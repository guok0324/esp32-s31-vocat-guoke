#include "modules/web/web_console.hpp"
#include "sdkconfig.h"
#if CONFIG_ESP_BOARD_ESP32_S31_VOCAT
#include "miniz.h"
#include "web_console_gzip.hpp"
#else
#include "modules/web/web_console_html.hpp"
#endif

#include <algorithm>
#include <atomic>
#include <cctype>
#include <charconv>
#include <climits>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dirent.h>
#include <fcntl.h>
#include <mutex>
#include <string>
#include <string_view>
#include <strings.h>
#include <sys/stat.h>
#include <unistd.h>
#include <vector>

#include "cJSON.h"
#include "esp_heap_caps.h"
#include "esp_http_server.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "esp_random.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "esp_wifi.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "lwip/sockets.h"

#include "brookesia/service_helper.hpp"
#include "modules/camera_capture.hpp"
#include "modules/power/clock_sync.hpp"
#include "modules/config/watch_config.hpp"
#include "modules/alarm/alarm_manager.hpp"
#include "modules/weather/weather_service.hpp"
#include "modules/display/display.hpp"
#include "modules/display/ui/ui_theme.hpp"
#include "modules/general_services.hpp"
#include "modules/cloud/cloud_client.hpp"
#include "modules/cloud/intercom.hpp"
#include "modules/media/music_session.hpp"
#include "modules/media/music_downloader.hpp"
#include "modules/power/battery.hpp"
#include "modules/storage/storage_manager.hpp"

