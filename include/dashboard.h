// dashboard.h - the phone dashboard page for the Safety Monitor   [D1]
//
// How it works:
//   1. The phone asks for "/"     -> the ESP32 sends THIS page ONCE.
//   2. The page's JavaScript asks "/data" every second
//                                  -> the ESP32 answers with just the numbers (JSON).
//   3. The JavaScript puts the numbers into the page. No reload, no blinking.
//
// R"rawliteral( ... )rawliteral" is a RAW STRING: everything between the brackets
// is taken exactly as written - quotes, % signs, new lines - no escaping needed.
// The page uses NO internet (no fonts or libraries from the web), because a phone
// on the ESP32's own network has no internet.

#pragma once

const char PAGE_HTML[] = R"rawliteral(<!DOCTYPE html>
<html lang="en"><head>
<meta charset="utf-8">
<meta name="viewport" content="width=device-width, initial-scale=1">
<title>Safety Monitor</title>
<style>
:root{--bg:#f2f4f7;--card:#fff;--ink:#141b24;--muted:#677285;--line:#e2e6ec;--track:#e8ecf1;
--ok:#15803d;--okbg:#dcfce7;--warn:#b45309;--warnbg:#fef3c7;--bad:#dc2626;--off:#7c8594}
@media (prefers-color-scheme:dark){:root{--bg:#0c1016;--card:#151b23;--ink:#e7edf4;--muted:#8a94a3;
--line:#252d38;--track:#212935;--ok:#22c55e;--okbg:#12301f;--warn:#f59e0b;--warnbg:#33260c}}
*{box-sizing:border-box;margin:0}
body{font-family:system-ui,-apple-system,"Segoe UI",Roboto,sans-serif;background:var(--bg);color:var(--ink);
padding:16px;max-width:920px;margin:auto;-webkit-font-smoothing:antialiased}
header{display:flex;align-items:center;justify-content:space-between;margin-bottom:14px}
h1{font-size:19px;font-weight:750}
.sub{font-size:12px;color:var(--muted);margin-top:2px}
.live{display:flex;align-items:center;gap:7px;font-size:12px;font-weight:600;color:var(--muted)}
.dot{width:9px;height:9px;border-radius:50%;background:var(--off)}
.dot.on{background:var(--ok);animation:pulse 2s infinite}
@keyframes pulse{0%{box-shadow:0 0 0 0 rgba(34,197,94,.55)}70%{box-shadow:0 0 0 8px rgba(34,197,94,0)}100%{box-shadow:0 0 0 0 rgba(34,197,94,0)}}
.banner{border-radius:16px;padding:16px 18px;color:#fff;margin-bottom:12px;background:var(--off);transition:background .3s}
.banner .big{font-size:23px;font-weight:800;letter-spacing:.4px}
.banner .small{font-size:13px;opacity:.93;margin-top:4px;line-height:1.35}
.banner.ok{background:linear-gradient(135deg,#16a34a,#15803d)}
.banner.warn{background:linear-gradient(135deg,#d97706,#b45309)}
.banner.bad{background:linear-gradient(135deg,#ef4444,#b91c1c);animation:flash 1s infinite}
@keyframes flash{50%{filter:brightness(1.18)}}
.grid{display:grid;grid-template-columns:1fr;gap:12px}
@media(min-width:640px){.grid{grid-template-columns:repeat(3,1fr)}}
.card{background:var(--card);border:1px solid var(--line);border-radius:16px;padding:14px 16px;transition:border-color .3s,box-shadow .3s}
.card.bad{border-color:var(--bad);box-shadow:0 0 0 3px rgba(220,38,38,.18)}
.top{display:flex;justify-content:space-between;align-items:center}
.label{font-size:13px;color:var(--muted);font-weight:650}
.chip{font-size:11px;font-weight:750;padding:3px 9px;border-radius:99px;background:var(--track);color:var(--muted);letter-spacing:.3px}
.chip.ok{background:var(--okbg);color:var(--ok)}
.chip.warn{background:var(--warnbg);color:var(--warn)}
.chip.bad{background:var(--bad);color:#fff}
.val{font-size:36px;font-weight:780;margin:6px 0 0;font-variant-numeric:tabular-nums;letter-spacing:-.5px}
.val small{font-size:15px;color:var(--muted);font-weight:650;margin-left:4px;letter-spacing:0}
.bar{height:7px;background:var(--track);border-radius:99px;margin:10px 0 6px;overflow:hidden}
.bar i{display:block;height:100%;width:0;background:var(--ok);border-radius:99px;transition:width .4s,background .4s}
.limit{font-size:12px;color:var(--muted);display:flex;justify-content:space-between}
svg{width:100%;height:46px;display:block;margin-top:8px}
.info{display:grid;grid-template-columns:repeat(2,1fr);gap:12px;margin-top:12px}
@media(min-width:640px){.info{grid-template-columns:repeat(4,1fr)}}
.info .card{padding:11px 14px}
.info b{display:block;font-size:17px;margin-top:3px;font-variant-numeric:tabular-nums}
.info b.red{color:var(--bad)}
footer{text-align:center;font-size:11px;color:var(--muted);margin-top:16px}
.stale .val,.stale svg,.stale .bar{opacity:.35}
</style></head><body>

<header>
  <div><h1>Safety Monitor</h1><div class="sub">Factory floor &middot; ESP32</div></div>
  <div class="live"><span class="dot" id="dot"></span><span id="liveTxt">connecting</span></div>
</header>

<div class="banner" id="banner">
  <div class="big" id="bTitle">Connecting&hellip;</div>
  <div class="small" id="bText">Waiting for the first reading.</div>
</div>

<div class="grid" id="grid">
  <div class="card" id="cT">
    <div class="top"><span class="label">Temperature</span><span class="chip" id="sT">&ndash;</span></div>
    <div class="val"><span id="vT">&ndash;</span><small>&deg;C</small></div>
    <div class="bar"><i id="bT"></i></div>
    <div class="limit"><span id="pT"></span><span id="lT"></span></div>
    <svg id="gT" viewBox="0 0 100 40" preserveAspectRatio="none"></svg>
  </div>
  <div class="card" id="cG">
    <div class="top"><span class="label">Gas (MQ-5)</span><span class="chip" id="sG">&ndash;</span></div>
    <div class="val"><span id="vG">&ndash;</span><small>raw</small></div>
    <div class="bar"><i id="bG"></i></div>
    <div class="limit"><span id="pG"></span><span id="lG"></span></div>
    <svg id="gG" viewBox="0 0 100 40" preserveAspectRatio="none"></svg>
  </div>
  <div class="card" id="cV">
    <div class="top"><span class="label">Vibration</span><span class="chip" id="sV">&ndash;</span></div>
    <div class="val"><span id="vV">&ndash;</span><small>g RMS</small></div>
    <div class="bar"><i id="bV"></i></div>
    <div class="limit"><span id="pV"></span><span id="lV"></span></div>
    <svg id="gV" viewBox="0 0 100 40" preserveAspectRatio="none"></svg>
  </div>
</div>

<div class="info">
  <div class="card"><span class="label">Uptime</span><b id="up">&ndash;</b></div>
  <div class="card"><span class="label">Last reset</span><b id="rst">&ndash;</b></div>
  <div class="card"><span class="label">Missed samples</span><b id="mis">&ndash;</b></div>
  <div class="card"><span class="label">Phones connected</span><b id="cli">&ndash;</b></div>
</div>

<footer>Live every second &middot; graphs show the last 60 s &middot; dashed line = alarm limit</footer>

<script>
const N = 60;                       // points kept for each graph (60 s)
const hist = { T: [], G: [], V: [] };
let lastOk = 0;                     // time of the last good answer from the ESP32

function $(id) { return document.getElementById(id); }

function fmtUptime(s) {
  const h = Math.floor(s / 3600), m = Math.floor(s % 3600 / 60), x = s % 60;
  return (h ? h + 'h ' : '') + (h || m ? m + 'm ' : '') + x + 's';
}

// Draw the small graph: last 60 values plus a dashed line at the alarm limit.
function drawGraph(k, limit) {
  const a = hist[k];
  if (a.length < 2) return;
  const top = Math.max(limit * 1.25, ...a);
  const off = N - a.length;
  const pts = a.map((y, i) => ((i + off) * 100 / (N - 1)).toFixed(1) + ',' + (39 - y / top * 37).toFixed(1)).join(' ');
  const ly = (39 - limit / top * 37).toFixed(1);
  $('g' + k).innerHTML =
    '<line x1="0" x2="100" y1="' + ly + '" y2="' + ly + '" stroke="#dc2626" stroke-width="1" stroke-dasharray="3 3" vector-effect="non-scaling-stroke"/>' +
    '<polyline fill="none" stroke="currentColor" stroke-width="2" stroke-linejoin="round" vector-effect="non-scaling-stroke" points="' + pts + '"/>';
}

// Fill one card. state: 'ok' | 'warn' | 'bad'
function setCard(k, value, text, limit, state, chipText, limitText) {
  $('v' + k).textContent = text;
  $('s' + k).textContent = chipText;
  $('s' + k).className = 'chip ' + state;
  $('c' + k).className = 'card' + (state === 'bad' ? ' bad' : '');
  const pct = value == null ? 0 : Math.min(100, value / limit * 100);
  $('b' + k).style.width = pct + '%';
  $('b' + k).style.background = state === 'bad' ? 'var(--bad)' : (pct > 70 ? 'var(--warn)' : 'var(--ok)');
  $('p' + k).textContent = value == null ? '' : Math.round(pct) + '% of limit';
  $('l' + k).textContent = limitText;
  if (value != null) { hist[k].push(value); if (hist[k].length > N) hist[k].shift(); }
  drawGraph(k, limit);
}

function show(d) {
  // Temperature
  if (!d.tempValid) setCard('T', null, '--', d.tempLimit, 'warn', 'NO SENSOR', 'limit ' + d.tempLimit.toFixed(1) + ' \u00b0C');
  else setCard('T', d.temp, d.temp.toFixed(1), d.tempLimit, d.tempAlarm ? 'bad' : 'ok', d.tempAlarm ? 'ALARM' : 'OK', 'limit ' + d.tempLimit.toFixed(1) + ' \u00b0C');

  // Gas (no alarm while the heater warms up). [F2] broken sensor is checked first.
  if (!d.gasOk) setCard('G', null, '--', d.gasLimit, 'warn', 'NO SENSOR', 'limit ' + d.gasLimit);
  else if (!d.warm) setCard('G', d.gas, d.gas, d.gasLimit, 'warn', 'WARMING UP', 'limit ' + d.gasLimit);
  else setCard('G', d.gas, d.gas, d.gasLimit, d.gasAlarm ? 'bad' : 'ok', d.gasAlarm ? 'ALARM' : 'OK', 'limit ' + d.gasLimit);

  // Vibration
  if (!d.vibOk) setCard('V', null, '--', d.vibLimit, 'warn', 'NO SENSOR', 'limit ' + d.vibLimit.toFixed(3) + ' g');
  else setCard('V', d.vib, d.vib.toFixed(4), d.vibLimit, d.vibAlarm ? 'bad' : 'ok', d.vibAlarm ? 'ALARM' : 'OK', 'limit ' + d.vibLimit.toFixed(3) + ' g');

  // Big banner at the top
  const b = $('banner');
  if (d.alarm) {
    const what = [];
    if (d.gasAlarm) what.push('Gas leak');
    if (d.tempAlarm) what.push('High temperature');
    if (d.vibAlarm) what.push('Machine vibration');
    b.className = 'banner bad';
    $('bTitle').textContent = '\u26a0 ALARM';
    $('bText').textContent = what.join(' \u00b7 ') + ' \u2014 buzzer is sounding on the board.';
  } else if (!d.tempValid || !d.gasOk || !d.vibOk) {     // [F2][F3] BEFORE warming up, so a fault is never hidden
    const bad = [];
    if (!d.gasOk) bad.push('Gas');
    if (!d.tempValid) bad.push('Temperature');
    if (!d.vibOk) bad.push('Vibration');
    b.className = 'banner warn';
    $('bTitle').textContent = 'SENSOR FAULT';
    $('bText').textContent = bad.join(' \u00b7 ') + ' sensor not working. It is NOT being checked - look at the wiring.';
  } else if (!d.warm) {
    b.className = 'banner warn';
    $('bTitle').textContent = 'WARMING UP';
    $('bText').textContent = 'Gas sensor ready in ' + d.warmLeft + ' s. Temperature and vibration are already active.';
  } else {
    b.className = 'banner ok';
    $('bTitle').textContent = 'ALL CLEAR';
    $('bText').textContent = 'All readings are within safe limits.';
  }

  // System info
  $('up').textContent = fmtUptime(d.uptime);
  $('rst').textContent = d.reset;
  $('rst').className = /BROWNOUT|CRASH|WATCHDOG/.test(d.reset) ? 'red' : '';
  $('mis').textContent = d.missed;
  $('cli').textContent = d.clients;
}

function showOffline() {
  const secs = Math.round((Date.now() - lastOk) / 1000);
  $('dot').className = 'dot';
  $('liveTxt').textContent = 'offline';
  $('grid').className = 'grid stale';
  $('banner').className = 'banner';
  $('bTitle').textContent = 'CONNECTION LOST';
  $('bText').textContent = (lastOk ? 'No data for ' + secs + ' s. ' : '') +
    'Values below may be old. The buzzer and LED on the board still work without Wi\u2011Fi.';
}

// Ask the ESP32 for fresh numbers. Give up after 2.5 s so a lost connection is noticed.
async function poll() {
  const ctrl = new AbortController();
  const timer = setTimeout(() => ctrl.abort(), 2500);
  try {
    const r = await fetch('/data', { signal: ctrl.signal, cache: 'no-store' });
    const d = await r.json();
    lastOk = Date.now();
    $('dot').className = 'dot on';
    $('liveTxt').textContent = 'live';
    $('grid').className = 'grid';
    show(d);
  } catch (e) {
    if (Date.now() - lastOk > 3000) showOffline();
  }
  clearTimeout(timer);
}

// Ask again 1 s after each answer (never two requests at once).
async function loop() { await poll(); setTimeout(loop, 1000); }
loop();
</script>
</body></html>
)rawliteral";