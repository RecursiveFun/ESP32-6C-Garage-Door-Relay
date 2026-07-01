/**
 * ESP32-C6 Garage Door Controller
 *
 * Drives a single relay with a momentary pulse (parallel to a wall button) to
 * operate a garage door opener. Control paths:
 *   - Web UI at /          (JWT Bearer)
 *   - Physical button on PIN_BUTTON
 *   - REST API             (see route table in setup())
 *
 * Relay safety model:
 *   - Idle: coil OFF (NO open) whether output is enabled or disabled
 *   - Enabled: triggers allowed; disabled: triggers rejected, coil stays OFF
 *   - During pulse / OTA: coil forced OFF when not actively pulsing
 *
 * First boot uses WiFiManager captive portal (AP name in config.h).
 */

#include <Arduino.h>
#include <WiFi.h>
#include <WebServer.h>
#include <WiFiManager.h>
#include <ESPmDNS.h>
#include <ArduinoJson.h>
#include <ArduinoOTA.h>
#include <Update.h>
#include <time.h>
#include "config.h"
#include "jwt_auth.h"

// =============================================================================
// Global state
// =============================================================================

WebServer server(80);

// Pulse in progress — set in triggerGarageDoor(), cleared in updateRelayPulse()
volatile bool relayBusy = false;

// Blocks door triggers while ArduinoOTA or web /update is running
volatile bool otaInProgress = false;

// When false, triggerGarageDoor() rejects requests; coil remains idle OFF
bool relayOutputEnabled = true;

unsigned long lastTriggerMs = 0;   // Start of last pulse (cooldown reference)
unsigned long lastPulseEndMs = 0;  // Reserved for future diagnostics

enum DoorState { DOOR_UNKNOWN, DOOR_OPEN, DOOR_CLOSED };
DoorState doorState = DOOR_UNKNOWN;

// =============================================================================
// Relay & GPIO
// =============================================================================

/** GPIO level when the relay coil should be de-energized (NO open). */
static uint8_t relayGpioIdle() {
  return RELAY_ACTIVE_HIGH ? LOW : HIGH;
}

/** GPIO level when the relay coil should be energized (NO closes). */
static uint8_t relayGpioActive() {
  return RELAY_ACTIVE_HIGH ? HIGH : LOW;
}

/**
 * Drive relay to safe idle unless a pulse or OTA is in progress.
 * Called after boot, after each pulse, and when toggling relayOutputEnabled.
 */
static void applyRelayOutputState() {
  if (relayBusy || otaInProgress) {
    return;
  }
  digitalWrite(PIN_RELAY, relayGpioIdle());
}

/** Configure relay pin and force idle OFF before WiFi / other init delays. */
static void initRelayGpioEarly() {
  pinMode(PIN_RELAY, OUTPUT);
  applyRelayOutputState();
}

static void setRelay(bool energized) {
  digitalWrite(PIN_RELAY, energized ? relayGpioActive() : relayGpioIdle());
}

static void setLed(bool on) {
  digitalWrite(PIN_STATUS_LED, (LED_ACTIVE_LOW ? !on : on) ? HIGH : LOW);
}

static DoorState readDoorSensor() {
#if PIN_DOOR_SENSOR >= 0
  // Reed to GND: LOW when magnet present (door closed)
  bool closed = digitalRead(PIN_DOOR_SENSOR) == LOW;
  return closed ? DOOR_CLOSED : DOOR_OPEN;
#else
  return DOOR_UNKNOWN;
#endif
}

static const char* doorStateStr(DoorState state) {
  switch (state) {
    case DOOR_OPEN:   return "open";
    case DOOR_CLOSED: return "closed";
    default:          return "unknown";
  }
}

// =============================================================================
// Relay pulse (non-blocking state machine)
// =============================================================================

/**
 * Start a garage door pulse if allowed.
 * @return true if pulse started; false if blocked (logged to Serial)
 */
