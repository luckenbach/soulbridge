// Bluetooth LE receipt printer: phones upload a 1-bit bitmap (or text) over the
// board's Wi-Fi, and a print task streams it as ESC/POS to the printer, connecting
// only for the job. Tested with the Munbyn IMP001 (58 mm, 384 dots).
//
// Printer quirks this works around:
// - it holds back pure feeds (LF runs, ESC d n) at the end of a job until the next
//   one arrives, so jobs end with printed blank lines (" \n") to clear the tear bar;
// - one GS v 0 per image: several raster commands leave a faint seam between them.
#include "printer.h"
#if SOULBRIDGE_PRINTER
#include <NimBLEDevice.h>
#include <Preferences.h>
#include <esp_heap_caps.h>

namespace printer {
namespace {

const NimBLEUUID SVC("18f0"), WRITE_CHR("2af1");
const int DOTS = 384;            // 58 mm head at 8 dots/mm
const int MAX_ROWS = 2000;       // 25 cm of paper, 96 KB
const size_t MAX_TEXT = 4096;
const uint32_t GAP_MS = 8;       // between BLE writes, so the printer's buffer keeps up
const uint32_t HOLD_MS = 2000;   // stay connected while it prints what's buffered
const char TRAILER[] = " \n \n \n \n \n \n";  // feed past the tear bar (see above)

// One upload / print job: ESC/POS bytes, built in place as the body arrives.
struct Job {
  size_t len, fill;  // total bytes; bytes filled so far
  size_t bodyAt;     // offset where the request body goes
  uint8_t data[];
};

QueueHandle_t jobs;
NimBLEClient* client = nullptr;
portMUX_TYPE lock = portMUX_INITIALIZER_UNLOCKED;
char state[16] = "idle", msg[96] = "", addr[18] = "";
uint32_t printed = 0, lastMs = 0;
// Bytes of an aborted job the printer still expects: it stays mid-command (e.g.
// mid-raster) and would swallow the next job as the rest of it. Paid off with
// zeros (white dots; NUL outside a raster) before the next job.
size_t owed = 0;

void setState(const char* s, const char* m = "") {
  portENTER_CRITICAL(&lock);
  snprintf(state, sizeof state, "%s", s);
  snprintf(msg, sizeof msg, "%s", m);
  portEXIT_CRITICAL(&lock);
  Serial.printf("printer: %s %s\n", s, m);
}

Job* newJob(size_t len) {
  const size_t n = sizeof(Job) + len;
  void* p = heap_caps_malloc(n, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
  if (!p) p = malloc(n);
  if (!p) return nullptr;
  Job* j = (Job*)p;
  j->len = len; j->fill = 0; j->bodyAt = 0;
  return j;
}

// Find a printer advertising the 18F0 service; remember the strongest.
bool scanForPrinter() {
  setState("scanning", "looking for a Bluetooth printer");
  NimBLEScan* s = NimBLEDevice::getScan();
  s->setActiveScan(true);
  NimBLEScanResults r = s->getResults(5000, false);
  int best = -1, bestRssi = -999;
  for (int i = 0; i < r.getCount(); ++i) {
    const NimBLEAdvertisedDevice* d = r.getDevice(i);
    if (d->isAdvertisingService(SVC) && d->getRSSI() > bestRssi) { best = i; bestRssi = d->getRSSI(); }
  }
  if (best < 0) { s->clearResults(); return false; }
  const NimBLEAdvertisedDevice* d = r.getDevice(best);
  portENTER_CRITICAL(&lock);
  snprintf(addr, sizeof addr, "%s", d->getAddress().toString().c_str());
  portEXIT_CRITICAL(&lock);
  Preferences p;
  p.begin("printer", false);
  p.putString("addr", addr);
  p.putUChar("type", d->getAddress().getType());
  p.end();
  Serial.printf("printer: found \"%s\" %s at %d dBm\n", d->getName().c_str(), addr, bestRssi);
  s->clearResults();
  return true;
}

bool connect() {
  if (client->isConnected()) return true;
  if (!addr[0] && !scanForPrinter()) { setState("error", "no printer found; is it on and awake?"); return false; }
  setState("connecting", addr);
  Preferences p;
  p.begin("printer", true);
  const uint8_t type = p.getUChar("type", BLE_ADDR_PUBLIC);
  p.end();
  if (client->connect(NimBLEAddress(std::string(addr), type))) return true;
  setState("error", "printer not reachable; is it on and awake?");
  return false;
}

void run(Job* j) {
  if (!connect()) return;
  NimBLERemoteService* svc = client->getService(SVC);
  NimBLERemoteCharacteristic* chr = svc ? svc->getCharacteristic(WRITE_CHR) : nullptr;
  if (!chr) { setState("error", "that device has no 18F0/2AF1 print service"); client->disconnect(); return; }
  const size_t chunk = client->getMTU() - 3;
  if (owed) {
    static const uint8_t zeros[244] = {};
    Serial.printf("printer: paying off %u bytes of the last aborted job\n", (unsigned)owed);
    while (owed && client->isConnected()) {
      const size_t n = min(owed, min(chunk, sizeof zeros));
      if (chr->writeValue(zeros, n, false)) { owed -= n; delay(GAP_MS); } else delay(25);
    }
    if (owed) { setState("error", "connection lost while clearing the last job"); client->disconnect(); return; }
  }
  setState("printing");
  const uint32_t t0 = millis();
  uint32_t retries = 0;
  for (size_t i = 0; i < j->len;) {
    if (chr->writeValue(j->data + i, min(chunk, j->len - i), false)) {
      i += chunk;
      delay(GAP_MS);
      continue;
    }
    // Refused: usually NimBLE's send buffers are full (Wi-Fi shares the radio, so
    // BLE drains slower). Wait and retry the same chunk unless the link is gone.
    if (!client->isConnected() || ++retries > 200) {
      owed = j->len - i;
      setState("error", client->isConnected() ? "printer stopped accepting data" : "connection lost while printing");
      client->disconnect();
      return;
    }
    delay(25);
  }
  if (retries) Serial.printf("printer: %lu write retries\n", (unsigned long)retries);
  const uint32_t ms = millis() - t0;
  delay(HOLD_MS);
  client->disconnect();  // free the radio for SoulBridge between jobs
  portENTER_CRITICAL(&lock);
  ++printed; lastMs = ms;
  portEXIT_CRITICAL(&lock);
  char m[48];
  snprintf(m, sizeof m, "sent %u bytes in %lu ms", (unsigned)j->len, (unsigned long)ms);
  setState("idle", m);
}

void task(void*) {
  for (Job* j; xQueueReceive(jobs, &j, portMAX_DELAY) == pdTRUE;) {
    run(j);
    free(j);
  }
}

void json(AsyncWebServerRequest* r, int code, const char* body) { r->send(code, "application/json", body); }

// Request body -> Job in _tempObject (freed by the request unless queued).
void onImageBody(AsyncWebServerRequest* r, uint8_t* data, size_t len, size_t index, size_t total) {
  if (index == 0) {
    const int w = r->hasParam("w") ? r->getParam("w")->value().toInt() : 0;
    const int h = r->hasParam("h") ? r->getParam("h")->value().toInt() : 0;
    if (w <= 0 || w > DOTS || w % 8 || h <= 0 || h > MAX_ROWS || total != (size_t)(w / 8) * h) return;
    const uint8_t head[] = {0x1b, '@', 0x1d, 'v', '0', 0, (uint8_t)(w / 8), (uint8_t)(w / 8 >> 8), (uint8_t)h, (uint8_t)(h >> 8)};
    Job* j = newJob(sizeof head + total + sizeof TRAILER - 1);
    if (!j) return;
    memcpy(j->data, head, sizeof head);
    memcpy(j->data + sizeof head + total, TRAILER, sizeof TRAILER - 1);
    j->bodyAt = sizeof head;
    j->fill = sizeof head + sizeof TRAILER - 1;
    r->_tempObject = j;
  }
  Job* j = (Job*)r->_tempObject;
  if (!j || j->bodyAt + index + len > j->len) return;
  memcpy(j->data + j->bodyAt + index, data, len);
  j->fill += len;
}

void onTextBody(AsyncWebServerRequest* r, uint8_t* data, size_t len, size_t index, size_t total) {
  if (index == 0) {
    if (total == 0 || total > MAX_TEXT) return;
    Job* j = newJob(2 + total + 1 + sizeof TRAILER - 1);
    if (!j) return;
    j->data[0] = 0x1b; j->data[1] = '@';
    j->data[2 + total] = '\n';
    memcpy(j->data + 3 + total, TRAILER, sizeof TRAILER - 1);
    j->bodyAt = 2;
    j->fill = 3 + sizeof TRAILER - 1;
    r->_tempObject = j;
  }
  Job* j = (Job*)r->_tempObject;
  if (!j || j->bodyAt + index + len > j->len) return;
  for (size_t i = 0; i < len; ++i)  // the printer's code page is ASCII-safe only
    j->data[j->bodyAt + index + i] = (data[i] == '\n' || (data[i] >= 0x20 && data[i] < 0x7f)) ? data[i] : '?';
  j->fill += len;
}

void submit(AsyncWebServerRequest* r) {
  Job* j = (Job*)r->_tempObject;
  if (!j || j->fill != j->len) { json(r, 400, "{\"ok\":false,\"msg\":\"bad or incomplete upload\"}"); return; }
  if (xQueueSend(jobs, &j, 0) != pdTRUE) { json(r, 409, "{\"ok\":false,\"msg\":\"printer busy\"}"); return; }
  r->_tempObject = nullptr;  // the print task owns it now
  Serial.printf("http: print job %u bytes from %s\n", (unsigned)j->len, r->client()->remoteIP().toString().c_str());
  json(r, 200, "{\"ok\":true}");
}

void serveStatus(AsyncWebServerRequest* r) {
  char out[256];
  const unsigned queued = uxQueueMessagesWaiting(jobs);
  portENTER_CRITICAL(&lock);
  snprintf(out, sizeof out, "{\"state\":\"%s\",\"msg\":\"%s\",\"printer\":\"%s\",\"printed\":%lu,\"lastMs\":%lu,\"queued\":%u}",
           state, msg, addr, (unsigned long)printed, (unsigned long)lastMs, queued);
  portEXIT_CRITICAL(&lock);
  json(r, 200, out);
}

const char Page[] PROGMEM = R"HTML(<!doctype html><html><head><meta charset="utf-8">
<meta name="viewport" content="width=device-width,initial-scale=1"><title>SoulBridge printer</title><style>
:root{color-scheme:light dark;--bg:#fff;--fg:#111;--mu:#666;--ln:#ddd;--ac:#7a3cff}
@media(prefers-color-scheme:dark){:root{--bg:#121214;--fg:#eee;--mu:#999;--ln:#333;--ac:#a98bff}}
body{background:var(--bg);color:var(--fg);font:15px system-ui,sans-serif;margin:0;padding:16px;max-width:640px}
h1{font-size:20px;margin:0 0 4px}p{color:var(--mu);margin:4px 0 12px}label{display:block;margin:10px 0 4px;color:var(--mu)}
button{font:inherit;padding:10px 14px;border-radius:8px;border:1px solid var(--ac);background:none;color:var(--ac);margin:8px 8px 8px 0}
button.d{background:var(--ac);color:var(--bg)}button:disabled{opacity:.4}textarea,select,input{font:inherit;width:100%;box-sizing:border-box}
textarea{min-height:5em;padding:8px;border-radius:8px;border:1px solid var(--ln);background:var(--bg);color:var(--fg)}
canvas{display:block;width:100%;max-width:384px;image-rendering:pixelated;background:#fff;border:1px solid var(--ln);margin:8px 0}
.row{display:flex;gap:12px}.row>div{flex:1}#st{min-height:1.4em}</style></head><body>
<h1>SoulBridge printer</h1><p id="st">Loading…</p>
<h3>Image</h3><input type="file" id="f" accept="image/*">
<div class="row"><div><label>Size</label><select id="sz"><option value="384">Full width (48 mm)</option><option value="192">Half width (24 mm)</option></select></div>
<div><label>Brightness</label><input type="range" id="g" min="0.6" max="2.6" step="0.1" value="1.5"></div></div>
<canvas id="c" width="384" height="1"></canvas><button class="d" id="pi" disabled>Print image</button>
<h3>Text</h3><textarea id="t" placeholder="Text to print (plain ASCII)"></textarea><button class="d" id="pt">Print text</button>
<button id="fg">Forget printer</button><p><a href="/">Back to SoulBridge</a></p><script>
const $=id=>document.getElementById(id),W=384;let img=null,bits=null,h=0;
// Grayscale, stretch contrast, lift mid-tones (gamma), then Atkinson dither:
// it keeps solids solid and mid-tones open, which suits thermal paper.
function render(){if(!img)return;const w=+$('sz').value,s=w/img.width;h=Math.max(1,Math.round(img.height*s));
const c=$('c');c.width=W;c.height=h;const x=c.getContext('2d');x.fillStyle='#fff';x.fillRect(0,0,W,h);x.drawImage(img,(W-w)/2,0,w,h);
const d=x.getImageData(0,0,W,h),p=d.data,g=new Float32Array(W*h);let lo=255,hi=0;
for(let i=0;i<W*h;i++){const v=.299*p[4*i]+.587*p[4*i+1]+.114*p[4*i+2];g[i]=v;if(v<lo)lo=v;if(v>hi)hi=v}
const k=1/+$('g').value,sp=Math.max(1,hi-lo);for(let i=0;i<W*h;i++)g[i]=255*Math.pow(Math.min(1,Math.max(0,(g[i]-lo)/sp)),k);
bits=new Uint8Array(W/8*h);for(let y=0;y<h;y++)for(let xx=0;xx<W;xx++){const i=y*W+xx,o=g[i],n=o<128?0:255,e=(o-n)/8;
if(!n)bits[y*W/8+(xx>>3)]|=128>>(xx&7);for(const[dx,dy]of[[1,0],[2,0],[-1,1],[0,1],[1,1],[0,2]]){const X=xx+dx,Y=y+dy;if(X>=0&&X<W&&Y<h)g[Y*W+X]+=e}
const q=4*i;p[q]=p[q+1]=p[q+2]=n;p[q+3]=255}x.putImageData(d,0,0);$('pi').disabled=false}
$('f').onchange=()=>{const u=URL.createObjectURL($('f').files[0]);const i=new Image();i.onload=()=>{img=i;render()};i.src=u};
$('sz').onchange=$('g').oninput=render;
async function send(url,body){$('st').textContent='Sending…';const r=await fetch(url,{method:'POST',body});const j=await r.json().catch(()=>({}));
$('st').textContent=r.ok?'Queued.':'Failed: '+(j.msg||r.status);setTimeout(load,400)}
$('pi').onclick=()=>bits&&send(`/print/image?w=${W}&h=${h}`,bits);
$('pt').onclick=()=>$('t').value&&send('/print/text',$('t').value);
$('fg').onclick=async()=>{if(confirm('Forget the saved printer? The next print looks for one again.')){await fetch('/print/forget',{method:'POST'});load()}};
async function load(){try{const s=await(await fetch('/print/status',{cache:'no-store'})).json();
$('st').textContent=`Printer ${s.printer||'not found yet'} · ${s.state}${s.msg?' · '+s.msg:''} · ${s.printed} printed`}catch(_){$('st').textContent='Board not reachable.'}}
load();setInterval(load,1500)</script></body></html>)HTML";

}  // namespace

void begin() {
  NimBLEDevice::init("SoulBridge");
  client = NimBLEDevice::createClient();
  client->setConnectTimeout(10 * 1000);
  Preferences p;
  p.begin("printer", true);
  snprintf(addr, sizeof addr, "%s", p.getString("addr", "").c_str());
  p.end();
  jobs = xQueueCreate(1, sizeof(Job*));
  xTaskCreatePinnedToCore(task, "printer", 6144, nullptr, 1, nullptr, 0);
  Serial.printf("printer: BLE up; saved printer %s\n", addr[0] ? addr : "(none, will scan)");
}

void addRoutes(AsyncWebServer& server) {
  // Sub-paths first: server.on("/print") also matches "/print/...".
  server.on("/print/status", HTTP_GET, serveStatus);
  server.on("/print/image", HTTP_POST, submit, nullptr, onImageBody);
  server.on("/print/text", HTTP_POST, submit, nullptr, onTextBody);
  server.on("/print/forget", HTTP_POST, [](AsyncWebServerRequest* r) {
    Preferences p;
    p.begin("printer", false);
    p.clear();
    p.end();
    portENTER_CRITICAL(&lock);
    addr[0] = 0;
    portEXIT_CRITICAL(&lock);
    json(r, 200, "{\"ok\":true}");
  });
  server.on("/print", HTTP_GET, [](AsyncWebServerRequest* r) {
    AsyncWebServerResponse* res = r->beginResponse(200, "text/html", Page); res->addHeader("Cache-Control", "no-store"); r->send(res); });
}

}  // namespace printer
#endif
