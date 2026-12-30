#ifndef WEB_UI_HPP
#define WEB_UI_HPP

/* TX2 玄關中控台 GUI 介面 (http://localhost:8080/) */
static const char kDashboardHtml[] = R"HTML(<!DOCTYPE html>
<html lang="zh-Hant">
<head>
<meta charset="UTF-8">
<meta name="viewport" content="width=device-width,initial-scale=1">
<title>阿爾法智慧宅 — 夜幕守護中控台</title>
<style>
  :root {
    --bg:#0d1117; --card:#161b22; --border:#30363d; --text:#e6edf3; --muted:#8b949e;
    --green:#2ea043; --yellow:#d29922; --blue:#388bfd; --red:#f85149; --purple:#a371f7;
  }
  * { box-sizing:border-box; margin:0; padding:0; }
  body { background:var(--bg); color:var(--text); font-family:"Noto Sans CJK TC","Microsoft JhengHei",sans-serif; padding:14px; }
  header { display:flex; justify-content:space-between; align-items:center; padding:10px 16px;
           background:var(--card); border:1px solid var(--border); border-radius:10px; margin-bottom:12px; }
  header h1 { font-size:20px; letter-spacing:1px; }
  .badge { padding:4px 10px; border-radius:20px; font-size:13px; font-weight:700; }
  .grid { display:grid; grid-template-columns: 1.25fr 1fr; gap:12px; }
  .card { background:var(--card); border:1px solid var(--border); border-radius:10px; padding:14px; margin-bottom:12px; }
  .card h2 { font-size:15px; color:#79c0ff; margin-bottom:10px; border-bottom:1px solid var(--border); padding-bottom:6px; }
  .cam-wrap { position:relative; width:100%; background:#000; border-radius:8px; overflow:hidden; aspect-ratio:4/3; }
  .cam-wrap canvas { width:100%; height:100%; object-fit:contain; display:block; }
  .live-pill { font-size:12px; font-weight:700; padding:2px 8px; border-radius:12px; background:#21262d; color:var(--muted); white-space:nowrap; }
  .live-pill.live { background:#12381d; color:#3fb950; border:1px solid #238636; }
  .live-pill.warn { background:#3b2c0a; color:#e3b341; border:1px solid #9e6a03; }
  .live-pill.paused { background:#21262d; color:#8b949e; border:1px solid #30363d; }
  .shortcuts { display:grid; grid-template-columns:repeat(5, 1fr); gap:8px; margin-bottom:10px; }
  button { cursor:pointer; border:1px solid var(--border); background:#21262d; color:var(--text);
           padding:10px 8px; border-radius:8px; font-size:13px; font-weight:600; transition:.15s; }
  button:hover { background:#30363d; }
  button.active { border-color:var(--blue); background:#1f3a5f; }
  button.primary { background:var(--blue); border-color:var(--blue); color:#fff; }
  button.danger { background:#6e1d1b; border-color:var(--red); color:#ffdcd7; }
  .row { display:flex; gap:8px; align-items:center; margin-top:8px; flex-wrap:wrap; }
  input[type=password], input[type=text], select {
    background:#0d1117; color:var(--text); border:1px solid var(--border); border-radius:6px; padding:8px 10px; font-size:14px;
  }
  .leds { display:grid; grid-template-columns:repeat(4,1fr); gap:8px; margin-top:6px; }
  .led-box { background:#0d1117; border:1px solid var(--border); border-radius:8px; padding:8px; text-align:center; font-size:12px; }
  .dot { width:18px; height:18px; border-radius:50%; margin:0 auto 6px; background:#333; box-shadow:none; }
  .dot.on-0 { background:#3fb950; box-shadow:0 0 10px #3fb950; }
  .dot.on-1 { background:#e3b341; box-shadow:0 0 10px #e3b341; }
  .dot.on-2 { background:#58a6ff; box-shadow:0 0 10px #58a6ff; }
  .dot.on-3 { background:#f85149; box-shadow:0 0 10px #f85149; }
  .blink { animation:blinker 0.8s linear infinite; }
  @keyframes blinker { 50% { opacity:0.2; } }
  .metrics { display:grid; grid-template-columns:repeat(2,1fr); gap:8px; margin-top:8px; font-size:13px; }
  .m-item { background:#0d1117; border:1px solid var(--border); border-radius:8px; padding:8px 10px; }
  .m-label { color:var(--muted); font-size:11px; }
  .m-val { font-size:15px; font-weight:700; margin-top:2px; }
  .log-box { background:#010409; border:1px solid var(--border); border-radius:8px; padding:10px;
             font-family:monospace; font-size:12px; height:210px; overflow-y:auto; white-space:pre-wrap; color:#c9d1d9; line-height:1.45; }
  .auth-banner { margin-top:8px; padding:10px; border-radius:8px; font-size:13px; border:1px solid var(--border); background:#0d1117; }
</style>
</head>
<body>
<header>
  <h1>🏠 阿爾法智慧宅 — 夜幕守護中控台</h1>
  <div>
    <span id="hdrMode" class="badge" style="background:#1f3a5f;">模式：回家模式</span>
    <span id="hdrVault" class="badge" style="background:#6e1d1b;margin-left:6px;">保險室：已上鎖</span>
  </div>
</header>

<div class="grid">
  <div>
    <div class="card">
      <div style="display:flex;justify-content:space-between;align-items:center;border-bottom:1px solid var(--border);padding-bottom:6px;margin-bottom:10px;gap:8px;">
        <h2 style="margin:0;border:0;padding:0;">📷 項目五：即時視覺保全（YOLO-Pose + 動態 + 特定識別色）</h2>
        <span id="liveBadge" class="live-pill warn">● 同步中...</span>
      </div>
      <div class="cam-wrap">
        <canvas id="camCanvas" width="480" height="360"></canvas>
      </div>
      <div class="row" style="justify-content:space-between; margin-top:8px; font-size:13px;">
        <span>識別證顏色：
          <select id="badgeColor" onchange="setBadgeColor(this.value)">
            <option value="blue">藍色識別證 (Blue)</option>
            <option value="red">紅色識別證 (Red)</option>
            <option value="green">綠色識別證 (Green)</option>
          </select>
        </span>
        <span id="aiSummary">AI 狀態載入中...</span>
      </div>
    </div>

    <div class="card">
      <h2>⚡ 項目一：情境快捷鍵（按鍵盤 1~5）與保險室解鎖</h2>
      <div class="shortcuts">
        <button id="btn_HOME" onclick="setMode('HOME')">[1] 🏡 回家模式</button>
        <button id="btn_THEATER" onclick="setMode('THEATER')">[2] 🎬 劇院模式</button>
        <button id="btn_AWAY" onclick="setMode('AWAY')">[3] 🛡️ 離家警戒</button>
        <button id="btn_VAULT" onclick="focusPwd()">[4] 🔐 保險室解鎖</button>
        <button class="danger" onclick="setMode('RESET')">[5] 🔕 解除警報</button>
      </div>
      <div class="row">
        <input id="pwdInput" type="password" placeholder="輸入保險室密碼 (預設 2026)" style="flex:1;">
        <button class="primary" onclick="requestUnlock()">送出密碼並等待手機授權</button>
      </div>
      <div id="authBanner" class="auth-banner">
        📱 雙人協同機制：請先輸入密碼，再由手機開啟 <b id="mobileUrl">/mobile</b> 按下 <b>Authorize</b>，中控台輪詢確認後才會發送 <code>ioctl</code> 解鎖。
      </div>
    </div>
  </div>

  <div>
    <div class="card">
      <h2>💡 項目一 / 三 / 四：數位訊號輸出與環境光感測 (MCP3008)</h2>
      <div class="leds">
        <div class="led-box"><div id="led0" class="dot"></div>LED1 綠<br><small>系統正常</small></div>
        <div class="led-box"><div id="led1" class="dot"></div>LED2 黃<br><small>等待授權</small></div>
        <div class="led-box"><div id="led2" class="dot"></div>LED3 藍<br><small>驗證通過</small></div>
        <div class="led-box"><div id="led3" class="dot"></div>LED4 紅<br><small>異常警告</small></div>
      </div>
      <div class="metrics">
        <div class="m-item"><div class="m-label">MCP3008 光敏電阻 ADC</div><div id="mAdc" class="m-val">--</div></div>
        <div class="m-item"><div class="m-label">日夜環境與自動調光</div><div id="mLight" class="m-val">--</div></div>
        <div class="m-item"><div class="m-label">門鎖狀態 / 警報器</div><div id="mLock" class="m-val">--</div></div>
        <div class="m-item"><div class="m-label">遠端協同授權狀態</div><div id="mAuth" class="m-val">--</div></div>
      </div>
    </div>

    <div class="card">
      <div style="display:flex;justify-content:space-between;align-items:center;margin-bottom:8px;">
        <h2 style="margin:0;border:0;padding:0;">🖤 項目六：黑盒子操作歷史紀錄 (Kernel read)</h2>
        <div>
          <button onclick="fetchLogs()" style="padding:4px 10px;font-size:12px;">🔄 重新讀取</button>
          <button onclick="clearLogs()" style="padding:4px 10px;font-size:12px;">🧹 清空</button>
        </div>
      </div>
      <div id="logBox" class="log-box">載入核心黑盒子紀錄中...</div>
    </div>
  </div>
</div>

<script>
(function() {
  var mobileEl = document.getElementById('mobileUrl');
  if (mobileEl) {
    mobileEl.textContent = location.origin + '/mobile';
  }

  window.focusPwd = function() {
    var inp = document.getElementById('pwdInput');
    if (inp) inp.focus();
  };

  window.setMode = function(mode) {
    fetch('/api/mode?name=' + encodeURIComponent(mode), {method: 'POST'})
      .then(function() { pollStatus(); fetchLogs(); })
      .catch(function() {});
  };

  window.setBadgeColor = function(color) {
    fetch('/api/badge?color=' + encodeURIComponent(color), {method: 'POST'})
      .catch(function() {});
  };

  window.requestUnlock = function() {
    var inp = document.getElementById('pwdInput');
    var pwd = inp ? inp.value.trim() : '';
    if (!pwd) {
      alert('請先輸入保險室密碼！');
      return;
    }
    fetch('/api/unlock_request?pwd=' + encodeURIComponent(pwd), {method: 'POST'})
      .then(function() {
        if (inp) { inp.value = ''; inp.blur(); }
        pollStatus();
        fetchLogs();
      })
      .catch(function() {});
  };

  window.clearLogs = function() {
    fetch('/api/clear_logs', {method: 'POST'})
      .then(function() { fetchLogs(); })
      .catch(function() {});
  };

  var statusBusy = false;
  var logsBusy = false;

  window.fetchLogs = function() {
    if (logsBusy) return;
    logsBusy = true;
    fetch('/api/logs')
      .then(function(r) { return r.text(); })
      .then(function(txt) {
        var box = document.getElementById('logBox');
        if (box) {
          box.textContent = txt || '(尚無黑盒子紀錄)';
          box.scrollTop = box.scrollHeight;
        }
        logsBusy = false;
      })
      .catch(function() { logsBusy = false; });
  };

  window.pollStatus = function() {
    if (statusBusy) return;
    statusBusy = true;
    fetch('/api/status')
      .then(function(r) { return r.json(); })
      .then(function(s) {
        document.getElementById('hdrMode').textContent = '模式：' + s.mode_label;
        var hv = document.getElementById('hdrVault');
        hv.textContent = s.vault_unlocked ? '保險室：已解鎖 🔓' : '保險室：已上鎖 🔒';
        hv.style.background = s.vault_unlocked ? '#238636' : '#6e1d1b';

        var modes = ['HOME', 'THEATER', 'AWAY'];
        for (var j = 0; j < modes.length; j++) {
          var el = document.getElementById('btn_' + modes[j]);
          if (el) el.classList.toggle('active', s.mode === modes[j]);
        }

        for (var i = 0; i < 4; i++) {
          var led = document.getElementById('led' + i);
          var isBlink = (s.led_blink >> i) & 1;
          var isSolid = (s.led_solid >> i) & 1;
          led.className = 'dot' + ((isBlink || isSolid) ? (' on-' + i) : '') + (isBlink ? ' blink' : '');
        }

        document.getElementById('mAdc').textContent = s.adc + ' / 1023';
        var mLight = document.getElementById('mLight');
        mLight.textContent = s.is_dark ? '🌙 昏暗（夜間警戒＋情境補光）' : '☀️ 明亮（日間省電）';
        mLight.style.color = s.is_dark ? '#e3b341' : '#3fb950';

        var mLock = document.getElementById('mLock');
        mLock.textContent = (s.vault_unlocked ? 'UNLOCKED' : 'LOCKED') + ' / ' + (s.alarm ? '🚨 警報觸發' : '正常');
        mLock.style.color = s.alarm ? '#f85149' : '#e6edf3';

        var authTxt = '待命';
        if (s.pending_auth && !s.remote_authorized) authTxt = '⏳ 等待手機按下 Authorize...';
        else if (s.remote_authorized) authTxt = '✅ 手機已授權 (Polled)';
        document.getElementById('mAuth').textContent = authTxt;

        var inferMs = (typeof s.infer_ms === 'number') ? s.infer_ms.toFixed(1) : '0.0';
        document.getElementById('aiSummary').innerHTML =
          'YOLO人數: <b>' + s.person_found + '</b> | 動態: <b>' + (s.motion ? '有動態' : '靜止') +
          '</b> | 識別色: <b style="color:' + (s.badge_ok ? '#3fb950' : '#f85149') + '">' +
          (s.badge_ok ? '合法通過' : '未偵測') + '</b> | ' + inferMs + ' ms';

        if (typeof s.stream_fps === 'number' && s.stream_fps > 0) {
          targetFps = s.stream_fps;
        }

        var banner = document.getElementById('authBanner');
        if (s.last_unlock_msg && banner) {
          banner.innerHTML = '🔔 <b>最近解鎖狀態：</b>' + s.last_unlock_msg +
            ' &nbsp;|&nbsp; 手機授權頁：<b>' + location.origin + '/mobile</b>';
        }
        statusBusy = false;
      })
      .catch(function() { statusBusy = false; });
  };

  document.addEventListener('keydown', function(e) {
    var active = document.activeElement;
    if (active && active.tagName === 'INPUT') {
      if (e.key === 'Enter') {
        requestUnlock();
      } else if (e.key === 'Escape') {
        active.blur();
      }
      return;
    }
    if (e.key === '1') setMode('HOME');
    else if (e.key === '2') setMode('THEATER');
    else if (e.key === '3') setMode('AWAY');
    else if (e.key === '4') { e.preventDefault(); focusPwd(); }
    else if (e.key === '5' || e.key === 'r' || e.key === 'R') setMode('RESET');
  });

  var canvas = document.getElementById('camCanvas');
  var ctx = canvas ? canvas.getContext('2d') : null;
  var liveBadge = document.getElementById('liveBadge');
  var targetFps = 5;
  var frameSeq = 0;
  var activeLoader = null;
  var nextTimer = null;
  var watchdogTimer = null;
  var stopped = false;
  var emaFps = 0;
  var lastDrawMs = 0;

  function setLiveBadge(cls, text) {
    if (!liveBadge) return;
    liveBadge.className = 'live-pill ' + cls;
    liveBadge.textContent = text;
  }

  function cancelPendingFrame() {
    if (nextTimer) {
      clearTimeout(nextTimer);
      nextTimer = null;
    }
    if (watchdogTimer) {
      clearTimeout(watchdogTimer);
      watchdogTimer = null;
    }
    if (activeLoader) {
      activeLoader.onload = null;
      activeLoader.onerror = null;
      activeLoader.src = '';
      activeLoader = null;
    }
  }

  function scheduleNextFrame(delayMs) {
    if (stopped || document.hidden) return;
    if (nextTimer) clearTimeout(nextTimer);
    nextTimer = setTimeout(pullLatestFrame, delayMs);
  }

  function pullLatestFrame() {
    if (stopped || !ctx || document.hidden) return;
    cancelPendingFrame();

    var loader = new Image();
    activeLoader = loader;
    var reqStart = Date.now();
    var handled = false;

    function onFail() {
      if (handled || stopped) return;
      handled = true;
      cancelPendingFrame();
      setLiveBadge('warn', '⏳ 重新同步中...');
      scheduleNextFrame(300);
    }

    watchdogTimer = setTimeout(onFail, 2500);

    loader.onload = function() {
      if (handled || stopped) return;
      handled = true;
      if (watchdogTimer) {
        clearTimeout(watchdogTimer);
        watchdogTimer = null;
      }
      activeLoader = null;

      if (loader.naturalWidth > 0 && loader.naturalHeight > 0) {
        if (canvas.width !== loader.naturalWidth || canvas.height !== loader.naturalHeight) {
          canvas.width = loader.naturalWidth;
          canvas.height = loader.naturalHeight;
        }
        ctx.drawImage(loader, 0, 0);
      }

      var now = Date.now();
      if (lastDrawMs > 0) {
        var dt = now - lastDrawMs;
        if (dt > 0) {
          var instFps = 1000 / dt;
          emaFps = (emaFps > 0) ? (emaFps * 0.7 + instFps * 0.3) : instFps;
        }
      }
      lastDrawMs = now;
      setLiveBadge('live', '● LIVE ' + (emaFps > 0 ? emaFps.toFixed(1) : targetFps.toFixed(0)) + ' FPS');

      var elapsed = now - reqStart;
      var period = Math.round(1000 / Math.max(1, targetFps));
      var delay = Math.max(20, period - elapsed);
      scheduleNextFrame(delay);
    };

    loader.onerror = onFail;
    loader.src = '/frame.jpg?t=' + (++frameSeq) + '_' + reqStart;
  }

  document.addEventListener('visibilitychange', function() {
    if (document.hidden) {
      cancelPendingFrame();
      setLiveBadge('paused', '⏸ 背景暫停');
    } else if (!stopped) {
      lastDrawMs = 0;
      setLiveBadge('warn', '● 同步中...');
      pullLatestFrame();
    }
  });

  window.addEventListener('beforeunload', function() {
    stopped = true;
    cancelPendingFrame();
  });

  setInterval(pollStatus, 800);
  setInterval(fetchLogs, 2500);
  pollStatus();
  fetchLogs();
  pullLatestFrame();
})();
</script>
</body>
</html>
)HTML";

/* 手機端遠端授權網頁 (http://<TX2_IP>:8080/mobile) */
static const char kMobileHtml[] = R"HTML(<!DOCTYPE html>
<html lang="zh-Hant">
<head>
<meta charset="UTF-8">
<meta name="viewport" content="width=device-width,initial-scale=1">
<title>阿爾法智慧宅 — 手機遠端授權</title>
<style>
  body { background:#0d1117; color:#e6edf3; font-family:"Noto Sans CJK TC",sans-serif;
         display:flex; flex-direction:column; align-items:center; justify-content:center; min-height:100vh; padding:20px; text-align:center; }
  .card { width:100%; max-width:420px; background:#161b22; border:1px solid #30363d; border-radius:16px; padding:24px; }
  h1 { font-size:22px; margin-bottom:10px; }
  .status { background:#0d1117; border:1px solid #30363d; border-radius:10px; padding:14px; margin:16px 0; font-size:15px; line-height:1.6; }
  button { width:100%; padding:18px; border-radius:12px; border:none; font-size:20px; font-weight:700; cursor:pointer; margin-top:10px; }
  .auth { background:#238636; color:#fff; }
  .auth:active { background:#2ea043; }
  .deny { background:#6e1d1b; color:#ffdcd7; font-size:15px; padding:12px; }
</style>
</head>
<body>
<div class="card">
  <h1>📱 家人遠端授權終端</h1>
  <p style="color:#8b949e;font-size:13px;">阿爾法智慧宅 — 保險室雙人協同驗證</p>
  <div id="st" class="status">連線中...</div>
  <button class="auth" onclick="doAuth(1)">✅ Authorize 授權解鎖</button>
  <button class="deny" onclick="doAuth(0)">❌ 拒絕 / 取消授權</button>
</div>
<script>
(function() {
  var mobileBusy = false;
  window.refresh = function() {
    if (mobileBusy) return;
    mobileBusy = true;
    fetch('/api/status')
      .then(function(r) { return r.json(); })
      .then(function(s) {
        var msg = '目前模式：<b>' + s.mode_label + '</b><br>';
        if (s.pending_auth && !s.remote_authorized) {
          msg += '<span style="color:#e3b341;">⚠️ 收到玄關保險室解鎖請求！<br>請按下下方 Authorize 按鈕放行。</span>';
        } else if (s.vault_unlocked) {
          msg += '<span style="color:#3fb950;">🔓 保險室已成功解鎖</span>';
        } else {
          msg += '<span style="color:#8b949e;">目前無待授權請求（請先在中控台輸入密碼）</span>';
        }
        if (s.last_unlock_msg) msg += '<br><small>' + s.last_unlock_msg + '</small>';
        document.getElementById('st').innerHTML = msg;
        mobileBusy = false;
      })
      .catch(function() {
        document.getElementById('st').textContent = '無法連線至 TX2 主機';
        mobileBusy = false;
      });
  };
  window.doAuth = function(allow) {
    fetch('/api/authorize?allow=' + allow, {method: 'POST'})
      .then(function() { refresh(); })
      .catch(function() {});
  };
  setInterval(refresh, 1000);
  refresh();
})();
</script>
</body>
</html>
)HTML";

#endif /* WEB_UI_HPP */