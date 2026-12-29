#pragma once

namespace web {

inline constexpr const char kWebConsoleHtml[] = R"HTML(<!DOCTYPE html>
<html lang="zh-CN">
<head>
<meta charset="utf-8">
<meta name="viewport" content="width=device-width,initial-scale=1">
<title>喵伴局域网控制台</title>
<style>
:root{
  color-scheme:light;
  --bg:#edf3f7;--card:#fff;--card-hi:#f0f6fa;--border:#d4e1eb;
  --text:#142e41;--sub:#4f6678;--accent:#146495;--accent2:#407d98;
  --green:#137452;--amber:#94600a;--red:#a82e43;
  --radius:14px;--shadow:0 4px 14px #183b5710;
}
*{box-sizing:border-box;margin:0;padding:0}
body{
  font-family:-apple-system,BlinkMacSystemFont,"Segoe UI","PingFang SC","Microsoft YaHei",sans-serif;
  background:var(--bg);color:var(--text);min-height:100vh;padding:24px 16px 42px;line-height:1.5;
}
.wrap{max-width:1120px;margin:0 auto}
header{
  display:flex;flex-wrap:wrap;align-items:center;justify-content:space-between;gap:14px;
  padding:18px 20px;border-radius:var(--radius);background:var(--card);border:1px solid var(--border);
  box-shadow:var(--shadow);margin-bottom:16px;
}
.brand{display:flex;align-items:center;gap:12px}
.orb{
  width:44px;height:44px;border-radius:50%;background:#14537a;
  display:grid;place-items:center;font-weight:750;font-size:13px;color:#fff;flex-shrink:0;
}
.brand h1{font-size:18px;font-weight:700;letter-spacing:.3px}
.brand p{font-size:12px;color:var(--sub)}
.hdr-badges{display:flex;flex-wrap:wrap;gap:8px;align-items:center}
.pill{
  display:inline-flex;align-items:center;gap:6px;padding:6px 11px;border-radius:999px;
  background:rgba(148,163,184,.12);border:1px solid var(--border);font-size:12px;color:var(--text);
}
.dot{width:8px;height:8px;border-radius:50%;background:var(--green);box-shadow:0 0 8px var(--green)}
.dot.warn{background:var(--amber);box-shadow:0 0 8px var(--amber)}
.dot.off{background:var(--red);box-shadow:none}
nav.tabs{
  display:flex;gap:4px;overflow-x:auto;margin-bottom:18px;padding:4px;
  border:1px solid var(--border);border-radius:12px;background:#f8fbfd;
}
.tab{
  padding:9px 15px;border-radius:8px;border:1px solid transparent;background:transparent;
  color:var(--sub);cursor:pointer;font-size:14px;font-weight:600;white-space:nowrap;
}
.tab:hover{color:var(--text);background:var(--card-hi)}
.tab.active{
  color:#fff;background:var(--accent);
}
.pane{display:none}
.pane.active{display:block}
.grid{display:grid;gap:14px}
.g4{grid-template-columns:repeat(auto-fit,minmax(min(100%,220px),1fr))}
.g2{grid-template-columns:repeat(auto-fit,minmax(min(100%,320px),1fr))}
.card{
  background:var(--card);border:1px solid var(--border);border-radius:var(--radius);
  padding:18px;min-width:0;box-shadow:var(--shadow);
}
.card h2{font-size:15px;font-weight:700;margin-bottom:12px;display:flex;align-items:center;justify-content:space-between;gap:8px}
.card h3{font-size:13px;color:var(--sub);font-weight:600;margin-bottom:6px}
.big{font-size:26px;font-weight:800;letter-spacing:-.3px}
.sub{font-size:12px;color:var(--sub);margin-top:4px}
.bar{height:7px;border-radius:999px;background:rgba(148,163,184,.16);overflow:hidden;margin-top:10px}
.bar>i{display:block;height:100%;border-radius:999px;background:linear-gradient(90deg,var(--accent),var(--accent2));transition:width .3s}
.bar.green>i{background:linear-gradient(90deg,#10b981,#34d399)}
.bar.amber>i{background:linear-gradient(90deg,#f59e0b,#fbbf24)}
.row{display:flex;align-items:center;gap:10px;flex-wrap:wrap}
.row.between{justify-content:space-between}
.mt{margin-top:14px}
.btn{
  padding:9px 15px;border-radius:11px;border:1px solid var(--border);
  background:rgba(56,189,248,.14);color:var(--text);font-size:13px;font-weight:600;
  cursor:pointer;transition:.16s;display:inline-flex;align-items:center;gap:6px;
}
.btn:hover{background:rgba(56,189,248,.26);border-color:rgba(56,189,248,.45)}
.btn.primary{background:var(--accent);color:#fff;border-color:transparent}
.btn.primary:hover{filter:brightness(1.08)}
.btn.green{background:#e7f5ed;border-color:#bcdcc9;color:var(--green)}
.btn.danger{background:#fff0f1;border-color:#ebc5cc;color:var(--red)}
.btn.ghost{background:rgba(148,163,184,.1);color:var(--text)}
.btn.sm{padding:6px 11px;font-size:12px;border-radius:9px}
.btn:disabled{opacity:.45;cursor:not-allowed}
.app-grid{display:grid;grid-template-columns:repeat(auto-fill,minmax(108px,1fr));gap:9px}
.app-btn{
  padding:11px 8px;border-radius:10px;border:1px solid var(--border);background:var(--card-hi);
  color:var(--text);cursor:pointer;font-size:13px;font-weight:600;text-align:center;transition:.16s;
}
.app-btn:hover{background:rgba(56,189,248,.18);border-color:rgba(56,189,248,.45);transform:translateY(-1px)}
.slider-row{display:flex;align-items:center;gap:12px;margin:10px 0}
.slider-row label{min-width:74px;font-size:13px;color:var(--sub)}
.slider-row input[type=range]{flex:1;accent-color:var(--accent);height:6px}
.slider-row span{min-width:44px;text-align:right;font-weight:700;font-size:13px}
input[type=text],input[type=password],input[type=number],select{
  background:#fff;border:1px solid #a9bdcc;border-radius:10px;
  color:var(--text);padding:9px 12px;font-size:13px;outline:none;width:100%;
}
input:focus,select:focus{border-color:var(--accent)}
:focus-visible{outline:2px solid var(--accent);outline-offset:3px}
.field{margin-bottom:12px}
.field label{display:block;font-size:12px;color:var(--sub);margin-bottom:5px}
.cam-box{
  position:relative;width:100%;max-width:440px;aspect-ratio:1/1;margin:0 auto;
  border-radius:16px;overflow:hidden;background:#e2edf4;border:1px solid var(--border);
  display:grid;place-items:center;
}
.cam-box img{width:100%;height:100%;object-fit:contain;display:none}
.cam-box .ph{color:var(--sub);font-size:13px;text-align:center;padding:20px}
.list{display:flex;flex-direction:column;gap:8px;max-height:420px;overflow:auto;padding-right:4px}
.item{
  display:flex;align-items:center;justify-content:space-between;gap:10px;
  padding:10px 12px;border-radius:10px;background:#f8fbfd;border:1px solid var(--border);
}
.item .meta{min-width:0;flex:1}
.item .name{font-size:13px;font-weight:600;white-space:nowrap;overflow:hidden;text-overflow:ellipsis}
.item .desc{font-size:11px;color:var(--sub)}
.dropzone{
  border:2px dashed rgba(56,189,248,.38);border-radius:14px;padding:22px 16px;text-align:center;
  background:rgba(56,189,248,.05);cursor:pointer;transition:.18s;
}
.dropzone.drag{background:rgba(56,189,248,.16);border-color:var(--accent)}
.toast{
  position:fixed;right:18px;bottom:18px;z-index:99;padding:11px 16px;border-radius:12px;
  background:#fff;border:1px solid #a1bfd3;color:var(--text);
  font-size:13px;box-shadow:var(--shadow);opacity:0;transform:translateY(12px);
  transition:.2s;pointer-events:none;max-width:min(340px,calc(100vw - 36px));
}
.toast.show{opacity:1;transform:none}
.modal{
  position:fixed;inset:0;z-index:90;background:#18394e73;
  display:none;align-items:center;justify-content:center;padding:16px;
}
.modal.open{display:flex}
.modal-card{
  width:100%;max-width:640px;background:#fff;border:1px solid var(--border);
  border-radius:18px;padding:18px;box-shadow:var(--shadow);
}
.modal-card{max-height:94vh;overflow:auto}
#modalTitle{min-width:0;overflow-wrap:anywhere}
.modal-body{margin-top:12px;text-align:center}
.local-film canvas,.local-film video{display:block;width:100%;max-height:52vh;object-fit:contain;background:#101820;border-radius:12px}
.local-film audio{display:none}
.film-controls{display:flex;align-items:center;gap:10px;margin:12px 0;font-size:12px;font-variant-numeric:tabular-nums}
.film-controls input{min-width:0;flex:1;width:1px;padding:0;accent-color:#176ca5}
.film-controls span{white-space:nowrap}
.film-actions{justify-content:center;flex-wrap:wrap}
.film-actions a{text-decoration:none}
.movie-choice{box-sizing:border-box;margin:auto;width:min(414px,calc(100vw - 28px));max-height:90vh;padding:21px;border:0;border-radius:21px;color:var(--text,#142e41);background:var(--surface,#fff);font:inherit;box-shadow:0 20px 58px #0b29402b;overflow:auto;text-align:left}
.movie-choice::backdrop{background:#0b223b80}
.movie-choice h2{font-size:20px;font-weight:700;line-height:1.4;margin:0;padding:0}
.movie-choice p{margin:4px 0 14px;color:var(--sub,#526578);font-size:13px;line-height:1.55;overflow-wrap:anywhere}
.movie-choice .mc-action{display:grid;grid-template-columns:26px minmax(0,1fr) 14px;gap:11px;align-items:center;text-align:left;width:100%;box-sizing:border-box;padding:15px 4px;margin:0;border:0;border-top:1px solid #deE6ee;background:transparent;color:inherit;font:inherit;cursor:pointer;border-radius:0}
.movie-choice .mc-action svg{width:23px;height:23px;color:var(--accent,#146495)}
.movie-choice .mc-action b,.movie-choice .mc-action small{display:block;line-height:1.5}
.movie-choice .mc-action b{font-size:15px;font-weight:650}
.movie-choice .mc-action small{font-size:13px;color:var(--sub,#526578);margin-top:3px}
.movie-choice .mc-action::after{content:"";width:7px;height:7px;border-right:2px solid #8195ad;border-top:2px solid #8195ad;transform:rotate(45deg)}
.movie-choice .mc-action:disabled{cursor:default;opacity:.67}
.movie-choice .mc-action:disabled::after{display:none}
.movie-choice .mc-action:enabled:hover b{color:var(--accent,#146495)}
.movie-choice button:focus-visible{outline:2px solid var(--accent,#146495);outline-offset:2px}
.movie-choice .mc-cancel{display:block;width:100%;margin:4px 0 0;padding:11px 4px;background:#edf3f8;color:#22415d;border:0;border-radius:12px;font:inherit;font-size:14px;cursor:pointer}
.movie-choice [role=status]:empty{display:none}
.movie-choice [role=status]{margin:0 0 9px;color:var(--accent,#146495)}

.modal-body img,.modal-body video{max-width:100%;max-height:60vh;border-radius:12px;background:#000}
.modal-body audio{width:100%;margin:12px 0}
.weather-summary{background:#e4f1fa}
.file-layout{display:grid;grid-template-columns:minmax(0,1fr) minmax(228px, .48fr);gap:18px}
.file-layout h2{margin-bottom:8px}
.file-pages{position:sticky;top:0;z-index:1;background:var(--card);padding:6px 0;justify-content:center}
.path-label{font:13px ui-monospace,monospace;color:var(--sub);overflow-wrap:anywhere}
.dropzone{width:100%;color:var(--accent);font:inherit;font-weight:700}
.upload-results{list-style:none;margin-top:10px;max-height:260px;overflow:auto}
.upload-results li{padding:8px 0;border-bottom:1px solid var(--border);overflow-wrap:anywhere;font-size:13px}
.upload-results [data-state=saved]{color:var(--green)}
.upload-results [data-state=error]{color:var(--red)}
@media(max-width:680px){
  .file-layout,.g2{grid-template-columns:1fr}body{padding:12px 10px 32px}.card{padding:14px}
  nav.tabs{display:grid;grid-template-columns:repeat(3,minmax(0,1fr))}.tab{padding:8px 4px}
  .file-layout aside{order:-1}.item{flex-wrap:wrap}.tab,.btn{min-height:40px}
}
@media(prefers-reduced-motion:reduce){*{transition:none!important}}
</style>
</head>
<body>
<div class="wrap">
  <header>
    <div class="brand">
      <div class="orb">S31</div>
      <div>
        <h1>喵伴局域网控制台</h1>
        <p id="hdrSub">正在连接设备...</p>
      </div>
    </div>
    <div class="hdr-badges">
      <span class="pill"><i class="dot" id="dotNet"></i><span id="bIp">--</span></span>
      <span class="pill" id="bWeather">天气 --</span>
      <span class="pill" id="bPhy">PHY --</span>
      <span class="pill" id="bScreen">页面: --</span>
      <button class="btn sm ghost" onclick="refreshAll()">刷新</button>
    </div>
  </header>

  <nav class="tabs" aria-label="控制台导航">
    <button class="tab active" data-tab="dash" aria-current="page">设备总览</button>
    <button class="tab" data-tab="weather">天气与提醒</button>
    <button class="tab" data-tab="cam">实时相机</button>
    <button class="tab" data-tab="music">音乐遥控</button>
    <button class="tab" data-tab="files">SD 卡文件</button>
    <button class="tab" data-tab="cfg">设备设置</button>
  </nav>

  <!-- TAB 1: DASHBOARD -->
  <section id="pane-dash" class="pane active">
    <div class="grid g4">
      <div class="card">
        <h3>电池状态</h3>
        <div class="big" id="vBatt">--%</div>
        <div class="sub" id="vBattSub">-- mV · -- mA</div>
        <div class="bar green"><i id="barBatt" style="width:0%"></i></div>
      </div>
      <div class="card">
        <h3>Wi-Fi 网络</h3>
        <div class="big" id="vRssi">-- dBm</div>
        <div class="sub" id="vWifiSub">SSID: --</div>
      </div>
      <div class="card">
        <h3>SD 卡存储</h3>
        <div class="big" id="vSd">--</div>
        <div class="sub" id="vSdSub">--</div>
        <div class="bar amber"><i id="barSd" style="width:0%"></i></div>
      </div>
      <div class="card">
        <h3>系统内存</h3>
        <div class="big" id="vMem">--</div>
        <div class="sub" id="vMemSub">SRAM -- KB · 运行 --</div>
        <div class="bar"><i id="barMem" style="width:0%"></i></div>
      </div>
    </div>

    <div class="grid g2 mt">
      <div class="card">
        <h2>硬件控制</h2>
        <div class="slider-row">
          <label>系统音量</label>
          <input type="range" id="slVol" min="0" max="100" value="70" oninput="q('lbVol').textContent=this.value+'%'" onchange="sendCtrl({action:'set_volume',value:+this.value})">
          <span id="lbVol">70%</span>
        </div>
        <div class="slider-row">
          <label>屏幕亮度</label>
          <input type="range" id="slBri" min="10" max="100" value="80" oninput="q('lbBri').textContent=this.value+'%'" onchange="sendCtrl({action:'set_brightness',value:+this.value})">
          <span id="lbBri">80%</span>
        </div>
        <div class="row mt">
          <button class="btn" id="btnMute" onclick="sendCtrl({action:'toggle_mute'})">静音切换</button>
          <button class="btn primary" onclick="savePhoto()">一键拍照存SD卡</button>
          <button class="btn green" onclick="switchTab('cam')">进入实时相机</button>
          <button class="btn danger" onclick="rebootDev()">重启手表</button>
        </div>
      </div>

      <div class="card">
        <h2>手表页面遥控</h2>
        <div class="app-grid">
          <button class="app-btn" onclick="openApp('emote')">表情主页</button>
          <button class="app-btn" onclick="openApp('control_center')">控制中心</button>
          <button class="app-btn" onclick="openApp('notifications')">通知中心</button>
          <button class="app-btn" onclick="openApp('minus_one')">负一屏</button>
          <button class="app-btn" onclick="openApp('alarm')">闹钟</button>
          <button class="app-btn" onclick="openApp('weather')">天气</button>
          <button class="app-btn" onclick="openApp('music')">音乐</button>
          <button class="app-btn" onclick="openApp('camera')">相机</button>
          <button class="app-btn" onclick="openApp('album')">相册</button>
          <button class="app-btn" onclick="openApp('files')">文件</button>
          <button class="app-btn" onclick="openApp('timer')">计时器</button>
          <button class="app-btn" onclick="openApp('game')">2048</button>
          <button class="app-btn" onclick="openApp('launcher')">应用桌面</button>
          <button class="app-btn" onclick="openApp('settings')">设置</button>
          <button class="app-btn" onclick="openApp('wifi')">Wi-Fi</button>
          <button class="app-btn" onclick="openApp('about')">硬件关于</button>
        </div>
      </div>
    </div>

    <div class="grid g2 mt">
      <div class="card">
        <h2>推送通知到手表 <span class="sub" id="nCount">0 条</span></h2>
        <div class="field">
          <label>通知标题</label>
          <input type="text" id="nTitle" placeholder="例如：会议提醒">
        </div>
        <div class="field">
          <label>通知正文</label>
          <input type="text" id="nBody" placeholder="例如：15:30 实验室讨论会" onkeydown="if(event.key==='Enter')pushNotify()">
        </div>
        <div class="row">
          <button class="btn primary" onclick="pushNotify()">立即推送</button>
          <button class="btn ghost sm" onclick="clearNotify()">清空手表通知</button>
        </div>
      </div>

      <div class="card">
        <h2>手表闹钟管理 <span class="sub" id="aCount">0 个</span></h2>
        <div class="row">
          <input type="number" id="aHour" min="0" max="23" value="8" style="width:72px">
          <span>:</span>
          <input type="number" id="aMin" min="0" max="59" value="0" style="width:72px">
          <input type="text" id="aLabel" placeholder="标签（如 起床）" style="flex:1">
          <button class="btn primary sm" onclick="addAlarm()">添加</button>
        </div>
        <div class="list mt" id="alarmList" style="max-height:170px"></div>
      </div>
    </div>
  </section>

  <!-- TAB: WEATHER, ALARMS & NOTIFICATIONS VISUALIZATION -->
  <section id="pane-weather" class="pane">
    <div class="grid g2">
      <div class="card weather-summary">
        <h2>彩云天气实况 <span class="row"><span class="pill" id="wCityBadge">--</span><button class="btn sm primary" onclick="refreshWeather(true)">立即刷新</button></span></h2>
        <div class="row between" style="align-items:flex-end">
          <div>
            <div class="big" style="font-size:42px;line-height:1.1" id="wTemp">--°C</div>
            <div class="sub" id="wDesc">正在获取彩云天气...</div>
          </div>
          <div style="text-align:right">
            <div class="pill" id="wAqi">AQI --</div>
            <div class="sub mt" id="wMeta">湿度 -- · 风力 -- · 紫外线 --</div>
          </div>
        </div>
        <div class="grid g4 mt" id="wLifeGrid" style="grid-template-columns:repeat(auto-fit,minmax(110px,1fr));gap:8px"></div>
        <h3 class="mt">逐小时预报</h3>
        <div id="wHourly" style="display:flex;gap:8px;overflow-x:auto;padding-bottom:6px"></div>
        <h3 class="mt">未来逐天预报</h3>
        <div class="list" id="wDaily" style="max-height:180px"></div>
      </div>

      <div class="card">
        <h2>城市管理与切换 <span class="sub">同步至手表天气页</span></h2>
        <div class="list" id="wCityList" style="max-height:210px"></div>
        <h3 class="mt">添加新城市（名称 + 经度 + 纬度）</h3>
        <div class="row">
          <input type="text" id="wNewName" placeholder="城市名，如 长沙" style="flex:1;min-width:90px">
          <input type="number" step="0.0001" id="wNewLon" placeholder="经度 112.94" style="width:110px">
          <input type="number" step="0.0001" id="wNewLat" placeholder="纬度 28.23" style="width:110px">
          <button class="btn primary sm" onclick="addCity()">添加并切换</button>
        </div>
        <h3 class="mt">快捷预设城市</h3>
        <div class="row">
          <button class="btn sm ghost" onclick="addPresetCity('北京',116.4074,39.9042)">北京</button>
          <button class="btn sm ghost" onclick="addPresetCity('上海',121.4737,31.2304)">上海</button>
          <button class="btn sm ghost" onclick="addPresetCity('广州',113.2644,23.1291)">广州</button>
          <button class="btn sm ghost" onclick="addPresetCity('深圳',114.0579,22.5431)">深圳</button>
          <button class="btn sm ghost" onclick="addPresetCity('杭州',120.1551,30.2741)">杭州</button>
          <button class="btn sm ghost" onclick="addPresetCity('成都',104.0668,30.5728)">成都</button>
          <button class="btn sm ghost" onclick="addPresetCity('武汉',114.3054,30.5931)">武汉</button>
          <button class="btn sm ghost" onclick="addPresetCity('长沙',112.9388,28.2282)">长沙</button>
        </div>
        <div class="sub mt" id="wKeyTip" style="display:none">
          尚未配置彩云天气 Key，
          <a href="#" onclick="switchTab('cfg');return false" style="color:var(--accent)">点此前往「参数配置」申请并填写 →</a>
        </div>
      </div>
    </div>

    <div class="grid g2 mt">
      <div class="card">
        <h2>手表通知中心实时列表 <span class="row"><span class="sub" id="nListCount">0 条</span><button class="btn sm ghost" onclick="loadNotifications()">刷新</button><button class="btn sm danger" onclick="clearNotify()">全部清空</button></span></h2>
        <div class="list" id="notifyList" style="max-height:220px"></div>
      </div>

      <div class="card">
        <h2>闹钟可视化管理 <span class="pill" id="aRingBadge" style="display:none;background:rgba(248,113,113,.25);border-color:var(--red)">正在响铃</span></h2>
        <div class="row" id="aRingCtrls" style="display:none;margin-bottom:10px">
          <button class="btn primary sm" onclick="alarmAction('snooze')">远程稍后 5 分钟</button>
          <button class="btn danger sm" onclick="alarmAction('dismiss')">远程关闭响铃</button>
        </div>
        <div class="row">
          <input type="number" id="aHour2" min="0" max="23" value="8" style="width:68px">
          <span>:</span>
          <input type="number" id="aMin2" min="0" max="59" value="0" style="width:68px">
          <select id="aRep2" style="width:94px">
            <option value="0">仅一次</option>
            <option value="127">每天</option>
            <option value="62">工作日</option>
            <option value="65">周末</option>
          </select>
          <input type="text" id="aLabel2" placeholder="备注标签" style="flex:1;min-width:80px">
          <button class="btn primary sm" onclick="addAlarmFull()">保存</button>
        </div>
        <div class="list mt" id="alarmList2" style="max-height:190px"></div>
      </div>
    </div>
  </section>

  <!-- TAB 2: CAMERA -->
  <section id="pane-cam" class="pane">
    <div class="grid g2">
      <div class="card">
        <h2>实时画面 <span class="pill" id="camState">未推流</span></h2>
        <div class="cam-box">
          <img id="camImg" alt="Live Camera">
          <div class="ph" id="camPh">点击下方「开启实时画面」查看 ESP32-S31 摄像头（Port 81 MJPEG），或点击「抓拍单帧」获取高清快照</div>
        </div>
        <div class="row mt" style="justify-content:center">
          <button class="btn primary" id="btnStream" onclick="toggleStream()">开启实时画面</button>
          <button class="btn" onclick="grabSnap()">抓拍单帧</button>
          <button class="btn green" onclick="savePhoto()">拍照存SD卡</button>
        </div>
      </div>

      <div class="card">
        <h2>相机实时参数</h2>
        <div class="field">
          <label>局域网相机推流权限</label>
          <div class="row">
            <button class="btn green sm" onclick="setCamShare(true)">允许共享</button>
            <button class="btn danger sm" onclick="setCamShare(false)">关闭共享</button>
            <span class="sub" id="camShareHint">--</span>
          </div>
        </div>
        <div class="field">
          <label>画面方向</label>
          <select id="camOri" onchange="applyCamCfg()">
            <option value="0">0 - 原图</option>
            <option value="1">1 - 左右翻转</option>
            <option value="2">2 - 上下翻转</option>
            <option value="3">3 - 旋转180°</option>
          </select>
        </div>
        <div class="field">
          <label>视野裁剪模式</label>
          <select id="camFs" onchange="applyCamCfg()">
            <option value="0">原生广角 1.0x</option>
            <option value="1">全屏满圆裁剪</option>
          </select>
        </div>
        <div class="slider-row">
          <label>JPEG 画质</label>
          <input type="range" id="camQ" min="35" max="92" value="65" oninput="q('lbCamQ').textContent=this.value" onchange="applyCamCfg()">
          <span id="lbCamQ">65</span>
        </div>
        <div class="slider-row">
          <label>推流帧率</label>
          <input type="range" id="camFps" min="2" max="25" value="15" oninput="q('lbCamFps').textContent=this.value+' fps'" onchange="applyCamCfg()">
          <span id="lbCamFps">15 fps</span>
        </div>
        <div class="sub mt">提示：切换离开本页签会自动释放 Port 81 推流占用，避免影响手表本地相机和 Wi-Fi 带宽。</div>
      </div>
    </div>
  </section>

  <!-- TAB 3: MUSIC -->
  <section id="pane-music" class="pane">
    <div class="grid g2">
      <div class="card">
        <h2>正在播放 <span class="pill" id="mSource">空闲</span></h2>
        <div class="big" id="mTitle" style="font-size:21px">未在播放</div>
        <div class="sub" id="mArtist">--</div>
        <div class="sub mt" id="mBuf">--</div>
        <div class="row mt">
          <button class="btn ghost" onclick="musicCtrl('prev')">上一曲</button>
          <button class="btn primary" onclick="musicCtrl('toggle')">播放 / 暂停</button>
          <button class="btn ghost" onclick="musicCtrl('next')">下一曲</button>
          <button class="btn danger" onclick="musicCtrl('stop')">停止</button>
        </div>
      </div>

      <div class="card">
        <h2>搜歌 / 点歌</h2>
        <div class="row">
          <input type="text" id="mQuery" placeholder="输入歌名或歌手，例如 晴天" style="flex:1" onkeydown="if(event.key==='Enter')searchMusic()">
          <select id="mSrc" style="width:105px">
            <option value="auto">智能</option>
            <option value="online">在线</option>
            <option value="local">本地SD</option>
          </select>
          <button class="btn primary" onclick="searchMusic()">搜索</button>
        </div>
        <div class="list mt" id="mResults">
          <div class="sub">输入关键词搜索本地 SD 卡歌曲或在线曲库，支持直接在手表播放或下载到 SD 卡。</div>
        </div>
      </div>
    </div>

    <div class="card mt">
      <h2>SD 卡本地歌单 <span class="row"><span class="sub" id="mSdCount">加载中...</span><button class="btn sm ghost" onclick="loadSdTracks(true)">刷新歌单</button></span></h2>
      <div class="list" id="mSdList">
        <div class="sub">正在读取 SD 卡歌曲...</div>
      </div>
    </div>
  </section>

  <!-- TAB 4: FILES & MEDIA -->
  <section id="pane-files" class="pane">
    <div class="card">
      <div class="row between"><h2>SD 卡文件</h2><span class="path-label" id="fPathLabel">/sdcard</span></div>
      <div class="row">
        <button class="btn sm ghost" onclick="loadDir('/sdcard')">根目录</button>
        <button class="btn sm ghost" onclick="loadDir('/sdcard/music')">音乐</button>
        <button class="btn sm ghost" onclick="loadDir('/sdcard/photos')">相册</button>
        <button class="btn sm ghost" onclick="loadDir('/sdcard/records')">录像</button>
        <button class="btn sm" onclick="mkFolder()">新建文件夹</button>
        <button class="btn sm ghost" onclick="loadDir(curDir,true)">刷新目录</button>
      </div>
      <div class="file-layout mt">
        <div class="list" id="fileList" aria-label="目录内容"></div>
        <aside aria-label="上传至 SD 卡">
          <input type="file" id="fileInput" multiple hidden onchange="uploadFiles(this.files)">
          <button type="button" class="dropzone" id="dropzone" onclick="q('fileInput').click()">选择或拖入文件</button>
          <p class="sub">写入 <span id="upDirText">/sdcard</span></p>
          <div class="bar mt" id="upBarWrap" style="display:none"><i id="upBar" style="width:0%"></i></div>
          <div class="sub" id="upStatus" role="status"></div>
          <ul id="upResults" class="upload-results" aria-label="每个文件的写入结果"></ul>
        </aside>
      </div>
    </div>
  </section>

  <!-- TAB 5: CONFIG -->
  <section id="pane-cfg" class="pane">
    <div class="card" style="max-width:680px;margin-bottom:16px">
      <h2>手表界面主题（三套旗舰 RGB565 风格 · 实时生效 &amp; 掉电保存）</h2>
      <div class="row" style="gap:10px;flex-wrap:wrap">
        <button class="btn ghost" id="btnTheme0" onclick="setWatchTheme(0)" style="flex:1;min-width:170px;justify-content:flex-start;gap:10px">
          <span style="width:16px;height:16px;border-radius:50%;background:#39BEF7;border:2px solid #181C21;display:inline-block"></span>
          <span>A · 玄黑精密表盘</span>
        </button>
        <button class="btn ghost" id="btnTheme1" onclick="setWatchTheme(1)" style="flex:1;min-width:170px;justify-content:flex-start;gap:10px">
          <span style="width:16px;height:16px;border-radius:50%;background:#4AD2C6;border:2px solid #FF8A5A;display:inline-block"></span>
          <span>B · 星夜萌宠拟物</span>
        </button>
        <button class="btn ghost" id="btnTheme2" onclick="setWatchTheme(2)" style="flex:1;min-width:170px;justify-content:flex-start;gap:10px">
          <span style="width:16px;height:16px;border-radius:50%;background:#FF5500;border:2px solid #181818;display:inline-block"></span>
          <span>C · 瑞士极简几何</span>
        </button>
      </div>
      <div class="sub mt" id="cfgThemeHint">当前主题：加载中...</div>
    </div>

    <div class="card" style="max-width:680px">
      <h2>在线音乐与系统参数（掉电保存，实时生效）</h2>
      <div class="field">
        <label>在线音乐 API 地址 (URL)</label>
        <input type="text" id="cfgApiUrl" placeholder="https://jkapi.com/api/music">
      </div>
      <div class="field">
        <label>音源平台参数 (plat)</label>
        <select id="cfgPlat">
          <option value="wy">wy (网易云)</option>
          <option value="qq">qq (QQ音乐)</option>
          <option value="kg">kg (酷狗)</option>
          <option value="kw">kw (酷我)</option>
        </select>
      </div>
      <div class="field">
        <label style="display:flex;justify-content:space-between;align-items:center;gap:8px;flex-wrap:wrap">
          <span>在线音乐 API Key（留空表示不修改当前 Key，存 NVS 刷机不丢失）</span>
          <a class="btn sm ghost" href="https://jkapi.com" target="_blank" rel="noopener" style="text-decoration:none">前往 jkapi.com 获取 Key ↗</a>
        </label>
        <input type="password" id="cfgApiKey" placeholder="粘贴在 jkapi.com 申请的音乐 API Key">
        <div class="sub" id="cfgKeyHint">当前状态：--</div>
        <div class="sub" style="margin-top:6px;padding:8px 10px;border-radius:8px;background:rgba(56,189,248,.08);border:1px solid rgba(56,189,248,.2);line-height:1.6">
          <strong>在线音乐 Key 获取步骤：</strong><br>
          1. 点击右上角「前往 jkapi.com 获取 Key ↗」打开 <code>https://jkapi.com</code> 注册/登录账号；<br>
          2. 在接口列表中开通音乐搜索与解析接口并复制专属 <code>API Key</code>；<br>
          3. 粘贴到上方输入框点击「保存全部参数」，即刻解锁手表在线搜歌与播控（写入 NVS，后续升级不丢失）。
        </div>
      </div>
      <div class="field">
        <label style="display:flex;justify-content:space-between;align-items:center;gap:8px;flex-wrap:wrap">
          <span>彩云天气 API Token（v2.6，留空表示不修改，存 NVS 刷机不丢失）</span>
          <a class="btn sm ghost" href="https://platform.caiyunapp.com/" target="_blank" rel="noopener" style="text-decoration:none">获取免费彩云 Key ↗</a>
        </label>
        <input type="password" id="cfgCaiyunTok" placeholder="粘贴在彩云开放平台申请的 API Token">
        <div class="sub" id="cfgCaiyunHint">当前状态：--</div>
        <div class="sub" style="margin-top:6px;padding:8px 10px;border-radius:8px;background:rgba(56,189,248,.08);border:1px solid rgba(56,189,248,.2);line-height:1.6">
          <strong>彩云天气 Key 获取步骤（个人开发者免费）：</strong><br>
          1. 点击右上角「获取免费彩云 Key ↗」进入 <code>platform.caiyunapp.com</code> 注册/登录；<br>
          2. 在控制台创建新应用，复制生成的 <code>API Token</code>（支持 v2.6 实况/逐小时/逐天/生活指数）；<br>
          3. 粘贴到上方输入框并点击「保存全部参数」，自动写入芯片 NVS（<strong>后续烧录固件无需重填</strong>）并立即刷新手表天气。
        </div>
      </div>
      <div class="row mt">
        <button class="btn primary" onclick="saveConfig(false,false)">保存全部参数</button>
        <button class="btn ghost" onclick="saveConfig(true,false)">清除音乐 Key</button>
        <button class="btn ghost" onclick="saveConfig(false,true)">清除彩云 Token</button>
      </div>
    </div>

    <div class="card mt" style="max-width:680px">
      <h2>硬件状态 · E 批 BMI270 实测结论</h2>
      <div class="sub">已完成 3 次冷启动 × 10 次只读检测（GPIO10=高断相机供电，I²C0 0x68 读 CHIP_ID 0x00）：30/30 次无应答（NACK），已锁定 <strong>camera-only</strong> 模式（日常固件不再操作 GPIO10，保护摄像头稳定）。</div>
      <div class="row mt">
        <button class="btn ghost sm" onclick="probeBmi270()">查看策略详情</button>
        <span class="sub" id="bmiOut">策略：camera-only</span>
      </div>
    </div>
  </section>
</div>

<div class="toast" id="toast"></div>
<div class="modal" id="modal" onclick="if(event.target===this)closeModal()">
  <div class="modal-card">
    <div class="row between">
      <strong id="modalTitle">预览</strong>
      <button class="btn sm ghost" onclick="closeModal()">关闭</button>
    </div>
    <div class="modal-body" id="modalBody"></div>
  </div>
</div>

<script>
const q=id=>document.getElementById(id);
let curDir='/sdcard', streaming=false, toastTimer=null;
function toast(msg){
  const el=q('toast'); el.textContent=msg; el.classList.add('show');
  clearTimeout(toastTimer); toastTimer=setTimeout(()=>el.classList.remove('show'),2600);
}
async function api(url,opt){
  const r=await fetch(url,opt);
  if(r.status===401){location.reload();throw new Error('局域网会话已过期');}
  const txt=await r.text();
  let j=null; try{j=JSON.parse(txt);}catch{}
  if(!r.ok||j?.ok===false) throw new Error(j?.error||j?.message||('HTTP '+r.status));
  return j||{ok:true};
}
function fmtSize(n){
  if(n>=1048576) return (n/1048576).toFixed(2)+' MB';
  if(n>=1024) return (n/1024).toFixed(1)+' KB';
  return n+' B';
}
function fmtUp(s){
  const h=Math.floor(s/3600), m=Math.floor((s%3600)/60), sc=s%60;
  return `${h}h ${m}m ${sc}s`;
}
function esc(s){return String(s).replace(/[&<>"']/g,c=>({'&':'&amp;','<':'&lt;','>':'&gt;','"':'&quot;',"'":'&#39;'}[c]));}

function switchTab(name){
  document.querySelectorAll('.tab').forEach(b=>{
    b.classList.toggle('active',b.dataset.tab===name);
    if(b.dataset.tab===name) b.setAttribute('aria-current','page');
    else b.removeAttribute('aria-current');
  });
  document.querySelectorAll('.pane').forEach(p=>p.classList.toggle('active',p.id==='pane-'+name));
  if(name!=='cam' && streaming) stopStream();
  if(name==='weather') { loadWeather(); loadNotifications(); loadAlarms(); }
  if(name==='files') loadDir(curDir);
  if(name==='music') { refreshMusic(); loadSdTracks(false); }
  if(name==='cfg') loadConfig();
}
document.querySelectorAll('.tab').forEach(b=>b.onclick=()=>switchTab(b.dataset.tab));

let statusRequestPending=false;
let browserClockSynced=false;
async function refreshStatus(){
  if(uploadingFiles||statusRequestPending) return;
  statusRequestPending=true;
  try{
    const s=await api('/api/status');
    if(!s.clock_calibrated&&!browserClockSynced){
      browserClockSynced=true;
      api('/api/time',{method:'POST',headers:{'Content-Type':'application/json'},body:JSON.stringify({epoch_ms:Date.now()})}).catch(()=>{browserClockSynced=false;});
    }
    q('dotNet').className='dot';
    q('bIp').textContent=s.ip||'--';
    if(q('bWeather')) q('bWeather').textContent=(s.weather&&s.weather.valid)?`${s.weather.city} ${s.weather.temp}°C ${s.weather.skycon_cn}`:'天气 --';
    q('bPhy').textContent=s.wifi_phy||'Wi-Fi';
    q('bScreen').textContent='页面: '+(s.screen||'--');
    q('hdrSub').textContent=`SSID: ${s.ssid||'--'} · 运行 ${fmtUp(s.uptime_s||0)}`;
    if(s.battery && s.battery.valid){
      q('vBatt').textContent=s.battery.percent+'%'+(s.battery.charging?' ⚡':'');
      q('vBattSub').textContent=`${s.battery.voltage_mv} mV · ${s.battery.current_ma} mA`;
      q('barBatt').style.width=Math.max(0,Math.min(100,s.battery.percent))+'%';
    } else {
      q('vBatt').textContent='--'; q('vBattSub').textContent='未检测到电量计';
    }
    q('vRssi').textContent=(s.rssi??'--')+' dBm';
    q('vWifiSub').textContent=`SSID: ${s.ssid||'--'} · ${s.wifi_phy||''}`;
    if(s.sd && s.sd.mounted){
      const used=Math.max(0,s.sd.total_mb-s.sd.free_mb);
      const pct=s.sd.total_mb>0?Math.round(used*100/s.sd.total_mb):0;
      q('vSd').textContent=s.sd.free_mb.toFixed(1)+' MB 可用';
      q('vSdSub').textContent=`总容量 ${s.sd.total_mb.toFixed(1)} MB (已用 ${pct}%)`;
      q('barSd').style.width=pct+'%';
    } else {
      q('vSd').textContent='未挂载'; q('vSdSub').textContent=s.sd?.message||'请插入 FAT32 microSD 卡';
      q('barSd').style.width='0%';
    }
    const pf=(s.psram_free_kb||0)/1024, pt=(s.psram_total_kb||1)/1024;
    q('vMem').textContent=pf.toFixed(1)+' MB';
    q('vMemSub').textContent=`内部 SRAM ${s.sram_free_kb||0} KB · PSRAM 总 ${pt.toFixed(0)} MB`;
    q('barMem').style.width=Math.round(((pt-pf)/pt)*100)+'%';
    if(document.activeElement!==q('slVol') && s.volume>=0){ q('slVol').value=s.volume; q('lbVol').textContent=s.volume+'%'; }
    if(q('btnMute')){ q('btnMute').textContent=s.muted?'已静音 (点击恢复)':'静音'; q('btnMute').className=s.muted?'btn danger':'btn ghost'; }
    if(q('nCount')) q('nCount').textContent=(s.notify_count||0)+' 条';
    if(q('aCount')) q('aCount').textContent=(s.alarm_count||0)+' 个';
    if(document.activeElement!==q('slBri') && s.brightness>=0){ q('slBri').value=s.brightness; q('lbBri').textContent=s.brightness+'%'; }
    q('camShareHint').textContent=s.web_stream_enabled?'当前状态：已允许共享':'当前状态：已禁止共享';
    const fpsTxt=(s.stream_fps&&s.stream_fps>0)?` · ${s.stream_fps.toFixed(1)} fps`:'';
    q('camState').textContent=s.stream_active?('推流中'+fpsTxt):(s.camera_leases?'相机占用':'空闲');
  }catch(e){
    if(!uploadingFiles) q('dotNet').className='dot off';
  }finally{
    statusRequestPending=false;
  }
}

async function sendCtrl(payload){
  try{
    const r=await api('/api/control',{method:'POST',headers:{'Content-Type':'application/json'},body:JSON.stringify(payload)});
    toast(r.message||'已执行');
    setTimeout(refreshStatus,250);
  }catch(e){toast('操作失败: '+e.message);}
}
function openApp(app){ sendCtrl({action:'open_app',app}); }
async function savePhoto(){
  toast('正在拍摄高清照片并保存到 SD 卡...');
  await sendCtrl({action:'camera_save_photo'});
}
function rebootDev(){
  if(!confirm('确定要远程重启手表吗？')) return;
  sendCtrl({action:'reboot'});
}

function startStream(){
  const img=q('camImg');
  img.src=`http://${location.hostname}:81/stream?t=${Date.now()}`;
  img.style.display='block';
  q('camPh').style.display='none';
  streaming=true;
  q('btnStream').textContent='停止实时画面';
  q('camState').textContent='连接推流中...';
  img.onload=()=>{ q('camState').textContent='实时推流中'; };
  img.onerror=()=>{ if(streaming){ toast('推流连接失败或已被禁止共享'); stopStream(); } };
}
function stopStream(){
  const img=q('camImg');
  img.onerror=null; img.onload=null; img.src=''; img.style.display='none';
  q('camPh').style.display='block';
  streaming=false;
  q('btnStream').textContent='开启实时画面';
  q('camState').textContent='未推流';
}
function toggleStream(){ streaming?stopStream():startStream(); }
function grabSnap(){
  if(streaming) stopStream();
  const img=q('camImg');
  q('camPh').style.display='none';
  img.style.display='block';
  q('camState').textContent='抓拍中...';
  img.onload=()=>{ q('camState').textContent='单帧快照'; toast('抓拍完成'); };
  img.onerror=()=>{ toast('抓拍失败'); q('camState').textContent='失败'; };
  img.src=`/api/camera/snapshot?hd=0&t=${Date.now()}`;
}
async function setCamShare(en){
  if(!en && streaming) stopStream();
  await sendCtrl({action:'camera_stream_enable',enabled:en});
  loadConfig();
}
async function applyCamCfg(){
  const body={
    cam_orientation:+q('camOri').value,
    cam_fullscreen:q('camFs').value==='1',
    cam_quality:+q('camQ').value,
    cam_stream_fps:+q('camFps').value
  };
  try{
    await api('/api/config',{method:'POST',headers:{'Content-Type':'application/json'},body:JSON.stringify(body)});
    toast('相机参数已保存并实时生效');
  }catch(e){toast('保存失败: '+e.message);}
}

async function refreshMusic(){
  try{
    const m=await api('/api/music/status');
    q('mTitle').textContent=m.title||'未在播放';
    q('mArtist').textContent=(m.artist||'')+(m.status?' · '+m.status:'');
    q('mSource').textContent=m.source||'idle';
    q('mBuf').textContent=m.http_active?`网络缓冲: ${fmtSize(m.http_filled)} / ${fmtSize(m.http_cap)} (${m.http_kbps} kbps)`:`本地曲目数: ${m.local_count||0}`;
  }catch{}
}
async function musicCtrl(cmd){
  try{
    await api('/api/music/control',{method:'POST',headers:{'Content-Type':'application/json'},body:JSON.stringify({action:cmd})});
    toast('指令已发送: '+cmd);
    setTimeout(refreshMusic,300);
  }catch(e){toast('控制失败: '+e.message);}
}
async function searchMusic(){
  const query=q('mQuery').value.trim(), source=q('mSrc').value;
  if(!query){toast('请输入关键词');return;}
  q('mResults').innerHTML='<div class="sub">正在搜索...</div>';
  try{
    const r=await api('/api/music/search',{method:'POST',headers:{'Content-Type':'application/json'},body:JSON.stringify({query,source})});
    if(!r.candidates || !r.candidates.length){
      q('mResults').innerHTML=`<div class="sub">${esc(r.error||'未找到匹配歌曲')}</div>`;
      return;
    }
    q('mResults').innerHTML=r.candidates.map(c=>`
      <div class="item">
        <div class="meta">
          <div class="name">${esc(c.title)}</div>
          <div class="desc">${esc(c.artist||'')} · ${esc(c.source_label||c.source)}</div>
        </div>
        <div class="row">
          <button class="btn sm primary" onclick="playTrack('${esc(c.track_id)}')">播放</button>
          ${c.source==='online'?`<button class="btn sm green" onclick="dlTrack('${esc(c.track_id)}')">下载</button>`:''}
        </div>
      </div>`).join('');
  }catch(e){ q('mResults').innerHTML=`<div class="sub">搜索失败: ${esc(e.message)}</div>`; }
}
async function playTrack(track_id){
  try{
    await api('/api/music/play',{method:'POST',headers:{'Content-Type':'application/json'},body:JSON.stringify({track_id,open_ui:false})});
    toast('已开始在手表播放');
    setTimeout(refreshMusic,400);
  }catch(e){toast('播放失败: '+e.message);}
}
async function dlTrack(track_id){
  try{
    await api('/api/music/download',{method:'POST',headers:{'Content-Type':'application/json'},body:JSON.stringify({track_id})});
    toast('已加入 SD 卡后台下载队列');
  }catch(e){toast('下载失败: '+e.message);}
}
async function loadSdTracks(force){
  q('mSdCount').textContent='扫描中...';
  try{
    const r=await api('/api/music/tracks'+(force?'?refresh=1':''));
    if(r.sd_message){
      q('mSdCount').textContent='未挂载';
      q('mSdList').textContent=r.sd_message;
      return;
    }
    const list=r.sd_tracks||[];
    q('mSdCount').textContent=`共 ${list.length} 首 SD 歌曲`;
    if(!list.length){
      q('mSdList').innerHTML='<div class="sub">SD 卡 /sdcard/music 暂无音频文件，可在「文件与媒体中心」上传 MP3/WAV/FLAC。</div>';
      return;
    }
    q('mSdList').innerHTML=list.map((c,i)=>`
      <div class="item">
        <div class="meta">
          <div class="name">${i+1}. 🎵 ${esc(c.title)}</div>
          <div class="desc">${esc(c.artist||c.source_label||'SD卡音乐')}</div>
        </div>
        <button class="btn sm primary" onclick="playTrack('${esc(c.track_id)}')">播放</button>
      </div>`).join('');
  }catch(e){
    q('mSdCount').textContent='读取失败';
    q('mSdList').innerHTML=`<div class="sub">加载 SD 歌单失败: ${esc(e.message)}</div>`;
  }
}
async function probeBmi270(){
  try{
    const r=await api('/api/diag/bmi270');
    q('bmiOut').textContent=`策略=${r.policy} · ${r.reason||''}`;
  }catch(e){ q('bmiOut').textContent='查询失败: '+e.message; }
}

let dirRequest=0;
async function loadDir(dir,quiet=false,offset=0,generation){
  const requested=dir||'/sdcard';
  const request=++dirRequest;
  curDir=requested;
  q('fPathLabel').textContent=curDir;
  q('upDirText').textContent=curDir;
  if(!quiet) q('fileList').innerHTML='<div class="sub">加载中...</div>';
  try{
    const page=offset?'&offset='+offset+'&generation='+generation:'';
    const r=await api('/api/files/list?dir='+encodeURIComponent(requested)+page,{cache:'no-store'});
    if(request!==dirRequest) return;
    if(offset&&!r.entries?.length) return loadDir(requested);
    let html='';
    if((offset||r.has_more)&&Number.isSafeInteger(r.generation)&&r.page_size>0){
      const go=(n,label)=>`<button class="btn sm ghost" data-file-page="${n}" data-generation="${r.generation}">${label}</button>`;
      html+=`<div class="row file-pages">${offset?go(Math.max(0,offset-r.page_size),'上一页'):''}
        <span class="sub">第 ${Math.floor(offset/r.page_size)+1} 页 · 每页单独排序</span>
        ${r.has_more&&Number.isSafeInteger(r.next_offset)&&r.next_offset>offset?go(r.next_offset,'下一页'):''}</div>`;
    }
    if(curDir!=='/sdcard'){
      const parent=curDir.replace(/\/[^\/]+$/,'')||'/sdcard';
      html+=`<div class="item"><div class="meta"><div class="name">上一级目录</div></div><button class="btn sm ghost" data-file-open="${esc(parent)}">返回</button></div>`;
    }
    if(!r.entries || !r.entries.length){
      html+='<div class="sub" style="padding:12px">当前目录为空</div>';
    } else {
      for(const it of r.entries){
        const full=(curDir==='/'?'':curDir)+'/'+it.name;
        if(it.is_dir){
          html+=`<div class="item">
            <div class="meta"><div class="name">📁 ${esc(it.name)}</div><div class="desc">文件夹</div></div>
            <div class="row">
              <button class="btn sm" data-file-open="${esc(full)}">打开</button>
              <button class="btn sm danger" data-file-delete="${esc(full)}">删除</button>
            </div></div>`;
        } else {
          const ext=(it.name.split('.').pop()||'').toLowerCase();
          const isAud=['mp3','wav','flac','aac','ogg','m4a'].includes(ext);
          const isImg=['jpg','jpeg','png','bmp','webp'].includes(ext);
          const isVid=['mp4','webm','mjpg','mjpeg'].includes(ext);
          const icon=isAud?'🎵':isImg?'🖼️':isVid?'🎬':'📄';
          const rawUrl='/api/files/raw?path='+encodeURIComponent(full);
          html+=`<div class="item">
            <div class="meta"><div class="name">${icon} ${esc(it.name)}</div><div class="desc">${fmtSize(it.size||0)}</div></div>
            <div class="row">
              ${(isAud||isImg||isVid)?`<button class="btn sm" data-file-preview="${esc(full)}" data-name="${esc(it.name)}" data-kind="${isAud?'aud':isImg?'img':'vid'}">预览</button>`:''}
              ${isVid?`<button class="btn sm ghost" data-video-download="${esc(full)}" data-name="${esc(it.name)}">下载</button>`:`<a class="btn sm ghost" style="text-decoration:none" href="${rawUrl}&download=1">下载</a>`}
              <button class="btn sm danger" data-file-delete="${esc(full)}">删除</button>
            </div></div>`;
        }
      }
    }
    q('fileList').innerHTML=html;
    q('fileList').scrollTop=0;
  }catch(e){
    if(request!==dirRequest) return;
    if(quiet) toast('目录刷新失败：'+e.message);
    else q('fileList').innerHTML=`<div class="sub">读取失败：${esc(e.message)}</div>`;
  }
}
q('fileList').addEventListener('click',e=>{
  const button=e.target.closest('button');
  if(!button) return;
  const {fileOpen,fileDelete,filePreview,filePage,generation,name,kind}=button.dataset;
  if(filePage!==undefined) return loadDir(curDir,false,Number(filePage),Number(generation));
  if(fileOpen) loadDir(fileOpen);
  if(fileDelete) delPath(fileDelete);
  if(filePreview) previewFile(filePreview,name,kind);
  if(button.dataset.videoDownload)downloadLocalVideo(button.dataset.videoDownload,name);
});
let lanPreview = null;
function chooseMovieDownload({name,raw,format='MP4',detail,disabled=false,convert}){
  if(document.querySelector('dialog.movie-choice[open]'))return;
  document.querySelector('dialog.movie-choice:not([open])')?.remove();
  const dialog=document.createElement('dialog');
  dialog.className='movie-choice';
  dialog.setAttribute('aria-labelledby','mc-title');
  dialog.setAttribute('aria-describedby','mc-name');
  dialog.innerHTML=`<h2 id="mc-title">下载视频</h2><p id="mc-name"></p>
    <button type="button" class="mc-action mc-original">
      <svg aria-hidden="true" viewBox="0 0 24 24" fill="none" stroke="currentColor" stroke-width="1.8" stroke-linecap="round" stroke-linejoin="round"><path d="M12 3v12m-5-5 5 5 5-5M4 16v3q0 2 2 2h12q2 0 2-2v-3"/></svg>
      <span><b>下载原片</b><small>保留原始画质，无需等待转码。部分播放器可能只有声音。</small></span>
    </button>
    <button type="button" class="mc-action mc-convert">
      <svg aria-hidden="true" viewBox="0 0 24 24" fill="none" stroke="currentColor" stroke-width="1.8" stroke-linecap="round" stroke-linejoin="round"><rect x="2" y="4" width="20" height="16" rx="4"/><path d="m10 9 5 3-5 3z"/></svg>
      <span><b></b><small></small></span>
    </button>
    <p role="status" aria-live="polite"></p>
    <button type="button" class="mc-cancel">取消</button>`;
  const original=dialog.querySelector('.mc-original'),encoded=dialog.querySelector('.mc-convert');
  const status=dialog.querySelector('[role=status]');
  const controller=new AbortController();
  dialog.querySelector('#mc-name').textContent=name;
  encoded.querySelector('b').textContent='下载兼容版（'+format+'）';
  encoded.querySelector('small').textContent=detail;
  encoded.disabled=disabled;
  function close(){controller.abort();dialog.close();dialog.remove();}
  original.onclick=()=>{close();raw();};
  encoded.onclick=async()=>{
    if(encoded.disabled)return;
    original.disabled=encoded.disabled=true;
    status.textContent='正在准备兼容版…';
    try{
      const finish=await convert(controller.signal);
      if(dialog.open&&!controller.signal.aborted){
        close();finish?.();
      }
    }catch(err){
      if(dialog.open&&!controller.signal.aborted){
        status.textContent=err.message||'转换失败，请重试或下载原片';
        original.disabled=encoded.disabled=false;
      }
    }
  };
  dialog.querySelector('.mc-cancel').onclick=close;
  dialog.addEventListener('click',e=>{if(e.target===dialog){
    const box=dialog.getBoundingClientRect();
    if(e.clientX<box.left||e.clientX>box.right||e.clientY<box.top||e.clientY>box.bottom)close();
  }});
  dialog.addEventListener('keydown',e=>e.stopPropagation());
  dialog.addEventListener('cancel',e=>{e.preventDefault();close();});
  dialog.addEventListener('close',()=>{controller.abort();dialog.remove();},{once:true});
  document.body.append(dialog);
  dialog.showModal();
}
function downloadLocalVideo(path,name,ctx=null){
  const native=ctx?.native||/\.webm$/i.test(name);
  const type=ctx?.type??recordingType(!/\.mjp(e)?g$/i.test(name));
  const mp4=type.startsWith('video/mp4');
  const raw=()=>{
    const a=document.createElement('a');
    a.download=name;
    a.href=ctx?.original||'/api/files/raw?path='+encodeURIComponent(path)+'&download=1';
    a.click();
  };
  const ready=ctx?.result;
  chooseMovieDownload({
    name,raw,format:mp4?'MP4':type?'WebM':'MP4',
    detail:ready?'已转换完成，直接保存即可。':
      native?'此视频使用原生播放，请直接下载原片。':
      ctx?.error?'录像读取或解码失败，暂时只能下载原片。':
      !type?'当前浏览器不能转码，可在云端相册下载兼容 MP4。':
      (mp4?'转成 H.264，适合手机和电脑播放。':'此浏览器只能导出 WebM。')+'本机转换约需一遍播放时间，请保持页面在前台。',
    disabled:!!native||!!ctx?.error||!type,
    convert:()=>{
      if(ready)return ()=>ready.click();
      // Unlock the audio context inside the actual user gesture on mobile.
      const Audio=window.AudioContext||window.webkitAudioContext;
      const unlocked=Audio?new Audio():null;
      unlocked?.resume().catch(()=>{});
      return ()=>{
        if(ctx&&ctx!==lanPreview){unlocked?.close().catch(()=>{});return;}
        if(!ctx){previewFile(path,name,'vid',unlocked,true);return;}
        ctx.requestExport(unlocked);
      };
    }
  });
}

function closeModal(){
  const old=lanPreview;
  lanPreview=null;
  if(old){
    old.unlock?.close().catch(()=>{});
    old.abort.abort();
    if(old.cleanup) old.cleanup();
    for(const u of old.urls) URL.revokeObjectURL(u);
  }
  const body=q('modalBody');
  for(const el of body.querySelectorAll('audio,video')){
    el.pause(); el.removeAttribute('src'); el.load();
  }
  body.replaceChildren();
  q('modal').classList.remove('open');
}
function previewFile(path,name,kind,unlock=null,auto=false){
  closeModal();
  const url='/api/files/raw?path='+encodeURIComponent(path);
  const ctx=lanPreview={unlock,auto,abort:new AbortController(),urls:[],link(blob){
    const u=URL.createObjectURL(blob);this.urls.push(u);return u;
  }};
  const body=q('modalBody');
  q('modalTitle').textContent=name;
  q('modal').classList.add('open');
  if(kind==='img') body.innerHTML='<img alt="照片预览">';
  else if(kind==='aud') body.innerHTML='<audio controls autoplay></audio>';

  else {
    body.innerHTML='<div class="local-film"></div><p class="sub mt" role="status">正在从手表读取录像…</p><div class="row mt film-actions"><button class="btn primary film-download">下载</button></div>';
    const note=body.querySelector('[role=status]');
    const download=body.querySelector('.film-download');
    download.onclick=()=>downloadLocalVideo(path,name,ctx);
    ctx.requestExport=ac=>{
      if(ctx.unlock!==ac)ctx.unlock?.close().catch(()=>{});
      ctx.unlock=ac;ctx.auto=true;download.disabled=true;
      if(ctx.startExport)ctx.startExport();
      else note.textContent='读取完成后将自动转换，请保持页面在前台';
    };
    if(auto)ctx.requestExport(unlock);
    if(/\.webm$/i.test(name)){
      const video=document.createElement('video');
      video.controls=video.playsInline=true;
      video.src=url;body.querySelector('.local-film').append(video);note.textContent='';
      return;
    }
    openRecording(ctx,url,name,body,note).catch(e=>{
      if(ctx===lanPreview){ctx.error=true;note.textContent=e.message||'无法预览，原片仍可下载';}
    }).finally(()=>{
      if(ctx!==lanPreview||ctx.startExport)return;
      ctx.unlock?.close().catch(()=>{});ctx.unlock=null;
      download.disabled=false;
    });
    return;
  }
  body.firstChild.src=url;
}

// Read only the MP4 index into JS memory. Keep JPEG frames and the original
// AAC track as Blob slices so a full recording need not be copied into RAM.
async function readMovie(blob){
  const fail=()=>{throw new Error('录像索引不完整，无法定位画面。请保留原片');};
  let pos=0, bytes, base, entryCount=0;
  const tag=(a,i)=>String.fromCharCode(...a.subarray(i,i+4));
  for(let k=0;k<4096 && pos+8<=blob.size;k++){
    const header=new Uint8Array(await blob.slice(pos,pos+16).arrayBuffer());
    const d=new DataView(header.buffer);
    let size=d.getUint32(0)||blob.size-pos, head=8;
    if(size===1){if(header.length<16||d.getUint32(8))fail();size=d.getUint32(12);head=16;}
    if(size<head||pos+size>blob.size)fail();
    if(tag(header,4)==='moov'){
      if(size>16*1024*1024)fail();
      base=pos+head;
      bytes=new Uint8Array(await blob.slice(base,pos+size).arrayBuffer());
      break;
    }
    pos+=size;
  }
  if(!bytes)fail();
  const d=new DataView(bytes.buffer);
  const u=i=>d.getUint32(i);
  function boxes(start,end){
    const result=[];
    for(let p=start;p+8<=end;){
      const n=u(p)||end-p;
      if(++entryCount>8192||n<8||p+n>end)fail();
      result.push({t:tag(bytes,p+4),s:p,d:p+8,e:p+n});p+=n;
    }
    return result;
  }
  const find=(list,type)=>list.find(it=>it.t===type);
  const children=b=>b?boxes(b.d,b.e):[];
  const tracks=boxes(0,bytes.length).filter(it=>it.t==='trak');
  let picture=null,audio=false;
  for(const track of tracks){
    const md=children(find(children(track),'mdia')),hdlr=find(md,'hdlr');
    if(!hdlr||hdlr.d+12>hdlr.e)continue;
    const role=tag(bytes,hdlr.d+8);
    if(role==='soun'){audio=true;continue;}
    if(role!=='vide'||picture)continue;
    const st=children(find(children(find(md,'minf')),'stbl'));
    const desc=find(st,'stsd');
    if(!desc||desc.d+16>desc.e)fail();
    const codec=tag(bytes,desc.d+12);
    if(['avc1','avc3','hvc1','hev1','vp09','av01'].includes(codec))return null;
    const mdhd=find(md,'mdhd'),sz=find(st,'stsz'),off=find(st,'stco')||find(st,'co64');
    const sc=find(st,'stsc'),ts=find(st,'stts');
    if(!mdhd||!sz||!off||!sc||!ts||sz.d+12>sz.e)fail();
    const scale=u(mdhd.d+(bytes[mdhd.d]===1?20:12)),fixed=u(sz.d+4),n=u(sz.d+8);
    if(!scale||!n||n>300000||(!fixed&&sz.d+12+4*n>sz.e))fail();
    function count(b,step){
      const c=u(b.d+4);
      if(!c||c>n||b.d+8+c*step>b.e)fail();
      return c;
    }
    const step=off.t==='co64'?8:4, chunks=count(off,step),runs=count(sc,12),times=count(ts,8);
    const starts=new Float64Array(n), lengths=new Uint32Array(n),stamps=new Float64Array(n+1);
    let sample=0,run=0;
    if(u(sc.d+8)!==1)fail();
    for(let i=0;i<chunks;i++){
      const at=off.d+8+i*step;
      let addr=step===4?u(at):u(at)*4294967296+u(at+4);
      if(run+1<runs&&u(sc.d+8+(run+1)*12)===i+1)++run;
      const num=u(sc.d+12+run*12);
      if(!num||num>n-sample)fail();
      for(let j=0;j<num;j++){
        const len=fixed||u(sz.d+12+sample*4);
        if(!len||len>8*1024*1024||addr+len>blob.size)fail();
        starts[sample]=addr;lengths[sample++]=len;addr+=len;
      }
    }
    if(sample!==n)fail();
    sample=0;
    for(let i=0;i<times;i++){
      const a=ts.d+8+i*8,num=u(a),delta=u(a+4)/scale;
      if(!num||num>n-sample)fail();
      for(let j=0;j<num;j++){stamps[sample+1]=stamps[sample]+delta;sample++;}
    }
    if(sample!==n||!stamps[n])fail();
    picture={track,n,starts,lengths,stamps,duration:stamps[n]};
  }
  if(!picture)fail();
  const {track,n,starts,lengths,stamps,duration}=picture;
  const sig=new Uint8Array(await blob.slice(starts[0],starts[0]+2).arrayBuffer());
  if(sig[0]!==255||sig[1]!==216)return null;
  // 'free' leaves mdat offsets intact. Only this in-memory view hides MJPEG
  // from the native audio decoder. Never change bytes on the watch.
  const at=base+track.s+4;
  return {duration, fps:n/duration,
    audio:audio?new Blob([blob.slice(0,at),'free',blob.slice(at+4)],{type:'audio/mp4'}):null,
    index(t){let lo=0,hi=n;while(lo+1<hi){const mid=(lo+hi)>>1;if(stamps[mid]<=t)lo=mid;else hi=mid;}return lo;},
    frame(i){return blob.slice(starts[i],starts[i]+lengths[i],'image/jpeg');}
  };
}
async function decodeStill(blob){
  if(typeof createImageBitmap==='function')return createImageBitmap(blob);
  const img=new Image(),u=URL.createObjectURL(blob);
  try{img.src=u;await img.decode();return img;}finally{URL.revokeObjectURL(u);}
}
function recordingType(audio){
  if(!window.MediaRecorder?.isTypeSupported||!HTMLCanvasElement.prototype.captureStream)return '';
  if(audio&&!(window.AudioContext||window.webkitAudioContext))return '';
  return [(audio?'video/mp4;codecs=avc1.42E01F,mp4a.40.2':'video/mp4;codecs=avc1.42E01F'),
          (audio?'video/webm;codecs=vp8,opus':'video/webm;codecs=vp8')].find(s=>MediaRecorder.isTypeSupported(s))||'';
}
async function openRecording(ctx,url,name,body,note){
  const alive=()=>ctx===lanPreview;
  const film=body.querySelector('.local-film'),actions=body.querySelector('.film-actions');
  const resp=await fetch(url,{signal:ctx.abort.signal});
  if(!resp.ok)throw new Error('无法读取录像，请检查手表连接');
  let blob;
  if(resp.body?.getReader){
    const reader=resp.body.getReader(), parts=[],packed=[];
    let size=0,pending=0,updated=0;
    try{
      while(alive()){
        const {done,value}=await reader.read();
        if(done)break;
        size+=value.byteLength;pending+=value.byteLength;parts.push(value);
        if(pending>=1024*1024){packed.push(new Blob(parts));parts.length=0;pending=0;}
        if(performance.now()-updated>280){
          note.textContent='已读取 '+(size/1048576).toFixed(1)+' MiB · 读取完成后即可播放';
          updated=performance.now();
        }
      }
    }finally{reader.releaseLock();}
    blob=new Blob([...packed,...parts],{type:resp.headers.get('Content-Type')||'video/mp4'});
  }else blob=await resp.blob();
  if(!alive())return;
  ctx.original=ctx.link(blob);
  const raw=/\.mjp(e)?g$/i.test(name);
  let movie;
  if(raw){
    if(blob.size>48*1024*1024)throw new Error('旧版录像过大，请下载原片');
    const arr=new Uint8Array(await blob.arrayBuffer()),frames=[];
    for(let i=0,start=-1;i+1<arr.length;i++){
      if(arr[i]!==255)continue;
      if(arr[i+1]===216)start=i;
      if(arr[i+1]===217&&start>=0){
        if(frames.length>=100000)throw new Error('录像帧数过多，请下载原片');
        frames.push([start,i+2]);start=-1;
      }
    }
    if(!frames.length)throw new Error('未找到 JPEG 画面');
    movie={fps:20,duration:frames.length/20,index:t=>Math.min(frames.length-1,Math.floor(t*20)),frame:i=>blob.slice(...frames[i],'image/jpeg')};
  }else movie=await readMovie(blob);
  if(!alive())return;
  if(!movie){
    ctx.native=true;
    const video=document.createElement('video');
    video.controls=video.playsInline=true;
    video.onloadedmetadata=()=>note.textContent=video.videoWidth?(ctx.auto?'该视频可直接播放，请选择下载原片。':''):'浏览器无法显示画面，请下载原片';
    video.onerror=()=>note.textContent='此设备无法播放该编码，请下载原片';
    video.src=ctx.original;film.append(video);return;
  }
  film.innerHTML='<canvas></canvas><div class="film-controls"><button class="btn sm primary">播放</button><input type="range" aria-label="播放进度" min="0" step="0.01" value="0"><span></span></div>';
  const canvas=film.querySelector('canvas'),g=canvas.getContext('2d',{alpha:false});
  const bar=film.querySelector('input'),play=film.querySelector('button'),clock=film.querySelector('span');
  const duration=movie.duration,fmt=t=>Math.floor(t/60)+':'+String(Math.floor(t%60)).padStart(2,'0');
  let audio=null,ac=null,source=null,dest=null,rec=null,stream=null,save=null,saving=false;
  let t=0,base=0,playing=false,raf=0,shown=-1,drawing=false,serial=0,failed=false;
  bar.max=duration;play.disabled=true;
  function stamp(){
    bar.value=t;
    clock.textContent=fmt(t)+' / '+fmt(duration);
  }
  function pause(){
    playing=false;cancelAnimationFrame(raf);audio?.pause();
    play.textContent='播放';
  }
  function finish(error){
    pause();
    if(error){failed=true; note.textContent=error;}
    if(rec?.state==='recording')rec.stop();
  }
  ctx.cleanup=()=>{
    ++serial;finish();stream?.getTracks().forEach(track=>track.stop());ac?.close().catch(()=>{});
  };
  let inFlight=null;
  function draw(){
    if(!inFlight)inFlight=drawStill().finally(()=>{inFlight=null;});
    return inFlight;
  }
  async function drawStill(){
    const id=movie.index(t);
    if(drawing||shown===id||!alive())return;
    drawing=true;
    try{
      const img=await decodeStill(movie.frame(id));
      try{
        if(!alive())return;
        if(shown<0){
          if(img.width*img.height>4096*2160)throw new Error('画面过大');
          canvas.width=img.width;canvas.height=img.height;
        }
        g.drawImage(img,0,0);shown=id;
      }finally{img.close?.();}
    }catch(e){finish('画面解码失败，请下载原片');}
    finally{drawing=false;}
    if(!playing&&shown===id&&id!==movie.index(t))await drawStill();
  }
  function tick(){
    if(!alive()||!playing)return;
    t=Math.min(duration,audio?audio.currentTime:(performance.now()-base)/1000);
    stamp();void draw();
    if(t>=duration){finish();return;}
    raf=requestAnimationFrame(tick);
  }
  async function start(){
    const id=++serial;
    if(t>=duration-.01||audio?.ended){t=0;if(audio)audio.currentTime=0;}
    playing=true;play.textContent='暂停';
    try{
      if(audio)await audio.play();
      if(!alive()||!playing||serial!==id)return;
      base=performance.now()-t*1000;tick();
    }catch{if(alive()&&id===serial)finish('播放失败，请重新点击播放或下载原片');}
  }
  play.onclick=()=>{if(playing){++serial;pause();}else void start();};
  bar.oninput=()=>{t=Number(bar.value);if(audio)audio.currentTime=t;base=performance.now()-t*1000;stamp();void draw();};
  await draw();if(!alive()||shown<0){ctx.error=true;return;}
  stamp();
  const type=ctx.type=recordingType(movie.audio);
  const ext=type.startsWith('video/mp4')?'mp4':'webm';
  note.textContent=type?'':'当前浏览器无法转码，仍可下载原片。';
  if(movie.audio){
    audio=document.createElement('audio');audio.preload='auto';
    audio.onended=()=>{t=duration;stamp();void draw();finish();};
    audio.onerror=()=>{if(alive()){finish('音轨无法解码，当前仅预览画面');audio=null;ctx.error=true;}};
    audio.src=ctx.link(movie.audio);film.append(audio);
  }
  play.disabled=false;
  if(!type)return;
  if(!movie.audio){ctx.unlock?.close().catch(()=>{});ctx.unlock=null;}
  save=actions.querySelector('.film-download');
  const label='下载';
  function resetExport(){
    stream?.getTracks().forEach(track=>track.stop());stream=null;
    if(source&&audio){source.disconnect();source.connect(ac.destination);}
    dest?.stream.getTracks().forEach(track=>track.stop());dest=null;
    rec=null;saving=false;bar.disabled=play.disabled=false;save.textContent=label;save.onclick=choose;
  }
  const choose=save.onclick;
  ctx.startExport=async()=>{
    if(saving||!alive())return;
    save.disabled=false;
    save.onclick=()=>finish('已取消导出');
    ++serial;pause();saving=true;failed=false;
    play.disabled=bar.disabled=true;save.textContent='取消导出';
    try{
      if(audio){
        if(!ac){
          ac=ctx.unlock||new (window.AudioContext||window.webkitAudioContext)();ctx.unlock=null;
          source=ac.createMediaElementSource(audio);
        }
        ctx.unlock?.close().catch(()=>{});ctx.unlock=null;
        await ac.resume();
        if(!alive())return;
        if(failed){resetExport();return;}
        source.disconnect();dest=ac.createMediaStreamDestination();source.connect(dest);
        audio.currentTime=0;
      }
      t=0;stamp();await draw();
      if(!alive())return;
      if(failed){resetExport();return;}
      stream=canvas.captureStream(Math.max(1,Math.min(30,Math.round(movie.fps))));
      if(audio)stream.addTrack(dest.stream.getAudioTracks()[0]);
      const chunks=[];
      rec=new MediaRecorder(stream,{mimeType:type,videoBitsPerSecond:2200000});
      rec.ondataavailable=e=>{if(e.data.size)chunks.push(e.data);};
      rec.onerror=()=>finish('此浏览器未能编码，原片可用');
      rec.onstop=()=>{
        if(!alive())return;
        resetExport();if(failed)return;
        if(!chunks.length){note.textContent='未生成可用文件，请下载原片';return;}
        const result=new Blob(chunks,{type:type.split(';')[0]});
        const link=document.createElement('a');link.className='btn primary';
        link.download=name.replace(/\.[^.]+$/,'')+'_compatible.'+ext;
        link.textContent='保存 '+ext.toUpperCase();link.href=ctx.link(result);
        ctx.result=link;actions.prepend(link);note.textContent='转换完成，点击保存。原片保持不变。';
        link.focus();
      };
      if(document.hidden){finish('请切到前台再导出');resetExport();return;}
      rec.start(1000);
      note.textContent='正在本机导出，请保持页面在前台';
      await start();
    }catch(e){if(alive()){finish('此环境未能导出，请保留原片或在云端相册下载兼容 MP4');resetExport();}}
  };
  if(ctx.auto)void ctx.startExport();
  document.addEventListener('visibilitychange',()=>{
    if(document.hidden&&saving)finish('页面进入后台，已取消导出，请重新开始');
  },{signal:ctx.abort.signal});
}
async function mkFolder(){
  const dir=curDir;
  const name=prompt('输入新文件夹名称（仅限当前目录）：');
  if(!name||!name.trim()) return;
  try{
    await api('/api/files/mkdir',{method:'POST',headers:{'Content-Type':'application/json'},body:JSON.stringify({dir,name:name.trim()})});
    toast('文件夹已创建'); if(curDir===dir) loadDir(dir,true);
  }catch(e){toast('创建失败: '+e.message);}
}
async function delPath(path){
  const dir=curDir;
  if(!confirm('确定要删除 '+path+' 吗？')) return;
  try{
    await api('/api/files/delete',{method:'POST',headers:{'Content-Type':'application/json'},body:JSON.stringify({path})});
    toast('已删除'); if(curDir===dir) loadDir(dir,true);
  }catch(e){toast('删除失败: '+e.message);}
}
let uploadingFiles=false;
async function uploadFiles(fileList){
  if(uploadingFiles||!fileList||!fileList.length) return;
  const files=Array.from(fileList);
  const dir=curDir;
  let saved=0;
  uploadingFiles=true;
  q('dropzone').disabled=true;
  const rows=files.map(file=>{
    const li=document.createElement('li');
    li.textContent=`${file.name} · 等待上传`;
    return li;
  });
  q('upResults').replaceChildren(...rows);
  q('upBarWrap').style.display='block';
  try{
    for(let i=0;i<files.length;i++){
      const f=files[i];
      const row=rows[i];
      const expectedPath=`${dir}/${f.name}`;
      q('upStatus').textContent=`正在上传 (${i+1}/${files.length}): ${f.name} (${fmtSize(f.size)})...`;
      q('upBar').style.width='0%';
      try{
        const receipt=await new Promise((res,rej)=>{
          const xhr=new XMLHttpRequest();
          xhr.open('POST',`/api/files/upload?dir=${encodeURIComponent(dir)}&name=${encodeURIComponent(f.name)}`);
          xhr.timeout=0;
          xhr.responseType='json';
          xhr.upload.onprogress=e=>{
            if(e.lengthComputable && e.total>0){
              const percent=Math.round(e.loaded*100/e.total);
              q('upBar').style.width=percent+'%';
              q('upStatus').textContent=`电脑发送 ${percent}% · ${fmtSize(e.loaded)} / ${fmtSize(e.total)} · ${f.name}`;
            }
          };
          xhr.upload.onload=()=>{
            row.textContent=`${f.name} · 等待桌宠确认写入`;
            q('upStatus').textContent=`电脑发送完成，等待喵伴确认写入 · ${f.name}`;
          };
          xhr.onload=()=>{
            const result=xhr.response;
            if(xhr.status>=200 && xhr.status<300 && result?.ok && result.size===f.size && result.path===expectedPath) res(result);
            else rej(new Error(xhr.status===401?'配对已过期，请刷新页面重新配对。':
              result?.error||'桌宠未确认写入（HTTP '+xhr.status+'）'));
          };
          xhr.onerror=()=>rej(new Error('连接中断，写入结果未确认'));
          xhr.send(f);
        });
        saved++;
        row.dataset.state='saved';
        row.textContent=`${f.name} · 已写入 ${fmtSize(f.size)}`;
        if(Number.isFinite(receipt.receive_ms)&&Number.isFinite(receipt.write_ms)) {
          row.title=`接收 ${(receipt.receive_ms/1000).toFixed(2)} 秒，写卡 ${(receipt.write_ms/1000).toFixed(2)} 秒`;
        }
        if(curDir===dir) await loadDir(dir,true);
      }catch(e){
        row.dataset.state='error';
        row.textContent=`${f.name} · ${e.message}`;
        toast(row.textContent);
      }
    }
    const result=saved===files.length?`已写入 MicroSD · ${saved} 个文件`:
      `成功 ${saved} 个，未确认写入 ${files.length-saved} 个`;
    q('upStatus').textContent=result;
    if(saved) toast(result);
  }finally{
    uploadingFiles=false;
    q('dropzone').disabled=false;
    q('fileInput').value='';
    refreshStatus();
  }
}
const dz=q('dropzone');
dz.addEventListener('dragover',e=>{e.preventDefault();dz.classList.add('drag');});
dz.addEventListener('dragleave',()=>dz.classList.remove('drag'));
dz.addEventListener('drop',e=>{e.preventDefault();dz.classList.remove('drag');uploadFiles(e.dataTransfer.files);});

const THEME_NAMES=['A · 玄黑精密表盘','B · 星夜萌宠拟物','C · 瑞士极简几何'];
function renderThemeBtns(idx){
  const cur=Math.max(0,Math.min(2,Number(idx)||0));
  for(let i=0;i<3;i++){
    const b=q('btnTheme'+i);
    if(b) b.className=(i===cur)?'btn primary':'btn ghost';
  }
  if(q('cfgThemeHint')) q('cfgThemeHint').textContent='当前主题：'+THEME_NAMES[cur]+'（手表设置 → 主题风格 也可随时切换）';
}
async function setWatchTheme(idx){
  try{
    await api('/api/config',{method:'POST',headers:{'Content-Type':'application/json'},body:JSON.stringify({ui_theme:idx})});
    renderThemeBtns(idx);
    toast('手表已切换至 '+THEME_NAMES[idx]);
  }catch(e){toast('切换主题失败: '+e.message);}
}
async function loadConfig(){
  try{
    const c=await api('/api/config');
    renderThemeBtns(c.ui_theme??0);
    q('cfgApiUrl').value=c.music_api_url||'';
    q('cfgPlat').value=c.music_platform||'wy';
    q('cfgApiKey').value='';
    q('cfgKeyHint').textContent=c.has_music_api_key
      ? '当前状态：已配置（保存在芯片 NVS，后续刷机升级无需重填）'
      : '当前状态：未配置音乐 API Key（在线搜歌需填写，本地 SD 卡音乐免 Key）';
    if(q('cfgCaiyunTok')) q('cfgCaiyunTok').value='';
    if(q('cfgCaiyunHint')) q('cfgCaiyunHint').textContent=c.has_caiyun_token
      ? '当前状态：已配置（保存在芯片 NVS，后续刷机升级无需重填）'
      : '当前状态：未配置彩云 Token — 请点击上方链接申请后粘贴保存';
    q('camOri').value=String(c.cam_orientation??1);
    q('camFs').value=c.cam_fullscreen?'1':'0';
    q('camQ').value=c.cam_quality??72; q('lbCamQ').textContent=q('camQ').value;
    q('camFps').value=c.cam_stream_fps??8; q('lbCamFps').textContent=q('camFps').value+' fps';
  }catch{}
}
async function saveConfig(clearKey, clearCaiyun){
  const body={
    music_api_url:q('cfgApiUrl').value.trim(),
    music_platform:q('cfgPlat').value,
    cam_orientation:+q('camOri').value,
    cam_fullscreen:q('camFs').value==='1',
    cam_quality:+q('camQ').value,
    cam_stream_fps:+q('camFps').value
  };
  const k=q('cfgApiKey').value.trim();
  if(clearKey) body.clear_music_api_key=true;
  else if(k) body.music_api_key=k;
  const ct=q('cfgCaiyunTok')?q('cfgCaiyunTok').value.trim():'';
  if(clearCaiyun) body.clear_caiyun_token=true;
  else if(ct) body.caiyun_token=ct;
  try{
    await api('/api/config',{method:'POST',headers:{'Content-Type':'application/json'},body:JSON.stringify(body)});
    toast('参数已保存至 NVS 并实时生效');
    loadConfig();
  }catch(e){toast('保存失败: '+e.message);}
}

async function loadWeather(){
  try{
    const w=await api('/api/weather');
    q('wCityBadge').textContent=w.city||'--';
    if(w.valid){
      if(q('wKeyTip')) q('wKeyTip').style.display='none';
      q('wTemp').textContent=`${w.temp}°C`;
      q('wDesc').textContent=`${w.skycon_cn||''}  ${w.min_temp}° ~ ${w.max_temp}°C  ·  体感 ${w.apparent_temp}°C`;
      q('wAqi').textContent=`AQI ${w.aqi} ${w.aqi_desc||''}`;
      q('wMeta').textContent=`湿度 ${w.humidity_pct}% · ${w.wind_dir||''}${w.wind_level}级 · 紫外线 ${w.uv_index} ${w.uv_desc||''}`;
    } else {
      if(q('wKeyTip')) q('wKeyTip').style.display=(w.error&&w.error.includes('Key'))?'block':'none';
      q('wTemp').textContent='--°C';
      q('wDesc').textContent=w.error||'尚未拉取，请点击「立即刷新」';
      q('wAqi').textContent='AQI --';
      q('wMeta').textContent='--';
    }
    const li=w.life_index||{};
    q('wLifeGrid').innerHTML=[
      ['穿衣指数',li.dressing||'--'],['舒适度',li.comfort||'--'],
      ['感冒风险',li.cold_risk||'--'],['洗车指数',li.car_washing||'--']
    ].map(([k,v])=>`<div class="item" style="flex-direction:column;align-items:flex-start;padding:8px 10px"><div class="desc">${k}</div><div class="name">${esc(v)}</div></div>`).join('');
    q('wHourly').innerHTML=(w.hourly||[]).slice(0,12).map(h=>`
      <div class="item" style="min-width:74px;flex-direction:column;gap:4px;padding:8px">
        <div class="desc">${esc(h.hhmm)}</div>
        <div class="name">${h.temp}°C</div>
        <div class="desc">${esc(h.skycon_cn||'')}</div>
      </div>`).join('')||'<div class="sub">暂无逐小时数据</div>';
    q('wDaily').innerHTML=(w.daily||[]).map(d=>`
      <div class="item">
        <div class="meta"><div class="name">${esc(d.label)} · ${esc(d.skycon_cn||'')}</div></div>
        <div style="font-weight:700">${d.min}° ~ ${d.max}°C</div>
      </div>`).join('')||'<div class="sub">暂无逐天数据</div>';
    q('wCityList').innerHTML=(w.cities||[]).map(c=>`
      <div class="item">
        <div class="meta">
          <div class="name">${esc(c.name)} ${c.index===w.active_city_index?'<span class="pill" style="padding:2px 8px">当前</span>':''}</div>
          <div class="desc">${c.lon.toFixed(4)}, ${c.lat.toFixed(4)}${c.has_cache?` · ${c.temp}°C (${c.min}~${c.max}°C)`:''}</div>
        </div>
        <div class="row">
          <button class="btn sm ${c.index===w.active_city_index?'green':'primary'}" onclick="selectCity(${c.index})">${c.index===w.active_city_index?'刷新':'切换'}</button>
          <button class="btn sm danger" onclick="delCity(${c.index})">删除</button>
        </div>
      </div>`).join('');
  }catch(e){ toast('读取天气失败: '+e.message); }
}
async function refreshWeather(force){
  toast('正在向彩云天气请求最新数据...');
  try{
    const r=await api('/api/weather',{method:'POST',headers:{'Content-Type':'application/json'},body:JSON.stringify({action:'refresh'})});
    toast(r.message||'已刷新'); loadWeather(); refreshStatus();
  }catch(e){ toast('刷新失败: '+e.message); }
}
async function selectCity(index){
  toast('正在切换城市并拉取天气...');
  try{
    const r=await api('/api/weather',{method:'POST',headers:{'Content-Type':'application/json'},body:JSON.stringify({action:'select_city',index})});
    toast(r.message||'已切换'); loadWeather(); refreshStatus();
  }catch(e){ toast('切换失败: '+e.message); }
}
async function addCity(){
  const name=q('wNewName').value.trim(), lon=parseFloat(q('wNewLon').value), lat=parseFloat(q('wNewLat').value);
  if(!name||isNaN(lon)||isNaN(lat)){toast('请填全城市名与经纬度');return;}
  try{
    await api('/api/weather',{method:'POST',headers:{'Content-Type':'application/json'},body:JSON.stringify({action:'add_city',name,lon,lat,select:true})});
    q('wNewName').value=''; toast('城市已添加并切换'); setTimeout(loadWeather,1200);
  }catch(e){ toast('添加失败: '+e.message); }
}
async function addPresetCity(name,lon,lat){
  try{
    await api('/api/weather',{method:'POST',headers:{'Content-Type':'application/json'},body:JSON.stringify({action:'add_city',name,lon,lat,select:true})});
    toast(`已切换至 ${name}`); setTimeout(loadWeather,1200);
  }catch(e){ toast('操作失败: '+e.message); }
}
async function delCity(index){
  try{
    await api('/api/weather',{method:'POST',headers:{'Content-Type':'application/json'},body:JSON.stringify({action:'delete_city',index})});
    toast('已删除城市'); loadWeather();
  }catch(e){ toast('删除失败: '+e.message); }
}
async function loadNotifications(){
  try{
    const r=await api('/api/notify');
    const list=r.notifications||[];
    if(q('nListCount')) q('nListCount').textContent=`${list.length} 条`;
    if(q('notifyList')) q('notifyList').innerHTML=list.length?list.map(n=>`
      <div class="item">
        <div class="meta">
          <div class="name">[${esc(n.source||'系统')}] ${esc(n.title)}</div>
          <div class="desc">${esc(n.body||'')}</div>
        </div>
        <button class="btn sm ghost" onclick="dismissNotify(${n.id})">关闭</button>
      </div>`).join(''):'<div class="sub">当前手表通知中心为空</div>';
  }catch{}
}
async function dismissNotify(id){
  try{ await api('/api/notify',{method:'POST',headers:{'Content-Type':'application/json'},body:JSON.stringify({action:'dismiss',id})}); loadNotifications(); refreshStatus(); }
  catch(e){toast('失败: '+e.message);}
}
async function alarmAction(action){
  try{ await api('/api/alarms',{method:'POST',headers:{'Content-Type':'application/json'},body:JSON.stringify({action})}); toast('已发送指令'); loadAlarms(); refreshStatus(); }
  catch(e){toast('失败: '+e.message);}
}
async function addAlarmFull(){
  const hour=Math.max(0,Math.min(23,+q('aHour2').value||0)), minute=Math.max(0,Math.min(59,+q('aMin2').value||0));
  const repeat_mask=+q('aRep2').value||0, label=q('aLabel2').value.trim()||'闹钟';
  try{
    await api('/api/alarms',{method:'POST',headers:{'Content-Type':'application/json'},body:JSON.stringify({action:'upsert',hour,minute,repeat_mask,label,enabled:true})});
    q('aLabel2').value=''; toast('闹钟已保存'); loadAlarms(); refreshStatus();
  }catch(e){toast('保存失败: '+e.message);}
}
async function pushNotify(){
  const title=q('nTitle').value.trim()||'局域网提醒', body=q('nBody').value.trim();
  if(!body && !q('nTitle').value.trim()){toast('请输入标题或正文');return;}
  try{
    await api('/api/notify',{method:'POST',headers:{'Content-Type':'application/json'},body:JSON.stringify({title,body,source:'Web总控'})});
    q('nBody').value=''; toast('已推送到手表通知中心'); loadNotifications(); refreshStatus();
  }catch(e){toast('推送失败: '+e.message);}
}
async function clearNotify(){
  try{ await api('/api/notify',{method:'POST',headers:{'Content-Type':'application/json'},body:JSON.stringify({action:'clear'})}); toast('已清空手表通知'); loadNotifications(); refreshStatus(); }
  catch(e){toast('失败: '+e.message);}
}
async function loadAlarms(){
  try{
    const r=await api('/api/alarms');
    const list=r.alarms||[];
    if(q('aRingBadge')) q('aRingBadge').style.display=r.ringing?'inline-flex':'none';
    if(q('aRingCtrls')) q('aRingCtrls').style.display=r.ringing?'flex':'none';
    const html=list.length?list.map(a=>`
      <div class="item">
        <div class="meta">
          <div class="name">${String(a.hour).padStart(2,'0')}:${String(a.minute).padStart(2,'0')} · ${esc(a.label||'闹钟')}</div>
          <div class="desc">${esc(a.repeat_text||'单次')} · ${a.enabled?'已开启':'已关闭'}</div>
        </div>
        <div class="row">
          <button class="btn sm ${a.enabled?'green':'ghost'}" onclick="toggleAlarm(${a.id},${!a.enabled})">${a.enabled?'关闭':'开启'}</button>
          <button class="btn sm danger" onclick="delAlarm(${a.id})">删除</button>
        </div>
      </div>`).join(''):'<div class="sub">暂无闹钟</div>';
    if(q('alarmList')) q('alarmList').innerHTML=html;
    if(q('alarmList2')) q('alarmList2').innerHTML=html;
  }catch{}
}
async function addAlarm(){
  const hour=Math.max(0,Math.min(23,+q('aHour').value||0)), minute=Math.max(0,Math.min(59,+q('aMin').value||0));
  const label=q('aLabel').value.trim()||'闹钟';
  try{
    await api('/api/alarms',{method:'POST',headers:{'Content-Type':'application/json'},body:JSON.stringify({action:'upsert',hour,minute,label,enabled:true,repeat_mask:0})});
    q('aLabel').value=''; toast('闹钟已保存'); loadAlarms(); refreshStatus();
  }catch(e){toast('添加失败: '+e.message);}
}
async function toggleAlarm(id,enabled){
  try{ await api('/api/alarms',{method:'POST',headers:{'Content-Type':'application/json'},body:JSON.stringify({action:'toggle',id,enabled})}); loadAlarms(); }
  catch(e){toast('操作失败: '+e.message);}
}
async function delAlarm(id){
  try{ await api('/api/alarms',{method:'POST',headers:{'Content-Type':'application/json'},body:JSON.stringify({action:'delete',id})}); toast('闹钟已删除'); loadAlarms(); refreshStatus(); }
  catch(e){toast('删除失败: '+e.message);}
}
function refreshAll(){
  refreshStatus();
  const tab=document.querySelector('.tab.active')?.dataset.tab;
  if(tab==='files') loadDir(curDir,true);
  if(tab==='weather'){loadWeather();loadNotifications();loadAlarms();}
  if(tab==='music'){refreshMusic();loadSdTracks(false);}
  if(tab==='cfg') loadConfig();
}
refreshAll();
setInterval(refreshStatus, 4000);
</script>
</body>
</html>
)HTML";

} // namespace web