static bool triggerGarageDoor(const char* source) {
  if (otaInProgress) {
    Serial.printf("[relay] OTA in progress, ignoring trigger from %s\n", source);
    return false;
  }
  if (!relayOutputEnabled) {
    Serial.printf("[relay] output disabled, ignoring trigger from %s\n", source);
    return false;
  }

  unsigned long now = millis();
  if (relayBusy) {
    Serial.printf("[relay] busy, ignoring trigger from %s\n", source);
    return false;
  }
  if (now - lastTriggerMs < COOLDOWN_MS) {
    Serial.printf("[relay] cooldown, ignoring trigger from %s\n", source);
    return false;
  }

  relayBusy = true;
  lastTriggerMs = now;
  digitalWrite(PIN_RELAY, relayGpioActive());
  setLed(true);
  Serial.printf("[relay] pulse started (%s)\n", source);
  return true;
}

/** Call every loop() iteration to end the pulse after PULSE_MS elapsed. */
static void updateRelayPulse() {
  if (!relayBusy) {
    return;
  }
  if (millis() - lastTriggerMs >= PULSE_MS) {
    relayBusy = false;
    lastPulseEndMs = millis();
    applyRelayOutputState();
    setLed(false);
    Serial.println("[relay] pulse ended");
  }
}

// =============================================================================
// JWT Bearer auth
// =============================================================================

static bool extractBearer(String& tokenOut) {
  if (!server.hasHeader("Authorization")) {
    return false;
  }
  String auth = server.header("Authorization");
  if (!auth.startsWith("Bearer ")) {
    return false;
  }
  tokenOut = auth.substring(7);
  return tokenOut.length() > 0;
}

static bool checkApiKey() {
  String token;
  if (!extractBearer(token)) {
    return false;
  }
  return token == String(API_KEY);
}

static bool checkAuth() {
  String token;
  if (!extractBearer(token)) {
    return false;
  }
  if (token == String(API_KEY)) {
    return true;
  }
  return jwtVerify(token, JWT_SECRET, time(nullptr));
}

static void sendUnauthorized() {
  server.sendHeader("WWW-Authenticate", "Bearer");
  server.send(401, "application/json", "{\"error\":\"Unauthorized\"}");
}

static void syncNetworkTime() {
  configTime(0, 0, "pool.ntp.org", "time.nist.gov");

  struct tm timeinfo;
  for (int i = 0; i < 20; i++) {
    if (getLocalTime(&timeinfo)) {
      Serial.printf("[time] NTP synced: %s", asctime(&timeinfo));
      return;
    }
    delay(500);
  }
  Serial.println("[time] NTP sync failed — JWT auth unavailable until clock is set");
}

// =============================================================================
// Embedded web UI (PROGMEM — served from flash, not RAM)
// =============================================================================