namespace web {
namespace {

using namespace esp_brookesia;
using AudioPlaybackHelper = service::helper::AudioPlayback;
using DisplayHelper = service::helper::Display;

constexpr const char *TAG = "WebConsole";
constexpr uint16_t kControlPort = 80;
constexpr uint16_t kStreamPort = 81;
constexpr size_t kChunkBytes = 64 * 1024;
constexpr size_t kUploadChunkBytes = 64 * 1024;
constexpr size_t kMaxJsonBodyBytes = 4096;
constexpr size_t kMaxListEntries = 128;

std::mutex s_srv_mu;
httpd_handle_t s_ctrl_srv = nullptr;
httpd_handle_t s_stream_srv = nullptr;
std::atomic<bool> s_stream_active{false};
std::atomic<bool> s_stream_abort{false};
std::atomic<int> s_stream_fps_x10{0};
std::atomic<int> s_cached_brightness{80};

constexpr int kSessionSeconds = 15 * 60;
std::mutex s_lan_mu;
std::string s_pair_code;
std::string s_session_token;
int64_t s_pair_expires_us = 0;
int64_t s_session_expires_us = 0;
int64_t s_last_pair_prompt_us = -5000000;
unsigned s_pair_attempts = 0;

std::string header(httpd_req_t *req, const char *name, size_t maximum)
{
    const size_t len = httpd_req_get_hdr_value_len(req, name);
    if (!len || len > maximum) return {};
    std::string value(len + 1, '\0');
    if (httpd_req_get_hdr_value_str(req, name, value.data(), value.size()) != ESP_OK) return {};
    value.resize(len);
    return value;
}

bool valid_host(httpd_req_t *req, bool stream = false)
{
    const auto ip = WebConsole::current_ip();
    const auto host = header(req, "Host", 32);
    if (ip.empty()) return false;
    if (stream) return host == ip + ":81";
    return host == ip || host == ip + ":80";
}

bool same_origin(httpd_req_t *req)
{
    return httpd_req_get_hdr_value_len(req, "Origin") == 0 ||
           header(req, "Origin", 72) == "http://" + header(req, "Host", 32);
}

bool session_matches(const std::string &cookies)
{
    std::lock_guard<std::mutex> lock(s_lan_mu);
    if (s_session_token.empty() || esp_timer_get_time() >= s_session_expires_us) return false;
    const std::string expected = "vocat_lan=" + s_session_token;
    size_t start = 0;
    while (start < cookies.size()) {
        while (start < cookies.size() && cookies[start] == ' ') ++start;
        const size_t end = cookies.find(';', start);
        if (cookies.substr(start, end == std::string::npos ? end : end - start) == expected) return true;
        if (end == std::string::npos) break;
        start = end + 1;
    }
    return false;
}

int hex_val(char c)
{
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return 10 + (c - 'a');
    if (c >= 'A' && c <= 'F') return 10 + (c - 'A');
    return -1;
}

std::string url_decode(const std::string &in)
{
    std::string out;
    out.reserve(in.size());
    for (size_t i = 0; i < in.size(); ++i) {
        if (in[i] == '%' && i + 2 < in.size()) {
            const int hi = hex_val(in[i + 1]);
            const int lo = hex_val(in[i + 2]);
            if (hi >= 0 && lo >= 0) {
                out.push_back(static_cast<char>((hi << 4) | lo));
                i += 2;
                continue;
            }
        } else if (in[i] == '+') {
            out.push_back(' ');
            continue;
        }
        out.push_back(in[i]);
    }
    return out;
}

bool get_query_param(httpd_req_t *req, const char *key, std::string &out)
{
    out.clear();
    const size_t qlen = httpd_req_get_url_query_len(req);
    if (qlen == 0 || qlen > 512) {
        return false;
    }
    std::string qs(qlen + 1, '\0');
    if (httpd_req_get_url_query_str(req, qs.data(), qs.size()) != ESP_OK) {
        return false;
    }
    std::string val(qlen + 1, '\0');
    if (httpd_query_key_value(qs.c_str(), key, val.data(), val.size()) != ESP_OK) {
        return false;
    }
    val.resize(std::strlen(val.c_str()));
    out = url_decode(val);
    return true;
}

bool read_json_body(httpd_req_t *req, cJSON **out_root, std::string &err)
{
    *out_root = nullptr;
    if (req->content_len <= 0 || req->content_len > kMaxJsonBodyBytes) {
        err = "Invalid JSON body size";
        return false;
    }
    std::string body(req->content_len, '\0');
    size_t received = 0;
    while (received < static_cast<size_t>(req->content_len)) {
        const int r = httpd_req_recv(req, body.data() + received, req->content_len - received);
        if (r <= 0) {
            err = r == HTTPD_SOCK_ERR_TIMEOUT ? "Request body timed out" : "Failed to receive body";
            return false;
        }
        received += static_cast<size_t>(r);
    }
    cJSON *root = cJSON_ParseWithOpts(body.c_str(), nullptr, true);
    if (root == nullptr || !cJSON_IsObject(root)) {
        if (root) cJSON_Delete(root);
        err = "Malformed JSON";
        return false;
    }
    *out_root = root;
    return true;
}

esp_err_t send_json(httpd_req_t *req, cJSON *obj, const char *status = "200 OK")
{
    char *txt = cJSON_PrintUnformatted(obj);
    cJSON_Delete(obj);
    if (txt == nullptr) {
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "JSON OOM");
        return ESP_FAIL;
    }
    httpd_resp_set_status(req, status);
    httpd_resp_set_type(req, "application/json; charset=utf-8");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    const esp_err_t ret = httpd_resp_send(req, txt, std::strlen(txt));
    cJSON_free(txt);
    return ret;
}

esp_err_t send_error_json(httpd_req_t *req, const char *status, const std::string &msg)
{
    cJSON *root = cJSON_CreateObject();
    cJSON_AddBoolToObject(root, "ok", false);
    cJSON_AddStringToObject(root, "error", msg.c_str());
    return send_json(req, root, status);
}

using storage::normalize_user_sd_path;

bool is_valid_filename(const std::string &name)
{
    if (name.empty() || name.size() > 96 || name[0] == '.') {
        return false;
    }
    std::string path;
    if (!normalize_user_sd_path("/sdcard/" + name, path)) return false;
    for (unsigned char c : name) {
        if (c < 0x20 || c == '/' || c == '\\' || c == ':' || c == '*' ||
            c == '?' || c == '"' || c == '<' || c == '>' || c == '|' || c == 0x7F) {
            return false;
        }
    }
    return true;
}

const char *mime_for_path(const std::string &path)
{
    auto ends = [&](const char *ext) {
        const size_t el = std::strlen(ext);
        return path.size() > el && strcasecmp(path.c_str() + path.size() - el, ext) == 0;
    };
    if (ends(".jpg") || ends(".jpeg")) return "image/jpeg";
    if (ends(".png")) return "image/png";
    if (ends(".bmp")) return "image/bmp";
    if (ends(".webp")) return "image/webp";
    if (ends(".mp3")) return "audio/mpeg";
    if (ends(".wav")) return "audio/wav";
    if (ends(".flac")) return "audio/flac";
    if (ends(".aac")) return "audio/aac";
    if (ends(".ogg")) return "audio/ogg";
    if (ends(".m4a")) return "audio/mp4";
    if (ends(".mp4")) return "video/mp4";
    if (ends(".webm")) return "video/webm";
    if (ends(".mjpg") || ends(".mjpeg")) return "video/x-motion-jpeg";
    if (ends(".json")) return "application/json; charset=utf-8";
    if (ends(".txt") || ends(".log") || ends(".md")) return "text/plain; charset=utf-8";
    return "application/octet-stream";
}

/* ==================== Port 80 Handlers ==================== */

esp_err_t handle_index(httpd_req_t *req)
{
    if (!valid_host(req)) return send_error_json(req, "403 Forbidden", "Use the watch IP address");
    static constexpr const char *pair_page = R"html(<!doctype html><html lang="zh-CN"><head><meta charset="utf-8">
<meta name="viewport" content="width=device-width,initial-scale=1,viewport-fit=cover">
<meta name="theme-color" content="#edf3f7"><title>连接喵伴 · 局域网管理</title>
<style>
:root{color-scheme:light;--bg:#edf3f7;--card:#ffffff;--card-hi:#f4f8fb;--border:#d3e0ea;--text:#122b3e;--sub:#526a7d;--accent:#146495;--accent-d:#0e4f78;--green:#137452;--red:#c0344c;--shadow:0 16px 40px rgba(18,43,62,.10)}
*{box-sizing:border-box;margin:0;padding:0;-webkit-tap-highlight-color:transparent}
html,body{min-height:100%}
body{
  font-family:-apple-system,BlinkMacSystemFont,"SF Pro Text","Segoe UI","PingFang SC","Microsoft YaHei",sans-serif;
  background:radial-gradient(120% 80% at 50% 0%,#dcecf7 0%,var(--bg) 56%,#e6eff5 100%);
  color:var(--text);min-height:100dvh;display:flex;align-items:center;justify-content:center;
  padding:max(20px,env(safe-area-inset-top)) max(16px,env(safe-area-inset-right)) max(24px,env(safe-area-inset-bottom)) max(16px,env(safe-area-inset-left));
  line-height:1.5;
}
.card{
  width:100%;max-width:420px;background:var(--card);border:1px solid var(--border);
  border-radius:24px;padding:clamp(22px,6vw,34px) clamp(18px,5vw,30px);box-shadow:var(--shadow);
}
.hdr{display:flex;flex-direction:column;align-items:center;text-align:center;margin-bottom:24px}
.orb{
  width:56px;height:56px;border-radius:50%;
  background:linear-gradient(145deg,#1976ae,#0f4c73);
  color:#fff;font-weight:800;font-size:17px;letter-spacing:.4px;
  display:grid;place-items:center;margin-bottom:14px;
  box-shadow:0 8px 20px rgba(20,100,149,.26),0 0 0 5px rgba(20,100,149,.10);
}
h1{font-size:21px;font-weight:750;letter-spacing:-.2px;margin-bottom:6px}
.lead{font-size:13.5px;color:var(--sub);max-width:300px}
.otp-label{
  display:flex;align-items:center;justify-content:space-between;
  font-size:13px;font-weight:650;color:var(--text);margin-bottom:10px;
}
.otp-label span{font-size:12px;font-weight:500;color:var(--sub)}
.otp-wrap{position:relative;margin-bottom:14px}
.otp-grid{display:grid;grid-template-columns:repeat(6,minmax(0,1fr));gap:clamp(6px,2.2vw,10px)}
.slot{
  height:clamp(50px,13vw,58px);border-radius:14px;border:1.5px solid var(--border);
  background:var(--card-hi);display:flex;align-items:center;justify-content:center;
  font-size:clamp(22px,6vw,26px);font-weight:750;font-variant-numeric:tabular-nums;
  color:var(--text);transition:border-color .16s,background .16s,box-shadow .16s,transform .12s;
  position:relative;user-select:none;
}
.slot.filled{background:#fff;border-color:#7ba8c7;transform:scale(1.02)}
.slot.active{border-color:var(--accent);background:#fff;box-shadow:0 0 0 3.5px rgba(20,100,149,.16)}
.slot.active::after{
  content:"";width:2px;height:22px;border-radius:2px;background:var(--accent);
  animation:blink 1s steps(1) infinite;
}
.slot.filled.active::after{display:none}
.otp-grid.ok .slot{border-color:var(--green);background:#eefaf4;color:var(--green)}
.otp-grid.err{animation:shake .38s ease}
.otp-grid.err .slot{border-color:var(--red);background:#fff5f6;color:var(--red)}
.otp-input{
  position:absolute;inset:0;width:100%;height:100%;opacity:0;
  font-size:16px;border:0;outline:none;background:transparent;color:transparent;
  caret-color:transparent;z-index:2;
}
.status{
  min-height:22px;font-size:13px;color:var(--sub);text-align:center;margin-bottom:16px;
  display:flex;align-items:center;justify-content:center;gap:6px;
}
.status.err{color:var(--red);font-weight:600}
.status.ok{color:var(--green);font-weight:600}
.actions{display:flex;flex-direction:column;gap:10px}
.btn{
  width:100%;min-height:48px;border-radius:14px;border:1px solid transparent;
  font:inherit;font-size:15px;font-weight:650;cursor:pointer;
  display:inline-flex;align-items:center;justify-content:center;gap:8px;
  transition:background .16s,border-color .16s,transform .1s,opacity .16s;
}
.btn:active:not(:disabled){transform:scale(.985)}
.btn-primary{background:var(--accent);color:#fff;box-shadow:0 6px 16px rgba(20,100,149,.22)}
.btn-primary:hover:not(:disabled){background:var(--accent-d)}
.btn-primary:disabled{opacity:.48;cursor:not-allowed;box-shadow:none}
.btn-ghost{background:var(--card-hi);border-color:var(--border);color:var(--text);font-size:14px;font-weight:600}
.btn-ghost:hover:not(:disabled){background:#e6f0f7;border-color:#b8cedf}
.btn-ghost:disabled{opacity:.55;cursor:not-allowed}
.foot{
  margin-top:18px;padding-top:14px;border-top:1px solid #e7eff5;
  font-size:12px;color:var(--sub);text-align:center;
}
.spin{
  width:16px;height:16px;border-radius:50%;border:2px solid rgba(255,255,255,.35);
  border-top-color:#fff;animation:spin .7s linear infinite;display:none;
}
.loading .spin{display:inline-block}
@keyframes blink{0%,49%{opacity:1}50%,100%{opacity:0}}
@keyframes spin{to{transform:rotate(360deg)}}
@keyframes shake{0%,100%{transform:translateX(0)}20%,60%{transform:translateX(-6px)}40%,80%{transform:translateX(6px)}}
@media(max-width:380px){.card{border-radius:20px;padding:20px 15px}.orb{width:48px;height:48px;font-size:15px}h1{font-size:19px}}
@media(prefers-reduced-motion:reduce){*{animation:none!important;transition:none!important}}
</style></head><body>
<main class="card">
  <div class="hdr">
    <div class="orb">S31</div>
    <h1>连接喵伴控制台</h1>
    <p class="lead">输入桌宠屏幕上显示的 6 位配对码，输满后将自动验证进入</p>
  </div>
  <form id="pairForm" novalidate>
    <div class="otp-label"><label for="pairCode">六位配对码</label><span id="lenHint">0 / 6</span></div>
    <div class="otp-wrap" id="otpWrap">
      <div class="otp-grid" id="otpGrid" aria-hidden="true">
        <div class="slot"></div><div class="slot"></div><div class="slot"></div>
        <div class="slot"></div><div class="slot"></div><div class="slot"></div>
      </div>
      <input class="otp-input" id="pairCode" name="code" type="tel" inputmode="numeric" pattern="[0-9]*" maxlength="6" autocomplete="one-time-code" enterkeyhint="done" aria-label="六位数字配对码" autofocus required>
    </div>
    <p class="status" id="st" role="status" aria-live="polite">正在通知桌宠显示配对码...</p>
    <div class="actions">
      <button type="submit" class="btn btn-primary" id="btnSubmit" disabled><span class="spin" aria-hidden="true"></span><span id="btnText">连接控制台</span></button>
      <button type="button" class="btn btn-ghost" id="showCode">在桌宠上重新显示配对码</button>
    </div>
  </form>
  <p class="foot">也可在桌宠「设置 → 局域网管理」中查看 · 配对码 2 分钟内有效</p>
</main>
<script>
const f=document.getElementById('pairForm'),inp=document.getElementById('pairCode'),
grid=document.getElementById('otpGrid'),slots=[...grid.children],st=document.getElementById('st'),
btn=document.getElementById('btnSubmit'),btnTxt=document.getElementById('btnText'),
showBtn=document.getElementById('showCode'),lenHint=document.getElementById('lenHint');
let busy=false,lastTried='',autoTimer=null,cdTimer=null;
function setStatus(msg,cls=''){st.textContent=msg;st.className='status'+(cls?' '+cls:'');}
function render(focused){
  const v=inp.value;
  lenHint.textContent=v.length+' / 6';
  slots.forEach((s,i)=>{
    const ch=v[i]||'';
    s.textContent=ch;
    s.classList.toggle('filled',!!ch);
    const isActive=focused&&!busy&&(i===v.length||(v.length===6&&i===5));
    s.classList.toggle('active',isActive);
  });
  btn.disabled=busy||v.length!==6;
}
function setBusy(on){
  busy=on;
  btn.classList.toggle('loading',on);
  btnTxt.textContent=on?'正在验证...':'连接控制台';
  btn.disabled=on||inp.value.length!==6;
}
async function submitCode(code){
  if(busy||code.length!==6)return;
  clearTimeout(autoTimer);
  lastTried=code;
  grid.classList.remove('err','ok');
  setBusy(true);
  setStatus('正在验证配对码...');
  try{
    const r=await fetch('/api/local/session',{method:'POST',mode:'same-origin',
      headers:{'Content-Type':'application/json'},body:JSON.stringify({code,epoch_ms:Date.now()})});
    if(r.ok){
      grid.classList.add('ok');
      setStatus('配对成功，正在进入控制台...','ok');
      btnTxt.textContent='已连接';
      setTimeout(()=>location.reload(),180);
      return;
    }
    setBusy(false);
    grid.classList.remove('err');void grid.offsetWidth;grid.classList.add('err');
    setStatus('配对码错误或已过期，请核对桌宠屏幕','err');
    setTimeout(()=>{
      grid.classList.remove('err');
      if(inp.value===code){inp.value='';lastTried='';render(document.activeElement===inp);}
      inp.focus();
    },460);
  }catch{
    setBusy(false);
    lastTried='';
    setStatus('连接中断，请确认与桌宠在同一 Wi-Fi 后重试','err');
  }
}
function startCooldown(){
  clearInterval(cdTimer);
  let sec=5;
  showBtn.disabled=true;
  showBtn.textContent=`已在桌宠显示（${sec}s）`;
  cdTimer=setInterval(()=>{
    if(--sec<=0){clearInterval(cdTimer);showBtn.disabled=false;showBtn.textContent='在桌宠上重新显示配对码';}
    else showBtn.textContent=`已在桌宠显示（${sec}s）`;
  },1000);
}
async function showCode(manual){
  if(manual)startCooldown();
  try{
    const r=await fetch('/api/local/pairing-prompt',{method:'POST',mode:'same-origin'});
    if(r.ok){setStatus('请查看桌宠屏幕上的 6 位配对码');if(!manual)startCooldown();}
    else setStatus('请在桌宠「设置 → 局域网管理」中查看配对码');
  }catch{setStatus('请求未送达，请确认与桌宠在同一局域网','err');}
}
inp.addEventListener('input',()=>{
  const cleaned=inp.value.replace(/\D/g,'').slice(0,6);
  if(inp.value!==cleaned)inp.value=cleaned;
  grid.classList.remove('err','ok');
  if(cleaned.length<6)lastTried='';
  render(true);
  clearTimeout(autoTimer);
  if(cleaned.length===6&&!busy&&cleaned!==lastTried){
    autoTimer=setTimeout(()=>submitCode(cleaned),80);
  }
});
inp.addEventListener('focus',()=>render(true));
inp.addEventListener('blur',()=>render(false));
document.getElementById('otpWrap').addEventListener('click',()=>inp.focus());
f.addEventListener('submit',e=>{e.preventDefault();submitCode(inp.value.replace(/\D/g,'').slice(0,6));});
showBtn.onclick=()=>{showCode(true);inp.focus();};
render(document.activeElement===inp);
if(window.top===window&&document.visibilityState==='visible')showCode(false);
setTimeout(()=>{try{inp.focus();}catch{}},120);
</script></body></html>)html";
    httpd_resp_set_type(req, "text/html; charset=utf-8");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    httpd_resp_set_hdr(req, "X-Frame-Options", "DENY");
    const bool authorized = session_matches(header(req, "Cookie", 512));
    if (!authorized) return httpd_resp_send(req, pair_page, HTTPD_RESP_USE_STRLEN);
#if CONFIG_ESP_BOARD_ESP32_S31_VOCAT
    httpd_resp_set_hdr(req, "Vary", "Accept-Encoding");
    const auto encodings = header(req, "Accept-Encoding", 160);
    for (size_t pos = 0; pos < encodings.size();) {
        const auto start = encodings.find_first_not_of(" \t", pos);
        if (start == std::string::npos) break;
        const auto end = encodings.find(',', start);
        const auto token_end = encodings.find_first_of("; ,\t", start);
        if ((token_end == std::string::npos ? encodings.size() : token_end) - start == 4 &&
            strncasecmp(encodings.c_str() + start, "gzip", 4) == 0) {
            const auto quality = encodings.find("q=", start + 4);
            if (quality == std::string::npos || (end != std::string::npos && quality > end) ||
                std::strtof(encodings.c_str() + quality + 2, nullptr) > 0) {
                httpd_resp_set_hdr(req, "Content-Encoding", "gzip");
                return httpd_resp_send(req, reinterpret_cast<const char *>(kWebConsoleGzip), sizeof(kWebConsoleGzip));
            }
        }
        if (end == std::string::npos) break;
        pos = end + 1;
    }

    // gzip.compress emits a ten-byte header and an eight-byte trailer.
    auto *inflate = static_cast<tinfl_decompressor *>(heap_caps_malloc(sizeof(tinfl_decompressor), MALLOC_CAP_SPIRAM));
    auto *html = static_cast<unsigned char *>(heap_caps_malloc(kWebConsoleLength, MALLOC_CAP_SPIRAM));
    bool decoded = false;
    if (inflate && html) {
        tinfl_init(inflate);
        size_t input = sizeof(kWebConsoleGzip) - 18, output = kWebConsoleLength;
        decoded = tinfl_decompress(inflate, kWebConsoleGzip + 10, &input, html, html, &output,
                                   TINFL_FLAG_USING_NON_WRAPPING_OUTPUT_BUF) == TINFL_STATUS_DONE &&
                  output == kWebConsoleLength;
    }
    heap_caps_free(inflate);
    const esp_err_t result = decoded ? httpd_resp_send(req, reinterpret_cast<const char *>(html), kWebConsoleLength)
                                     : send_error_json(req, "503 Service Unavailable", "无法加载局域网控制台");
    heap_caps_free(html);
    return result;
#else
    return httpd_resp_send(req, kWebConsoleHtml, HTTPD_RESP_USE_STRLEN);
#endif
}

esp_err_t handle_pairing_prompt(httpd_req_t *req)
{
    if (!valid_host(req) || header(req, "Origin", 72) != "http://" + header(req, "Host", 32)) {
        return send_error_json(req, "403 Forbidden", "Invalid origin");
    }
    bool throttled;
    {
        std::lock_guard lock(s_lan_mu);
        const auto now = esp_timer_get_time();
        throttled = now - s_last_pair_prompt_us < 5000000;
        if (!throttled) s_last_pair_prompt_us = now;
    }
    if (!throttled && !Display::get_instance().request_lan_pairing_prompt()) {
        return send_error_json(req, "503 Service Unavailable", "请在桌宠设置中查看配对码");
    }
    httpd_resp_set_status(req, "202 Accepted");
    return httpd_resp_send(req, nullptr, 0);
}

esp_err_t handle_pair(httpd_req_t *req)
{
    if (!valid_host(req) || !same_origin(req)) {
        return send_error_json(req, "403 Forbidden", "Invalid origin");
    }
    cJSON *body = nullptr;
    std::string error;
    if (!read_json_body(req, &body, error)) return send_error_json(req, "400 Bad Request", error);
    const char *value = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(body, "code"));
    const std::string code = value ? value : "";
    const cJSON *j_epoch_ms = cJSON_GetObjectItemCaseSensitive(body, "epoch_ms");
    const std::time_t browser_epoch = cJSON_IsNumber(j_epoch_ms)
        ? static_cast<std::time_t>(j_epoch_ms->valuedouble / 1000.0) : 0;
    cJSON_Delete(body);

    std::string cookie;
    {
        std::unique_lock<std::mutex> lock(s_lan_mu);
        const int64_t now = esp_timer_get_time();
        if (s_pair_code.empty() || now >= s_pair_expires_us || s_pair_attempts >= 5 || code != s_pair_code) {
            if (++s_pair_attempts >= 5) s_pair_code.clear();
            lock.unlock();
            return send_error_json(req, "401 Unauthorized", "Pairing code expired or invalid");
        }
        s_pair_code.clear();
        uint8_t nonce[16]{};
        esp_fill_random(nonce, sizeof(nonce));
        char token[33]{};
        for (size_t i = 0; i < sizeof(nonce); ++i) {
            snprintf(token + i * 2, 3, "%02x", static_cast<unsigned>(nonce[i]));
        }
        s_session_token = token;
        s_session_expires_us = now + static_cast<int64_t>(kSessionSeconds) * 1000000;
        cookie = "vocat_lan=" + s_session_token + "; Path=/; HttpOnly; SameSite=Strict; Max-Age=" +
                 std::to_string(kSessionSeconds);
    }
    if (browser_epoch > 0) {
        watch_clock::apply_time(browser_epoch, watch_clock::Source::LocalWeb, false);
    }
    httpd_resp_set_hdr(req, "Set-Cookie", cookie.c_str());
    cJSON *result = cJSON_CreateObject();
    cJSON_AddBoolToObject(result, "ok", true);
    return send_json(req, result);
}

esp_err_t require_session(httpd_req_t *req)
{
    if (!valid_host(req) || (req->method == HTTP_POST && !same_origin(req))) {
        return send_error_json(req, "403 Forbidden", "Invalid origin");
    }
    if (!session_matches(header(req, "Cookie", 512))) {
        return send_error_json(req, "401 Unauthorized", "Pairing required");
    }
    const auto *route = static_cast<const httpd_uri_t *>(req->user_ctx);
    return route->handler(req);
}

esp_err_t handle_time_sync(httpd_req_t *req)
{
    cJSON *body = nullptr;
    std::string error;
    if (!read_json_body(req, &body, error)) return send_error_json(req, "400 Bad Request", error);
    const cJSON *j_ms = cJSON_GetObjectItemCaseSensitive(body, "epoch_ms");
    const cJSON *j_sec = cJSON_GetObjectItemCaseSensitive(body, "epoch");
    const bool force = cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(body, "force"));
    std::time_t epoch = 0;
    if (cJSON_IsNumber(j_ms) && j_ms->valuedouble > 0) {
        epoch = static_cast<std::time_t>(j_ms->valuedouble / 1000.0);
    } else if (cJSON_IsNumber(j_sec) && j_sec->valuedouble > 0) {
        epoch = static_cast<std::time_t>(j_sec->valuedouble);
    }
    cJSON_Delete(body);
    if (!watch_clock::valid_epoch(static_cast<int64_t>(epoch))) {
        return send_error_json(req, "400 Bad Request", "无效时间戳");
    }
    const bool applied = watch_clock::apply_time(epoch, watch_clock::Source::LocalWeb, force);
    cJSON *resp = cJSON_CreateObject();
    cJSON_AddBoolToObject(resp, "ok", true);
    cJSON_AddBoolToObject(resp, "applied", applied);
    cJSON_AddBoolToObject(resp, "clock_calibrated", watch_clock::is_calibrated());
    cJSON_AddStringToObject(resp, "clock_source", watch_clock::source_label());
    return send_json(req, resp);
}

esp_err_t handle_status(httpd_req_t *req)
{
    cJSON *root = cJSON_CreateObject();
    cJSON_AddBoolToObject(root, "ok", true);
    cJSON_AddBoolToObject(root, "clock_calibrated", watch_clock::is_calibrated());
    cJSON_AddStringToObject(root, "clock_source", watch_clock::source_label());
    cJSON_AddStringToObject(root, "ip", WebConsole::current_ip().c_str());
    cJSON_AddStringToObject(root, "wifi_phy", WebConsole::negotiated_phy_mode().c_str());

    wifi_ap_record_t ap{};
    if (esp_wifi_sta_get_ap_info(&ap) == ESP_OK) {
        char ssid[33] = {};
        std::memcpy(ssid, ap.ssid, 32);
        cJSON_AddStringToObject(root, "ssid", ssid);
        cJSON_AddNumberToObject(root, "rssi", ap.rssi);
    } else {
        cJSON_AddStringToObject(root, "ssid", "");
        cJSON_AddNumberToObject(root, "rssi", 0);
    }

    const auto batt = battery::get();
    cJSON *jb = cJSON_CreateObject();
    cJSON_AddBoolToObject(jb, "valid", batt.valid);
    cJSON_AddBoolToObject(jb, "charging", batt.charging);
    cJSON_AddNumberToObject(jb, "percent", batt.percent);
    cJSON_AddNumberToObject(jb, "voltage_mv", batt.voltage_mv);
    cJSON_AddNumberToObject(jb, "current_ma", batt.current_ma);
    cJSON_AddItemToObject(root, "battery", jb);

    const bool sd_ok = storage::sd_ready();
    cJSON *jsd = cJSON_CreateObject();
    cJSON_AddBoolToObject(jsd, "mounted", sd_ok);
    if (!sd_ok) cJSON_AddStringToObject(jsd, "message", storage::sd_unavailable_message());
    cJSON_AddNumberToObject(jsd, "free_mb", sd_ok ? (static_cast<double>(storage::free_kb()) / 1024.0) : 0.0);
    cJSON_AddNumberToObject(jsd, "total_mb", sd_ok ? (static_cast<double>(storage::total_kb()) / 1024.0) : 0.0);
    cJSON_AddItemToObject(root, "sd", jsd);

    cJSON_AddNumberToObject(root, "psram_free_kb", heap_caps_get_free_size(MALLOC_CAP_SPIRAM) / 1024);
    cJSON_AddNumberToObject(root, "psram_total_kb", heap_caps_get_total_size(MALLOC_CAP_SPIRAM) / 1024);
    multi_heap_info_t sram{};
    heap_caps_get_info(&sram, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    cJSON_AddNumberToObject(root, "sram_free_kb", sram.total_free_bytes / 1024);
    cJSON_AddNumberToObject(root, "sram_free_bytes", sram.total_free_bytes);
    cJSON_AddNumberToObject(root, "sram_largest_free_bytes", sram.largest_free_block);
    cJSON_AddNumberToObject(root, "sram_min_free_bytes", sram.minimum_free_bytes);
    cJSON_AddNumberToObject(root, "uptime_s", static_cast<double>(esp_timer_get_time() / 1000000LL));
    cJSON_AddStringToObject(root, "screen", Display::get_instance().current_screen_name().c_str());
    cJSON_AddNumberToObject(root, "volume", GeneralServices::get_instance().user_volume(70));
    cJSON_AddBoolToObject(root, "muted", GeneralServices::get_instance().is_muted());
    cJSON_AddNumberToObject(root, "brightness", s_cached_brightness.load());
    cJSON_AddNumberToObject(root, "alarm_count", static_cast<double>(watch_alarm::AlarmManager::get_instance().list_alarms().size()));
    cJSON_AddBoolToObject(root, "alarm_ringing", watch_alarm::AlarmManager::get_instance().is_ringing());
    cJSON_AddNumberToObject(root, "notify_count", static_cast<double>(watch_alarm::AlarmManager::get_instance().list_notifications().size()));
    {
        const auto ws = watch_weather::WeatherService::get_instance().snapshot();
        cJSON *jw = cJSON_CreateObject();
        cJSON_AddBoolToObject(jw, "valid", ws.valid);
        cJSON_AddStringToObject(jw, "city", ws.city_name.c_str());
        cJSON_AddNumberToObject(jw, "temp", ws.temp);
        cJSON_AddNumberToObject(jw, "min", ws.min_temp);
        cJSON_AddNumberToObject(jw, "max", ws.max_temp);
        cJSON_AddStringToObject(jw, "skycon_cn", ws.skycon_cn.c_str());
        cJSON_AddNumberToObject(jw, "aqi", ws.aqi_chn);
        cJSON_AddStringToObject(jw, "aqi_desc", ws.aqi_desc.c_str());
        cJSON_AddItemToObject(root, "weather", jw);
    }
    cJSON_AddNumberToObject(root, "camera_leases", camera_capture::active_leases());
    cJSON_AddBoolToObject(root, "stream_active", s_stream_active.load());
    cJSON_AddNumberToObject(root, "stream_fps", static_cast<double>(s_stream_fps_x10.load()) / 10.0);
    cJSON_AddBoolToObject(root, "web_stream_enabled", watch_config::get().web_stream_enabled);
    cJSON_AddNumberToObject(root, "ui_theme", watch_config::get().ui_theme);

    return send_json(req, root);
}

esp_err_t handle_get_config(httpd_req_t *req)
{
    const auto cfg = watch_config::get();
    cJSON *root = cJSON_CreateObject();
    cJSON_AddBoolToObject(root, "ok", true);
    cJSON_AddStringToObject(root, "music_api_url", cfg.music_api_url.c_str());
    cJSON_AddStringToObject(root, "music_platform", cfg.music_platform.c_str());
    cJSON_AddBoolToObject(root, "has_music_api_key", watch_config::has_music_api_key());
    cJSON_AddBoolToObject(root, "custom_music_api_key", watch_config::has_custom_music_api_key());
    cJSON_AddBoolToObject(root, "has_caiyun_token", watch_config::has_caiyun_token());
    cJSON_AddBoolToObject(root, "custom_caiyun_token", watch_config::has_custom_caiyun_token());
    cJSON_AddNumberToObject(root, "cam_quality", cfg.cam_quality);
    cJSON_AddNumberToObject(root, "cam_stream_fps", cfg.cam_stream_fps);
    cJSON_AddNumberToObject(root, "cam_orientation", cfg.cam_orientation);
    cJSON_AddBoolToObject(root, "cam_fullscreen", cfg.cam_fullscreen);
    cJSON_AddBoolToObject(root, "web_stream_enabled", cfg.web_stream_enabled);
    cJSON_AddNumberToObject(root, "ui_theme", cfg.ui_theme);
    return send_json(req, root);
}

esp_err_t handle_post_config(httpd_req_t *req)
{
    cJSON *body = nullptr;
    std::string err;
    if (!read_json_body(req, &body, err)) {
        return send_error_json(req, "400 Bad Request", err);
    }

    bool abort_stream = false;
    bool theme_changed = false;
    bool caiyun_updated = false;
    int new_theme = 0;
    const bool saved = watch_config::update_and_save([&](watch_config::Config &c) {
        if (cJSON *v = cJSON_GetObjectItemCaseSensitive(body, "ui_theme"); cJSON_IsNumber(v)) {
            int idx = v->valueint;
            if (idx < 0) idx = 0;
            if (idx > 2) idx = 2;
            c.ui_theme = idx;
            new_theme = idx;
            theme_changed = true;
        }
        if (cJSON *v = cJSON_GetObjectItemCaseSensitive(body, "music_api_url"); cJSON_IsString(v) && v->valuestring[0]) {
            c.music_api_url = v->valuestring;
        }
        if (cJSON *v = cJSON_GetObjectItemCaseSensitive(body, "music_platform"); cJSON_IsString(v) && v->valuestring[0]) {
            c.music_platform = v->valuestring;
        }
        if (cJSON *v = cJSON_GetObjectItemCaseSensitive(body, "clear_music_api_key"); cJSON_IsTrue(v)) {
            c.music_api_key.clear();
        } else if (cJSON *v = cJSON_GetObjectItemCaseSensitive(body, "music_api_key"); cJSON_IsString(v) && v->valuestring[0]) {
            c.music_api_key = v->valuestring;
        }
        if (cJSON *v = cJSON_GetObjectItemCaseSensitive(body, "clear_caiyun_token"); cJSON_IsTrue(v)) {
            c.caiyun_api_token.clear();
            caiyun_updated = true;
        } else if (cJSON *v = cJSON_GetObjectItemCaseSensitive(body, "caiyun_token"); cJSON_IsString(v) && v->valuestring[0]) {
            c.caiyun_api_token = v->valuestring;
            caiyun_updated = true;
        }
        if (cJSON *v = cJSON_GetObjectItemCaseSensitive(body, "cam_quality"); cJSON_IsNumber(v)) {
            c.cam_quality = v->valueint;
        }
        if (cJSON *v = cJSON_GetObjectItemCaseSensitive(body, "cam_stream_fps"); cJSON_IsNumber(v)) {
            c.cam_stream_fps = v->valueint;
        }
        if (cJSON *v = cJSON_GetObjectItemCaseSensitive(body, "cam_orientation"); cJSON_IsNumber(v)) {
            c.cam_orientation = v->valueint;
        }
        if (cJSON *v = cJSON_GetObjectItemCaseSensitive(body, "cam_fullscreen"); cJSON_IsBool(v)) {
            c.cam_fullscreen = cJSON_IsTrue(v);
        }
        if (cJSON *v = cJSON_GetObjectItemCaseSensitive(body, "web_stream_enabled"); cJSON_IsBool(v)) {
            c.web_stream_enabled = cJSON_IsTrue(v);
            if (!c.web_stream_enabled) abort_stream = true;
        }
    });
    cJSON_Delete(body);

    if (saved && abort_stream) {
        s_stream_abort.store(true, std::memory_order_release);
    }
    if (saved && theme_changed) {
        watch_ui::set_theme(new_theme, false);
    }
    if (saved && caiyun_updated) {
        watch_weather::WeatherService::get_instance().request_refresh(true);
    }

    cJSON *resp = cJSON_CreateObject();
    cJSON_AddBoolToObject(resp, "ok", saved);
    if (!saved) {
        cJSON_AddStringToObject(resp, "error", "NVS persistence failed");
        return send_json(req, resp, "500 Internal Server Error");
    }
    return send_json(req, resp);
}

esp_err_t handle_control(httpd_req_t *req)
{
    cJSON *body = nullptr;
    std::string err;
    if (!read_json_body(req, &body, err)) {
        return send_error_json(req, "400 Bad Request", err);
    }
    cJSON *ja = cJSON_GetObjectItemCaseSensitive(body, "action");
    if (!cJSON_IsString(ja) || !ja->valuestring[0]) {
        cJSON_Delete(body);
        return send_error_json(req, "400 Bad Request", "Missing action");
    }
    const std::string action = ja->valuestring;
    std::string msg = "OK";
    bool ok = true;

    if ((action == "reboot" && (watch_intercom::busy() || watch_cloud::CloudClient::get_instance().viewing())) ||
        (action == "open_app" && watch_intercom::foreground_call())) {
        cJSON_Delete(body);
        return send_error_json(req, "409 Conflict", "请先结束远程查看或通话");
    }
    if (action == "open_app") {
        cJSON *japp = cJSON_GetObjectItemCaseSensitive(body, "app");
        const std::string app = (cJSON_IsString(japp) && japp->valuestring) ? japp->valuestring : "";
        std::string active_app;
        ok = Display::get_instance().open_app(app, active_app, err, false);
        msg = ok ? ("已切换至 " + active_app) : err;
    } else if (action == "set_volume") {
        cJSON *jv = cJSON_GetObjectItemCaseSensitive(body, "value");
        const int vol = cJSON_IsNumber(jv) ? std::clamp(jv->valueint, 0, 100) : 70;
        GeneralServices::get_instance().set_user_volume(vol);
        if (AudioPlaybackHelper::is_available()) {
            AudioPlaybackHelper::call_function_async(AudioPlaybackHelper::FunctionId::SetVolume, static_cast<double>(vol));
        }
        msg = (vol == 0) ? "已静音 (0%)" : ("音量已设为 " + std::to_string(vol) + "%");
    } else if (action == "toggle_mute") {
        GeneralServices::get_instance().toggle_mute();
        msg = GeneralServices::get_instance().is_muted() ? "已开启静音" : "已取消静音";
    } else if (action == "set_mute") {
        cJSON *jm = cJSON_GetObjectItemCaseSensitive(body, "muted");
        const bool m = cJSON_IsTrue(jm);
        GeneralServices::get_instance().set_muted(m);
        msg = m ? "已开启静音" : "已取消静音";
    } else if (action == "set_brightness") {
        cJSON *jv = cJSON_GetObjectItemCaseSensitive(body, "value");
        const int bri = cJSON_IsNumber(jv) ? std::clamp(jv->valueint, 10, 100) : 80;
        s_cached_brightness.store(bri);
        if (DisplayHelper::is_available()) {
            DisplayHelper::call_function_async(
                DisplayHelper::FunctionId::SetBacklightBrightness,
                static_cast<double>(Display::get_instance().output_id()),
                static_cast<double>(bri));
        }
        msg = "亮度已设为 " + std::to_string(bri) + "%";
    } else if (action == "camera_stream_enable") {
        cJSON *je = cJSON_GetObjectItemCaseSensitive(body, "enabled");
        const bool en = cJSON_IsTrue(je);
        ok = WebConsole::get_instance().set_stream_enabled(en);
        msg = en ? "已允许局域网相机共享" : "已关闭局域网相机共享";
    } else if (action == "camera_save_photo") {
        storage::mount();
        storage::SdAccess sd;
        if (!sd) {
            ok = false;
            err = storage::sd_unavailable_message();
        } else if (!camera_capture::acquire(camera_capture::Lease::Snapshot)) {
            ok = false;
            err = "摄像头启动失败";
        } else {
            std::vector<uint8_t> jpg;
            const int q = watch_config::get().cam_quality;
            const bool got = camera_capture::capture_jpeg_frame(jpg, std::max(q, 80), true);
            camera_capture::release(camera_capture::Lease::Snapshot);
            if (!got || jpg.empty()) {
                ok = false;
                err = "拍照编码失败";
            } else {
                std::string path;
                ok = storage::save_photo(jpg.data(), jpg.size(), path);
                if (ok) {
                    Display::get_instance().refresh_storage_screens(true);
                    msg = "已保存 " + path;
                } else {
                    err = "保存照片失败";
                }
            }
        }
    } else if (action == "reboot") {
        msg = "手表将在 500ms 后重启";
        auto sched = GeneralServices::get_instance().task_scheduler();
        if (sched) {
            sched->post_delayed([]() { esp_restart(); }, 500);
        } else {
            esp_restart();
        }
    } else {
        ok = false;
        err = "未知控制动作: " + action;
    }

    cJSON_Delete(body);
    if (!ok) {
        return send_error_json(req, "400 Bad Request", err.empty() ? msg : err);
    }
    cJSON *resp = cJSON_CreateObject();
    cJSON_AddBoolToObject(resp, "ok", true);
    cJSON_AddStringToObject(resp, "message", msg.c_str());
    return send_json(req, resp);
}

esp_err_t handle_camera_snapshot(httpd_req_t *req)
{
    if (!watch_config::get().web_stream_enabled) {
        return send_error_json(req, "403 Forbidden", "局域网相机共享已关闭");
    }
    std::string hd_str;
    const bool hd = get_query_param(req, "hd", hd_str) && (hd_str == "1" || hd_str == "true");

    if (!camera_capture::acquire(camera_capture::Lease::Snapshot)) {
        return send_error_json(req, "503 Service Unavailable", "摄像头启动失败");
    }
    std::vector<uint8_t> jpg;
    const int q = watch_config::get().cam_quality;
    const bool ok = camera_capture::capture_jpeg_frame(jpg, q, hd);
    camera_capture::release(camera_capture::Lease::Snapshot);

    if (!ok || jpg.empty()) {
        return send_error_json(req, "500 Internal Server Error", "抓拍失败");
    }
    httpd_resp_set_type(req, "image/jpeg");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    return httpd_resp_send(req, reinterpret_cast<const char *>(jpg.data()), jpg.size());
}

esp_err_t handle_music_status(httpd_req_t *req)
{
    auto &ms = media::MusicSession::get_instance();
    const auto st = ms.snapshot(true);
    cJSON *root = cJSON_CreateObject();
    cJSON_AddBoolToObject(root, "ok", true);
    cJSON_AddStringToObject(root, "source", media::music_source_name(st.source));
    cJSON_AddStringToObject(root, "status", media::play_status_name(st.state));
    cJSON_AddStringToObject(root, "title", st.title.c_str());
    cJSON_AddStringToObject(root, "artist", st.artist.c_str());
    cJSON_AddStringToObject(root, "track_id", st.track_id.c_str());
    cJSON_AddNumberToObject(root, "elapsed_ms", st.elapsed_ms);
    cJSON_AddNumberToObject(root, "duration_ms", st.duration_ms);
    cJSON_AddBoolToObject(root, "http_active", st.buffering || st.buffer_capacity > 0);
    cJSON_AddNumberToObject(root, "http_filled", st.buffer_bytes);
    cJSON_AddNumberToObject(root, "http_cap", st.buffer_capacity);
    cJSON_AddNumberToObject(root, "http_kbps", st.buffer_speed_kbps);
    auto locals = ms.cached_local_tracks();
    if (locals.empty()) {
        locals = ms.scan_local_tracks();
    }
    int sd_count = 0;
    for (const auto &t : locals) {
        if (t.url.starts_with("file://sdcard/")) sd_count++;
    }
    cJSON_AddNumberToObject(root, "local_count", sd_count);
    return send_json(req, root);
}

esp_err_t handle_music_tracks(httpd_req_t *req)
{
    std::string refresh;
    const bool force_scan = get_query_param(req, "refresh", refresh) && (refresh == "1" || refresh == "true");
    auto &ms = media::MusicSession::get_instance();
    auto tracks = force_scan ? ms.scan_local_tracks() : ms.cached_local_tracks();
    if (tracks.empty()) {
        tracks = ms.scan_local_tracks();
    }
    cJSON *root = cJSON_CreateObject();
    cJSON_AddBoolToObject(root, "ok", true);
    cJSON *sd_arr = cJSON_AddArrayToObject(root, "sd_tracks");
    cJSON *bi_arr = cJSON_AddArrayToObject(root, "builtin_tracks");
    if (!storage::sd_ready()) cJSON_AddStringToObject(root, "sd_message", storage::sd_unavailable_message());
    for (const auto &t : tracks) {
        cJSON *it = cJSON_CreateObject();
        cJSON_AddStringToObject(it, "track_id", t.track_id.c_str());
        cJSON_AddStringToObject(it, "title", t.title.c_str());
        cJSON_AddStringToObject(it, "artist", t.artist.c_str());
        cJSON_AddStringToObject(it, "source_label", t.source_label.c_str());
        cJSON_AddStringToObject(it, "url", t.url.c_str());
        if (t.url.starts_with("file://sdcard/")) {
            cJSON_AddItemToArray(sd_arr, it);
        } else {
            cJSON_AddItemToArray(bi_arr, it);
        }
    }
    return send_json(req, root);
}

esp_err_t handle_notify_get(httpd_req_t *req)
{
    auto &mgr = watch_alarm::AlarmManager::get_instance();
    const auto list = mgr.list_notifications();
    cJSON *root = cJSON_CreateObject();
    cJSON_AddBoolToObject(root, "ok", true);
    cJSON *arr = cJSON_AddArrayToObject(root, "notifications");
    for (const auto &n : list) {
        cJSON *it = cJSON_CreateObject();
        cJSON_AddNumberToObject(it, "id", n.id);
        cJSON_AddStringToObject(it, "source", n.source.c_str());
        cJSON_AddStringToObject(it, "title", n.title.c_str());
        cJSON_AddStringToObject(it, "body", n.body.c_str());
        cJSON_AddNumberToObject(it, "created_ms", static_cast<double>(n.created_us / 1000LL));
        cJSON_AddItemToArray(arr, it);
    }
    return send_json(req, root);
}

esp_err_t handle_notify_post(httpd_req_t *req)
{
    cJSON *body = nullptr;
    std::string err;
    if (!read_json_body(req, &body, err)) {
        return send_error_json(req, "400 Bad Request", err);
    }
    auto &mgr = watch_alarm::AlarmManager::get_instance();
    cJSON *ja = cJSON_GetObjectItemCaseSensitive(body, "action");
    const std::string action = (cJSON_IsString(ja) && ja->valuestring) ? ja->valuestring : "push";
    if (action == "clear") {
        mgr.clear_notifications();
        cJSON_Delete(body);
        cJSON *resp = cJSON_CreateObject();
        cJSON_AddBoolToObject(resp, "ok", true);
        cJSON_AddStringToObject(resp, "message", "已清空通知");
        return send_json(req, resp);
    }
    if (action == "dismiss") {
        cJSON *jid = cJSON_GetObjectItemCaseSensitive(body, "id");
        const uint32_t id = cJSON_IsNumber(jid) ? static_cast<uint32_t>(jid->valueint) : 0;
        mgr.dismiss_notification(id);
        cJSON_Delete(body);
        cJSON *resp = cJSON_CreateObject();
        cJSON_AddBoolToObject(resp, "ok", true);
        return send_json(req, resp);
    }
    cJSON *jt = cJSON_GetObjectItemCaseSensitive(body, "title");
    cJSON *jb = cJSON_GetObjectItemCaseSensitive(body, "body");
    cJSON *js = cJSON_GetObjectItemCaseSensitive(body, "source");
    const std::string title = (cJSON_IsString(jt) && jt->valuestring) ? jt->valuestring : "局域网提醒";
    const std::string msg_body = (cJSON_IsString(jb) && jb->valuestring) ? jb->valuestring : "";
    const std::string src = (cJSON_IsString(js) && js->valuestring && js->valuestring[0]) ? js->valuestring : "Web总控";
    cJSON_Delete(body);

    const uint32_t nid = mgr.push_notification(title, msg_body, src);
    cJSON *resp = cJSON_CreateObject();
    cJSON_AddBoolToObject(resp, "ok", true);
    cJSON_AddNumberToObject(resp, "id", nid);
    cJSON_AddStringToObject(resp, "message", "通知已推送到手表");
    return send_json(req, resp);
}

esp_err_t handle_alarms_get(httpd_req_t *req)
{
    auto &mgr = watch_alarm::AlarmManager::get_instance();
    const auto list = mgr.list_alarms();
    cJSON *root = cJSON_CreateObject();
    cJSON_AddBoolToObject(root, "ok", true);
    cJSON_AddBoolToObject(root, "ringing", mgr.is_ringing());
    cJSON *arr = cJSON_AddArrayToObject(root, "alarms");
    for (const auto &a : list) {
        cJSON *it = cJSON_CreateObject();
        cJSON_AddNumberToObject(it, "id", a.id);
        cJSON_AddNumberToObject(it, "hour", a.hour);
        cJSON_AddNumberToObject(it, "minute", a.minute);
        cJSON_AddNumberToObject(it, "repeat_mask", a.repeat_mask);
        cJSON_AddStringToObject(it, "repeat_text", watch_alarm::format_repeat_mask(a.repeat_mask).c_str());
        cJSON_AddBoolToObject(it, "enabled", a.enabled);
        cJSON_AddStringToObject(it, "label", a.label.c_str());
        cJSON_AddItemToArray(arr, it);
    }
    return send_json(req, root);
}

esp_err_t handle_alarms_post(httpd_req_t *req)
{
    cJSON *body = nullptr;
    std::string err;
    if (!read_json_body(req, &body, err)) {
        return send_error_json(req, "400 Bad Request", err);
    }
    auto &mgr = watch_alarm::AlarmManager::get_instance();
    cJSON *ja = cJSON_GetObjectItemCaseSensitive(body, "action");
    const std::string action = (cJSON_IsString(ja) && ja->valuestring) ? ja->valuestring : "upsert";
    cJSON *resp = cJSON_CreateObject();

    if (action == "delete") {
        cJSON *jid = cJSON_GetObjectItemCaseSensitive(body, "id");
        const uint8_t id = cJSON_IsNumber(jid) ? static_cast<uint8_t>(jid->valueint) : 0;
        const bool ok = mgr.remove_alarm(id);
        cJSON_Delete(body);
        cJSON_AddBoolToObject(resp, "ok", ok);
        cJSON_AddStringToObject(resp, "message", ok ? "闹钟已删除" : "未找到该闹钟");
        return send_json(req, resp, ok ? "200 OK" : "404 Not Found");
    }
    if (action == "toggle") {
        cJSON *jid = cJSON_GetObjectItemCaseSensitive(body, "id");
        cJSON *je = cJSON_GetObjectItemCaseSensitive(body, "enabled");
        const uint8_t id = cJSON_IsNumber(jid) ? static_cast<uint8_t>(jid->valueint) : 0;
        const bool ok = mgr.set_enabled(id, cJSON_IsTrue(je));
        cJSON_Delete(body);
        cJSON_AddBoolToObject(resp, "ok", ok);
        return send_json(req, resp, ok ? "200 OK" : "404 Not Found");
    }
    if (action == "dismiss") {
        mgr.dismiss_ringing();
        cJSON_Delete(body);
        cJSON_AddBoolToObject(resp, "ok", true);
        return send_json(req, resp);
    }
    if (action == "snooze") {
        mgr.snooze_ringing(5);
        cJSON_Delete(body);
        cJSON_AddBoolToObject(resp, "ok", true);
        return send_json(req, resp);
    }

    watch_alarm::AlarmItem item{};
    if (cJSON *jid = cJSON_GetObjectItemCaseSensitive(body, "id"); cJSON_IsNumber(jid) && jid->valueint > 0) {
        item.id = static_cast<uint8_t>(jid->valueint);
    }
    if (cJSON *jh = cJSON_GetObjectItemCaseSensitive(body, "hour"); cJSON_IsNumber(jh)) {
        item.hour = static_cast<uint8_t>(std::clamp(jh->valueint, 0, 23));
    }
    if (cJSON *jm = cJSON_GetObjectItemCaseSensitive(body, "minute"); cJSON_IsNumber(jm)) {
        item.minute = static_cast<uint8_t>(std::clamp(jm->valueint, 0, 59));
    }
    if (cJSON *jr = cJSON_GetObjectItemCaseSensitive(body, "repeat_mask"); cJSON_IsNumber(jr)) {
        item.repeat_mask = static_cast<uint8_t>(jr->valueint & 0x7F);
    }
    if (cJSON *je = cJSON_GetObjectItemCaseSensitive(body, "enabled"); cJSON_IsBool(je)) {
        item.enabled = cJSON_IsTrue(je);
    }
    if (cJSON *jl = cJSON_GetObjectItemCaseSensitive(body, "label"); cJSON_IsString(jl) && jl->valuestring[0]) {
        item.label = jl->valuestring;
    }
    cJSON_Delete(body);

    const uint8_t saved_id = mgr.upsert_alarm(item);
    if (saved_id == 0) {
        cJSON_Delete(resp);
        return send_error_json(req, "400 Bad Request", "闹钟数量已达上限(6个)");
    }
    cJSON_AddBoolToObject(resp, "ok", true);
    cJSON_AddNumberToObject(resp, "id", saved_id);
    cJSON_AddStringToObject(resp, "message", "闹钟已保存");
    return send_json(req, resp);
}

esp_err_t handle_weather_get(httpd_req_t *req)
{
    auto &ws = watch_weather::WeatherService::get_instance();
    const auto s = ws.snapshot();
    const auto cities = ws.cities();

    cJSON *root = cJSON_CreateObject();
    cJSON_AddBoolToObject(root, "ok", true);
    cJSON_AddBoolToObject(root, "valid", s.valid);
    cJSON_AddBoolToObject(root, "fetching", s.fetching);
    cJSON_AddBoolToObject(root, "has_token", watch_config::has_caiyun_token());
    cJSON_AddStringToObject(root, "error", s.error.c_str());
    cJSON_AddNumberToObject(root, "active_city_index", s.active_city_index);
    cJSON_AddStringToObject(root, "city", s.city_name.c_str());
    cJSON_AddNumberToObject(root, "lon", s.lon);
    cJSON_AddNumberToObject(root, "lat", s.lat);
    cJSON_AddNumberToObject(root, "temp", s.temp);
    cJSON_AddNumberToObject(root, "apparent_temp", s.apparent_temp);
    cJSON_AddNumberToObject(root, "min_temp", s.min_temp);
    cJSON_AddNumberToObject(root, "max_temp", s.max_temp);
    cJSON_AddNumberToObject(root, "humidity_pct", s.humidity_pct);
    cJSON_AddStringToObject(root, "skycon", s.skycon.c_str());
    cJSON_AddStringToObject(root, "skycon_cn", s.skycon_cn.c_str());
    cJSON_AddNumberToObject(root, "aqi", s.aqi_chn);
    cJSON_AddStringToObject(root, "aqi_desc", s.aqi_desc.c_str());
    cJSON_AddNumberToObject(root, "pm25", s.pm25);
    cJSON_AddNumberToObject(root, "uv_index", s.uv_index);
    cJSON_AddStringToObject(root, "uv_desc", s.uv_desc.c_str());
    cJSON_AddStringToObject(root, "wind_dir", s.wind_dir_cn.c_str());
    cJSON_AddNumberToObject(root, "wind_level", s.wind_level);
    cJSON_AddNumberToObject(root, "wind_speed_kmh", s.wind_speed_kmh);
    cJSON_AddNumberToObject(root, "updated_age_s",
                            s.updated_us > 0 ? static_cast<double>((esp_timer_get_time() - s.updated_us) / 1000000LL) : -1);

    cJSON *life = cJSON_CreateObject();
    cJSON_AddStringToObject(life, "dressing", s.dressing.desc.c_str());
    cJSON_AddStringToObject(life, "comfort", s.comfort.desc.c_str());
    cJSON_AddStringToObject(life, "cold_risk", s.cold_risk.desc.c_str());
    cJSON_AddStringToObject(life, "car_washing", s.car_washing.desc.c_str());
    cJSON_AddItemToObject(root, "life_index", life);

    cJSON *harr = cJSON_AddArrayToObject(root, "hourly");
    for (const auto &hp : s.hourly) {
        cJSON *it = cJSON_CreateObject();
        cJSON_AddStringToObject(it, "hhmm", hp.hhmm.c_str());
        cJSON_AddNumberToObject(it, "temp", hp.temp);
        cJSON_AddStringToObject(it, "skycon", hp.skycon.c_str());
        cJSON_AddStringToObject(it, "skycon_cn", watch_weather::skycon_to_cn(hp.skycon).c_str());
        cJSON_AddItemToArray(harr, it);
    }

    cJSON *darr = cJSON_AddArrayToObject(root, "daily");
    for (const auto &dp : s.daily) {
        cJSON *it = cJSON_CreateObject();
        cJSON_AddStringToObject(it, "label", dp.date_label.c_str());
        cJSON_AddNumberToObject(it, "min", dp.min_temp);
        cJSON_AddNumberToObject(it, "max", dp.max_temp);
        cJSON_AddStringToObject(it, "skycon", dp.skycon.c_str());
        cJSON_AddStringToObject(it, "skycon_cn", watch_weather::skycon_to_cn(dp.skycon).c_str());
        cJSON_AddItemToArray(darr, it);
    }

    cJSON *carr = cJSON_AddArrayToObject(root, "cities");
    for (size_t i = 0; i < cities.size(); ++i) {
        const auto &c = cities[i];
        cJSON *it = cJSON_CreateObject();
        cJSON_AddNumberToObject(it, "index", static_cast<double>(i));
        cJSON_AddStringToObject(it, "name", c.name.c_str());
        cJSON_AddNumberToObject(it, "lon", c.lon);
        cJSON_AddNumberToObject(it, "lat", c.lat);
        cJSON_AddBoolToObject(it, "has_cache", c.has_cache);
        cJSON_AddNumberToObject(it, "temp", c.cached_temp);
        cJSON_AddNumberToObject(it, "min", c.cached_min);
        cJSON_AddNumberToObject(it, "max", c.cached_max);
        cJSON_AddItemToArray(carr, it);
    }
    return send_json(req, root);
}

esp_err_t handle_weather_post(httpd_req_t *req)
{
    cJSON *body = nullptr;
    std::string err;
    if (!read_json_body(req, &body, err)) {
        return send_error_json(req, "400 Bad Request", err);
    }
    auto &ws = watch_weather::WeatherService::get_instance();
    cJSON *ja = cJSON_GetObjectItemCaseSensitive(body, "action");
    const std::string action = (cJSON_IsString(ja) && ja->valuestring) ? ja->valuestring : "refresh";
    bool ok = true;
    std::string msg = "OK";

    if (action == "refresh") {
        ok = ws.fetch_now_sync();
        msg = ok ? "彩云天气已更新" : ws.snapshot().error;
    } else if (action == "select_city") {
        cJSON *ji = cJSON_GetObjectItemCaseSensitive(body, "index");
        const int idx = cJSON_IsNumber(ji) ? ji->valueint : -1;
        ok = ws.select_city(idx, false);
        if (ok) {
            msg = ws.request_refresh(true) ? "已切换城市，天气更新中" : "已切换城市，暂时无法刷新";
        } else {
            msg = "城市索引无效";
        }
    } else if (action == "add_city") {
        cJSON *jn = cJSON_GetObjectItemCaseSensitive(body, "name");
        cJSON *jlo = cJSON_GetObjectItemCaseSensitive(body, "lon");
        cJSON *jla = cJSON_GetObjectItemCaseSensitive(body, "lat");
        cJSON *jsel = cJSON_GetObjectItemCaseSensitive(body, "select");
        const std::string name = (cJSON_IsString(jn) && jn->valuestring) ? jn->valuestring : "";
        const double lon = cJSON_IsNumber(jlo) ? jlo->valuedouble : 999.0;
        const double lat = cJSON_IsNumber(jla) ? jla->valuedouble : 999.0;
        const bool sel = cJSON_IsTrue(jsel);
        ok = ws.add_city(name, lon, lat, sel);
        msg = ok ? "城市已保存" : "城市名或经纬度无效，或已达上限(6个)";
    } else if (action == "delete_city") {
        cJSON *ji = cJSON_GetObjectItemCaseSensitive(body, "index");
        const int idx = cJSON_IsNumber(ji) ? ji->valueint : -1;
        ok = ws.remove_city(idx);
        msg = ok ? "已删除城市" : "至少需保留 1 个城市";
    } else {
        ok = false;
        msg = "未知天气操作";
    }
    cJSON_Delete(body);

    cJSON *resp = cJSON_CreateObject();
    cJSON_AddBoolToObject(resp, "ok", ok);
    cJSON_AddStringToObject(resp, "message", msg.c_str());
    return send_json(req, resp, ok ? "200 OK" : "400 Bad Request");
}

esp_err_t handle_diag_bmi270(httpd_req_t *req)
{
    cJSON *root = cJSON_CreateObject();
    cJSON_AddBoolToObject(root, "ok", true);
    cJSON_AddBoolToObject(root, "probed_live", false);
    cJSON_AddStringToObject(root, "reason", "3 cold boots, 30 reads with camera off: BMI270 identity not confirmed");
    cJSON_AddNumberToObject(root, "gpio10_level", -1);
    cJSON_AddNumberToObject(root, "camera_leases", camera_capture::active_leases());
    cJSON_AddNumberToObject(root, "ok_count", 0);
    cJSON_AddNumberToObject(root, "match_0x24_count", 0);
    cJSON_AddBoolToObject(root, "confirmed_bmi270", false);
    cJSON_AddStringToObject(root, "policy", "camera-only");
    cJSON_AddArrayToObject(root, "samples");
    return send_json(req, root);
}

esp_err_t handle_music_search(httpd_req_t *req)
{
    cJSON *body = nullptr;
    std::string err;
    if (!read_json_body(req, &body, err)) {
        return send_error_json(req, "400 Bad Request", err);
    }
    cJSON *jq = cJSON_GetObjectItemCaseSensitive(body, "query");
    cJSON *js = cJSON_GetObjectItemCaseSensitive(body, "source");
    const std::string query = (cJSON_IsString(jq) && jq->valuestring) ? jq->valuestring : "";
    const std::string source = (cJSON_IsString(js) && js->valuestring) ? js->valuestring : "auto";
    cJSON_Delete(body);

    const auto res = media::MusicSession::get_instance().search_sync(query, source);
    cJSON *root = cJSON_CreateObject();
    cJSON_AddBoolToObject(root, "ok", res.ok);
    if (!res.error.empty()) {
        cJSON_AddStringToObject(root, "error", res.error.c_str());
    }
    cJSON *arr = cJSON_AddArrayToObject(root, "candidates");
    for (const auto &t : res.candidates) {
        cJSON *it = cJSON_CreateObject();
        cJSON_AddStringToObject(it, "track_id", t.track_id.c_str());
        cJSON_AddStringToObject(it, "title", t.title.c_str());
        cJSON_AddStringToObject(it, "artist", t.artist.c_str());
        cJSON_AddStringToObject(it, "source", media::music_source_name(t.source));
        cJSON_AddStringToObject(it, "source_label", t.source_label.c_str());
        cJSON_AddBoolToObject(it, "downloaded", t.downloaded);
        cJSON_AddItemToArray(arr, it);
    }
    return send_json(req, root);
}

esp_err_t handle_music_play(httpd_req_t *req)
{
    if (watch_intercom::foreground_call() || watch_intercom::monitor_talking()) return send_error_json(req, "409 Conflict", "通话占用音频输出");
    cJSON *body = nullptr;
    std::string err;
    if (!read_json_body(req, &body, err)) {
        return send_error_json(req, "400 Bad Request", err);
    }
    cJSON *jid = cJSON_GetObjectItemCaseSensitive(body, "track_id");
    cJSON *jui = cJSON_GetObjectItemCaseSensitive(body, "open_ui");
    const std::string tid = (cJSON_IsString(jid) && jid->valuestring) ? jid->valuestring : "";
    const bool open_ui = cJSON_IsTrue(jui);
    cJSON_Delete(body);

    const auto res = media::MusicSession::get_instance().play_track_id(tid, open_ui);
    if (!res.ok) {
        return send_error_json(req, "400 Bad Request", res.error.empty() ? "播放失败" : res.error);
    }
    cJSON *root = cJSON_CreateObject();
    cJSON_AddBoolToObject(root, "ok", true);
    return send_json(req, root);
}

esp_err_t handle_music_control(httpd_req_t *req)
{
    if (watch_intercom::foreground_call() || watch_intercom::monitor_talking()) return send_error_json(req, "409 Conflict", "通话占用音频输出");
    cJSON *body = nullptr;
    std::string err;
    if (!read_json_body(req, &body, err)) {
        return send_error_json(req, "400 Bad Request", err);
    }
    cJSON *ja = cJSON_GetObjectItemCaseSensitive(body, "action");
    std::string action = (cJSON_IsString(ja) && ja->valuestring) ? ja->valuestring : "";
    cJSON_Delete(body);

    auto &ms = media::MusicSession::get_instance();
    if (action == "prev") {
        action = "previous";
    } else if (action == "toggle") {
        const auto st = ms.snapshot(false);
        action = (st.state == media::PlayStatus::Playing || st.state == media::PlayStatus::Buffering)
                     ? "pause" : "resume";
    }
    const auto res = ms.control(action);
    if (!res.ok) {
        return send_error_json(req, "400 Bad Request", res.error.empty() ? "控制失败" : res.error);
    }
    cJSON *root = cJSON_CreateObject();
    cJSON_AddBoolToObject(root, "ok", true);
    return send_json(req, root);
}

esp_err_t handle_music_download(httpd_req_t *req)
{
    cJSON *body = nullptr;
    std::string err;
    if (!read_json_body(req, &body, err)) {
        return send_error_json(req, "400 Bad Request", err);
    }
    cJSON *jid = cJSON_GetObjectItemCaseSensitive(body, "track_id");
    const std::string tid = (cJSON_IsString(jid) && jid->valuestring) ? jid->valuestring : "";
    cJSON_Delete(body);

    const auto res = media::MusicSession::get_instance().download_track(tid);
    if (!res.ok) {
        return send_error_json(req, res.status == "busy" ? "409 Conflict" : "400 Bad Request",
                               res.message.empty() ? "下载失败" : res.message);
    }
    cJSON *root = cJSON_CreateObject();
    cJSON_AddBoolToObject(root, "ok", true);
    cJSON_AddNumberToObject(root, "request_id", res.request_id);
    cJSON_AddStringToObject(root, "status", res.status.c_str());
    cJSON_AddStringToObject(root, "message", res.message.c_str());
    return send_json(req, root);
}

esp_err_t handle_files_list(httpd_req_t *req)
{
    storage::mount();
    storage::SdAccess sd;
    if (!sd) {
        return send_error_json(req, "503 Service Unavailable", storage::sd_unavailable_message());
    }
    std::string raw_dir = "/sdcard";
    get_query_param(req, "dir", raw_dir);
    if (raw_dir.empty()) raw_dir = "/sdcard";

    std::string dir_path;
    if (!normalize_user_sd_path(raw_dir, dir_path)) {
        return send_error_json(req, "400 Bad Request", "非法路径，仅允许访问 /sdcard");
    }

    size_t offset = 0;
    const auto generation = storage::sd_generation();
    size_t requested_generation = generation;
    const auto query_number = [&](const char *key, size_t &number) {
        std::string text;
        if (!get_query_param(req, key, text)) return true;
        const auto *end = text.data() + text.size();
        const auto parsed = std::from_chars(text.data(), end, number);
        return parsed.ec == std::errc{} && parsed.ptr == end;
    };
    if (!query_number("offset", offset) || !query_number("generation", requested_generation)) {
        return send_error_json(req, "400 Bad Request", "无效的目录分页参数");
    }
    if (requested_generation != generation) {
        return send_error_json(req, "409 Conflict", "SD 卡已更换，请刷新目录");
    }
    storage::DirectoryPage page;
    const int status = storage::list_user_dir(dir_path, offset, kMaxListEntries, page);
    if (status == 404) return send_error_json(req, "404 Not Found", "目录不存在");
    if (status == 503) return send_error_json(req, "503 Service Unavailable", storage::sd_unavailable_message());
    if (status != 200) return send_error_json(req, "500 Internal Server Error", "目录读取失败");

    cJSON *root = cJSON_CreateObject();
    cJSON_AddBoolToObject(root, "ok", true);
    cJSON_AddStringToObject(root, "dir", dir_path.c_str());
    cJSON_AddNumberToObject(root, "generation", generation);
    cJSON_AddNumberToObject(root, "offset", offset);
    cJSON_AddNumberToObject(root, "page_size", kMaxListEntries);
    cJSON_AddNumberToObject(root, "next_offset", page.next_offset);
    cJSON_AddBoolToObject(root, "has_more", page.has_more);
    cJSON *arr = cJSON_AddArrayToObject(root, "entries");
    for (const auto &e : page.entries) {
        cJSON *it = cJSON_CreateObject();
        cJSON_AddStringToObject(it, "name", e.name.c_str());
        cJSON_AddBoolToObject(it, "is_dir", e.is_dir);
        cJSON_AddNumberToObject(it, "size", static_cast<double>(e.size));
        cJSON_AddItemToArray(arr, it);
    }
    return send_json(req, root);
}

bool parse_file_range(std::string_view range, size_t size, size_t &start, size_t &end)
{
    if (!size || !range.starts_with("bytes=")) return false;
    range.remove_prefix(6);
    const auto dash = range.find('-');
    if (dash == std::string_view::npos) return false;
    const auto first = range.substr(0, dash);
    const auto last = range.substr(dash + 1);
    const auto parse = [](std::string_view value, uint64_t &number) {
        if (value.empty()) return false;
        const auto *finish = value.data() + value.size();
        const auto result = std::from_chars(value.data(), finish, number);
        return result.ec == std::errc{} && result.ptr == finish;
    };

    uint64_t left = 0;
    uint64_t right = size - 1;
    if (first.empty()) {
        uint64_t suffix = 0;
        if (!parse(last, suffix) || !suffix) return false;
        left = suffix >= size ? 0 : size - suffix;
    } else if (!parse(first, left) || left >= size ||
               (!last.empty() && (!parse(last, right) || right < left))) {
        return false;
    }
    start = static_cast<size_t>(left);
    end = static_cast<size_t>(std::min<uint64_t>(right, size - 1));
    return true;
}

esp_err_t handle_files_raw(httpd_req_t *req)
{
    storage::mount();
    storage::SdAccess sd;
    if (!sd) {
        return send_error_json(req, "503 Service Unavailable", storage::sd_unavailable_message());
    }
    std::string raw_path;
    if (!get_query_param(req, "path", raw_path)) {
        return send_error_json(req, "400 Bad Request", "Missing path");
    }
    std::string path;
    if (!normalize_user_sd_path(raw_path, path)) {
        return send_error_json(req, "400 Bad Request", "非法路径");
    }

    struct stat st{};
    if (stat(path.c_str(), &st) != 0 || S_ISDIR(st.st_mode)) {
        return send_error_json(req, "404 Not Found", "文件不存在");
    }
    const int fd = open(path.c_str(), O_RDONLY);
    if (fd < 0) {
        return send_error_json(req, "500 Internal Server Error", "无法打开文件");
    }
    if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode) || st.st_size < 0) {
        close(fd);
        return send_error_json(req, "500 Internal Server Error", "无法读取文件信息");
    }
    const size_t total_size = static_cast<size_t>(st.st_size);

    // Optional HTTP Range support for audio/video seeking in browser
    size_t range_start = 0;
    size_t range_end = (total_size > 0) ? (total_size - 1) : 0;
    const bool partial = httpd_req_get_hdr_value_len(req, "Range") > 0;
    char range_hdr[64] = {};
    if (partial && (httpd_req_get_hdr_value_str(req, "Range", range_hdr, sizeof(range_hdr)) != ESP_OK ||
                    !parse_file_range(range_hdr, total_size, range_start, range_end))) {
        close(fd);
        char content_range[48]{};
        snprintf(content_range, sizeof(content_range), "bytes */%zu", total_size);
        httpd_resp_set_hdr(req, "Content-Range", content_range);
        return send_error_json(req, "416 Range Not Satisfiable", "无效的文件字节范围");
    }

    if (range_start > LONG_MAX || (range_start > 0 && lseek(fd, static_cast<off_t>(range_start), SEEK_SET) < 0)) {
        close(fd);
        return send_error_json(req, "500 Internal Server Error", "无法定位文件字节范围");
    }

    httpd_resp_set_type(req, mime_for_path(path));
    httpd_resp_set_hdr(req, "Accept-Ranges", "bytes");
    std::string dl;
    std::string disp_hdr;
    if (get_query_param(req, "download", dl) && dl == "1") {
        const size_t slash = path.find_last_of('/');
        const std::string fname = (slash != std::string::npos) ? path.substr(slash + 1) : "file.bin";
        disp_hdr = "attachment; filename=\"" + fname + "\"";
        httpd_resp_set_hdr(req, "Content-Disposition", disp_hdr.c_str());
    }

    char cr_hdr[96] = {};
    if (partial) {
        httpd_resp_set_status(req, "206 Partial Content");
        snprintf(cr_hdr, sizeof(cr_hdr), "bytes %zu-%zu/%zu", range_start, range_end, total_size);
        httpd_resp_set_hdr(req, "Content-Range", cr_hdr);
    }

    size_t chunk_bytes = kChunkBytes;
    uint8_t *buf = storage::allocate_sd_io_buffer(chunk_bytes);
    if (!buf) {
        chunk_bytes = 16 * 1024;
        buf = storage::allocate_sd_io_buffer(chunk_bytes);
    }
    if (!buf) {
        close(fd);
        return send_error_json(req, "500 Internal Server Error", "OOM");
    }

    const int sockfd = httpd_req_to_sockfd(req);
    if (sockfd >= 0) {
        int nodelay = 1;
        setsockopt(sockfd, IPPROTO_TCP, TCP_NODELAY, &nodelay, sizeof(nodelay));
    }
    auto &downloader = media::MusicDownloader::get_instance();
    downloader.set_lan_upload_boost(true);
    struct RestoreDownloadWifi {
        media::MusicDownloader &downloader;
        ~RestoreDownloadWifi() { downloader.set_lan_upload_boost(false); }
    } restore_wifi{downloader};

    size_t remaining = (total_size == 0) ? 0 : (range_end - range_start + 1);
    const size_t xfer_total = remaining;
    const size_t slash_pos = path.find_last_of('/');
    const std::string fname = (slash_pos != std::string::npos) ? path.substr(slash_pos + 1) : path;
    const bool track_dl = (xfer_total >= 32 * 1024) || (dl == "1");
    auto &am = watch_alarm::AlarmManager::get_instance();
    const int64_t dl_start_us = esp_timer_get_time();
    int64_t last_ui_us = dl_start_us;
    if (track_dl) {
        am.update_activity("lan_xfer", "局域网下载", fname, 0, 0);
    }
    struct ClearLanDl {
        watch_alarm::AlarmManager &am;
        bool active;
        ~ClearLanDl() { if (active) am.finish_activity("lan_xfer"); }
    } clear_dl{am, track_dl};

    esp_err_t ret = ESP_OK;
    bool read_err = false;
    while (remaining > 0) {
        const size_t to_read = std::min(remaining, chunk_bytes);
        const ssize_t rd = read(fd, buf, to_read);
        if (rd <= 0) {
            read_err = (rd < 0);
            break;
        }
        ret = httpd_resp_send_chunk(req, reinterpret_cast<const char *>(buf), static_cast<size_t>(rd));
        if (ret != ESP_OK) break;
        remaining -= static_cast<size_t>(rd);
        if (track_dl) {
            const int64_t now_us = esp_timer_get_time();
            if (now_us - last_ui_us >= 250000LL || remaining == 0) {
                last_ui_us = now_us;
                const size_t done = xfer_total - remaining;
                const int pct = static_cast<int>((static_cast<uint64_t>(done) * 100ULL) / std::max<size_t>(1, xfer_total));
                const int kbps = static_cast<int>((static_cast<uint64_t>(done) * 1000000ULL) /
                                                  (1024ULL * std::max<int64_t>(1, now_us - dl_start_us)));
                am.update_activity("lan_xfer", "局域网下载", fname, pct, kbps);
            }
        }
    }
    if (ret == ESP_OK) {
        ret = (remaining == 0 && !read_err) ? httpd_resp_send_chunk(req, nullptr, 0) : ESP_FAIL;
    }

    heap_caps_free(buf);
    close(fd);
    return ret;
}

esp_err_t handle_files_upload(httpd_req_t *req)
{
    const auto started_us = esp_timer_get_time();
    storage::mount();
    storage::SdAccess sd;
    if (!sd) {
        return send_error_json(req, "503 Service Unavailable", storage::sd_unavailable_message());
    }
    std::string raw_dir, name;
    if (!get_query_param(req, "dir", raw_dir) || !get_query_param(req, "name", name)) {
        return send_error_json(req, "400 Bad Request", "Missing dir or name");
    }
    std::string dir_path, target;
    if (!normalize_user_sd_path(raw_dir, dir_path) || !is_valid_filename(name) ||
        !normalize_user_sd_path(dir_path + "/" + name, target)) {
        return send_error_json(req, "400 Bad Request", "非法目录或文件名");
    }
    if (req->content_len <= 0) {
        return send_error_json(req, "400 Bad Request", "空文件不支持上传");
    }

    auto space = storage::check_sd_space(req->content_len);
    if (space != storage::SdSpace::Ready) {
        return space == storage::SdSpace::Insufficient ?
            send_error_json(req, "507 Insufficient Storage", "SD 卡空间不足，上传后需保留 4 MiB") :
            send_error_json(req, "503 Service Unavailable", storage::sd_space_message(space));
    }

    mkdir(dir_path.c_str(), 0777);
    struct stat existing{};
    if (stat(target.c_str(), &existing) == 0) {
        return send_error_json(req, "409 Conflict", "目标文件已存在");
    }
    const std::string part = storage::kLanUploadTemp;

    const int fd = open(part.c_str(), O_WRONLY | O_CREAT | O_EXCL, 0600);
    if (fd < 0) {
        return send_error_json(req, "500 Internal Server Error", "无法创建临时写入文件");
    }
    size_t chunk_bytes = kUploadChunkBytes;
    auto *buf = storage::allocate_sd_io_buffer(chunk_bytes);
    if (!buf) {
        chunk_bytes = 16 * 1024;
        buf = storage::allocate_sd_io_buffer(chunk_bytes);
    }
    if (!buf) {
        close(fd);
        if (storage::sd_ready()) unlink(part.c_str());
        return send_error_json(req, "500 Internal Server Error", "OOM");
    }

    const auto prepared_us = esp_timer_get_time() - started_us;
    size_t free_min = SIZE_MAX;
    size_t largest_min = SIZE_MAX;
    int64_t next_heap_sample_us = 0;
    auto sample_heap = [&] {
        multi_heap_info_t heap{};
        heap_caps_get_info(&heap, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
        free_min = std::min(free_min, heap.total_free_bytes);
        largest_min = std::min(largest_min, heap.largest_free_block);
        next_heap_sample_us = esp_timer_get_time() + 250000;
    };
    sample_heap();
    wifi_ap_record_t ap{};
    const bool has_rssi = esp_wifi_sta_get_ap_info(&ap) == ESP_OK;
    const int sockfd = httpd_req_to_sockfd(req);
    if (sockfd >= 0) {
        int nodelay = 1;
        setsockopt(sockfd, IPPROTO_TCP, TCP_NODELAY, &nodelay, sizeof(nodelay));
    }
    auto &downloader = media::MusicDownloader::get_instance();
    downloader.set_lan_upload_boost(true);
    struct RestoreWifiPowerSave {
        media::MusicDownloader &downloader;
        ~RestoreWifiPowerSave() { downloader.set_lan_upload_boost(false); }
    } restore_wifi{downloader};
    int64_t receive_us = 0;
    int64_t write_us = 0;
    const size_t total_len = static_cast<size_t>(req->content_len);
    size_t remaining = total_len;
    size_t buffered = 0;
    auto &am = watch_alarm::AlarmManager::get_instance();
    am.update_activity("lan_xfer", "局域网上传", name, 0, 0);
    struct ClearLanUp {
        watch_alarm::AlarmManager &am;
        ~ClearLanUp() { am.finish_activity("lan_xfer"); }
    } clear_up{am};
    int64_t last_ui_us = started_us;
    bool ok = true;
    std::string err;
    while (remaining > 0) {
        const size_t want = std::min(remaining, chunk_bytes - buffered);
        const auto receive_start = esp_timer_get_time();
        const int r = httpd_req_recv(req, reinterpret_cast<char *>(buf + buffered), want);
        receive_us += esp_timer_get_time() - receive_start;
        if (esp_timer_get_time() >= next_heap_sample_us) sample_heap();
        if (r <= 0) {
            ok = false;
            err = r == HTTPD_SOCK_ERR_TIMEOUT ? "上传接收超时" : "客户端连接中断";
            break;
        }
        remaining -= static_cast<size_t>(r);
        buffered += static_cast<size_t>(r);
        const int64_t now_us = esp_timer_get_time();
        if (now_us - last_ui_us >= 250000LL || remaining == 0) {
            last_ui_us = now_us;
            const size_t done = total_len - remaining;
            const int pct = static_cast<int>((static_cast<uint64_t>(done) * 100ULL) / std::max<size_t>(1, total_len));
            const int kbps = static_cast<int>((static_cast<uint64_t>(done) * 1000000ULL) /
                                              (1024ULL * std::max<int64_t>(1, now_us - started_us)));
            am.update_activity("lan_xfer", "局域网上传", name, pct, kbps);
        }
        if (buffered == chunk_bytes || remaining == 0) {
            // Send aligned full blocks directly to FatFS, without a stdio staging buffer.
            const auto write_start = esp_timer_get_time();
            const auto written = write(fd, buf, buffered);
            write_us += esp_timer_get_time() - write_start;
            if (written != static_cast<ssize_t>(buffered)) {
                ok = false;
                err = "写入SD卡失败";
                break;
            }
            buffered = 0;
        }
    }

    const auto finish_started_us = esp_timer_get_time();
    const int close_rc = close(fd);
    heap_caps_free(buf);
    const auto log_transfer = [&](const char *result) {
        sample_heap();
        const auto now = esp_timer_get_time();
        ESP_LOGI(TAG, "LAN upload %s %zu/%zu B in %lld ms (prepare %lld, receive %lld, SD write %lld, finish %lld ms; buffer %zu B, RSSI %d dBm, SRAM min %zu B, largest min %zu B)",
                 result, req->content_len - remaining, req->content_len, (now - started_us) / 1000,
                 prepared_us / 1000, receive_us / 1000, write_us / 1000, (now - finish_started_us) / 1000,
                 chunk_bytes, has_rssi ? ap.rssi : 0, free_min, largest_min);
    };
    if (!storage::sd_ready()) {
        ok = false;
        err = storage::sd_unavailable_message();
    }
    // A concurrent capture or upload can have consumed the reserve since preflight.
    if (ok && close_rc == 0) {
        space = storage::check_sd_space(0);
        if (space != storage::SdSpace::Ready) err = storage::sd_space_message(space);
    }
    if (!ok || close_rc != 0 || space != storage::SdSpace::Ready) {
        if (storage::sd_ready()) unlink(part.c_str());
        am.push_notification("局域网上传失败", name + " · " + (err.empty() ? "写入失败" : err), "局域网");
        log_transfer(err.empty() ? "close_failed" : err.c_str());
        if (space == storage::SdSpace::Insufficient) return send_error_json(req, "507 Insufficient Storage", err);
        if (space != storage::SdSpace::Ready) return send_error_json(req, "503 Service Unavailable", err);
        return send_error_json(req, "500 Internal Server Error", err.empty() ? "文件关闭刷盘失败" : err);
    }

    const auto commit = storage::publish_new_file(part, target, req->content_len);
    if (commit != storage::PublishResult::Saved) {
        if (storage::sd_ready()) unlink(part.c_str());
        log_transfer(commit == storage::PublishResult::Exists ? "exists" : "commit_failed");
        if (commit == storage::PublishResult::Exists) {
            return send_error_json(req, "409 Conflict", "目标文件已存在");
        }
        return send_error_json(req, "500 Internal Server Error", "文件保存失败");
    }

    log_transfer("saved");
    // Auto-refresh watch MusicSession library if an audio file was uploaded
    if (media::MusicSession::is_indexed_sd_track(target)) {
        const auto refresh = [] { media::MusicSession::get_instance().scan_local_tracks(); };
        if (!Display::get_instance().send_storage_task(refresh)) refresh();
    }

    cJSON *root = cJSON_CreateObject();
    cJSON_AddBoolToObject(root, "ok", true);
    cJSON_AddStringToObject(root, "path", target.c_str());
    cJSON_AddNumberToObject(root, "size", static_cast<double>(req->content_len));
    cJSON_AddNumberToObject(root, "receive_ms", static_cast<double>(receive_us) / 1000);
    cJSON_AddNumberToObject(root, "write_ms", static_cast<double>(write_us) / 1000);
    return send_json(req, root);
}

esp_err_t handle_files_mkdir(httpd_req_t *req)
{
    storage::mount();
    storage::SdAccess sd;
    if (!sd) {
        return send_error_json(req, "503 Service Unavailable", storage::sd_unavailable_message());
    }
    cJSON *body = nullptr;
    std::string err;
    if (!read_json_body(req, &body, err)) {
        return send_error_json(req, "400 Bad Request", err);
    }
    cJSON *jd = cJSON_GetObjectItemCaseSensitive(body, "dir");
    cJSON *jn = cJSON_GetObjectItemCaseSensitive(body, "name");
    const std::string raw_dir = (cJSON_IsString(jd) && jd->valuestring) ? jd->valuestring : "/sdcard";
    const std::string name = (cJSON_IsString(jn) && jn->valuestring) ? jn->valuestring : "";
    cJSON_Delete(body);

    std::string dir_path, full;
    if (!normalize_user_sd_path(raw_dir, dir_path) || !is_valid_filename(name) ||
        !normalize_user_sd_path(dir_path + "/" + name, full)) {
        return send_error_json(req, "400 Bad Request", "非法目录名");
    }
    if (mkdir(full.c_str(), 0777) != 0) {
        return send_error_json(req, "400 Bad Request", "创建目录失败（可能已存在）");
    }
    cJSON *root = cJSON_CreateObject();
    cJSON_AddBoolToObject(root, "ok", true);
    cJSON_AddStringToObject(root, "path", full.c_str());
    return send_json(req, root);
}

esp_err_t handle_files_delete(httpd_req_t *req)
{
    storage::mount();
    storage::SdAccess sd;
    if (!sd) {
        return send_error_json(req, "503 Service Unavailable", storage::sd_unavailable_message());
    }
    cJSON *body = nullptr;
    std::string err;
    if (!read_json_body(req, &body, err)) {
        return send_error_json(req, "400 Bad Request", err);
    }
    cJSON *jp = cJSON_GetObjectItemCaseSensitive(body, "path");
    const std::string raw_path = (cJSON_IsString(jp) && jp->valuestring) ? jp->valuestring : "";
    cJSON_Delete(body);

    const int status = storage::delete_user_path(raw_path, err);
    if (status != 200) {
        const char *http = status == 403 ? "403 Forbidden" : status == 404 ? "404 Not Found" :
                           status == 409 ? "409 Conflict" : "400 Bad Request";
        return send_error_json(req, http, err);
    }
    cJSON *root = cJSON_CreateObject();
    cJSON_AddBoolToObject(root, "ok", true);
    return send_json(req, root);
}

/* ==================== Port 81 MJPEG Stream Handler ==================== */

esp_err_t handle_mjpeg_stream(httpd_req_t *req)
{
    const auto cookie = header(req, "Cookie", 512);
    if (!valid_host(req, true) || !session_matches(cookie)) {
        return send_error_json(req, "401 Unauthorized", "Pairing required");
    }
    if (!watch_config::get().web_stream_enabled) {
        httpd_resp_set_status(req, "403 Forbidden");
        httpd_resp_sendstr(req, "Camera LAN sharing disabled");
        return ESP_OK;
    }
    if (s_stream_active.exchange(true, std::memory_order_acq_rel)) {
        httpd_resp_set_status(req, "503 Service Unavailable");
        httpd_resp_sendstr(req, "Stream busy (single viewer only)");
        return ESP_OK;
    }
    s_stream_abort.store(false, std::memory_order_release);

    struct StreamGuard {
        bool leased = false;
        ~StreamGuard()
        {
            if (leased) {
                camera_capture::release(camera_capture::Lease::WebStream);
            }
            s_stream_fps_x10.store(0, std::memory_order_release);
            s_stream_active.store(false, std::memory_order_release);
        }
    } guard;

    if (!camera_capture::acquire(camera_capture::Lease::WebStream)) {
        httpd_resp_set_status(req, "503 Service Unavailable");
        httpd_resp_sendstr(req, "Camera start failed");
        return ESP_FAIL;
    }
    guard.leased = true;

    /* Eliminate 40-200ms TCP Nagle + Delayed-ACK stalls per MJPEG frame. */
    const int sockfd = httpd_req_to_sockfd(req);
    if (sockfd >= 0) {
        int nodelay = 1;
        setsockopt(sockfd, IPPROTO_TCP, TCP_NODELAY, &nodelay, sizeof(nodelay));
    }

    static constexpr const char kStreamRespHdr[] =
        "HTTP/1.1 200 OK\r\n"
        "Content-Type: multipart/x-mixed-replace;boundary=frame\r\n"
        "Cache-Control: no-store\r\n"
        "Connection: close\r\n\r\n";

    auto send_all = [req](const char *buf, size_t len) -> bool {
        size_t sent = 0;
        while (sent < len) {
            const int r = httpd_send(req, buf + sent, len - sent);
            if (r <= 0) return false;
            sent += static_cast<size_t>(r);
        }
        return true;
    };

    if (!send_all(kStreamRespHdr, sizeof(kStreamRespHdr) - 1)) {
        return ESP_FAIL;
    }

    std::vector<uint8_t> jpg;
    jpg.reserve(32 * 1024);
    std::vector<char> pkt;
    pkt.reserve(36 * 1024);

    ESP_LOGI(TAG, "MJPEG viewer connected on port %u (TCP_NODELAY=1)", kStreamPort);
    uint32_t last_cap_seq = 0;
    int64_t fps_win_us = esp_timer_get_time();
    int fps_frames = 0;

    while (!s_stream_abort.load(std::memory_order_acquire) && session_matches(cookie)) {
        const auto cfg = watch_config::get();
        if (!cfg.web_stream_enabled) {
            break;
        }
        const int64_t t0 = esp_timer_get_time();

        /* Wait briefly for a fresh camera frame instead of re-encoding stale frames. */
        uint32_t cur_seq = camera_capture::frame_count();
        for (int wait = 0; wait < 12 && cur_seq == last_cap_seq && !s_stream_abort.load(std::memory_order_acquire); ++wait) {
            vTaskDelay(pdMS_TO_TICKS(5));
            cur_seq = camera_capture::frame_count();
        }
        last_cap_seq = cur_seq;

        if (camera_capture::capture_jpeg_frame(jpg, cfg.cam_quality, false) && !jpg.empty()) {
            char part_hdr[128];
            const int hlen = snprintf(part_hdr, sizeof(part_hdr),
                                      "--frame\r\nContent-Type: image/jpeg\r\nContent-Length: %u\r\n\r\n",
                                      (unsigned)jpg.size());
            pkt.resize(static_cast<size_t>(hlen) + jpg.size() + 2);
            std::memcpy(pkt.data(), part_hdr, static_cast<size_t>(hlen));
            std::memcpy(pkt.data() + hlen, jpg.data(), jpg.size());
            pkt[static_cast<size_t>(hlen) + jpg.size()] = '\r';
            pkt[static_cast<size_t>(hlen) + jpg.size() + 1] = '\n';

            if (!send_all(pkt.data(), pkt.size())) {
                break;
            }
            fps_frames++;
            const int64_t now_us = esp_timer_get_time();
            if (now_us - fps_win_us >= 1000000LL) {
                const int fps_x10 = static_cast<int>((fps_frames * 10000000LL) / (now_us - fps_win_us));
                s_stream_fps_x10.store(fps_x10, std::memory_order_release);
                fps_frames = 0;
                fps_win_us = now_us;
            }
        }

        const int period_ms = std::max(33, 1000 / std::clamp(cfg.cam_stream_fps, 2, 25));
        const int elapsed_ms = static_cast<int>((esp_timer_get_time() - t0) / 1000);
        if (period_ms > elapsed_ms) {
            vTaskDelay(pdMS_TO_TICKS(period_ms - elapsed_ms));
        } else {
            taskYIELD();
        }
    }
    ESP_LOGI(TAG, "MJPEG viewer disconnected");
    return ESP_OK;
}

} // namespace

WebConsole &WebConsole::get_instance()
{
    static WebConsole inst;
    return inst;
}

std::string WebConsole::current_ip()
{
    esp_netif_t *netif = esp_netif_get_handle_from_ifkey("WIFI_STA_DEF");
    if (!netif) return "";
    esp_netif_ip_info_t ip{};
    if (esp_netif_get_ip_info(netif, &ip) != ESP_OK || ip.ip.addr == 0) {
        return "";
    }
    char buf[24];
    snprintf(buf, sizeof(buf), IPSTR, IP2STR(&ip.ip));
    return buf;
}

std::string WebConsole::negotiated_phy_mode()
{
    wifi_phy_mode_t phy = WIFI_PHY_MODE_11B;
    if (esp_wifi_sta_get_negotiated_phymode(&phy) != ESP_OK) {
        return "Offline";
    }
    switch (phy) {
    case WIFI_PHY_MODE_HE20:  return "Wi-Fi 6 (11ax)";
    case WIFI_PHY_MODE_VHT20: return "Wi-Fi 5 (11ac)";
    case WIFI_PHY_MODE_HT40:  return "Wi-Fi 4 (11n HT40)";
    case WIFI_PHY_MODE_HT20:  return "Wi-Fi 4 (11n HT20)";
    case WIFI_PHY_MODE_11G:   return "11g";
    case WIFI_PHY_MODE_11A:   return "11a";
    case WIFI_PHY_MODE_11B:   return "11b";
    case WIFI_PHY_MODE_LR:    return "LR";
    default:                  return "Wi-Fi";
    }
}

bool WebConsole::start()
{
    std::lock_guard<std::mutex> lock(s_srv_mu);
    if (s_ctrl_srv != nullptr && s_stream_srv != nullptr) {
        return true;
    }

    if (s_ctrl_srv == nullptr) {
        httpd_config_t cfg = HTTPD_DEFAULT_CONFIG();
        cfg.server_port = kControlPort;
        cfg.ctrl_port = ESP_HTTPD_DEF_CTRL_PORT;
        cfg.max_open_sockets = 4;
        cfg.lru_purge_enable = true;
        cfg.max_uri_handlers = 30;
        cfg.stack_size = 8192;
        cfg.task_priority = 4;
        cfg.core_id = 0;
        cfg.task_caps = MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT;
        cfg.send_wait_timeout = 5;
        cfg.recv_wait_timeout = 5;

        esp_err_t err = httpd_start(&s_ctrl_srv, &cfg);
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "Failed to start control httpd on port %u: %s", kControlPort, esp_err_to_name(err));
            return false;
        }

        static const httpd_uri_t uris[] = {
            {"/api/local/session",   HTTP_POST, handle_pair,            nullptr},
            {"/api/local/pairing-prompt", HTTP_POST, handle_pairing_prompt, nullptr},
            {"/",                    HTTP_GET,  handle_index,           nullptr},
            {"/api/status",          HTTP_GET,  handle_status,          nullptr},
            {"/api/time",            HTTP_POST, handle_time_sync,       nullptr},
            {"/api/config",          HTTP_GET,  handle_get_config,      nullptr},
            {"/api/config",          HTTP_POST, handle_post_config,     nullptr},
            {"/api/control",         HTTP_POST, handle_control,         nullptr},
            {"/api/notify",          HTTP_GET,  handle_notify_get,      nullptr},
            {"/api/notify",          HTTP_POST, handle_notify_post,     nullptr},
            {"/api/alarms",          HTTP_GET,  handle_alarms_get,      nullptr},
            {"/api/alarms",          HTTP_POST, handle_alarms_post,     nullptr},
            {"/api/weather",         HTTP_GET,  handle_weather_get,     nullptr},
            {"/api/weather",         HTTP_POST, handle_weather_post,    nullptr},
            {"/api/camera/snapshot", HTTP_GET,  handle_camera_snapshot, nullptr},
            {"/api/music/status",    HTTP_GET,  handle_music_status,    nullptr},
            {"/api/music/tracks",    HTTP_GET,  handle_music_tracks,    nullptr},
            {"/api/music/search",    HTTP_POST, handle_music_search,    nullptr},
            {"/api/music/play",      HTTP_POST, handle_music_play,      nullptr},
            {"/api/music/control",   HTTP_POST, handle_music_control,   nullptr},
            {"/api/music/download",  HTTP_POST, handle_music_download,  nullptr},
            {"/api/files/list",      HTTP_GET,  handle_files_list,      nullptr},
            {"/api/files/raw",       HTTP_GET,  handle_files_raw,       nullptr},
            {"/api/files/upload",    HTTP_POST, handle_files_upload,    nullptr},
            {"/api/files/mkdir",     HTTP_POST, handle_files_mkdir,     nullptr},
            {"/api/files/delete",    HTTP_POST, handle_files_delete,    nullptr},
            {"/api/diag/bmi270",     HTTP_GET,  handle_diag_bmi270,     nullptr},
        };
        for (const auto &u : uris) {
            httpd_uri_t route = u;
            if (u.handler != handle_index && u.handler != handle_pair && u.handler != handle_pairing_prompt) {
                route.handler = require_session;
                route.user_ctx = const_cast<httpd_uri_t *>(&u);
            }
            if (httpd_register_uri_handler(s_ctrl_srv, &route) != ESP_OK) {
                ESP_LOGE(TAG, "Failed to register %s", u.uri);
                httpd_stop(s_ctrl_srv);
                s_ctrl_srv = nullptr;
                return false;
            }
        }
    }

    if (s_stream_srv == nullptr) {
        httpd_config_t scfg = HTTPD_DEFAULT_CONFIG();
        scfg.server_port = kStreamPort;
        scfg.ctrl_port = ESP_HTTPD_DEF_CTRL_PORT + 1;
        scfg.max_open_sockets = 2;
        scfg.lru_purge_enable = true;
        scfg.max_uri_handlers = 4;
        scfg.stack_size = 6144;
        scfg.task_priority = 6;
        scfg.core_id = 0;
        scfg.task_caps = MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT;
        scfg.send_wait_timeout = 3;
        scfg.recv_wait_timeout = 3;

        esp_err_t err = httpd_start(&s_stream_srv, &scfg);
        if (err != ESP_OK) {
            ESP_LOGW(TAG, "Failed to start MJPEG httpd on port %u: %s", kStreamPort, esp_err_to_name(err));
        } else {
            const httpd_uri_t stream_uri = {"/stream", HTTP_GET, handle_mjpeg_stream, nullptr};
            httpd_register_uri_handler(s_stream_srv, &stream_uri);
        }
    }

    const std::string ip = current_ip();
    ESP_LOGI(TAG, "Web Master Console ready: http://%s/ (MJPEG: http://%s:%u/stream, PHY=%s)",
             ip.empty() ? "0.0.0.0" : ip.c_str(),
             ip.empty() ? "0.0.0.0" : ip.c_str(),
             kStreamPort, negotiated_phy_mode().c_str());
    return true;
}

std::string WebConsole::begin_pairing()
{
    std::lock_guard<std::mutex> lock(s_lan_mu);
    char code[7]{};
    snprintf(code, sizeof(code), "%06u", static_cast<unsigned>(esp_random() % 1000000));
    s_pair_code = code;
    s_pair_attempts = 0;
    s_pair_expires_us = esp_timer_get_time() + 120000000;
    return s_pair_code;
}

int WebConsole::pairing_seconds_left(const std::string &code)
{
    std::lock_guard<std::mutex> lock(s_lan_mu);
    if (code.empty() || code != s_pair_code || s_pair_attempts >= 5) return 0;
    const int64_t remaining = s_pair_expires_us - esp_timer_get_time();
    return remaining > 0 ? static_cast<int>((remaining + 999999) / 1000000) : 0;
}

bool WebConsole::stop()
{
    {
        std::lock_guard<std::mutex> lock(s_lan_mu);
        s_pair_code.clear();
        s_session_token.clear();
    }
    s_stream_abort.store(true, std::memory_order_release);
    for (int i = 0; i < 20 && s_stream_active.load(std::memory_order_acquire); ++i) {
        vTaskDelay(pdMS_TO_TICKS(25));
    }
    std::lock_guard<std::mutex> lock(s_srv_mu);
    const auto stop_server = [](httpd_handle_t &server, uint16_t port) {
        if (server == nullptr) return;
        const auto result = httpd_stop(server);
        if (result == ESP_OK) server = nullptr;
        else ESP_LOGW(TAG, "HTTP server on port %u failed to stop: %s", unsigned(port), esp_err_to_name(result));
    };
    stop_server(s_stream_srv, kStreamPort);
    stop_server(s_ctrl_srv, kControlPort);
    if (!s_ctrl_srv && !s_stream_srv) ESP_LOGI(TAG, "Web Master Console stopped");
    return s_ctrl_srv == nullptr;
}

bool WebConsole::is_running() const
{
    std::lock_guard<std::mutex> lock(s_srv_mu);
    return s_ctrl_srv != nullptr;
}

bool WebConsole::is_stream_active() const
{
    return s_stream_active.load(std::memory_order_acquire);
}

bool WebConsole::set_stream_enabled(bool enabled)
{
    const bool saved = watch_config::update_and_save([enabled](watch_config::Config &c) {
        c.web_stream_enabled = enabled;
    });
    if (saved && !enabled) {
        s_stream_abort.store(true, std::memory_order_release);
    }
    return saved;
}

bool WebConsole::is_stream_enabled() const
{
    return watch_config::get().web_stream_enabled;
}

} // namespace web
