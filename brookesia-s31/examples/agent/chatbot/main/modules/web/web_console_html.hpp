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
.modal-body{margin-top:12px;text-align:center}
.modal-body img,.modal-body video{max-width:100%;max-height:60vh;border-radius:12px;background:#000}
.modal-body audio{width:100%;margin:12px 0}
.weather-summary{background:#e4f1fa}
.file-layout{display:grid;grid-template-columns:minmax(0,1fr) minmax(228px, .48fr);gap:18px}
.file-layout h2{margin-bottom:8px}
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
async function refreshStatus(){
  if(uploadingFiles||statusRequestPending) return;
  statusRequestPending=true;
  try{
    const s=await api('/api/status');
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
      q('vSd').textContent='未挂载'; q('vSdSub').textContent='请插入 FAT32 microSD 卡';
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
async function loadDir(dir,quiet=false){
  const requested=dir||'/sdcard';
  const request=++dirRequest;
  curDir=requested;
  q('fPathLabel').textContent=curDir;
  q('upDirText').textContent=curDir;
  if(!quiet) q('fileList').innerHTML='<div class="sub">加载中...</div>';
  try{
    const r=await api('/api/files/list?dir='+encodeURIComponent(requested),{cache:'no-store'});
    if(request!==dirRequest) return;
    let html='';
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
          const isMp4=ext==='mp4';
          const rawUrl='/api/files/raw?path='+encodeURIComponent(full);
          html+=`<div class="item">
            <div class="meta"><div class="name">${icon} ${esc(it.name)}</div><div class="desc">${fmtSize(it.size||0)}</div></div>
            <div class="row">
              ${(isAud||isImg||isVid)?`<button class="btn sm" data-file-preview="${esc(full)}" data-name="${esc(it.name)}" data-kind="${isAud?'aud':isImg?'img':'vid'}">预览</button>`:''}
              ${isMp4?`<button class="btn sm primary" data-file-mobile="${esc(full)}" data-name="${esc(it.name)}">手机版</button>`:''}
              <a class="btn sm ghost" style="text-decoration:none" href="${rawUrl}&download=1">下载</a>
              <button class="btn sm danger" data-file-delete="${esc(full)}">删除</button>
            </div></div>`;
        }
      }
    }
    q('fileList').innerHTML=html;
  }catch(e){
    if(request!==dirRequest) return;
    if(quiet) toast('目录刷新失败：'+e.message);
    else q('fileList').innerHTML=`<div class="sub">读取失败：${esc(e.message)}</div>`;
  }
}
q('fileList').addEventListener('click',e=>{
  const button=e.target.closest('button');
  if(!button) return;
  const {fileOpen,fileDelete,filePreview,fileMobile,name,kind}=button.dataset;
  if(fileOpen) loadDir(fileOpen);
  if(fileDelete) delPath(fileDelete);
  if(filePreview) previewFile(filePreview,name,kind);
  if(fileMobile) exportMobileMp4('/api/files/raw?path='+encodeURIComponent(fileMobile),name,button);
});
function previewFile(path,name,kind){
  const url='/api/files/raw?path='+encodeURIComponent(path);
  q('modalTitle').textContent=name;
  if(kind==='img') q('modalBody').innerHTML=`<img src="${url}">`;
  else if(kind==='aud') q('modalBody').innerHTML=`<audio controls autoplay src="${url}"></audio>`;
  else {
    const isMp4=name.toLowerCase().endsWith('.mp4');
    const isWebm=name.toLowerCase().endsWith('.webm');
    q('modalBody').innerHTML=(isMp4||isWebm)
      ? `<video controls autoplay src="${url}"></video>${isMp4?`<div class="sub mt">若浏览器只有声音无画面，可在当前浏览器直接转为手机通用 H.264 MP4（不占用手表性能）：</div><div class="row mt"><button class="btn primary" id="mExpBtn">导出手机兼容 MP4</button><a class="btn ghost" style="text-decoration:none" href="${url}&download=1">下载原文件</a></div>`:''}`
      : `<div class="sub">手表录像为原生 MJPEG 流格式，可直接下载用 VLC / PotPlayer 播放。</div><div class="mt"><a class="btn primary" style="text-decoration:none" href="${url}&download=1">下载视频文件</a></div>`;
    const expBtn=q('mExpBtn');
    if(expBtn) expBtn.onclick=()=>exportMobileMp4(url,name,expBtn);
  }
  q('modal').classList.add('open');
}
async function exportMobileMp4(url,name,btn){
  if(typeof VideoEncoder==='undefined'||typeof VideoFrame==='undefined'||typeof createImageBitmap==='undefined'){
    toast('当前浏览器不支持前端转码，请用 Chrome/Edge 导出或使用云端导出手机版');
    return;
  }
  const origText=btn?btn.textContent:'';
  if(btn){btn.disabled=true;btn.textContent='读取中...';}
  try{
    const resp=await fetch(url);
    if(!resp.ok) throw new Error('下载失败 '+resp.status);
    const bytes=new Uint8Array(await resp.arrayBuffer());
    const dv=new DataView(bytes.buffer,bytes.byteOffset,bytes.byteLength);
    const r32=o=>dv.getUint32(o,false), r16=o=>dv.getUint16(o,false), tag=o=>String.fromCharCode(bytes[o],bytes[o+1],bytes[o+2],bytes[o+3]);
    const boxes=(s,e)=>{const a=[];let p=s;while(p+8<=e){let sz=r32(p),t=tag(p+4),h=8;if(sz===1&&p+16<=e){sz=Number(dv.getBigUint64(p+8,false));h=16;}else if(sz===0)sz=e-p;if(sz<h||p+sz>e)break;a.push({t,s:p,d:p+h,e:p+sz});p+=sz;}return a;};
    const f1=(l,t)=>l.find(b=>b.t===t);
    const moov=f1(boxes(0,bytes.length),'moov');
    if(!moov) throw new Error('不是有效 MP4 文件');
    let vt=null, at=null;
    for(const tr of boxes(moov.d,moov.e).filter(b=>b.t==='trak')){
      const mdia=f1(boxes(tr.d,tr.e),'mdia'); if(!mdia) continue;
      const mb=boxes(mdia.d,mdia.e), mdhd=f1(mb,'mdhd'), hdlr=f1(mb,'hdlr'), minf=f1(mb,'minf');
      if(!mdhd||!hdlr||!minf) continue;
      const mv=bytes[mdhd.d], ts=r32(mdhd.d+(mv===1?20:12));
      const hType=tag(hdlr.d+8);
      const stbl=f1(boxes(minf.d,minf.e),'stbl'); if(!stbl) continue;
      const sb=boxes(stbl.d,stbl.e), stsd=f1(sb,'stsd'), stsz=f1(sb,'stsz'), stco=f1(sb,'stco'), co64=f1(sb,'co64'), stsc=f1(sb,'stsc'), stts=f1(sb,'stts');
      if(!stsd||!stsz||(!stco&&!co64)||!stsc||!stts) continue;
      const fixedSz=r32(stsz.d+4), cnt=r32(stsz.d+8), sizes=new Uint32Array(cnt);
      for(let i=0;i<cnt;i++) sizes[i]=fixedSz||r32(stsz.d+12+i*4);
      const cOffs=[];
      if(stco){const n=r32(stco.d+4);for(let i=0;i<n;i++)cOffs.push(r32(stco.d+8+i*4));}
      else{const n=r32(co64.d+4);for(let i=0;i<n;i++)cOffs.push(Number(dv.getBigUint64(co64.d+8+i*8,false)));}
      const scN=r32(stsc.d+4), sc=[];
      for(let i=0;i<scN;i++) sc.push({fc:r32(stsc.d+8+i*12),spc:r32(stsc.d+12+i*12)});
      const offs=new Uint32Array(cnt); let si=0;
      for(let ci=0;ci<cOffs.length&&si<cnt;ci++){
        let spc=1; for(let k=sc.length-1;k>=0;k--){if(ci+1>=sc[k].fc){spc=sc[k].spc;break;}}
        let cur=cOffs[ci]; for(let j=0;j<spc&&si<cnt;j++){offs[si]=cur;cur+=sizes[si];si++;}
      }
      const tsN=r32(stts.d+4), durs=new Uint32Array(cnt); let di=0;
      for(let i=0;i<tsN&&di<cnt;i++){const c=r32(stts.d+8+i*8),d=r32(stts.d+12+i*8);for(let j=0;j<c&&di<cnt;j++)durs[di++]=d;}
      const eOff=stsd.d+8, eSz=r32(eOff), eTag=tag(eOff+4), entryRaw=bytes.slice(eOff,eOff+eSz);
      const samps=[];
      for(let i=0;i<cnt;i++){if(offs[i]+sizes[i]<=bytes.length)samps.push({data:bytes.subarray(offs[i],offs[i]+sizes[i]),dur:durs[i]||1});}
      if(hType==='vide'){vt={ts,codec:eTag,w:r16(eOff+32),h:r16(eOff+34),samps};}
      else if(hType==='soun'){at={ts,codec:eTag,entryRaw,samps};}
    }
    if(!vt||!vt.samps.length) throw new Error('未找到视频轨');
    if(vt.codec==='avc1'||vt.codec==='avc3'){
      const a=document.createElement('a');a.href=URL.createObjectURL(new Blob([bytes],{type:'video/mp4'}));a.download=name;a.click();
      toast('已是标准 H.264 格式，已直接下载'); return;
    }
    const W=vt.w&~1, H=vt.h&~1, vChunks=[], vMetas=[]; let avcC=null;
    const enc=new VideoEncoder({
      output:(ch,meta)=>{const b=new Uint8Array(ch.byteLength);ch.copyTo(b);vChunks.push({data:b,key:ch.type==='key',ts:ch.timestamp,dur:ch.duration||0});if(meta?.decoderConfig?.description&&!avcC)avcC=new Uint8Array(meta.decoderConfig.description);vMetas.push(meta);},
      error:e=>{throw e;}
    });
    const cfg={codec:'avc1.42E01E',width:W,height:H,bitrate:900000,framerate:15,avc:{format:'avc'}};
    const sup=await VideoEncoder.isConfigSupported(cfg);
    if(!sup.supported) throw new Error('浏览器不支持 H.264 编码');
    enc.configure(cfg);
    let tUs=0;
    for(let i=0;i<vt.samps.length;i++){
      if(btn&&i%4===0) btn.textContent=`转码 ${Math.round((i+1)*100/vt.samps.length)}%`;
      const s=vt.samps[i], dUs=Math.max(1000,Math.round(s.dur*1e6/vt.ts));
      const bmp=await createImageBitmap(new Blob([s.data],{type:'image/jpeg'}));
      const vf=new VideoFrame(bmp,{timestamp:tUs,duration:dUs});
      enc.encode(vf,{keyFrame:i===0||i%30===0});
      vf.close(); bmp.close(); tUs+=dUs;
      if(enc.encodeQueueSize>6) await new Promise(r=>setTimeout(r,8));
    }
    await enc.flush(); enc.close();
    if(!vChunks.length||!avcC) throw new Error('H.264 编码未产出有效帧');
    const cat=(...parts)=>{const n=parts.reduce((a,b)=>a+b.length,0),o=new Uint8Array(n);let p=0;for(const x of parts){o.set(x,p);p+=x.length;}return o;};
    const u32=v=>new Uint8Array([(v>>>24)&255,(v>>>16)&255,(v>>>8)&255,v&255]);
    const u16=v=>new Uint8Array([(v>>>8)&255,v&255]);
    const str=s=>Uint8Array.from(s,c=>c.charCodeAt(0));
    const box=(t,...p)=>{const b=cat(...p);return cat(u32(b.length+8),str(t),b);};
    const fbox=(t,v,f,...p)=>box(t,new Uint8Array([v,(f>>>16)&255,(f>>>8)&255,f&255]),...p);
    const vTs=90000, vDurs=vChunks.map((c,i)=>Math.max(1,Math.round(((i+1<vChunks.length?vChunks[i+1].ts-c.ts:c.dur)||66667)*vTs/1e6)));
    const vTot=vDurs.reduce((a,b)=>a+b,0), mTs=1000, mDur=Math.max(1,Math.round(vTot*mTs/vTs));
    const buildTrak=(id,isV,ts,durs,samps,offs,stsdEntry)=>{
      const tot=durs.reduce((a,b)=>a+b,0), tkDur=Math.max(1,Math.round(tot*mTs/ts));
      const tkhd=fbox('tkhd',0,3,u32(0),u32(0),u32(id),u32(0),u32(tkDur),new Uint8Array(8),u16(0),u16(0),u16(isV?0:0x0100),u16(0),u32(0x10000),u32(0),u32(0),u32(0),u32(0x10000),u32(0),u32(0),u32(0),u32(0x40000000),u32(isV?W<<16:0),u32(isV?H<<16:0));
      const mdhd=fbox('mdhd',0,0,u32(0),u32(0),u32(ts),u32(tot),u16(0x55c4),u16(0));
      const hdlr=fbox('hdlr',0,0,u32(0),str(isV?'vide':'soun'),new Uint8Array(12),new Uint8Array([0]));
      const mhd=isV?fbox('vmhd',0,1,new Uint8Array(8)):fbox('smhd',0,0,new Uint8Array(4));
      const dinf=box('dinf',fbox('dref',0,0,u32(1),fbox('url ',0,1)));
      const stsd=fbox('stsd',0,0,u32(1),stsdEntry);
      const sttsRuns=[]; for(const d of durs){if(sttsRuns.length&&sttsRuns[sttsRuns.length-1][1]===d)sttsRuns[sttsRuns.length-1][0]++;else sttsRuns.push([1,d]);}
      const stts=fbox('stts',0,0,u32(sttsRuns.length),...sttsRuns.flatMap(([c,d])=>[u32(c),u32(d)]));
      const keys=isV?samps.map((s,i)=>s.key?i+1:0).filter(Boolean):[];
      const stss=isV&&keys.length?fbox('stss',0,0,u32(keys.length),...keys.map(u32)):new Uint8Array(0);
      const stsc=fbox('stsc',0,0,u32(1),u32(1),u32(1),u32(1));
      const stsz=fbox('stsz',0,0,u32(0),u32(samps.length),...samps.map(s=>u32(s.data.length)));
      const stco=fbox('stco',0,0,u32(offs.length),...offs.map(u32));
      return box('trak',tkhd,box('mdia',mdhd,hdlr,box('minf',mhd,dinf,box('stbl',stsd,stts,stss,stsc,stsz,stco))));
    };
    const avcEntry=box('avc1',new Uint8Array(6),u16(1),new Uint8Array(16),u16(W),u16(H),u32(0x480000),u32(0x480000),u32(0),u16(1),new Uint8Array(32),u16(24),u16(0xffff),box('avcC',avcC));
    const ftyp=box('ftyp',str('isom'),u32(512),str('isom'),str('iso2'),str('avc1'),str('mp41'));
    const hasA=!!(at&&at.samps.length&&at.entryRaw);
    const buildMoov=(vBase,aBase)=>{
      let p=vBase; const vOffs=vChunks.map(c=>{const o=p;p+=c.data.length;return o;});
      let aTrak=new Uint8Array(0);
      if(hasA){let ap=aBase;const aOffs=at.samps.map(s=>{const o=ap;ap+=s.data.length;return o;});aTrak=buildTrak(2,false,at.ts,at.samps.map(s=>s.dur),at.samps,aOffs,at.entryRaw);}
      const mvhd=fbox('mvhd',0,0,u32(0),u32(0),u32(mTs),u32(mDur),u32(0x10000),u16(0x0100),new Uint8Array(10),u32(0x10000),u32(0),u32(0),u32(0),u32(0x10000),u32(0),u32(0),u32(0),u32(0x40000000),new Uint8Array(24),u32(hasA?3:2));
      return box('moov',mvhd,buildTrak(1,true,vTs,vDurs,vChunks,vOffs,avcEntry),aTrak);
    };
    const vBytes=vChunks.reduce((a,c)=>a+c.data.length,0);
    const m0=buildMoov(0,0), mdatStart=ftyp.length+m0.length+8;
    const moovOut=buildMoov(mdatStart,mdatStart+vBytes);
    const mdatPayload=cat(...vChunks.map(c=>c.data),...(hasA?at.samps.map(s=>s.data):[]));
    const out=cat(ftyp,moovOut,box('mdat',mdatPayload));
    const dlName=name.replace(/\.mp4$/i,'')+'_mobile.mp4';
    const a=document.createElement('a'); a.href=URL.createObjectURL(new Blob([out],{type:'video/mp4'})); a.download=dlName; a.click();
    setTimeout(()=>URL.revokeObjectURL(a.href),15000);
    toast('手机兼容 MP4 已导出：'+dlName);
  }catch(e){
    toast('导出失败：'+(e.message||e));
  }finally{
    if(btn){btn.disabled=false;btn.textContent=origText;}
  }
}
function closeModal(){ q('modalBody').innerHTML=''; q('modal').classList.remove('open'); }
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