static const char INDEX_HTML[] PROGMEM = R"rawliteral(
<!DOCTYPE html>
<html lang="en">
<head>
<meta charset="UTF-8">
<meta name="viewport" content="width=device-width,initial-scale=1,viewport-fit=cover">
<meta name="theme-color" content="#0f172a">
<title>Garage Door</title>
<style>
:root{--bg:#0f172a;--card:#1e293b;--accent:#3b82f6;--accent2:#2563eb;--ok:#22c55e;--warn:#f59e0b;--text:#f1f5f9;--muted:#94a3b8;--border:#334155}
*{box-sizing:border-box;margin:0;padding:0}
body{font-family:system-ui,-apple-system,Segoe UI,Roboto,sans-serif;background:var(--bg);color:var(--text);min-height:100dvh;display:flex;flex-direction:column}
header{padding:1.25rem 1.5rem;border-bottom:1px solid var(--border);display:flex;align-items:center;justify-content:space-between;gap:1rem}
header h1{font-size:1.25rem;font-weight:600}
.badge{font-size:.75rem;padding:.25rem .6rem;border-radius:999px;background:var(--card);color:var(--muted);border:1px solid var(--border)}
main{flex:1;display:flex;align-items:center;justify-content:center;padding:1.5rem}
.card{background:var(--card);border:1px solid var(--border);border-radius:1.25rem;padding:2rem;max-width:22rem;width:100%;text-align:center;box-shadow:0 25px 50px -12px rgba(0,0,0,.5)}
.door-icon{width:7rem;height:7rem;margin:0 auto 1.5rem;border-radius:50%;display:flex;align-items:center;justify-content:center;font-size:3rem;background:#0f172a;border:3px solid var(--border);transition:border-color .3s,box-shadow .3s}
.door-icon.open{border-color:var(--warn);box-shadow:0 0 30px rgba(245,158,11,.25)}
.door-icon.closed{border-color:var(--ok);box-shadow:0 0 30px rgba(34,197,94,.25)}
.door-icon.unknown{border-color:var(--muted)}
.status{font-size:1.5rem;font-weight:700;margin-bottom:.25rem;text-transform:capitalize}
.sub{color:var(--muted);font-size:.875rem;margin-bottom:1.75rem}
.btn{display:block;width:100%;padding:1rem 1.5rem;font-size:1.125rem;font-weight:600;border:none;border-radius:.75rem;cursor:pointer;transition:transform .1s,background .2s,opacity .2s}
.btn:active{transform:scale(.97)}
.btn-primary{background:linear-gradient(135deg,var(--accent),var(--accent2));color:#fff}
.btn-primary:hover:not(:disabled){filter:brightness(1.1)}
.btn-primary:disabled{opacity:.45;cursor:not-allowed}
.relay-row{display:flex;align-items:center;justify-content:space-between;gap:1rem;margin-bottom:1.25rem;padding:.85rem 1rem;background:#0f172a;border:1px solid var(--border);border-radius:.75rem;text-align:left}
.relay-row span{font-size:.9rem;font-weight:500}
.relay-row small{display:block;color:var(--muted);font-size:.75rem;margin-top:.15rem;font-weight:400}
.switch{position:relative;width:3rem;height:1.65rem;flex-shrink:0}
.switch input{opacity:0;width:0;height:0}
.slider{position:absolute;inset:0;background:#334155;border-radius:999px;cursor:pointer;transition:.2s}
.slider:before{content:'';position:absolute;height:1.25rem;width:1.25rem;left:.2rem;bottom:.2rem;background:#fff;border-radius:50%;transition:.2s}
.switch input:checked+.slider{background:var(--ok)}
.switch input:checked+.slider:before{transform:translateX(1.35rem)}
.switch input:disabled+.slider{opacity:.45;cursor:not-allowed}
.meta{margin-top:1.5rem;padding-top:1.25rem;border-top:1px solid var(--border);display:grid;grid-template-columns:1fr 1fr;gap:.75rem;text-align:left}
.meta dt{font-size:.7rem;color:var(--muted);text-transform:uppercase;letter-spacing:.05em}
.meta dd{font-size:.85rem;margin-top:.15rem}
footer{padding:1rem;text-align:center;color:var(--muted);font-size:.75rem}
footer a{color:var(--accent);text-decoration:none}
footer a:hover{text-decoration:underline}
.toast{position:fixed;bottom:1.5rem;left:50%;transform:translateX(-50%) translateY(120%);background:var(--card);border:1px solid var(--border);padding:.75rem 1.25rem;border-radius:.5rem;font-size:.875rem;transition:transform .3s;z-index:10}
.toast.show{transform:translateX(-50%) translateY(0)}
.login-overlay{position:fixed;inset:0;background:rgba(15,23,42,.92);display:flex;align-items:center;justify-content:center;z-index:20;padding:1.5rem}
.login-card{background:var(--card);border:1px solid var(--border);border-radius:1rem;padding:1.75rem;max-width:20rem;width:100%}
.login-card h2{font-size:1.1rem;margin-bottom:.5rem}
.login-card p{color:var(--muted);font-size:.875rem;margin-bottom:1rem}
.login-card input{width:100%;padding:.75rem;border:1px solid var(--border);border-radius:.5rem;background:#0f172a;color:var(--text);margin-bottom:1rem}
.login-card .btn{margin-top:0}
</style>
</head>
<body>
<header>
  <h1 id="deviceName">Garage Door</h1>
  <span class="badge" id="connBadge">Connecting…</span>
</header>
<main>
  <div class="card">
    <div class="door-icon unknown" id="doorIcon">🚗</div>
    <div class="status" id="statusText">—</div>
    <p class="sub" id="statusSub">Checking door state…</p>
    <div class="relay-row">
      <div>
        <span>Relay Output</span>
        <small id="relaySub">Enabled — idle off, ready</small>
      </div>
      <label class="switch">
        <input type="checkbox" id="relaySwitch" checked onchange="setRelayEnabled(this.checked)">
        <span class="slider"></span>
      </label>
    </div>
    <button class="btn btn-primary" id="toggleBtn" onclick="toggleDoor()">Open / Close</button>
    <dl class="meta">
      <div><dt>WiFi</dt><dd id="wifiInfo">—</dd></div>
      <div><dt>Uptime</dt><dd id="uptimeInfo">—</dd></div>
      <div><dt>Version</dt><dd id="versionInfo">—</dd></div>
      <div><dt>Chip</dt><dd>ESP32-C6</dd></div>
    </dl>
  </div>
</main>
<footer>ESP32-C6 Relay X1 · <a href="/update">Firmware Update</a></footer>
<div class="login-overlay" id="loginOverlay" style="display:none">
  <div class="login-card">
    <h2>Enter API key</h2>
    <p>Same key as <code>API_KEY</code> in config.h</p>
    <input type="password" id="tokenInput" placeholder="API key" autocomplete="off">
    <button class="btn btn-primary" onclick="saveToken()">Continue</button>
  </div>
</div>
<div class="toast" id="toast"></div>
<script>
function getToken(){return sessionStorage.getItem('jwt')||''}
function authHeaders(extra){return Object.assign({},extra||{},{'Authorization':'Bearer '+getToken()})}
function showLogin(){document.getElementById('loginOverlay').style.display='flex'}
function hideLogin(){document.getElementById('loginOverlay').style.display='none'}
async function saveToken(){
  const key=document.getElementById('tokenInput').value.trim();
  if(!key){toast('Enter an API key');return}
  try{
    const r=await fetch('/api/auth/token',{method:'POST',headers:{'Authorization':'Bearer '+key}});
    if(!r.ok){toast('Invalid API key');return}
    const d=await r.json();
    sessionStorage.setItem('jwt',d.token);
    hideLogin();fetchStatus();
  }catch(e){toast('Request failed')}
}
if(!getToken())showLogin();
let busy=false;
function toast(m){const t=document.getElementById('toast');t.textContent=m;t.classList.add('show');setTimeout(()=>t.classList.remove('show'),2500)}
function fmtUptime(s){const h=Math.floor(s/3600),m=Math.floor((s%3600)/60),sec=s%60;return h?`${h}h ${m}m`:`${m}m ${sec}s`}
async function fetchStatus(){
  try{
    const r=await fetch('/api/status',{headers:authHeaders()});
    if(r.status===401){sessionStorage.removeItem('jwt');showLogin();throw new Error('auth')}
    const d=await r.json();
    document.getElementById('deviceName').textContent=d.name||'Garage Door';
    document.getElementById('connBadge').textContent='Online';
    document.getElementById('connBadge').style.color='var(--ok)';
    const st=d.door||'unknown';
    document.getElementById('statusText').textContent=st;
    document.getElementById('statusSub').textContent=st==='unknown'?'No position sensor connected':'Door is '+st;
    const icon=document.getElementById('doorIcon');
    icon.className='door-icon '+st;
    document.getElementById('wifiInfo').textContent=d.ssid||'—';
    document.getElementById('uptimeInfo').textContent=fmtUptime(d.uptime||0);
    document.getElementById('versionInfo').textContent=d.version||'—';
    const rs=document.getElementById('relaySwitch');
    rs.checked=!!d.relay_enabled;
    rs.disabled=!!d.busy;
    document.getElementById('relaySub').textContent=d.relay_enabled?'Enabled — idle off, ready':'Disabled — locked off';
    document.getElementById('toggleBtn').disabled=d.busy||d.cooldown||!d.relay_enabled;
    document.getElementById('toggleBtn').textContent=d.busy?'Activating…':d.cooldown?'Wait…':'Open / Close';
  }catch(e){
    document.getElementById('connBadge').textContent='Offline';
    document.getElementById('connBadge').style.color='var(--warn)';
  }
}
async function toggleDoor(){
  if(busy)return;busy=true;
  const btn=document.getElementById('toggleBtn');
  btn.disabled=true;btn.textContent='Activating…';
  try{
    const r=await fetch('/api/trigger',{method:'POST',headers:authHeaders()});
    const d=await r.json();
    toast(d.ok?'Door triggered!':(d.message||'Could not trigger'));
  }catch(e){toast('Request failed')}
  busy=false;fetchStatus();
}
async function setRelayEnabled(on){
  const sw=document.getElementById('relaySwitch');
  sw.disabled=true;
  try{
    const r=await fetch('/api/relay',{method:'POST',headers:authHeaders({'Content-Type':'application/json'}),body:JSON.stringify({enabled:on})});
    const d=await r.json();
    if(!d.ok){sw.checked=!on;toast(d.message||'Could not update relay')}
    else toast(on?'Relay enabled':'Relay disabled');
  }catch(e){sw.checked=!on;toast('Request failed')}
  sw.disabled=false;fetchStatus();
}
setInterval(fetchStatus,2000);
fetchStatus();
</script>
</body>
</html>
)rawliteral";

static const char UPDATE_HTML[] PROGMEM = R"rawliteral(
<!DOCTYPE html>
<html lang="en">
<head>
<meta charset="UTF-8">
<meta name="viewport" content="width=device-width,initial-scale=1">
<meta name="theme-color" content="#0f172a">
<title>Firmware Update</title>
<style>
:root{--bg:#0f172a;--card:#1e293b;--accent:#3b82f6;--text:#f1f5f9;--muted:#94a3b8;--border:#334155;--ok:#22c55e;--err:#ef4444}
*{box-sizing:border-box;margin:0;padding:0}
body{font-family:system-ui,sans-serif;background:var(--bg);color:var(--text);min-height:100dvh;padding:1.5rem}
.card{max-width:24rem;margin:2rem auto;background:var(--card);border:1px solid var(--border);border-radius:1rem;padding:1.75rem}
h1{font-size:1.25rem;margin-bottom:.5rem}
p{color:var(--muted);font-size:.875rem;margin-bottom:1.25rem;line-height:1.5}
label{display:block;font-size:.8rem;color:var(--muted);margin-bottom:.5rem}
input[type=file]{width:100%;padding:.75rem;border:1px dashed var(--border);border-radius:.5rem;background:#0f172a;color:var(--text);margin-bottom:1rem}
.btn{width:100%;padding:.9rem;border:none;border-radius:.5rem;background:var(--accent);color:#fff;font-weight:600;cursor:pointer}
.btn:disabled{opacity:.5;cursor:not-allowed}
.progress{height:6px;background:#0f172a;border-radius:3px;margin:1rem 0;overflow:hidden;display:none}
.progress div{height:100%;background:var(--accent);width:0%;transition:width .2s}
.msg{margin-top:1rem;font-size:.875rem;text-align:center}
.back{display:block;text-align:center;margin-top:1.5rem;color:var(--muted);font-size:.875rem}
</style>
</head>
<body>
<div class="card">
  <h1>Firmware Update</h1>
  <p>Upload a <code>.bin</code> file built for this device. The board will reboot when complete. Do not power off during the update.</p>
  <form id="form">
    <label for="fw">Firmware file (.bin)</label>
    <input type="file" id="fw" accept=".bin" required>
    <div class="progress" id="prog"><div id="bar"></div></div>
    <button class="btn" type="submit" id="btn">Upload &amp; Install</button>
    <p class="msg" id="msg"></p>
  </form>
  <a class="back" href="/">← Back to garage</a>
</div>
<script>
function getToken(){return sessionStorage.getItem('jwt')||''}
if(!getToken()){location.href='/';}
document.getElementById('form').onsubmit=async e=>{
  e.preventDefault();
  const f=document.getElementById('fw').files[0];
  if(!f||!f.name.endsWith('.bin')){document.getElementById('msg').textContent='Select a .bin file';return}
  const btn=document.getElementById('btn'),msg=document.getElementById('msg'),prog=document.getElementById('prog'),bar=document.getElementById('bar');
  btn.disabled=true;msg.textContent='Uploading…';prog.style.display='block';
  const xhr=new XMLHttpRequest();
  xhr.open('POST','/update');
  xhr.setRequestHeader('Authorization','Bearer '+getToken());
  xhr.upload.onprogress=e=>{if(e.lengthComputable)bar.style.width=(e.loaded/e.total*100)+'%'};
  xhr.onload=()=>{
    btn.disabled=false;
    if(xhr.status===200){msg.style.color='var(--ok)';msg.textContent='Success! Rebooting…';setTimeout(()=>location.href='/',8000)}
    else{msg.style.color='var(--err)';msg.textContent=xhr.responseText||'Update failed'}
  };
  xhr.onerror=()=>{btn.disabled=false;msg.style.color='var(--err)';msg.textContent='Upload failed'};
  xhr.send(f);
};
</script>
</body>
</html>
)rawliteral";

// =============================================================================
// OTA — ArduinoOTA (port 3232) and web upload at /update
// =============================================================================

static void setupArduinoOta() {
  ArduinoOTA.setHostname(MDNS_HOSTNAME);
  ArduinoOTA.setPassword(OTA_PASSWORD);

  ArduinoOTA.onStart([]() {
    otaInProgress = true;
    setRelay(false);
    setLed(true);
    String type = (ArduinoOTA.getCommand() == U_FLASH) ? "sketch" : "filesystem";
    Serial.println("[ota] start: " + type);
  });

  ArduinoOTA.onEnd([]() {
    Serial.println("[ota] end");
    setLed(false);
  });

  ArduinoOTA.onProgress([](unsigned int progress, unsigned int total) {
    Serial.printf("[ota] progress: %u%%\r", (progress * 100) / total);
  });

  ArduinoOTA.onError([](ota_error_t error) {
    otaInProgress = false;
    setLed(false);
    Serial.printf("[ota] error[%u]\n", error);
  });

  ArduinoOTA.begin();
  Serial.println("[ota] ArduinoOTA ready");
}

static void handleUpdateForm() {
  server.send_P(200, "text/html", UPDATE_HTML);
}

static void handleUpdateDone() {
  if (!checkAuth()) {
    sendUnauthorized();
    return;
  }
  otaInProgress = false;
  setLed(false);
  if (Update.hasError()) {
    server.send(500, "text/plain", "Update failed");
    Update.printError(Serial);
    return;
  }
  server.send(200, "text/plain", "OK");
  delay(500);
  ESP.restart();
}

/** Multipart handler — registered as upload callback for POST /update */
static void handleUpdateUpload() {
  HTTPUpload& upload = server.upload();

  switch (upload.status) {
    case UPLOAD_FILE_START:
      if (!checkAuth()) {
        otaInProgress = false;
        return;
      }
      otaInProgress = true;
      setRelay(false);
      setLed(true);
      Serial.printf("[ota] web upload: %s\n", upload.filename.c_str());
      if (!Update.begin(UPDATE_SIZE_UNKNOWN)) {
        Update.printError(Serial);
      }
      break;

    case UPLOAD_FILE_WRITE:
      if (Update.write(upload.buf, upload.currentSize) != upload.currentSize) {
        Update.printError(Serial);
      }
      break;

    case UPLOAD_FILE_END:
      if (Update.end(true)) {
        Serial.printf("[ota] web upload OK: %u bytes\n", upload.totalSize);
      } else {
        otaInProgress = false;
        setLed(false);
        Update.printError(Serial);
      }
      break;

    case UPLOAD_FILE_ABORTED:
      otaInProgress = false;
      setLed(false);
      Update.end();
      Serial.println("[ota] web upload aborted");
      break;

    default:
      break;
  }
}

// =============================================================================
// REST API & web routes
//
//   GET  /              Main control UI
//   POST /api/auth/token Exchange API_KEY for JWT
//   GET  /api/status    JSON device state (polled by UI every 2s)
//   POST /api/trigger   Start garage pulse
//   POST /api/relay     Body: {"enabled": true|false}
//   GET  /update        Firmware upload form
//   POST /update        Multipart .bin upload (handleUpdateUpload)
//
// Protected routes require Authorization: Bearer <JWT>.
// POST /api/auth/token accepts Authorization: Bearer <API_KEY>.
// GET / and GET /update serve HTML without auth (API key entered in the browser).
// =============================================================================

static void handleAuthToken() {
  if (!checkApiKey()) {
    sendUnauthorized();
    return;
  }

  time_t now = time(nullptr);
  if (!jwtClockReady(now)) {
    server.send(503, "application/json", "{\"error\":\"Clock not synced\"}");
    return;
  }

  String jwt;
  if (!jwtCreate(jwt, JWT_SECRET, now, JWT_EXPIRY_SEC)) {
    server.send(500, "application/json", "{\"error\":\"Token creation failed\"}");
    return;
  }

  JsonDocument doc;
  doc["token"] = jwt;
  doc["expires_in"] = JWT_EXPIRY_SEC;

  String out;
  serializeJson(doc, out);
  server.send(200, "application/json", out);
}

static void handleRoot() {
  server.send_P(200, "text/html", INDEX_HTML);
}

static void handleStatus() {
  if (!checkAuth()) {
    sendUnauthorized();
    return;
  }

  doorState = readDoorSensor();
  unsigned long now = millis();
  bool cooldown = !relayBusy
                  && (now - lastTriggerMs < COOLDOWN_MS)
                  && lastTriggerMs > 0;

  JsonDocument doc;
  doc["name"] = DEVICE_NAME;
  doc["door"] = doorStateStr(doorState);
  doc["busy"] = relayBusy;
  doc["cooldown"] = cooldown;
  doc["ssid"] = WiFi.SSID();
  doc["rssi"] = WiFi.RSSI();
  doc["uptime"] = millis() / 1000;
  doc["chip"] = "ESP32-C6";
  doc["version"] = FIRMWARE_VERSION;
  doc["relay_pin"] = PIN_RELAY;
  doc["relay_enabled"] = relayOutputEnabled;

  String out;
  serializeJson(doc, out);
  server.send(200, "application/json", out);
}

static void handleTrigger() {
  if (!checkAuth()) {
    sendUnauthorized();
    return;
  }

  bool ok = triggerGarageDoor("web");
  JsonDocument doc;
  doc["ok"] = ok;
  if (!ok) {
    doc["message"] = !relayOutputEnabled ? "Relay output disabled"
                     : relayBusy ? "Relay busy" : "Cooldown active";
  }

  String out;
  serializeJson(doc, out);
  server.send(ok ? 200 : 429, "application/json", out);
}

static void handleRelaySet() {
  if (!checkAuth()) {
    sendUnauthorized();
    return;
  }

  if (relayBusy || otaInProgress) {
    JsonDocument doc;
    doc["ok"] = false;
    doc["message"] = "Relay busy";
    doc["relay_enabled"] = relayOutputEnabled;
    String out;
    serializeJson(doc, out);
    server.send(429, "application/json", out);
    return;
  }

  JsonDocument body;
  if (deserializeJson(body, server.arg("plain"))) {
    server.send(400, "application/json", "{\"ok\":false,\"message\":\"Invalid JSON\"}");
    return;
  }

  if (!body["enabled"].is<bool>()) {
    server.send(400, "application/json", "{\"ok\":false,\"message\":\"Missing enabled field\"}");
    return;
  }

  relayOutputEnabled = body["enabled"].as<bool>();
  applyRelayOutputState();
  Serial.printf("[relay] output %s\n", relayOutputEnabled ? "enabled" : "disabled");

  JsonDocument doc;
  doc["ok"] = true;
  doc["relay_enabled"] = relayOutputEnabled;

  String out;
  serializeJson(doc, out);
  server.send(200, "application/json", out);
}

static void handleNotFound() {
  server.send(404, "text/plain", "Not found");
}

// =============================================================================
// Physical button (50 ms debounce, active LOW)
// =============================================================================

static void handlePhysicalButton() {
  static bool lastState = HIGH;
  static unsigned long lastChange = 0;
  bool reading = digitalRead(PIN_BUTTON);

  if (reading != lastState && millis() - lastChange > 50) {
    lastChange = millis();
    lastState = reading;
    if (reading == LOW) {
      triggerGarageDoor("button");
    }
  }
}

// =============================================================================
// Arduino entry points
// =============================================================================

void setup() {
  // Force relay OFF before any lengthy init (WiFi can take seconds)
  initRelayGpioEarly();

  Serial.begin(115200);
  delay(100);
  Serial.println();
  Serial.println("=== ESP32-C6 Garage Door Controller ===");

  pinMode(PIN_STATUS_LED, OUTPUT);
  pinMode(PIN_BUTTON, INPUT_PULLUP);
  applyRelayOutputState();
  setLed(false);

#if PIN_DOOR_SENSOR >= 0
  pinMode(PIN_DOOR_SENSOR, INPUT_PULLUP);
  Serial.printf("Door sensor on GPIO%d\n", PIN_DOOR_SENSOR);
#endif

  Serial.printf("Relay GPIO%d, LED GPIO%d, Button GPIO%d\n",
                PIN_RELAY, PIN_STATUS_LED, PIN_BUTTON);

  WiFiManager wm;
  wm.setConfigPortalTimeout(180);
  wm.setConnectTimeout(30);
  wm.autoConnect(WIFI_AP_NAME);

  if (WiFi.status() != WL_CONNECTED) {
    Serial.println("WiFi failed — restarting in 5s");
    delay(5000);
    ESP.restart();
  }

  Serial.print("Connected: ");
  Serial.println(WiFi.localIP());

  if (MDNS.begin(MDNS_HOSTNAME)) {
    Serial.printf("mDNS: http://%s.local\n", MDNS_HOSTNAME);
  }

  syncNetworkTime();

  server.on("/", HTTP_GET, handleRoot);
  server.on("/api/auth/token", HTTP_POST, handleAuthToken);
  server.on("/api/status", HTTP_GET, handleStatus);
  server.on("/api/trigger", HTTP_POST, handleTrigger);
  server.on("/api/relay", HTTP_POST, handleRelaySet);
  server.on("/update", HTTP_GET, handleUpdateForm);
  server.on("/update", HTTP_POST, handleUpdateDone, handleUpdateUpload);
  server.onNotFound(handleNotFound);
  server.begin();

  setupArduinoOta();

  Serial.println("Web server started");
  Serial.printf("Open http://%s/\n", WiFi.localIP().toString().c_str());
  Serial.printf("OTA: pio run -e esp32-c6-devkitc-1-ota -t upload\n");

  // Visual confirmation that setup completed
  for (int i = 0; i < 3; i++) {
    setLed(true);
    delay(100);
    setLed(false);
    delay(100);
  }
}

void loop() {
  ArduinoOTA.handle();
  server.handleClient();
  updateRelayPulse();      // End pulse after PULSE_MS
  handlePhysicalButton();
  doorState = readDoorSensor();
}
