#pragma once

// Keep the template outside the sketch so Arduino skips JS when generating prototypes.
static constexpr char DASHBOARD_HTML[] = R"HTML(
<!DOCTYPE html>
<html lang="en">
<head>
<meta charset="UTF-8">
<meta name="viewport" content="width=device-width,initial-scale=1.0">
<title>ESP32 Print Server</title>
<style>
*{margin:0;padding:0;box-sizing:border-box}
body{font-family:-apple-system,BlinkMacSystemFont,"Segoe UI",sans-serif;
     background:#0f172a;color:#e2e8f0;min-height:100vh}
.wrap{max-width:900px;margin:0 auto;padding:20px}
.topbar{display:flex;justify-content:space-between;align-items:flex-start;gap:10px}
h1{font-size:1.35rem;font-weight:600;margin-bottom:4px}
.sub{color:#64748b;font-size:.82rem;margin-bottom:18px}
.grid{display:grid;grid-template-columns:repeat(auto-fit,minmax(280px,1fr));gap:14px}
.card{background:#1e293b;border:1px solid #334155;border-radius:12px;padding:16px 18px}
.card h2{font-size:.78rem;text-transform:uppercase;letter-spacing:.06em;color:#94a3b8;margin-bottom:12px}
.row{display:flex;justify-content:space-between;align-items:center;gap:10px;padding:7px 0;border-bottom:1px solid #293548}
.row:last-child{border-bottom:none}
.k{color:#94a3b8;font-size:.85rem;white-space:nowrap}
.v{font-weight:500;font-size:.85rem;text-align:right;word-break:break-all}
.badge{display:inline-block;padding:2px 10px;border-radius:999px;font-size:.75rem;font-weight:600}
.b-green{background:#064e3b;color:#6ee7b7}
.b-red{background:#7f1d1d;color:#fca5a5}
.b-yellow{background:#713f12;color:#fde68a}
.b-gray{background:#334155;color:#cbd5e1}
.btn{padding:10px 16px;border:none;border-radius:8px;font-size:.9rem;font-weight:600;cursor:pointer;width:100%;margin-top:12px}
.btn-danger{background:#991b1b;color:#fca5a5}.btn-danger:hover{background:#7f1d1d}
.btn-primary{background:#3b82f6;color:#fff}.btn-primary:hover{background:#2563eb}
.raw{margin-top:8px;color:#64748b;font-size:.78rem;line-height:1.5;word-break:break-all;white-space:pre-wrap}
.two{display:grid;grid-template-columns:1fr 1fr;gap:16px}
@media(max-width:620px){.two{grid-template-columns:1fr}.topbar{flex-direction:column}}
ol{margin:0;padding-left:18px;color:#94a3b8;font-size:.82rem;line-height:1.75}
ol b{color:#e2e8f0}
.foot{text-align:center;color:#475569;font-size:.76rem;margin:22px 0 8px}
</style>
</head>
<body>
<div class="wrap">
  <div class="topbar">
    <div>
      <h1>&#x1F5A8; ESP32 Print Server</h1>
      <div class="sub"><span data-i18n="subtitle">-</span> &middot; <span id="ipaddr">-</span></div>
    </div>
  </div>

  <div class="grid">
    <div class="card">
      <h2 data-i18n="printer">-</h2>
      <div class="row"><span class="k" data-i18n="state">-</span><span id="p-state" class="badge b-gray">—</span></div>
      <div class="row"><span class="k" data-i18n="manufacturer">-</span><span class="v" id="p-mfg">—</span></div>
      <div class="row"><span class="k" data-i18n="model">-</span><span class="v" id="p-mdl">—</span></div>
      <div class="row"><span class="k" data-i18n="serial">-</span><span class="v" id="p-sn">—</span></div>
      <div class="raw" id="p-raw"></div>
    </div>

    <div class="card">
      <h2 data-i18n="usbConn">-</h2>
      <div class="row"><span class="k" data-i18n="state">-</span><span id="u-conn" class="badge b-gray">—</span></div>
      <div class="row"><span class="k" data-i18n="devAddr">-</span><span class="v" id="u-addr">—</span></div>
      <div class="row"><span class="k">Bulk OUT</span><span class="v" id="u-epout">—</span></div>
      <div class="row"><span class="k">Bulk IN</span><span class="v" id="u-epin">—</span></div>
      <div class="row"><span class="k" data-i18n="pktSize">-</span><span class="v" id="u-mps">—</span></div>
    </div>

    <div class="card">
      <h2>WI-FI</h2>
      <div class="row"><span class="k" data-i18n="network">-</span><span class="v" id="w-ssid">—</span></div>
      <div class="row"><span class="k" data-i18n="ipAddr">-</span><span class="v" id="w-ip">—</span></div>
      <div class="row"><span class="k">MAC</span><span class="v" id="w-mac">—</span></div>
      <div class="row"><span class="k" data-i18n="signal">-</span><span class="v" id="w-rssi">—</span></div>
      <form action="/reset-wifi" method="POST" onsubmit="return confirm(T.confirmReset);">
        <button class="btn btn-danger" type="submit" data-i18n="resetWifi">-</button>
      </form>
    </div>

    <div class="card">
      <h2 data-i18n="system">-</h2>
      <div class="row"><span class="k" data-i18n="uptime">-</span><span class="v" id="s-up">—</span></div>
      <div class="row"><span class="k" data-i18n="freeMem">-</span><span class="v" id="s-heap">—</span></div>
      <form action="/set-portal-pass" method="POST" style="margin-top:14px;padding-top:14px;border-top:1px solid #293548">
        <span class="k" data-i18n="portalPass" style="display:block;margin-bottom:6px">-</span>
        <input type="password" name="portalpass" placeholder="••••••••"
               style="width:100%;padding:9px 11px;background:#0f172a;border:1px solid #475569;
                      border-radius:8px;color:#e2e8f0;font-size:.9rem;box-sizing:border-box">
        <div class="raw" style="margin-top:6px" data-i18n="portalPassHint">-</div>
        <button class="btn btn-primary" type="submit" data-i18n="portalPassBtn">-</button>
      </form>
    </div>
  </div>

  <div class="card" style="margin-top:14px">
    <h2 data-i18n="setupTitle">-</h2>
    <div class="two">
      <div>
        <p class="k" style="margin-bottom:6px">Windows 10 / 11</p>
        <ol data-i18n-html="setupWin"></ol>
      </div>
      <div>
        <p class="k" style="margin-bottom:6px">macOS</p>
        <ol data-i18n-html="setupMac"></ol>
      </div>
    </div>
    <div class="raw" style="margin-top:12px" data-i18n="setupNote">-</div>
  </div>

  <div class="card" style="margin-top:14px" __IPP_HIDDEN__>
    <h2>Android / Poco · IPP</h2>
    <ol data-i18n-html="setupAndroid"></ol>
  </div>
  <div class="foot">ESP32 Print Server</div>
</div>

<script>
var T = {
    subtitle: 'WiFi \u2192 USB bridge',
    printer: 'PRINTER', usbConn: 'USB CONNECTION', state: 'Status',
    manufacturer: 'Manufacturer', model: 'Model', serial: 'Serial number',
    devAddr: 'Device address', pktSize: 'Packet size', network: 'Network',
    ipAddr: 'IP address', signal: 'Signal', system: 'System',
    uptime: 'Uptime', freeMem: 'Free memory', resetWifi: 'Reset WiFi settings',
    confirmReset: 'Reset saved WiFi settings and reboot the board?',
    portalPass: 'Portal password',
    portalPassHint: 'Leave blank and save to remove protection. After setting it, the browser will '
                    + 'ask for a login/password the next time you open the portal (login: admin).',
    portalPassBtn: 'Save password',
    setupTitle: 'Adding the printer on a computer',
    setupAndroid: "<li>Connect the phone to the same Wi-Fi network or the ESP32 access point.</li><li>Search Android settings for Printing and enable the Default Print Service or Mopria Print Service.</li><li>Open a document \u2192 Print \u2192 HP P2015 ESP32. If discovery fails, add the printer by IP: <b><span class=\"ipv\">\u2014</span></b>.</li><li>Choose A4, monochrome, one copy and one-sided printing. Server resolution is 600 dpi (300 dpi also supported).</li><li>Experimental Android support: phone testing required. AirPrint and Bluetooth are not enabled yet.</li>",
    setupWin: '<li>First install the official driver for <b><span class="pmdl">this printer</span></b></li><li>Settings &rarr; Bluetooth &amp; devices &rarr; Printers &amp; scanners &rarr; <b>Add device</b></li><li>Click \u201c<b>Add manually</b>\u201d &rarr; \u201c<b>Add a printer using a TCP/IP address or hostname</b>\u201d</li><li>Device type \u2014 <b>TCP/IP Device</b>, hostname/IP \u2014 <b><span class="ipv">\u2014</span></b></li><li>Protocol \u2014 either <b>Raw</b> (port <b>9100</b>) or <b>LPR</b> (any queue name, port 515)</li><li>If Windows won\u2019t let you pick LPR directly \u2014 add it via \u201cSpecial\u201d, protocol <b>LPR</b></li><li><b>Make sure \u201cSNMP Status Enabled\u201d is unchecked</b> \u2014 the printer doesn\u2019t support it</li><li>For the driver, pick the already-installed <b><span class="pmdl">this printer</span></b></li>',
    setupMac: '<li>First install the official driver for <span class="pmdl">this printer</span></li><li>System Settings &rarr; Printers &amp; Scanners &rarr; <b>Add Printer</b></li><li>Switch to the <b>IP</b> tab</li><li>Protocol \u2014 <b>HP Jetdirect - Socket</b> (Raw, 9100) or <b>LPD</b> (LPR, 515)</li><li>Address \u2014 <b><span class="ipv">\u2014</span></b>; for LPD, type any name into the \u201cQueue\u201d field</li><li>Under Use, pick <b>Select Software</b> &rarr; find <span class="pmdl">this printer</span></li>',
    setupNote: 'Both protocols (Raw and LPR) work at the same time on this board \u2014 there is no difference in print quality.',
    stReady: 'Ready', stPrinting: 'Printing', stIssue: 'Issue', stDisc: 'Disconnected',
    conn: 'Connected', notConn: 'Not connected',
    bytes: 'bytes', dbm: 'dBm', kb: 'KB',
    h: 'h ', m: 'm ', s: 's', defPrinter: 'this printer'
};

function $(id){return document.getElementById(id)}
function ups(sec){var h=Math.floor(sec/3600),m=Math.floor((sec%3600)/60),x=sec%60;
  return h+T.h+m+T.m+x+T.s}
function setB(id,cls,txt){var e=$(id);e.className='badge '+cls;e.textContent=txt}

function applyI18n(){
  document.querySelectorAll('[data-i18n]').forEach(function(el){
    var k = el.getAttribute('data-i18n');
    if (T[k]) el.textContent = T[k];
  });
  document.querySelectorAll('[data-i18n-html]').forEach(function(el){
    var k = el.getAttribute('data-i18n-html');
    if (T[k]) el.innerHTML = T[k];
  });
}

function update(){
  fetch('/api/status').then(function(r){return r.json()}).then(function(d){
    $('ipaddr').textContent = d.wifi.ip;

    var st=d.printer.state;
    if(st==='ready') setB('p-state','b-green',T.stReady);
    else if(st==='printing') setB('p-state','b-green',T.stPrinting);
    else if(st==='issue') setB('p-state','b-yellow',T.stIssue);
    else setB('p-state','b-red',T.stDisc);

    $('p-mfg').textContent = d.printer.manufacturer || '\u2014';
    $('p-mdl').textContent = d.printer.product || '\u2014';
    $('p-sn').textContent  = d.printer.serial || '\u2014';
    $('p-raw').textContent = d.printer.pjlRaw || '';

    setB('u-conn', d.usb.attached?'b-green':'b-red', d.usb.attached?T.conn:T.notConn);
    $('u-addr').textContent = d.usb.attached ? d.usb.address : '\u2014';
    $('u-epout').textContent = d.usb.attached ? d.usb.epOut : '\u2014';
    $('u-epin').textContent  = d.usb.attached ? d.usb.epIn  : '\u2014';
    $('u-mps').textContent   = d.usb.attached ? (d.usb.mps+' '+T.bytes) : '\u2014';

    $('w-ssid').textContent = d.wifi.ssid || '\u2014';
    $('w-ip').textContent = d.wifi.ip;
    $('w-mac').textContent = d.wifi.mac;
    $('w-rssi').textContent = d.wifi.rssi + ' ' + T.dbm;

    $('s-up').textContent = ups(d.system.uptime);
    $('s-heap').textContent = (d.system.freeHeap/1024).toFixed(0)+' '+T.kb;

    var mdlName = d.printer.product || T.defPrinter;
    var pm = document.querySelectorAll('.pmdl');
    for (var i = 0; i < pm.length; i++) pm[i].textContent = mdlName;
    var ipv = document.querySelectorAll('.ipv');
    for (var i2 = 0; i2 < ipv.length; i2++) ipv[i2].textContent = d.wifi.ip;
  }).catch(function(e){ console.error(e) });
}
applyI18n();
update();
setInterval(update, 2000);
</script>
</body>
</html>
)HTML";
