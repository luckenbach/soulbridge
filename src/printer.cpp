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
const int MAX_COPIES = 9;
const size_t MAX_TEXT = 4096;
const uint32_t GAP_MS = 8;       // between BLE writes, so the printer's buffer keeps up
const uint32_t HOLD_MS = 2000;   // stay connected while it prints what's buffered
const char TRAILER[] = " \n \n \n \n \n \n";  // feed past the tear bar (see above)

// One upload / print job: ESC/POS bytes, built in place as the body arrives.
struct Job {
  size_t len, fill;  // total bytes; bytes filled so far
  size_t bodyAt;     // offset where the request body goes
  size_t block;      // bytes per copy (images); copies after the first are filled on submit
  uint8_t copies;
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
  j->len = len; j->fill = 0; j->bodyAt = 0; j->block = 0; j->copies = 1;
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
    const int n = r->hasParam("copies") ? constrain(r->getParam("copies")->value().toInt(), 1, MAX_COPIES) : 1;
    if (w <= 0 || w > DOTS || w % 8 || h <= 0 || h > MAX_ROWS || total != (size_t)(w / 8) * h) return;
    // ESC @, then per copy: GS v 0 raster + blank lines (a tear gap; the last clears the bar).
    const uint8_t raster[] = {0x1d, 'v', '0', 0, (uint8_t)(w / 8), (uint8_t)(w / 8 >> 8), (uint8_t)h, (uint8_t)(h >> 8)};
    const size_t block = sizeof raster + total + sizeof TRAILER - 1;
    Job* j = newJob(2 + n * block);
    if (!j) return;
    j->data[0] = 0x1b; j->data[1] = '@';
    memcpy(j->data + 2, raster, sizeof raster);
    memcpy(j->data + 2 + sizeof raster + total, TRAILER, sizeof TRAILER - 1);
    j->bodyAt = 2 + sizeof raster;
    j->block = block; j->copies = n;
    j->fill = 2 + sizeof raster + sizeof TRAILER - 1 + (n - 1) * block;  // the copies are filled on submit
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
  for (uint8_t c = 1; c < j->copies; ++c) memcpy(j->data + 2 + c * j->block, j->data + 2, j->block);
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
input[type=text],input[type=number],textarea,select{padding:8px;border-radius:8px;border:1px solid var(--ln);background:var(--bg);color:var(--fg)}
textarea{min-height:4em}input[type=checkbox]{width:auto}
canvas{display:block;width:100%;max-width:384px;image-rendering:pixelated;background:#fff;border:1px solid var(--ln);margin:8px 0}
.row{display:flex;gap:12px}.row>div{flex:1}#st{min-height:1.4em}.cols label{display:inline-block;margin:4px 10px 4px 0;color:var(--fg)}
#arts{display:grid;grid-template-columns:repeat(3,1fr);gap:6px}#arts img{width:100%;border-radius:6px;border:2px solid transparent;cursor:pointer}
#arts img.on{border-color:var(--ac)}section{border-top:1px solid var(--ln);margin-top:14px}</style></head><body>
<h1>SoulBridge printer</h1><p id="st">Loading…</p>
<section><h3>Token maker</h3>
<div class="row"><div><label>Name</label><input type="text" id="tn" value="Goblin" maxlength="24"></div>
<div style="flex:0 0 30%"><label>Power / toughness</label><input type="text" id="tpt" value="1/1" maxlength="7"></div></div>
<label>Type line</label><input type="text" id="tty" value="Token Creature — Goblin" maxlength="40">
<label>Colors</label><div class="cols" id="tco"></div>
<label>Abilities</label><textarea id="tab" placeholder="e.g. Flying, haste"></textarea>
<div class="row"><div><label>Art</label><select id="tart"><option value="">Blank box (draw your own)</option><option value="s">Art from Scryfall</option></select></div>
<div style="flex:0 0 30%"><label>Copies</label><input type="number" id="tcp" min="1" max="9" value="1"></div></div>
<div id="artbox" hidden><button id="tfind">Find art for this name</button><div id="arts"></div><p id="artmsg"></p></div>
<canvas id="tc" width="384" height="537"></canvas><button class="d" id="tp">Print token</button></section>
<section><h3>Image</h3><input type="file" id="f" accept="image/*">
<div class="row"><div><label>Size</label><select id="sz"><option value="384">Full width (48 mm)</option><option value="192">Half width (24 mm)</option></select></div>
<div><label>Brightness</label><input type="range" id="g" min="0.6" max="2.6" step="0.1" value="1.5"></div></div>
<canvas id="c" width="384" height="1"></canvas><button class="d" id="pi" disabled>Print image</button></section>
<section><h3>Text</h3><textarea id="t" placeholder="Text to print (plain ASCII)"></textarea><button class="d" id="pt">Print text</button></section>
<button id="fg">Forget printer</button><p><a href="/">Back to SoulBridge</a></p>
<p style="font-size:12px">Card art found through Scryfall is fetched by your phone and stays there. SoulBridge is unofficial Fan Content
permitted under the Fan Content Policy, not approved or endorsed by Wizards. Portions of the materials used are property of Wizards
of the Coast. ©Wizards of the Coast LLC.</p><script>
const $=id=>document.getElementById(id),W=384;let img=null,bits=null,h=0,art=null;
// Grayscale, stretch contrast, lift mid-tones (gamma), then Atkinson dither a
// region in place: it keeps solids solid and mid-tones open, which suits thermal paper.
function dither(x,X0,Y0,w,hh,gam){const d=x.getImageData(X0,Y0,w,hh),p=d.data,g=new Float32Array(w*hh);let lo=255,hi=0;
for(let i=0;i<w*hh;i++){const v=.299*p[4*i]+.587*p[4*i+1]+.114*p[4*i+2];g[i]=v;if(v<lo)lo=v;if(v>hi)hi=v}
const k=1/gam,sp=Math.max(1,hi-lo);for(let i=0;i<w*hh;i++)g[i]=255*Math.pow(Math.min(1,Math.max(0,(g[i]-lo)/sp)),k);
for(let y=0;y<hh;y++)for(let xx=0;xx<w;xx++){const i=y*w+xx,o=g[i],n=o<128?0:255,e=(o-n)/8;
for(const[dx,dy]of[[1,0],[2,0],[-1,1],[0,1],[1,1],[0,2]]){const X=xx+dx,Y=y+dy;if(X>=0&&X<w&&Y<hh)g[Y*w+X]+=e}
const q=4*i;p[q]=p[q+1]=p[q+2]=n;p[q+3]=255}x.putImageData(d,X0,Y0)}
// Canvas -> packed 1-bit rows (MSB = left dot, 1 = black), thresholding text edges.
function pack(c){const x=c.getContext('2d'),d=x.getImageData(0,0,W,c.height).data,b=new Uint8Array(W/8*c.height);
for(let i=0;i<W*c.height;i++)if(d[4*i]+d[4*i+1]+d[4*i+2]<384)b[i>>3]|=128>>(i&7);return b}
function render(){if(!img)return;const w=+$('sz').value,s=w/img.width;h=Math.max(1,Math.round(img.height*s));
const c=$('c');c.width=W;c.height=h;const x=c.getContext('2d');x.fillStyle='#fff';x.fillRect(0,0,W,h);x.drawImage(img,(W-w)/2,0,w,h);
dither(x,0,0,W,h,+$('g').value);bits=pack(c);$('pi').disabled=false}
$('f').onchange=()=>{const u=URL.createObjectURL($('f').files[0]);const i=new Image();i.onload=()=>{img=i;render()};i.src=u};
$('sz').onchange=$('g').oninput=render;
// ---- token maker: a card-shaped token, 63 x 88 mm proportions at 384 dots wide
const CO={W:'White',U:'Blue',B:'Black',R:'Red',G:'Green'};
$('tco').innerHTML=Object.keys(CO).map(k=>`<label><input type="checkbox" value="${k}"> ${CO[k]}</label>`).join('');
function wrap(x,t,w){const out=[];for(const para of t.split('\n')){let l='';for(const word of para.split(' ')){const tr=l?l+' '+word:word;
if(x.measureText(tr).width>w&&l){out.push(l);l=word}else l=tr}out.push(l)}return out}
function fit(x,t,w,px,wt){let s=px;do{x.font=`${wt} ${s}px system-ui,sans-serif`;s--}while(x.measureText(t).width>w&&s>10)}
function box(x,X,Y,w,hh,r,fill){x.beginPath();x.roundRect(X,Y,w,hh,r);if(fill){x.fillStyle='#fff';x.fill()}x.stroke()}
function card(){const c=$('tc'),x=c.getContext('2d'),H=c.height;x.fillStyle='#fff';x.fillRect(0,0,W,H);
const AY=68,AH=236;if(art){const s=Math.max(352/art.width,AH/art.height),w=art.width*s,hh=art.height*s;
x.save();x.beginPath();x.rect(16,AY,352,AH);x.clip();x.drawImage(art,16+(352-w)/2,AY+(AH-hh)/2,w,hh);x.restore();dither(x,16,AY,352,AH,1.5)}
x.strokeStyle='#000';x.fillStyle='#000';x.lineWidth=6;box(x,3,3,W-6,H-6,18);x.lineWidth=3;
box(x,12,14,W-24,46,10,1);box(x,16,AY,352,AH,4);box(x,12,312,W-24,40,10,1);box(x,16,360,352,148,4);
const cols=[...$('tco').querySelectorAll('input:checked')].map(i=>i.value);let cx=W-30;x.fillStyle='#000';
for(const k of cols.reverse()){x.beginPath();x.arc(cx,37,16,0,7);x.stroke();x.font='bold 21px system-ui,sans-serif';x.textAlign='center';x.fillText(k,cx,44);cx-=36}
x.textAlign='left';fit(x,$('tn').value||'Token',cx-12,26,'bold');x.fillText($('tn').value||'Token',24,46);
fit(x,$('tty').value,W-48,19,'bold');x.fillText($('tty').value,24,339);
// Short abilities (a keyword or two) print big and bold; longer text shrinks to fit the box.
const ab=$('tab').value.trim();if(ab){const big=ab.length<=28&&!ab.includes('\n'),wt=big?'bold ':'';let px=big?32:22,ls;
do{x.font=`${wt}${px}px system-ui,sans-serif`;ls=wrap(x,ab,322);px--}while((ls.length*px*1.25>128||(big&&ls.length>2))&&px>11);
const lh=(px+1)*1.25,y0=ls.length===1?440:378+lh*.8;x.textAlign=ls.length===1?'center':'left';
ls.forEach((l,i)=>x.fillText(l,ls.length===1?W/2:30,y0+i*lh));x.textAlign='left'}
const pt=$('tpt').value.trim();if(pt){x.lineWidth=3;box(x,276,486,92,38,10,1);x.font='bold 26px system-ui,sans-serif';x.textAlign='center';x.fillStyle='#000';x.fillText(pt,322,514);x.textAlign='left'}
x.font='11px system-ui,sans-serif';x.fillText('SoulBridge token',22,H-15)}
for(const id of['tn','tty','tab','tpt'])$(id).oninput=card;$('tco').onchange=card;
$('tart').onchange=()=>{$('artbox').hidden=!$('tart').value;if(!$('tart').value){art=null;card()}};
// Art search runs on the phone, over its own internet (the board's Wi-Fi has none).
$('tfind').onclick=async()=>{const n=$('tn').value.trim();if(!n)return;$('artmsg').textContent='Searching Scryfall…';$('arts').innerHTML='';
try{const find=async q=>{const r=await fetch(`https://api.scryfall.com/cards/search?q=${encodeURIComponent(q)}&unique=art&order=released&dir=desc`);
const j=await r.json();if(r.status===404)return null;if(!r.ok)throw new Error(j.details||r.status);return j};
const j=await find(`t:token !"${n}"`)||await find(`t:token name:"${n}"`);if(!j)throw new Error(`no token named "${n}"`);const cs=j.data.slice(0,12);
$('arts').innerHTML=cs.map((c,i)=>{const u=(c.image_uris||c.card_faces?.[0]?.image_uris||{}).art_crop;return u?`<img data-i="${i}" src="${u}" alt="">`:''}).join('');
$('artmsg').textContent=`${j.total_cards} found. Tap one; it fills in the details too. Art © its artist and Wizards of the Coast.`;
$('arts').onclick=e=>{const t=e.target.closest('img');if(!t)return;const c=cs[+t.dataset.i],f=c.card_faces?.[0]||c;
$('arts').querySelectorAll('img').forEach(i=>i.classList.toggle('on',i===t));
$('tn').value=f.name||$('tn').value;$('tty').value=f.type_line||$('tty').value;$('tpt').value=f.power!=null?f.power+'/'+f.toughness:'';$('tab').value=(f.oracle_text||'').replace(/\s*\([^)]*\)/g,'');
$('tco').querySelectorAll('input').forEach(i=>i.checked=(c.colors||f.colors||[]).includes(i.value));
const a=new Image();a.crossOrigin='anonymous';a.onload=()=>{art=a;card()};a.onerror=()=>$('artmsg').textContent='Could not load that art.';a.src=t.src}}
catch(e){$('artmsg').textContent=/no token named/.test(e.message)?'Scryfall has '+e.message+'.':
'Could not reach Scryfall. Art search uses your phone\'s cellular data; if that is on, Scryfall may be busy, so try again in a minute.'}};
$('tp').onclick=()=>{card();const n=Math.min(9,Math.max(1,+$('tcp').value||1));send(`/print/image?w=${W}&h=${$('tc').height}&copies=${n}`,pack($('tc')))};
card();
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
