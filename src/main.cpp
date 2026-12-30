// SoulBridge: a phone browser joins Soul Dial rooms as a player.
// Adafruit HUZZAH32 runs a WPA2 soft AP + DNS/mDNS + one web page; the page
// talks WebSocket to this firmware, which drives the-gathering's Session over
// ESP-NOW on the same channel as the AP.
//
// Threading: AsyncTCP callbacks only enqueue messages. All Session/radio work
// happens in loop(), as the library requires.
#include <Arduino.h>
#include <WiFi.h>
#include <DNSServer.h>
#include <ESPmDNS.h>
#include <esp_netif.h>
#include <esp_mac.h>
#include <dhcpserver/dhcpserver.h>
#include <Preferences.h>
#include <AsyncTCP.h>
#include <ESPAsyncWebServer.h>
#include <OpenLifeCounterEspNow.h>
#include "ap_secret.h"   // generated at build time from $SOULBRIDGE_AP_PASS
#include "web_index.h"   // generated: gzipped web/index.html
#include "printer.h"     // Bluetooth receipt printer (SOULBRIDGE_PRINTER builds only)
using namespace OpenLifeCounter;

static const char* const DEFAULT_SSID = "SoulBridge";
// The board's Wi-Fi network. Player 1 can set its name and password (kept in
// NVS); the defaults are "SoulBridge" and the build's SOULBRIDGE_AP_PASS.
// apSsid is the name actually broadcast: ssidBase, or ssidBase-XXXX (the end of
// this board's MAC) when another network by that name was heard (pickSsid).
char ssidBase[33] = "SoulBridge", apPass[64] = SOULBRIDGE_AP_PASS, apSsid[33] = "SoulBridge";
bool ssidRenamed = false;
static const IPAddress AP_IP(192, 168, 4, 1);
static const char* const HOST_NAME = "soulbridge";  // http://soulbridge.local/ (mDNS) and http://soulbridge/ (DNS)

// One monotonic timeline for every session: a restored host continues the
// clock its saved image was written on (see restoreHostRoom).
uint32_t timeOffset = 0;
uint32_t vnow() { return millis() + timeOffset; }
EspNowRadio radio;
// One Session per player on this board ("virtual devices", each with its own
// sender id). Every browser that connects gets a slot of its own. Any slot can
// join a room; all of them share one radio, so they play in the same room.
// Only slot 0 hosts (host resume is kept for slot 0).
static const unsigned MaxSlots = 4;
Session* sessions[MaxSlots] = {};
Session* game = nullptr;   // the session a command/state build applies to
unsigned curSlot = 0;      // its slot
unsigned serialSlot = 0;   // slot the serial console acts as
void use(unsigned k) { curSlot = k; game = sessions[k]; }
AsyncWebServer server(80);
AsyncWebSocket ws("/ws");
DNSServer dns;
Preferences prefs;
char playerName[16] = "Phone";
char deckName[28] = "";
char slotName[MaxSlots][16] = {}, slotDeck[MaxSlots][28] = {}, slotToken[MaxSlots][24] = {};  // slots 1..3
char* nameOf(unsigned k) { return k ? slotName[k] : playerName; }
char* deckOf(unsigned k) { return k ? slotDeck[k] : deckName; }
bool coupleCommander = true;  // commander damage also lowers life (Soul Dial default)

// ---------------------------------------------------------------- web inbox
struct Inbox { uint32_t client, ip; uint8_t kind; char text[128]; };  // kind 0 connect (ip: its address), 1 disconnect, 2 text, 3 admin
QueueHandle_t inbox;
// Commands are refused with "busy" once only InboxReserve slots are left, so
// connect/disconnect events always fit (a lost disconnect could leave a dead
// browser as the main player; checkClients() also catches those).
static const unsigned InboxSize = 32, InboxReserve = 6;
// Browsers beyond MaxClients are told so and closed at connect; the library's
// own cleanup (which closes the OLDEST socket, often the main player) never runs.
static const unsigned MaxClients = 10;
uint32_t clients[MaxClients] = {};   // connected ws ids, oldest first
uint32_t slotClient[MaxSlots] = {};  // ws id acting as each slot's player; 0 = none
// The phone (its IP on our Wi-Fi) last seen playing each slot, and when. After a
// sleep a phone's tabs reconnect in any order; one without the slot's token still
// finds its phone's slot here, even before the tab holding the token is back.
IPAddress slotIp[MaxSlots]; uint32_t slotIpAt[MaxSlots] = {};
const uint32_t SlotIpKeepMs = 10 * 60 * 1000;
#define controller slotClient[0]
// The loop never holds an AsyncWebSocketClient*: the AsyncTCP task deletes a client
// when it disconnects. It uses the id-based ws calls (locked) and the IP kept here.
struct ClientInfo { uint32_t id; char token[24]; uint32_t fullSince, ip; } clientInfo[MaxClients] = {};
ClientInfo* infoOf(uint32_t id) { for (auto& c : clientInfo) if (c.id == id) return &c; return nullptr; }
char* tokenOf(unsigned k);
// A browser's other tabs (same token) share its seat, so opening the page twice never demotes one to a viewer.
int slotOfClient(uint32_t id) {
  for (unsigned k = 0; k < MaxSlots; ++k) if (slotClient[k] == id) return int(k);
  if (const ClientInfo* c = infoOf(id)) if (c->token[0]) for (unsigned k = 0; k < MaxSlots; ++k) if (!strcmp(c->token, tokenOf(k))) return int(k);
  return -1;
}
// The player's browser keeps a random token (localStorage) and sends it in
// "hello TOKEN": a phone that slept and reconnects reclaims the player role
// even before its old socket times out. Kept in NVS across reboots.
char controllerToken[24] = "";
char* tokenOf(unsigned k) { return k ? slotToken[k] : controllerToken; }
void saveSlot(unsigned k) {
  if (!k) { prefs.putString("ctl", controllerToken); return; }
  char key[8]; snprintf(key, sizeof key, "tok%u", k); prefs.putString(key, slotToken[k]);
  snprintf(key, sizeof key, "nm%u", k); prefs.putString(key, slotName[k]);
  snprintf(key, sizeof key, "dk%u", k); prefs.putString(key, slotDeck[k]);
}
void loadSlots() {
  for (unsigned k = 1; k < MaxSlots; ++k) {
    char key[8];
    snprintf(key, sizeof key, "tok%u", k); if (prefs.isKey(key)) snprintf(slotToken[k], 24, "%s", prefs.getString(key, "").c_str());
    snprintf(key, sizeof key, "nm%u", k); if (prefs.isKey(key)) snprintf(slotName[k], 16, "%s", prefs.getString(key, "").c_str());
    snprintf(key, sizeof key, "dk%u", k); if (prefs.isKey(key)) snprintf(slotDeck[k], 28, "%s", prefs.getString(key, "").c_str());
    if (!slotName[k][0]) snprintf(slotName[k], 16, "Player %u", k + 1);
  }
}
bool slotOnline(unsigned k) { for (auto id : clients) if (id && slotOfClient(id) == int(k)) return true; return false; }
// The slot (other than skip) that is in or joining a room, else -1.
int roomSlot(int skip = -1) {
  for (unsigned k = 0; k < MaxSlots; ++k) if (int(k) != skip && sessions[k]->active()) return int(k);
  return -1;
}

// --------------------------------------------------------- deferred actions
// Channel moves drop AP stations, so the UI gets a notice first and the move
// runs a moment later from loop().
enum Action : uint8_t { None, DoJoin, DoHost, DoScan, DoTune, DoWifi };
struct Pending { Action action = None; uint32_t at = 0; unsigned a = 0, b = 0, c = 0, slot = 0; } pending;
bool scanning = false; uint32_t scanStepAt = 0; uint8_t scanCh = 0, homeChannel = 1;
bool forcePush = true;
// Rooms seen recently, kept longer than the radio's 15 s lobby list so rooms
// found by a scan on other channels stay joinable while the phone reconnects.
struct Seen { bool used = false; uint16_t code = 0; uint32_t sender = 0; uint8_t seats = 0, ch = 1; bool inGame = false; uint32_t at = 0; } seen[8];
static const uint32_t SeenKeepMs = 90000;
// A join waits for a fresh beacon on the room's channel, then joins pinned to it.
struct JoinWait { bool on = false, moved = false; uint16_t code = 0; uint32_t sender = 0, since = 0, until = 0; unsigned slot = 0; } jw;
// Intentional (reviewed for Gitea #9): 4 KB per slot. The worst-case state is
// about 2.6 KB (4 seats, long escaped labels, every counter, 8 rooms), so a
// "right-sized" 2 KB buffer would overflow. If RAM is ever tight, keep a
// 32-bit hash per slot instead of the copy; don't shrink the buffer.
char lastState[MaxSlots][4096];
char note[96] = "";  // last notable event, shown in the UI

// ------------------------------------------------------------------ helpers
void logf(const char* fmt, ...) {
  char b[192]; va_list ap; va_start(ap, fmt); vsnprintf(b, sizeof b, fmt, ap); va_end(ap);
  Serial.println(b);
}
void setNote(const char* s) { snprintf(note, sizeof note, "%s", s); logf("note: %s", note); }

// JSON string escape for short ASCII labels.
// Intentional (reviewed for Gitea #12): bytes >= 128 are dropped, never escaped.
// Dropping every one means a UTF-8 sequence can't be cut in half, so the JSON
// stays valid; labels are ASCII by contract (cleanLabel/wifiLabel clean input,
// the Dial's font is ASCII). Don't add \u escapes here without changing both.
size_t jstr(char* out, size_t cap, const char* s, size_t max = 32) {
  size_t n = 0; if (cap < 3) return 0; out[n++] = '"';
  for (size_t i = 0; s && s[i] && i < max && n + 3 < cap; ++i) {
    char ch = s[i];
    if (ch == '"' || ch == '\\') { out[n++] = '\\'; out[n++] = ch; }
    else if ((uint8_t)ch >= 32 && (uint8_t)ch < 127) out[n++] = ch;
  }
  out[n++] = '"'; out[n] = 0; return n;
}

void sendRole(uint32_t id) {
  const int k = slotOfClient(id); char b[64];
  snprintf(b, sizeof b, "{\"t\":\"role\",\"ctl\":%s,\"slot\":%d}", k >= 0 ? "true" : "false", k);
  ws.text(id, b);
}
void sendRoles() { for (auto id : clients) if (id) sendRole(id); }
void reply(uint32_t id, bool ok, const char* cmd, const char* msg) {
  char b[256], m[160], c[48]; jstr(m, sizeof m, msg, 140); jstr(c, sizeof c, cmd, 40);
  snprintf(b, sizeof b, "{\"t\":\"r\",\"ok\":%s,\"cmd\":%s,\"msg\":%s}", ok ? "true" : "false", c, m);
  if (id) ws.text(id, b);
}
void broadcastMove(uint8_t ch, const char* why) {
  char b[200], w[120]; jstr(w, sizeof w, why, 110);
  snprintf(b, sizeof b, "{\"t\":\"move\",\"ch\":%u,\"why\":%s}", ch, w);
  ws.textAll(b); logf("move: channel %u (%s)", ch, why);
}

// SOULBRIDGE_NO_GATEWAY (default 1): the DHCP server offers no router and no
// DNS server, so phones keep cellular for the internet and use Wi-Fi only for
// 192.168.4.0/24 (the page). mDNS (soulbridge.local) needs neither.
#ifndef SOULBRIDGE_NO_GATEWAY
#define SOULBRIDGE_NO_GATEWAY 1
#endif
void dhcpNoGateway() {
#if SOULBRIDGE_NO_GATEWAY
  esp_netif_t* n = WiFi.AP.netif(); if (!n) return;
  dhcps_offer_t offer = 0;  // neither OFFER_ROUTER nor OFFER_DNS
  esp_netif_dhcps_stop(n);
  const esp_err_t a = esp_netif_dhcps_option(n, ESP_NETIF_OP_SET, ESP_NETIF_ROUTER_SOLICITATION_ADDRESS, &offer, sizeof offer);
  const esp_err_t b = esp_netif_dhcps_option(n, ESP_NETIF_OP_SET, ESP_NETIF_DOMAIN_NAME_SERVER, &offer, sizeof offer);
  const esp_err_t c = esp_netif_dhcps_start(n);
  if (a || b || c) Serial.printf("dhcp: no-gateway setup failed (%d/%d/%d)\n", a, b, c);
#endif
}
bool startAp(uint8_t ch) {
  WiFi.softAPConfig(AP_IP, AP_IP, IPAddress(255, 255, 255, 0));
  const bool ok = WiFi.softAP(apSsid, apPass, ch, 0, 4);
  if (ok) dhcpNoGateway();
  return ok;
}

// ------------------------------------------------------- network name check
// Two boards broadcasting one name look like one network to a phone: it joins
// either board and can roam to the other mid-game. So a board renames itself
// to NAME-XXXX when it hears another network called NAME.
bool sameMac(const uint8_t* a, const uint8_t* b) { return !memcmp(a, b, 6); }
// The soft AP's MAC from eFuse: valid before the AP is up (the boot scan runs in STA mode).
void apMac(uint8_t* mac) { esp_read_mac(mac, ESP_MAC_WIFI_SOFTAP); }
// Index in the finished scan of a network named `name` that is not this board, else -1.
int otherNetwork(const char* name, int found) {
  uint8_t own[6]; apMac(own);
  for (int i = 0; i < found; ++i) if (WiFi.SSID(i) == name && !sameMac(WiFi.BSSID(i), own)) return i;
  return -1;
}
void renameSsid() {
  uint8_t mac[6]; apMac(mac);
  snprintf(apSsid, sizeof apSsid, "%.27s-%02X%02X", ssidBase, mac[4], mac[5]); ssidRenamed = true;
}
// Choose apSsid by scanning for ssidBase (blocking, ~2 s on 2.4 GHz; the soft AP may be up).
// jitter: boards powered on together don't scan in lockstep.
void pickSsid(bool jitter) {
  if (jitter) delay(esp_random() % 2000);
  snprintf(apSsid, sizeof apSsid, "%s", ssidBase); ssidRenamed = false;
  const int found = WiFi.scanNetworks(false, true, false, 120, 0, ssidBase);
  if (found > 0 && otherNetwork(ssidBase, found) >= 0) renameSsid();
  WiFi.scanDelete();
  logf("wifi: %s%s", apSsid, ssidRenamed ? " (another network had the name)" : "");
}
// Boards powered on together can still miss each other at boot. One more scan a
// few seconds after the network is up settles it: of two boards with one name,
// the one with the higher MAC renames. Skipped once a phone or a room is
// involved, since renaming drops every phone.
uint32_t recheckAt = 0; bool rechecking = false;
void recheckSsid(uint32_t now) {
  if (!recheckAt || int32_t(now - recheckAt) < 0) return;
  const bool quiet = !ssidRenamed && !ws.count() && !WiFi.softAPgetStationNum() && roomSlot() < 0;
  if (!rechecking) {
    if (!quiet || WiFi.scanNetworks(true, true, false, 120, 0, ssidBase) == WIFI_SCAN_FAILED) { recheckAt = 0; return; }
    rechecking = true; return;
  }
  const int found = WiFi.scanComplete(); if (found == WIFI_SCAN_RUNNING) return;
  rechecking = false; recheckAt = 0;
  const int i = found > 0 ? otherNetwork(ssidBase, found) : -1;
  uint8_t own[6]; apMac(own);
  if (i >= 0 && quiet && memcmp(WiFi.BSSID(i), own, 6) < 0) {
    renameSsid(); startAp(radio.channel());
    logf("wifi: %s (a board with a lower MAC has the name)", apSsid);
  }
  WiFi.scanDelete();
}
uint8_t radioChannel() { uint8_t p = 0; wifi_second_chan_t s; esp_wifi_get_channel(&p, &s); return p; }
// Put the soft AP and the ESP-NOW radio on channel ch (stations are dropped).
// IDF forbids esp_wifi_set_channel while the soft AP has stations, so the AP
// itself is reconfigured to the new channel (verified on mon0).
bool applyChannel(uint8_t ch) {
  if (ch < 1 || ch > 11) return false;
  if (ch != radio.channel()) esp_wifi_deauth_sta(0);
  if (!(WiFi.getMode() & WIFI_MODE_AP)) WiFi.mode(WIFI_AP_STA);
  startAp(ch);
  const bool ok = radio.tune(ch);
  logf("channel -> %u %s (radio %u, rf %u)", ch, ok ? "ok" : "FAILED", radio.channel(), radioChannel());
  return ok;
}

// Schedule an action, announcing a channel move first when one is needed.
void schedule(Action a, uint8_t targetCh, unsigned x = 0, unsigned y = 0, unsigned z = 0, const char* why = "") {
  const bool moving = targetCh && targetCh != radio.channel();
  const bool drops = moving || a == DoScan || a == DoWifi;
  if (drops) broadcastMove(moving ? targetCh : 0, why);
  pending.action = a; pending.a = x; pending.b = y; pending.c = z; pending.slot = curSlot;
  pending.at = vnow() + (drops ? 600 : 0);
}

// ------------------------------------------------------------- resume ticket
// A joined seat survives a reboot/reflash: the ticket (room, seat, host MAC,
// channel) is kept in NVS and restored at boot. Leaving clears it.
uint8_t savedTicket[MaxSlots][SoulDialProtocol::ResumeSize] = {};
void resumeKey(char* key, unsigned k) { if (k) snprintf(key, 10, "resume%u", k); else snprintf(key, 10, "resume"); }
void forgetResume() { char key[10]; resumeKey(key, curSlot); memset(savedTicket[curSlot], 0, sizeof savedTicket[0]); prefs.remove(key); }
void saveResume() {
  SoulDialProtocol::ResumeTicket t; uint8_t b[SoulDialProtocol::ResumeSize]; char key[10]; resumeKey(key, curSlot);
  if (!radio.ticket(*game, t) || !SoulDialProtocol::encodeResume(t, b) || !memcmp(b, savedTicket[curSlot], sizeof b)) return;
  memcpy(savedTicket[curSlot], b, sizeof b); prefs.putBytes(key, b, sizeof b);
  logf("resume: slot %u saved seat %u of %04X", curSlot, t.seat + 1, t.key);
}
void restoreResume() {
  uint8_t b[SoulDialProtocol::ResumeSize]; SoulDialProtocol::ResumeTicket t; char key[10]; resumeKey(key, curSlot);
  if (!prefs.isKey(key) || prefs.getBytesLength(key) != sizeof b || prefs.getBytes(key, b, sizeof b) != sizeof b) return;
  if (!SoulDialProtocol::decodeResume(b, sizeof b, t) || t.self != radio.deviceId(curSlot)) { forgetResume(); return; }
  if (t.channel != radio.channel()) { if (roomSlot(int(curSlot)) >= 0) return; applyChannel(t.channel); }
  const bool ok = radio.restore(*game, t, vnow());
  memcpy(savedTicket[curSlot], b, sizeof b);
  char m[96]; snprintf(m, sizeof m, ok ? "Resuming seat %u in %04X..." : "Could not resume %04X.", t.seat + 1, t.key);
  if (curSlot) logf("slot %u: %s", curSlot, m); else setNote(m);
}

// --------------------------------------------------------------- host resume
// While slot 0 hosts, its room is saved to NVS when it changes: once edits pause
// for 300 ms (a burst of taps is one write), at least every 2 s while they go
// on, and every 60 s to keep the clock fresh. After a reboot it is restored
// with the same code/term/stamp/revisions, so joined Dials and phones carry on;
// edits made after the last save come back from the Dials' digests (library).
// If no other device is heard within 45 s the room is dropped (stale image).
void leaveExtras(uint32_t now);
Session::HostImage hostImg;  // static scratch (~2 KB)
uint32_t hostKey = 0, hostSavedAt = 0, hostRestoredAt = 0, hostSeenKey = 0, hostChangedAt = 0; bool hostWatch = false;
void forgetHost() { if (prefs.isKey("host")) prefs.remove("host"); if (prefs.isKey("hclk")) prefs.remove("hclk"); hostKey = 0; hostWatch = false; }
// The room clock must never run backwards across a restore: a Soul Dial took a
// timer that went back (image saved up to 60 s earlier) as a new game and showed
// its "pick a face" start screen. The clock is saved every 5 s on its own, and a
// restore resumes slightly ahead of it (a small forward jump is harmless).
static const uint32_t ClockSaveMs = 5000, BootAllowanceMs = 1500;
uint32_t clockSavedAt = 0;
void saveHostClock(uint32_t now) {
  if (!sessions[0]->isCoordinator() || now - clockSavedAt < ClockSaveMs) return;
  prefs.putUInt("hclk", now); clockSavedAt = now;
}
void saveHost(uint32_t now) {
  Session* h = sessions[0];
  if (!h->isCoordinator()) return;
  const uint32_t key = h->hostChangeKey();
  if (key != hostSeenKey) { hostSeenKey = key; hostChangedAt = now; }
  const bool changed = key != hostKey;
  // Intentional (reviewed for Gitea #11): the ~2 KB image is written at most every
  // 2 s while edits happen (after 300 ms of quiet), plus a 60 s refresh. NVS has
  // 20 KB here for ~4 KB of data; an edit lost to a crash between saves comes
  // back from the Dials' own reports on restore. Don't write on every edit.
  if (!(changed && (now - hostChangedAt >= 300 || now - hostSavedAt >= 2000)) && !(now - hostSavedAt >= 60000)) return;
  if (!h->hostImage(hostImg, now)) return;
  prefs.putBytes("host", &hostImg, sizeof hostImg); hostKey = key; hostSavedAt = now;
}
bool isLocal(uint32_t id) { for (auto* s : sessions) if (s && s->state.id == id) return true; return false; }
void restoreHostRoom() {
  if (!prefs.isKey("host") || prefs.getBytesLength("host") != sizeof hostImg) return;
  if (prefs.getBytes("host", &hostImg, sizeof hostImg) != sizeof hostImg) { forgetHost(); return; }
  // Continue the saved timeline, never behind where it was: the last saved clock
  // plus its save interval and the boot time (or, without one, the image's
  // maximum age). The downtime itself is not known and not counted.
  uint32_t resumeAt = hostImg.savedAt + 60000 + BootAllowanceMs;
  if (prefs.isKey("hclk")) { const uint32_t clk = prefs.getUInt("hclk", 0); if (int32_t(clk - hostImg.savedAt) >= 0) resumeAt = clk + ClockSaveMs + BootAllowanceMs; }
  timeOffset = resumeAt - millis();
  if (radio.channel() != 1) applyChannel(1);
  use(0);
  if (!sessions[0]->restoreHost(hostImg, vnow(), false)) { logf("host: saved room not restorable"); forgetHost(); timeOffset = 0; return; }
  hostKey = hostSeenKey = sessions[0]->hostChangeKey(); hostSavedAt = hostRestoredAt = vnow(); hostWatch = true;
  char m[96]; snprintf(m, sizeof m, "Resumed hosting %04X.", sessions[0]->state.key); setNote(m);
}
// Drop a restored room nobody else is in any more.
void watchHost(uint32_t now) {
  if (!hostWatch) return;
  Session* h = sessions[0];
  if (!h->isCoordinator()) { hostWatch = false; return; }
  for (const auto& p : h->coordinator.peers)
    if (p.id && !isLocal(p.id) && int32_t(p.seen - hostRestoredAt) > 0) { hostWatch = false; logf("host: room %04X resumed, peers back", h->state.key); return; }
  // Other players on this board that resumed into the room count too.
  for (unsigned k = 1; k < MaxSlots; ++k)
    if (sessions[k]->state.phase == SoulDialProtocol::Client::Joined && sessions[k]->state.key == h->state.key) { hostWatch = false; logf("host: room %04X resumed with this board's players", h->state.key); return; }
  if (now - hostRestoredAt >= 45000) {
    logf("host: no other device came back to %04X; ending it", h->state.key);
    leaveExtras(now); h->leave(now); forgetHost(); setNote("The resumed room was empty and has ended."); forcePush = true; hostWatch = false;
  }
}

// ---------------------------------------------------------------- name book
// Soul Dial hosts announce their own name around a fresh join and the game
// start, not on a rejoin/resume, and a resync does not repeat it. Remember
// labels per device id (persisted) and fill seats whose label is still empty;
// anything the room broadcasts later overwrites it as usual.
struct NameEntry { uint32_t id; char n[16]; char d[28]; };
NameEntry book[8] = {};
bool bookDirty = false; uint32_t bookSavedAt = 0;
void loadBook() { if (prefs.isKey("book") && prefs.getBytesLength("book") == sizeof book) prefs.getBytes("book", book, sizeof book); }
void loadRoomLabels();
// A device can own several seats (Soul Dial "quick add" players), each with its
// own label: the book only applies to owners holding exactly one seat, and
// never to a seat whose label (even an empty one) was broadcast.
unsigned seatsOwnedBy(uint32_t id) { unsigned n = 0; const auto& s = game->state; for (unsigned i = 0; i < s.seats && i < 4; ++i) n += s.owner[i] == id; return n; }
void learnNames() {
  auto& s = game->state;
  for (unsigned i = 0; i < s.seats && i < 4; ++i) {
    if (!s.owner[i] || s.owner[i] == s.id || !s.seatNames[i][0] || !s.nameHeard[i] || seatsOwnedBy(s.owner[i]) != 1) continue;
    NameEntry* e = nullptr;
    for (auto& b : book) if (b.id == s.owner[i]) { e = &b; break; }
    if (e && !strncmp(e->n, s.seatNames[i], 15) && !strncmp(e->d, s.seatDecks[i], 27)) continue;
    if (!e) { e = &book[0]; for (auto& b : book) if (!b.id) { e = &b; break; }  // else reuse slot 0, shift the rest
      if (e == &book[0] && book[0].id) { memmove(book, book + 1, sizeof book - sizeof book[0]); e = &book[7]; } }
    e->id = s.owner[i]; snprintf(e->n, sizeof e->n, "%s", s.seatNames[i]); snprintf(e->d, sizeof e->d, "%s", s.seatDecks[i]);
    bookDirty = true;
  }
}
void fillNames() {
  auto& s = game->state;
  for (unsigned i = 0; i < s.seats && i < 4; ++i) {
    if (!s.owner[i] || s.owner[i] == s.id || s.seatNames[i][0] || s.nameHeard[i] || seatsOwnedBy(s.owner[i]) != 1) continue;
    for (const auto& b : book) if (b.id == s.owner[i] && b.n[0]) {
      memcpy(s.seatNames[i], b.n, sizeof b.n); if (!s.seatDecks[i][0]) memcpy(s.seatDecks[i], b.d, sizeof b.d);
      logf("names: seat %u label restored from book", i + 1); break;
    }
  }
}
// Labels of the current room by seat (room code + term), persisted: a resume
// restores exactly what was heard per seat, including empty labels.
struct RoomLabels { uint16_t key; uint8_t term[3]; uint8_t heard; char n[4][16]; char d[4][28]; } roomLabels = {};
bool roomDirty = false;
void tendRoomLabels() {
  auto& s = game->state;
  const bool same = roomLabels.key == s.key && !memcmp(roomLabels.term, s.context, 3);
  if (!same) {  // a new room: start over
    bool anyHeard = false; for (unsigned i = 0; i < s.seats && i < 4; ++i) anyHeard |= s.nameHeard[i];
    if (!anyHeard) return;
    roomLabels = RoomLabels{}; roomLabels.key = s.key; memcpy(roomLabels.term, s.context, 3); roomDirty = true;
  }
  for (unsigned i = 0; i < s.seats && i < 4; ++i) {
    if (s.nameHeard[i]) {
      if (!(roomLabels.heard & (1u << i)) || strncmp(roomLabels.n[i], s.seatNames[i], 15) || strncmp(roomLabels.d[i], s.seatDecks[i], 27)) {
        roomLabels.heard |= 1u << i; memcpy(roomLabels.n[i], s.seatNames[i], 16); memcpy(roomLabels.d[i], s.seatDecks[i], 28); roomDirty = true;
      }
    } else if (roomLabels.heard & (1u << i)) {
      memcpy(s.seatNames[i], roomLabels.n[i], 16); if (!s.seatDecks[i][0]) memcpy(s.seatDecks[i], roomLabels.d[i], 28);
      s.nameHeard[i] = true; logf("names: seat %u label restored for this room", i + 1);
    }
  }
}
void tendNames(uint32_t now) {
  if (game->isCoordinator() || game->state.phase != SoulDialProtocol::Client::Joined) return;
  tendRoomLabels(); learnNames(); fillNames();
  if ((bookDirty || roomDirty) && now - bookSavedAt >= 10000) {
    if (bookDirty) prefs.putBytes("book", book, sizeof book);
    if (roomDirty) prefs.putBytes("roomlbl", &roomLabels, sizeof roomLabels);
    bookDirty = roomDirty = false; bookSavedAt = now;
  }
}

void loadRoomLabels() { if (prefs.isKey("roomlbl") && prefs.getBytesLength("roomlbl") == sizeof roomLabels) prefs.getBytes("roomlbl", &roomLabels, sizeof roomLabels); }

// ------------------------------------------------------------------ commands
struct Result { bool ok; char msg[140]; };
Result res(bool ok, const char* fmt, ...) {
  Result r; r.ok = ok; va_list ap; va_start(ap, fmt); vsnprintf(r.msg, sizeof r.msg, fmt, ap); va_end(ap); return r;
}
const char* SYNC_HINT = "Not available yet. Wait for sync, check turn/seat, then retry.";

void printRooms() {
  for (unsigned i = 0; i < 8; ++i) {
    const auto& l = radio.lobbies[i]; if (!l.used) continue;
    Serial.printf("%u: code %04X, %u seats, channel %u%s%s\n   rssi ch1-11:", i, l.announcement.sessionKey,
                  l.announcement.body[0], l.channel, l.inGame() ? ", in game" : "", l.stamp ? ", stamp known" : "");
    for (unsigned c = 1; c <= 11; ++c) Serial.printf(" %d", l.rssi[c]);
    Serial.println();
  }
}
void printStatus() {
  const auto& s = game->state;
  Serial.printf("ch=%u ws=%u ctl=%lu phase=%d coordinator=%d seat=%d started=%d recovering=%d active=%u totalTurns=%lu canPass=%d rxDrops=%lu txFailures=%lu rejected=%u heap=%u hostMacDrops=%lu bindDrops=%lu conflict=%d\n",
    radio.channel(), (unsigned)ws.count(), (unsigned long)controller, s.phase, game->isCoordinator(), s.selected, s.started, s.recovering,
    s.activePlayer, (unsigned long)game->totalTurns(), s.canPass(), (unsigned long)radio.drops, (unsigned long)game->sendFailures,
    s.rejectReason, (unsigned)ESP.getFreeHeap(), (unsigned long)radio.hostMacDrops, (unsigned long)radio.bindingDrops, s.resumeConflict);
  if (game->active())
    for (unsigned i = 0; i < s.seats; ++i)
      Serial.printf("  seat %u owner=%08lX life=%d ready=%d poison=%d\n", i, (unsigned long)s.owner[i], s.life[i], s.lifeReady[i], s.poison[i].value);
}
// CPU share per FreeRTOS task since the previous "cpu" (first call: since boot). IDLE tasks = spare CPU.
void printCpu() {
  static constexpr unsigned MaxTasks = 32;
  static TaskStatus_t now[MaxTasks];
  static struct { UBaseType_t id; configRUN_TIME_COUNTER_TYPE rt; } prev[MaxTasks];
  static unsigned prevCount = 0;
  const unsigned n = uxTaskGetSystemState(now, MaxTasks, nullptr);
  configRUN_TIME_COUNTER_TYPE delta[MaxTasks], total = 0;
  for (unsigned i = 0; i < n; ++i) {
    configRUN_TIME_COUNTER_TYPE before = 0;
    for (unsigned j = 0; j < prevCount; ++j) if (prev[j].id == now[i].xTaskNumber) { before = prev[j].rt; break; }
    delta[i] = now[i].ulRunTimeCounter - before; total += delta[i];
  }
  configRUN_TIME_COUNTER_TYPE idle = 0;
  for (unsigned i = 0; i < n; ++i) {
    if (!strncmp(now[i].pcTaskName, "IDLE", 4)) idle += delta[i];
    if (total && delta[i] * 1000 / total >= 1)
      Serial.printf("  %-16s %5.1f%%  stack-free=%lu\n", now[i].pcTaskName, 100.0 * delta[i] / total, (unsigned long)now[i].usStackHighWaterMark);
  }
  Serial.printf("cpu: busy %.1f%% (idle %.1f%%) over %.1f s, %u tasks\n", total ? 100.0 - 100.0 * idle / total : 0.0,
                total ? 100.0 * idle / total : 0.0, total / 1e6 / portNUM_PROCESSORS, n);
  for (unsigned i = 0; i < n; ++i) prev[i] = {now[i].xTaskNumber, now[i].ulRunTimeCounter};
  prevCount = n;
}
// Intentional (reviewed for Gitea #16): the "SerialCounter:" line lists the
// original SerialCounter-compatible commands (docs/DEVELOPMENT.md); it is not a
// leftover name. The "Bridge:" line lists SoulBridge's own.
void help() {
  Serial.println("SerialCounter: l=list rooms; h HEXCODE SEATS=create; j INDEX=join; J INDEX CH=join forcing channel; c SEAT=claim; s=start; "
                 "+/-=own life; L SEAT DELTA=edit any seat life; p=pass; q=leave; t=turn tracking; e/x/m/o=energy/exp/white mana/poison up; k=partner");
  Serial.println("Bridge: name NAME; host CODE SEATS [LIFE]; join IDX [CODE]; claim S; life SEAT DELTA; start; pass; leave; scan; tune CH; status; cpu; json; rooms; wifi NAME<TAB>PASS | wifi reset");
  Serial.println("Counters: ctr SEAT TYPE DELTA [REF] (TYPE 0 poison,1 energy,2 exp,10 commander REF=src or src+6,11-16 WUBRGC mana,20 storm); partner SEAT 0|1; turns 0|1; deck TEXT; couple 0|1");
}

// Printable ASCII without quotes/backslashes, trimmed; returns length.
unsigned cleanLabel(char* out, const char* in, unsigned max) {
  unsigned k = 0; while (*in == ' ') ++in;
  for (; *in && k < max; ++in) if ((uint8_t)*in >= 32 && (uint8_t)*in < 127 && *in != '"' && *in != '\\') out[k++] = *in;
  while (k && out[k - 1] == ' ') --k;
  out[k] = 0; return k;
}
void setDeck(const char* in) {
  cleanLabel(deckOf(curSlot), in, 27);
  if (curSlot) saveSlot(curSlot); else prefs.putString("deck", deckName);
  game->labels(nameOf(curSlot), deckOf(curSlot));
}
bool setName(const char* in) {
  char n[16]; if (!cleanLabel(n, in, 15)) return false;
  memcpy(nameOf(curSlot), n, 16);
  if (curSlot) saveSlot(curSlot); else prefs.putString("name", playerName);
  game->labels(nameOf(curSlot), deckOf(curSlot));
  return true;
}
// The lobby of the room slot k is in, so another slot can join it as its own device.
bool lobbyOfRoom(unsigned& index, unsigned k = 0) {
  const auto& st = sessions[k]->state;
  for (unsigned i = 0; i < 8; ++i) { const auto& l = radio.lobbies[i];
    if (l.used && l.announcement.sessionKey == st.key && l.announcement.senderId == st.host) { index = i; return true; } }
  return false;
}
void leaveExtras(uint32_t now) {
  for (unsigned k = 1; k < MaxSlots; ++k) if (sessions[k]->active() || sessions[k]->state.phase == SoulDialProtocol::Client::Lost) {
    const unsigned keep = curSlot; use(k); game->leave(now); forgetResume(); use(keep);
  }
}

void rxTap(const SoulDialProtocol::Packet& p, const uint8_t*, int8_t rssi) {
  if (isLocal(p.senderId) || p.type == 25) return;  // skip our own sessions and POWER_TIMING
  char b[19]; for (unsigned i = 0; i < 9; ++i) snprintf(b + 2 * i, 3, "%02x", p.body[i]);
  logf("rx %08lX t%u f%02x seq %04x ctx %02x%02x%02x%02x%02x body %s rssi %d", (unsigned long)p.senderId, p.type, p.flags, p.sequence,
       p.context[0], p.context[1], p.context[2], p.context[3], p.context[4], b, rssi);
}

// wifi NAME<TAB>PASSWORD (a blank password keeps the current one) | wifi reset.
// Saved to NVS, then the network restarts under the new name: every phone drops
// off and has to join it. The name gets the same nearby-name check as at boot.
bool wifiLabel(const char* s, size_t len, size_t min, size_t max) {
  if (len < min || len > max) return false;
  for (size_t i = 0; i < len; ++i) if ((uint8_t)s[i] < 32 || (uint8_t)s[i] > 126 || s[i] == '"' || s[i] == '\\') return false;
  return true;
}
Result wifiCommand(const char* args) {
  if (roomSlot() >= 0) return res(false, "Leave the room first: changing Wi-Fi drops every phone.");
  if (scanning || pending.action || jw.on) return res(false, "Busy.");
  while (*args == ' ') ++args;
  const char* tab = strchr(args, '\t');
  if (!tab && !strcmp(args, "reset")) {
    prefs.remove("apssid"); prefs.remove("appass");
    snprintf(ssidBase, sizeof ssidBase, "%s", DEFAULT_SSID); snprintf(apPass, sizeof apPass, "%s", SOULBRIDGE_AP_PASS);
  } else {
    const size_t nameLen = tab ? size_t(tab - args) : strlen(args);
    const char* pw = tab ? tab + 1 : "";
    if (!wifiLabel(args, nameLen, 1, 32)) return res(false, "Network name: 1-32 characters, no quotes or backslashes.");
    if (*pw && !wifiLabel(pw, strlen(pw), 8, 63)) return res(false, "Password: 8-63 characters, no quotes or backslashes.");
    snprintf(ssidBase, sizeof ssidBase, "%.*s", int(nameLen), args); prefs.putString("apssid", ssidBase);
    if (*pw) { snprintf(apPass, sizeof apPass, "%s", pw); prefs.putString("appass", apPass); }
  }
  char why[110]; snprintf(why, sizeof why, "Wi-Fi is restarting as %s. Not listed? Toggle Wi-Fi or add it by name.", ssidBase);
  schedule(DoWifi, 0, 0, 0, 0, why);
  return res(true, "Saved. Restarting Wi-Fi as %s.", ssidBase);
}

Result execute(const char* line) {
  const uint32_t now = vnow();
  char verb[12] = ""; int n = 0; sscanf(line, "%11s%n", verb, &n);
  const char* args = line + n;
  unsigned a = 0, b = 0, c = 0; int d = 0;
  auto is = [&](const char* w) { return !strcmp(verb, w); };

  if (is("name")) return setName(args) ? res(true, "Name set to %s.", nameOf(curSlot)) : res(false, "Enter a name (letters, up to 15).");
  if (is("deck")) { setDeck(args); return res(true, deckOf(curSlot)[0] ? "Deck set to %s." : "Deck cleared.", deckOf(curSlot)); }
  if (curSlot && (is("h") || is("host") || is("couple") || is("book") || is("label") || is("wifi")))
    return res(false, "Only Player 1 on this board can do that.");
  if (is("wifi")) return wifiCommand(args);
  if (is("couple")) {
    if (sscanf(args, "%u", &a) != 1) return res(false, "couple 0|1");
    coupleCommander = a; prefs.putBool("couple", coupleCommander);
    return res(true, coupleCommander ? "Commander damage also lowers life." : "Commander damage no longer changes life.");
  }
  if (is("ctr")) {
    // ctr SEAT TYPE DELTA [REF]: TYPE per OpenLifeCounter::Counter; REF for commander damage
    unsigned ref = 255;
    if (sscanf(args, "%u %u %d %u", &a, &b, &d, &ref) < 3 || !d || d < -99 || d > 99) return res(false, "ctr SEAT TYPE DELTA [REF]");
    const bool okType = b == Poison || b == Commander || SoulDialProtocol::Client::extraIndex(b) >= 0;
    if (!okType) return res(false, "Unknown counter.");
    if (b == Commander && ref == 255) return res(false, "Commander damage needs a source seat.");
    if (b != Commander) ref = 255;
    if (game->active() && (a >= game->state.seats || (b == Commander && ref % 6 >= game->state.seats))) return res(false, "There is no seat %u in this room.", (a >= game->state.seats ? a : ref % 6) + 1);
    return game->adjustCounter(a, b, d, now, ref, coupleCommander) ? res(true, "%+d sent.", d) : res(false, SYNC_HINT);
  }
  if (is("partner")) {
    if (sscanf(args, "%u %u", &a, &b) != 2) return res(false, "partner SEAT 0|1");
    return game->setPartnerFor(a, b) ? res(true, b ? "Partner on: two commanders." : "Partner off.")
                                    : res(false, "Only your own seat (or any seat when hosting), after the start.");
  }
  if (is("book")) {  // book OWNERHEX NAME: seed the name book (serial debugging)
    char nm[16]; int k = 0;
    if (sscanf(args, "%x %n", &a, &k) < 1 || !a || !cleanLabel(nm, args + k, 15)) return res(false, "book OWNERHEX NAME");
    NameEntry* e = nullptr; for (auto& x : book) if (x.id == a) { e = &x; break; }
    if (!e) for (auto& x : book) if (!x.id) { e = &x; break; }
    if (!e) e = &book[7];
    e->id = a; snprintf(e->n, sizeof e->n, "%s", nm); e->d[0] = 0; prefs.putBytes("book", book, sizeof book);
    auto& st = game->state;
    for (unsigned i = 0; i < st.seats && i < 4; ++i) if (st.owner[i] == a && !st.nameHeard[i] && seatsOwnedBy(a) == 1) memcpy(st.seatNames[i], e->n, sizeof e->n);
    forcePush = true; return res(true, "Name book: %08X = %s", a, nm);
  }
  if (is("label")) {  // label SEAT NAME: set a seat's label locally for this room (serial debugging)
    char nm[16]; int k = 0;
    if (sscanf(args, "%u %n", &a, &k) < 1 || a >= game->state.seats || a > 3) return res(false, "label SEAT NAME");
    cleanLabel(nm, args + k, 15); auto& st = game->state;
    memcpy(st.seatNames[a], nm, sizeof nm); st.nameHeard[a] = true; forcePush = true;
    return res(true, "Seat %u label: %s", a + 1, nm[0] ? nm : "(empty)");
  }
  if (is("snap")) {  // snap: the host pushes a full state snapshot now (serial diagnostics)
    if (!game->isCoordinator()) return res(false, "Only while hosting.");
    game->coordinator.requestSnapshot(); return res(true, "Full snapshot requested.");
  }
  if (is("rxlog")) {  // rxlog 0|1: print every room frame from other devices (serial diagnostics)
    if (sscanf(args, "%u", &a) != 1) return res(false, "rxlog 0|1");
    radio.tap = a ? rxTap : nullptr; return res(true, a ? "Logging received frames." : "Frame log off.");
  }
  if (is("json")) { Serial.println(lastState[curSlot]); return res(true, "ok"); }
  if (is("slot")) {  // slot K: following serial commands act as slot K's player (serial debugging)
    if (sscanf(args, "%u", &a) != 1 || a >= MaxSlots) return res(false, "slot 0-3");
    serialSlot = a; return res(true, "Serial now acts as slot %u.", a);
  }
  if (is("status")) { printStatus(); return res(true, "ok"); }
  if (is("cpu")) { printCpu(); return res(true, "ok"); }
  if (is("l") || is("rooms")) { printRooms(); forcePush = true; return res(true, "Rooms refreshed."); }
  if (is("scan")) {
    if (roomSlot() >= 0) return res(false, game->active() ? "Leave the room before scanning." : "Another player on this board is in a room.");
    if (scanning || pending.action) return res(false, "Busy.");
    char why[110]; snprintf(why, sizeof why, "Scanning channels 1-11 (~12 s). Wi-Fi drops; rejoin %s if it does not reconnect.", apSsid);
    schedule(DoScan, 0, 0, 0, 0, why);
    return res(true, "Scanning all channels.");
  }
  if (is("tune")) {
    if (sscanf(args, "%u", &a) != 1 || a < 1 || a > 11) return res(false, "tune CH (1-11)");
    if (roomSlot() >= 0) return res(false, game->active() ? "Leave the room first." : "Another player on this board is in a room.");
    schedule(DoTune, a, a, 0, 0, "Moving to another channel.");
    return res(true, "Moving to channel %u.", a);
  }
  if (is("h") || is("host")) {
    c = 40; const int got = sscanf(args, "%x %u %u", &a, &b, &c);
    if (got < 2 || !a || a > 0xffff || b < 2 || b > 4 || (c != 20 && c != 30 && c != 40)) return res(false, "Use a 4-hex code, 2-4 seats, life 20/30/40.");
    if (game->active()) return res(false, "Leave the current room first.");
    if (roomSlot() >= 0) return res(false, "Another player on this board is in room %04X. Join that one, or they leave first.", sessions[roomSlot()]->state.key);
    if (radio.codeSeen(a, now)) return res(false, "Code %04X is in use nearby. Pick another.", a);
    schedule(DoHost, 1, a, b, c, "Hosting needs channel 1.");
    return res(true, "Hosting %04X.", a);
  }
  if (is("j") || is("join") || is("J")) {
    // join CODE (hex, web UI) | j INDEX | J INDEX CH (forced channel)
    if (game->active()) return res(false, "Leave the current room first.");
    if (scanning || pending.action || jw.on) return res(false, "Busy.");
    const Seen* target = nullptr; unsigned ch = 0;
    if (is("join")) {
      if (sscanf(args, "%x", &a) != 1) return res(false, "join CODE");
      for (const auto& e : seen) if (e.used && e.code == a && now - e.at < SeenKeepMs) { target = &e; break; }
    } else {
      if (sscanf(args, "%u %u", &a, &ch) < 1 || a >= 8 || !radio.lobbies[a].used) return res(false, "No room at that index.");
      if (is("J") && (ch < 1 || ch > 11)) return res(false, "J INDEX CH");
      const auto& l = radio.lobbies[a];
      for (const auto& e : seen) if (e.used && e.code == l.announcement.sessionKey && e.sender == l.announcement.senderId) { target = &e; break; }
    }
    if (!target) return res(false, "That room is gone. Refresh the list.");
    // The board's players share one radio: with one of them in a room, the others can only join that room.
    const int r = roomSlot();
    if (r >= 0) {
      const auto& st = sessions[r]->state; unsigned idx = 0;
      if (target->code != st.key || target->sender != st.host) return res(false, "Another player on this board is in room %04X: join that one.", st.key);
      if (!lobbyOfRoom(idx, unsigned(r))) return res(false, "Room not heard yet. Try again in a few seconds.");
      const bool ok = radio.joinSame(*game, idx, now);
      logf("slot %u: %s", curSlot, ok ? "joining the room another player here is in" : "join failed");
      return ok ? res(true, "Joining %04X: claim a seat.", st.key) : res(false, "Could not join.");
    }
    if (!is("J")) ch = target->ch;
    schedule(DoJoin, ch, target->code, target->sender, ch, "Joining a room on another channel.");
    return res(true, "Joining %04X on channel %u.", target->code, ch);
  }
  if (is("c") || is("claim")) {
    if (sscanf(args, "%u", &a) != 1) return res(false, "claim SEAT");
    if (game->active() && a >= game->state.seats) return res(false, "There is no seat %u in this room.", a + 1);
    return game->claim(a, now) ? res(true, "Claim sent for seat %u.", a + 1) : res(false, "Can't claim that seat now.");
  }
  if (is("life") || is("L")) {
    if (sscanf(args, "%u %d", &a, &d) != 2 || !d || d < -99 || d > 99) return res(false, "life SEAT DELTA");
    if (game->active() && a >= game->state.seats) return res(false, "There is no seat %u in this room.", a + 1);
    return game->adjustSeat(a, d, now) ? res(true, "Seat %u %+d sent.", a + 1, d) : res(false, SYNC_HINT);
  }
  if (is("q") || is("leave")) {
    if (!curSlot) { if (game->isCoordinator()) leaveExtras(now); forgetHost(); }  // a hosted room ends for everyone
    game->leave(now); forgetResume(); return res(true, curSlot ? "Left your seat." : "Left the room.");
  }
  if (is("s") || is("start")) return game->start(now) ? res(true, "Game starting.") : res(false, "Only the host can start, once seats are claimed.");
  if (is("p") || is("pass")) return game->pass(now) ? res(true, "Turn passed.") : res(false, "Not your turn (or turn not synced).");
  if (is("passfor")) return game->passAny(now) ? res(true, "Turn passed (override).") : res(false, "Turn not synced yet, or turn tracking is off.");
  if (is("+")) return game->adjust(Life, 1, now) ? res(true, "+1") : res(false, SYNC_HINT);
  if (is("-")) return game->adjust(Life, -1, now) ? res(true, "-1") : res(false, SYNC_HINT);
  if (is("turns") && sscanf(args, "%u", &a) == 1)
    return game->setTurnTracking(a != 0, now) ? res(true, a ? "Turn tracking on." : "Turn tracking off.") : res(false, SYNC_HINT);
  if (is("t") || is("turns")) return game->setTurnTracking(!game->state.turnEnabled, now) ? res(true, "Turn tracking toggled.") : res(false, SYNC_HINT);
  if (is("e")) return game->adjust(Energy, 1, now) ? res(true, "ok") : res(false, SYNC_HINT);
  if (is("x")) return game->adjust(Experience, 1, now) ? res(true, "ok") : res(false, SYNC_HINT);
  if (is("m")) return game->adjust(WhiteMana, 1, now) ? res(true, "ok") : res(false, SYNC_HINT);
  if (is("o")) return game->adjust(Poison, 1, now) ? res(true, "ok") : res(false, SYNC_HINT);
  if (is("k")) return (game->state.selected >= 0 && game->setPartner(game->state.commanderCount[game->state.selected] != 2)) ? res(true, "ok") : res(false, SYNC_HINT);
  help(); return res(false, "Unknown command.");
}

void trackRooms(uint32_t now) {
  for (const auto& l : radio.lobbies) {
    if (!l.used || l.seen == 0) continue;
    Seen* slot = nullptr;
    for (auto& e : seen) if (e.used && e.sender == l.announcement.senderId && e.code == l.announcement.sessionKey) { slot = &e; break; }
    if (!slot) for (auto& e : seen) if (!e.used || now - e.at >= SeenKeepMs) { slot = &e; *slot = Seen{}; break; }
    if (!slot) continue;
    slot->used = true; slot->code = l.announcement.sessionKey; slot->sender = l.announcement.senderId;
    slot->seats = l.announcement.body[0]; slot->inGame = l.inGame(); slot->ch = l.channel;
    if (int32_t(l.seen - slot->at) > 0 || !slot->at) slot->at = l.seen;
  }
  for (auto& e : seen) if (e.used && now - e.at >= SeenKeepMs) e.used = false;
}
void runJoinWait(uint32_t now) {
  if (!jw.on) return;
  for (unsigned i = 0; i < 8; ++i) {
    auto& l = radio.lobbies[i];
    if (!l.used || l.announcement.sessionKey != jw.code || l.announcement.senderId != jw.sender) continue;
    if (jw.moved && int32_t(l.seen - jw.since) < 0) continue;  // need a beacon heard on this channel
    // Pin the lobby to the channel we are on (the AP's); never hop away from it.
    const uint8_t ch = radio.channel();
    for (auto& r : l.rssi) r = -128; l.rssi[ch] = 0; l.channel = ch;
    jw.on = false;
    const bool ok = radio.join(*sessions[jw.slot], i, now);
    char m[96]; snprintf(m, sizeof m, ok ? "Joining %04X on channel %u..." : "Join %04X failed (channel %u).", jw.code, ch); setNote(m);
    forcePush = true; return;
  }
  if (int32_t(now - jw.until) >= 0) {
    jw.on = false; char m[96]; snprintf(m, sizeof m, "Room %04X not heard on channel %u.", jw.code, radio.channel()); setNote(m); forcePush = true;
  }
}

void runPending(uint32_t now) {
  if (!pending.action || int32_t(now - pending.at) < 0) return;
  const Pending p = pending; pending = Pending{};
  switch (p.action) {
    case DoJoin: {
      jw = JoinWait{}; jw.on = true; jw.code = uint16_t(p.a); jw.sender = p.b; jw.since = now; jw.until = now + 12000; jw.slot = p.slot;
      jw.moved = p.c != radio.channel(); if (jw.moved) applyChannel(uint8_t(p.c));
      char m[96]; snprintf(m, sizeof m, "Looking for room %04X on channel %u...", p.a, radio.channel()); setNote(m);
      break;
    }
    case DoHost: {
      if (radio.channel() != 1) applyChannel(1);
      forgetHost(); use(0); forgetResume();
      const bool ok = radio.host(*sessions[0], p.b, uint16_t(p.a), int(p.c), true, now);
      char m[96]; snprintf(m, sizeof m, ok ? "Hosting %04X, %u seats." : "Host %04X failed.", p.a, p.b); setNote(m);
      break;
    }
    case DoScan:
      // Step channels 1..11 ourselves (the library's idle hop dwells while an
      // in-game room is heard). The soft AP is down meanwhile; ESP-NOW stays on STA.
      homeChannel = radio.channel(); esp_wifi_deauth_sta(0); WiFi.mode(WIFI_STA); scanning = true; scanCh = 0; scanStepAt = now;
      logf("scan: from channel %u", homeChannel);
      break;
    case DoTune: applyChannel(uint8_t(p.a)); setNote("Channel changed."); break;
    case DoWifi: {
      esp_wifi_deauth_sta(0); pickSsid(false); startAp(radio.channel());
      char m[96]; snprintf(m, sizeof m, "Wi-Fi is now %s.", apSsid); setNote(m);
      break;
    }
    default: break;
  }
  forcePush = true;
}

// ------------------------------------------------------------- state push
const char* modeName() {
  const auto& s = game->state;
  if (s.phase == SoulDialProtocol::Client::Joining) return "joining";
  if (s.phase == SoulDialProtocol::Client::Joined) return "joined";
  if (s.phase == SoulDialProtocol::Client::Lost) return "lost";
  return "idle";
}
// Per-seat optional counters sent to the page as "ox" (Day/Night is room-wide: "dn").
static const uint8_t OptionalSeat[] = {Treasure, Radiation, Food, CommanderTax, Shield, Monarch, Initiative, Ascend, KnockedOut};
size_t buildState(char* out, size_t cap) {
  const auto& s = game->state; const bool coord = game->isCoordinator(); const bool act = game->active();
  size_t n = 0; char tmp[64];
  // Once a write is truncated n >= cap (the caller's overflow check) and later writes are skipped,
  // so out + n never points past the buffer.
#define PUT(...) do { if (n < cap) { const int w = snprintf(out + n, cap - n, __VA_ARGS__); if (w > 0) n += size_t(w); } } while (0)
  jstr(tmp, sizeof tmp, nameOf(curSlot), 15);
  PUT("{\"t\":\"s\",\"slot\":%u,", curSlot);
  PUT("\"ch\":%u,\"name\":%s,\"mode\":\"%s\",\"coord\":%d,\"busy\":%d,\"scan\":%d,", radio.channel(), tmp, modeName(),
      coord, pending.action != None || jw.on, scanning);
  jstr(tmp, sizeof tmp, note, 90); PUT("\"note\":%s,", tmp);
  jstr(tmp, sizeof tmp, apSsid, 32); PUT("\"ssid\":%s,", tmp);
  jstr(tmp, sizeof tmp, ssidBase, 32); PUT("\"ssidBase\":%s,\"renamed\":%d,", tmp, ssidRenamed);
  jstr(tmp, sizeof tmp, deckOf(curSlot), 27); PUT("\"deck\":%s,\"couple\":%d,", tmp, coupleCommander);
  { unsigned freeSlots = 0; for (unsigned k = 1; k < MaxSlots; ++k) freeSlots += !slotToken[k][0] && !sessions[k]->active();
    PUT("\"extra\":%d,", sessions[0]->state.phase == SoulDialProtocol::Client::Joined && freeSlots > 0); }
  if (act || s.phase == SoulDialProtocol::Client::Lost) {
    PUT("\"code\":\"%04X\",\"seats\":%u,\"started\":%d,\"sel\":%d,\"claiming\":%d,\"recovering\":%d,\"turnOn\":%d,\"turnKnown\":%d,"
        "\"active\":%u,\"canPass\":%d,\"canPassAny\":%d,\"turns\":%lu,\"rej\":%u,\"conflict\":%d,\"life0\":%d,",
        s.key, s.seats, s.started, s.selected, s.claiming, s.recovering, s.turnEnabled, s.turnKnown, s.activePlayer, s.canPass(),
        s.phase == SoulDialProtocol::Client::Joined && s.started && !s.recovering && s.selected >= 0 && s.turnEnabled && s.turnKnown && !s.turnPending,
        (unsigned long)game->totalTurns(), s.rejectReason, s.resumeConflict, s.startingLife);
    if (act) { const auto* st = game->counter(0, Storm, 255); PUT("\"storm\":%d,", st && st->known ? int(st->value) : -1);
      const auto* dn = game->counter(0, DayNight, 255); PUT("\"dn\":%d,", dn && dn->known ? int(dn->value) : -1); }
    PUT("\"seat\":[");
    for (unsigned i = 0; act && i < s.seats && i < 4; ++i) {
      const char* nm = coord ? game->coordinator.names[i] : s.seatNames[i];
      jstr(tmp, sizeof tmp, nm, 15);
      PUT("%s{\"o\":\"%08lX\",\"n\":%s,\"l\":%d,\"r\":%d,\"me\":%d,\"host\":%d,\"sh\":%u,\"pc\":%u,", i ? "," : "", (unsigned long)s.owner[i], tmp,
          s.life[i], s.known[i] && s.lifeReady[i], s.owner[i] && s.owner[i] == s.id, s.owner[i] && s.owner[i] == s.host,
          s.owner[i] ? seatsOwnedBy(s.owner[i]) : 0u, s.commanderCount[i]);
      jstr(tmp, sizeof tmp, coord ? game->coordinator.decks[i] : s.seatDecks[i], 27); PUT("\"d\":%s,", tmp);
      // Counter values; -1 = not synced yet.
      auto val = [&](unsigned type, unsigned ref) { const auto* c = game->counter(i, type, ref); return c && c->known ? int(c->value) : -1; };
      PUT("\"p\":%d,\"e\":%d,\"x\":%d,\"m\":[", val(Poison, 255), val(Energy, 255), val(Experience, 255));
      for (unsigned t = WhiteMana; t <= ColorlessMana; ++t) PUT("%s%d", t == WhiteMana ? "" : ",", val(t, 255));
      // Optional counters, in OptionalSeat order; -1 = nobody added it to this seat.
      PUT("],\"ox\":[");
      for (unsigned k = 0; k < sizeof OptionalSeat; ++k) PUT("%s%d", k ? "," : "", val(OptionalSeat[k], 255));
      PUT("],\"ca\":[");  // commander A damage received from each source seat
      for (unsigned src = 0; src < s.seats; ++src) PUT("%s%d", src ? "," : "", val(Commander, src));
      PUT("],\"cb\":[");  // commander B (partner) damage, source + 6
      for (unsigned src = 0; src < s.seats; ++src) PUT("%s%d", src ? "," : "", val(Commander, src + 6));
      PUT("]}");
    }
    PUT("],");
  }
  PUT("\"rooms\":[");
  bool first = true; const uint32_t now = vnow();
  for (const auto& e : seen) {
    if (!e.used || now - e.at >= SeenKeepMs) continue;
    PUT("%s{\"code\":\"%04X\",\"seats\":%u,\"game\":%d,\"ch\":%u,\"old\":%d}", first ? "" : ",", e.code, e.seats, e.inGame, e.ch,
        now - e.at >= 15000);
    first = false;
  }
  PUT("]}");
#undef PUT
  return n;
}
// Each slot gets its own view (its seat, name, turn); viewers see slot 0's.
void pushState() {
  static char buf[4096]; static uint32_t clockAt[MaxSlots] = {}; const uint32_t now = vnow();
  const bool force = forcePush; forcePush = false;
  for (unsigned k = 0; k < MaxSlots; ++k) {
    bool any = !k; for (auto id : clients) if (id && slotOfClient(id) == int(k)) any = true;
    if (!any) continue;
    use(k); const size_t n = buildState(buf, sizeof buf);
    if (n >= sizeof buf) { logf("state JSON overflow"); continue; }
    if (!force && !strcmp(buf, lastState[k]) && now - clockAt[k] < 10000) continue;
    memcpy(lastState[k], buf, n + 1); clockAt[k] = now;
    // The game clock is appended after the comparison; the page ticks it locally.
    if (n < 12 || n + 24 >= sizeof buf) continue;
    snprintf(buf + n - 1, sizeof buf - n + 1, ",\"clk\":%lu}", (unsigned long)game->elapsed(now));
    for (auto id : clients) { if (!id) continue; const int s2 = slotOfClient(id); if (s2 == int(k) || (!k && s2 < 0)) ws.text(id, buf); }
  }
  use(0);
}

// --------------------------------------------------------------- web setup
// Runs in the AsyncTCP task: no Session access, only the inbox and this client.
void onWs(AsyncWebSocket* server, AsyncWebSocketClient* c, AwsEventType type, void* arg, uint8_t* data, size_t len) {
  Inbox m{}; m.client = c->id();
  if (type == WS_EVT_CONNECT) {
    if (server->count() > MaxClients) {
      c->text("{\"t\":\"full\",\"msg\":\"Too many browsers are connected to SoulBridge. Close one, then reload.\"}");
      c->close(); return;
    }
    m.kind = 0; m.ip = uint32_t(c->remoteIP());
  } else if (type == WS_EVT_DISCONNECT) m.kind = 1;
  else if (type == WS_EVT_DATA) {
    auto* info = static_cast<AwsFrameInfo*>(arg);
    if (!info->final || info->index || info->len != len || info->opcode != WS_TEXT) return;
    if (uxQueueSpacesAvailable(inbox) <= InboxReserve) {
      c->text("{\"t\":\"r\",\"ok\":false,\"cmd\":\"\",\"msg\":\"Busy: too many commands at once. Try again.\"}"); return;
    }
    m.kind = 2; const size_t k = len < sizeof m.text - 1 ? len : sizeof m.text - 1; memcpy(m.text, data, k); m.text[k] = 0;
  } else return;
  xQueueSend(inbox, &m, m.kind == 2 ? 0 : pdMS_TO_TICKS(20));
}
void servePage(AsyncWebServerRequest* r) {
  Serial.printf("http: page for %s\n", r->client()->remoteIP().toString().c_str());
  AsyncWebServerResponse* res = r->beginResponse(200, "text/html", INDEX_GZ, INDEX_GZ_LEN);
  res->addHeader("Content-Encoding", "gzip"); res->addHeader("Cache-Control", "no-store"); r->send(res);
}
// No captive portal: the OS connectivity checks are answered "online", so
// phones treat SoulBridge as a normal network and the page runs in the real
// browser (the captive mini-browser is killed when the phone sleeps).
// These run in the AsyncTCP task: Serial only (no Session access). Intentional
// (reviewed for Gitea #16): one log line per page load or OS probe, not per loop.
void probeLog(AsyncWebServerRequest* r, const char* what) { Serial.printf("http: %s%s -> %s\n", r->host().c_str(), r->url().c_str(), what); }
void appleOnline(AsyncWebServerRequest* r) {
  probeLog(r, "online (apple)");
  r->send(200, "text/html", "<HTML><HEAD><TITLE>Success</TITLE></HEAD><BODY>Success</BODY></HTML>");
}
void android204(AsyncWebServerRequest* r) { probeLog(r, "204"); r->send(204); }
void text(AsyncWebServerRequest* r, const char* body) { probeLog(r, "online"); r->send(200, "text/plain", body); }
// Our own names get the page; anything else is a plain 404 (never a redirect).
void notFound(AsyncWebServerRequest* r) {
  const String h = r->host();
  if (h == "192.168.4.1" || h.startsWith(HOST_NAME)) { probeLog(r, "page"); r->redirect("/"); return; }
  r->send(404, "text/plain", "Not here. Open http://soulbridge.local/ or http://192.168.4.1/");
}

// /admin status snapshot (see the admin section below).
char adminStatus[1536] = "{}";
portMUX_TYPE adminLock = portMUX_INITIALIZER_UNLOCKED;
static const char AdminPage[] PROGMEM = R"HTML(<!doctype html><html><head><meta charset="utf-8">
<meta name="viewport" content="width=device-width,initial-scale=1"><title>SoulBridge admin</title><style>
:root{color-scheme:light dark;--bg:#fff;--fg:#111;--mu:#666;--ln:#ddd;--ac:#7a3cff}
@media(prefers-color-scheme:dark){:root{--bg:#121214;--fg:#eee;--mu:#999;--ln:#333;--ac:#a98bff}}
body{background:var(--bg);color:var(--fg);font:15px system-ui,sans-serif;margin:0;padding:16px;max-width:640px}
h1{font-size:20px;margin:0 0 4px}p{color:var(--mu);margin:4px 0 12px}table{border-collapse:collapse;width:100%;margin:8px 0 16px}
th,td{text-align:left;padding:6px 4px;border-bottom:1px solid var(--ln);font-size:14px}th{color:var(--mu);font-weight:500}
button{font:inherit;padding:10px 14px;border-radius:8px;border:1px solid var(--ac);background:none;color:var(--ac);margin:0 8px 8px 0}
button.d{background:var(--ac);color:var(--bg)}#msg{min-height:1.4em}</style></head><body>
<h1>SoulBridge admin</h1><p id="sum">Loading…</p>
<h3>Player slots</h3><table><thead><tr><th>Slot</th><th>Name</th><th>Browser</th><th>Room</th></tr></thead><tbody id="slots"></tbody></table>
<h3>Connected browsers</h3><table><thead><tr><th>Socket</th><th>IP</th><th>Slot</th></tr></thead><tbody id="br"></tbody></table>
<button onclick="act('kick','Disconnect every browser? Pages reconnect by themselves and keep their slots.')">Disconnect all browsers</button>
<button class="d" onclick="act('reset','Reset players? Every browser is disconnected and slots are handed out again in the order phones reconnect. Rooms in progress keep their seats.')">Reset players</button>
<p id="msg"></p><p><a href="/">Back to SoulBridge</a></p><script>
const $=id=>document.getElementById(id),e=s=>String(s).replace(/[&<>]/g,c=>({'&':'&amp;','<':'&lt;','>':'&gt;'}[c]));
async function load(){try{const s=await(await fetch('/admin/status',{cache:'no-store'})).json();
$('sum').textContent=`${s.stations} phone(s) on Wi-Fi · ${s.sockets} socket(s) · up ${Math.floor(s.uptime/60)} min · ${Math.round(s.heap/1024)} KB free`;
$('slots').innerHTML=s.slots.map(x=>`<tr><td>${x.slot+1}</td><td>${e(x.name)}</td><td>${x.online?'online':x.claimed?'away (seat kept)':'free'}</td><td>${x.room}</td></tr>`).join('');
$('br').innerHTML=s.browsers.map(b=>`<tr><td>${b.ws}${b.stalled?' (stalled)':''}</td><td>${b.ip}</td><td>${b.slot>=0?'Player '+(b.slot+1):'view only'}</td></tr>`).join('')||'<tr><td colspan=3>none</td></tr>'}
catch(_){$('sum').textContent='Board not reachable.'}}
async function act(w,q){if(!confirm(q))return;const r=await fetch('/admin/'+w,{method:'POST'});$('msg').textContent=r.ok?'Done.':'Failed: '+r.status;setTimeout(load,600)}
load();setInterval(load,2000)</script></body></html>)HTML";
void adminQueue(AsyncWebServerRequest* r, const char* what) {
  Inbox m{}; m.kind = 3; snprintf(m.text, sizeof m.text, "%s", what);
  if (xQueueSend(inbox, &m, pdMS_TO_TICKS(50)) != pdTRUE) { r->send(503, "application/json", "{\"ok\":false,\"msg\":\"busy\"}"); return; }
  Serial.printf("http: admin %s from %s\n", what, r->client()->remoteIP().toString().c_str());
  r->send(200, "application/json", "{\"ok\":true}");
}
void serveAdminStatus(AsyncWebServerRequest* r) {
  static char copy[sizeof adminStatus];
  portENTER_CRITICAL(&adminLock); memcpy(copy, adminStatus, sizeof copy); portEXIT_CRITICAL(&adminLock);
  AsyncWebServerResponse* res = r->beginResponse(200, "application/json", copy);
  res->addHeader("Cache-Control", "no-store"); r->send(res);
}

void dropClient(uint32_t client, const char* why) {
  bool known = false;
  for (auto& id : clients) if (id == client) { id = 0; known = true; }
  if (auto* c = infoOf(client)) { *c = ClientInfo{}; known = true; }
  if (!known) return;
  logf("ws: client %lu %s", (unsigned long)client, why);
  // Keep slot tokens: a sleeping phone reclaims its seat when it wakes.
  // Without a token (older page), hand slot 0 to the oldest viewer.
  for (unsigned k = 0; k < MaxSlots; ++k) if (slotClient[k] == client) {
    slotClient[k] = 0;
    if (!k && !controllerToken[0]) for (auto id : clients) if (id && slotOfClient(id) < 0) { controller = id; break; }
  }
  sendRoles();
}
// Once a second: forget sockets that are gone (a missed disconnect event), and
// close ones that stopped reading (their send queue full for 10 s).
void checkClients(uint32_t now) {
  for (auto& c : clientInfo) {
    if (!c.id) continue;
    if (!ws.hasClient(c.id)) { dropClient(c.id, "gone"); continue; }
    if (ws.availableForWrite(c.id)) { c.fullSince = 0; continue; }
    if (!c.fullSince) c.fullSince = now ? now : 1;
    else if (now - c.fullSince >= 10000) { logf("ws: client %lu stalled; closing it", (unsigned long)c.id); ws.close(c.id); dropClient(c.id, "closed"); }
  }
}

// A slot can go to a new browser when nobody holds it, or when its browser is
// gone and it is not in (or joining) a room. A seated phone that sleeps keeps it.
bool slotFree(unsigned k) {
  if (!tokenOf(k)[0]) return !slotClient[k];
  const bool joining = (jw.on && jw.slot == k) || (pending.action == DoJoin && pending.slot == k);
  return !slotOnline(k) && !sessions[k]->active() && sessions[k]->state.phase != SoulDialProtocol::Client::Lost && !joining;
}
// Remember which phone plays each slot (see slotIp); called each second and on hello.
void notePhones(uint32_t now) {
  for (auto& c : clientInfo) {
    if (!c.id) continue;
    const int k = slotOfClient(c.id);
    if (k < 0) continue;
    if (c.ip) { slotIp[k] = IPAddress(c.ip); slotIpAt[k] = now ? now : 1; }
  }
}
// The slot this phone plays: one of its other sockets holds it, or it played it
// in the last SlotIpKeepMs. -1 if none.
int phoneSlot(uint32_t client, const IPAddress& ip, uint32_t now) {
  for (auto& c : clientInfo) {
    if (!c.id || c.id == client) continue;
    const int k = c.ip && IPAddress(c.ip) == ip && ws.hasClient(c.id) ? slotOfClient(c.id) : -1;
    if (k >= 0) return k;
  }
  for (unsigned k = 0; k < MaxSlots; ++k)
    if (slotIpAt[k] && slotIp[k] == ip && tokenOf(k)[0] && now - slotIpAt[k] < SlotIpKeepMs) return int(k);
  return -1;
}
// Every browser is its own player: give a new one the first free slot (with fresh labels).
int seatBrowser(uint32_t id, const char* tok) {
  for (unsigned k = 0; k < MaxSlots; ++k) {
    if (!slotFree(k)) continue;
    memcpy(tokenOf(k), tok, 24); snprintf(nameOf(k), 16, "Player %u", k + 1); deckOf(k)[0] = 0;
    if (!k) { prefs.putString("name", playerName); prefs.putString("deck", deckName); }
    saveSlot(k); sessions[k]->labels(nameOf(k), deckOf(k)); slotClient[k] = id;
    logf("slot %u: given to a new browser", k); return int(k);
  }
  return -1;
}

// ------------------------------------------------------------------ admin
// /admin: see which browser holds which slot, and clear things up when a slept
// phone's socket still looks connected and keeps its slot (new browsers then
// land on Player 2 or view only). Anyone on the board's Wi-Fi can open it.
// The page posts to /admin/kick or /admin/reset; the AsyncTCP task only queues
// the action, and the loop runs it. /admin/status is a snapshot the loop
// rebuilds once a second, so the web task never touches Sessions.
const char* phaseName(const Session& g) {
  switch (g.state.phase) {
    case SoulDialProtocol::Client::Joining: return "joining";
    case SoulDialProtocol::Client::Joined: return "joined";
    case SoulDialProtocol::Client::Lost: return "lost";
    default: return "idle";
  }
}
void buildAdminStatus() {
  char b[sizeof adminStatus], q[40]; size_t n = 0;
  auto put = [&](const char* fmt, auto... a) { if (n < sizeof b) n += snprintf(b + n, sizeof b - n, fmt, a...); };
  put("{\"uptime\":%lu,\"heap\":%u,\"stations\":%u,\"sockets\":%u,\"slots\":[", (unsigned long)(millis() / 1000),
      (unsigned)ESP.getFreeHeap(), (unsigned)WiFi.softAPgetStationNum(), (unsigned)ws.count());
  for (unsigned k = 0; k < MaxSlots; ++k) {
    jstr(q, sizeof q, nameOf(k), 15);
    put("%s{\"slot\":%u,\"name\":%s,\"claimed\":%s,\"online\":%s,\"ws\":%lu,\"room\":\"%s\"}", k ? "," : "", k, q,
        tokenOf(k)[0] ? "true" : "false", slotOnline(k) ? "true" : "false", (unsigned long)slotClient[k], phaseName(*sessions[k]));
  }
  put("],\"browsers\":[");
  bool first = true;
  for (auto& c : clientInfo) {
    if (!c.id) continue;
    put("%s{\"ws\":%lu,\"ip\":\"%s\",\"slot\":%d,\"stalled\":%s}", first ? "" : ",", (unsigned long)c.id,
        c.ip ? IPAddress(c.ip).toString().c_str() : "?", slotOfClient(c.id), c.fullSince ? "true" : "false");
    first = false;
  }
  put("]}");
  if (n >= sizeof b) snprintf(b, sizeof b, "{\"error\":\"status too long\"}");
  portENTER_CRITICAL(&adminLock); memcpy(adminStatus, b, sizeof b); portEXIT_CRITICAL(&adminLock);
}
// Close every socket and forget them; the pages reconnect within a few seconds
// and say hello again, so a phone with its token gets its own slot back.
void adminDisconnectAll() {
  ws.closeAll(1001, "SoulBridge admin: reconnecting");
  memset(clients, 0, sizeof clients);
  for (auto& c : clientInfo) c = ClientInfo{};
  memset(slotClient, 0, sizeof slotClient);
}
// Forget every slot's browser token (and name): the next browsers to connect
// take slots in the order they say hello. Slot 0 in a room keeps its seat; the
// browser that takes it plays it. Extra slots (1-3) leave their room: a freed
// slot in a room is never handed out again, so its seat would be stuck.
void adminResetPlayers() {
  for (unsigned k = 1; k < MaxSlots; ++k) {
    use(k);
    if (game->active()) { const Result r = execute("leave"); logf("slot %u: %s", k, r.msg); }
  }
  use(0);
  for (unsigned k = 0; k < MaxSlots; ++k) {
    tokenOf(k)[0] = 0; slotIpAt[k] = 0; snprintf(nameOf(k), 16, "Player %u", k + 1);
    if (!k) prefs.putString("name", playerName);
    saveSlot(k); sessions[k]->labels(nameOf(k), deckOf(k));
  }
  adminDisconnectAll();
}
void runAdmin(const char* what) {
  if (!strcmp(what, "kick")) { adminDisconnectAll(); logf("admin: disconnected all browsers"); }
  else if (!strcmp(what, "reset")) { adminResetPlayers(); logf("admin: reset players and disconnected all browsers"); }
  buildAdminStatus();
}

void handleInbox() {
  Inbox m;
  while (xQueueReceive(inbox, &m, 0) == pdTRUE) {
    if (m.kind == 0) {
      bool placed = false;
      for (auto& id : clients) if (!id) { id = m.client; placed = true; break; }
      for (auto& c : clientInfo) if (!c.id) { c = ClientInfo{}; c.id = m.client; c.ip = m.ip; break; }
      if (!placed) {  // the table is full of sockets not yet seen gone: refuse rather than starve
        ws.text(m.client, "{\"t\":\"full\",\"msg\":\"SoulBridge is busy. Reload in a moment.\"}"); ws.close(m.client);
        if (auto* c = infoOf(m.client)) *c = ClientInfo{};
        continue;
      }
      logf("ws: client %lu connected", (unsigned long)m.client);
      sendRole(m.client); forcePush = true;  // role is settled by its hello
    } else if (m.kind == 1) {
      dropClient(m.client, "left");
    } else if (m.kind == 3) {
      runAdmin(m.text);
    } else {
      char tok[24] = ""; const bool hello = !strncmp(m.text, "hello", 5) && (m.text[5] == 0 || m.text[5] == ' ');
      const bool take = !strncmp(m.text, "takeover", 8) && (m.text[8] == 0 || m.text[8] == ' ');
      if (hello || take) { const char* t = m.text + (hello ? 5 : 8); while (*t == ' ') ++t; cleanLabel(tok, t, sizeof tok - 1);
        if (auto* c = infoOf(m.client)) memcpy(c->token, tok, sizeof tok); }
      if (take) {  // become the board's main player (slot 0)
        const int had = slotOfClient(m.client);
        if (had > 0) { reply(m.client, false, m.text, "You already have your own player slot."); continue; }
        for (unsigned k = 0; k < MaxSlots; ++k) if (slotClient[k] == m.client) slotClient[k] = 0;
        controller = m.client; if (tok[0]) { memcpy(controllerToken, tok, sizeof tok); saveSlot(0); }
        sendRoles(); reply(m.client, true, "takeover", "You are the main player now."); forcePush = true; continue;
      }
      if (hello) {
        bool bound = false;
        for (unsigned k = 0; k < MaxSlots && tok[0]; ++k) if (!strcmp(tok, tokenOf(k))) { slotClient[k] = m.client; bound = true; }  // seat is back
        // The same phone's other tab can carry another token (soulbridge.local and
        // 192.168.4.1 keep separate storage); every phone has its own IP on this
        // network, so a socket from a seated phone's IP shares that seat.
        if (ClientInfo* me = infoOf(m.client)) if (!bound && tok[0] && me->ip && ws.hasClient(m.client)) {
          const int k = phoneSlot(m.client, IPAddress(me->ip), millis());
          if (k >= 0) {
            memcpy(me->token, tokenOf(unsigned(k)), sizeof me->token);
            logf("ws: client %lu shares slot %d with its phone's other tab", (unsigned long)m.client, k);
            bound = true;
          }
        }
        if (!bound && tok[0]) seatBrowser(m.client, tok);
        else if (!bound && !controller) controller = m.client;  // an older page without a token
        notePhones(millis());
        const int k = slotOfClient(m.client);
        logf("ws: client %lu is %s %d", (unsigned long)m.client, k >= 0 ? "player slot" : "view only", k);
        sendRoles(); forcePush = true; continue;
      }
      if (!strcmp(m.text, "joinplayer")) {  // a viewer becomes an extra player in this room
        auto* ci = infoOf(m.client); unsigned idx = 0; int free = -1;
        for (unsigned k = 1; k < MaxSlots && free < 0; ++k) if (!slotToken[k][0] && !sessions[k]->active()) free = int(k);
        if (slotOfClient(m.client) >= 0) { reply(m.client, false, m.text, "You are already a player."); continue; }
        if (!ci || !ci->token[0]) { reply(m.client, false, m.text, "Reload the page and try again."); continue; }
        if (sessions[0]->state.phase != SoulDialProtocol::Client::Joined) { reply(m.client, false, m.text, "The main player must be in a room first."); continue; }
        if (free < 0) { reply(m.client, false, m.text, "No free player slot on this board."); continue; }
        if (!lobbyOfRoom(idx)) { reply(m.client, false, m.text, "Room not heard yet. Try again in a few seconds."); continue; }
        const unsigned k = unsigned(free);
        memcpy(slotToken[k], ci->token, 24); snprintf(slotName[k], 16, "Player %u", k + 1); slotDeck[k][0] = 0; saveSlot(k);
        sessions[k]->labels(slotName[k], slotDeck[k]);
        const bool ok = radio.joinSame(*sessions[k], idx, vnow());
        if (ok) slotClient[k] = m.client; else { slotToken[k][0] = 0; saveSlot(k); }
        logf("slot %u: %s", k, ok ? "joining the room as another player" : "join failed");
        sendRoles(); reply(m.client, ok, m.text, ok ? "Joining as another player: claim a seat." : "Could not join."); forcePush = true; continue;
      }
      const int k = slotOfClient(m.client);
      if (k < 0) { reply(m.client, false, m.text, "View only: tap \"Join as a player\" or \"Take over\"."); continue; }
      const bool secret = !strncmp(m.text, "wifi ", 5);  // carries the password: never echoed or logged
      logf("ws[%d]> %s", k, secret ? "wifi (settings)" : m.text);
      use(unsigned(k)); const Result r = execute(m.text);
      use(0);
      reply(m.client, r.ok, secret ? "wifi" : m.text, r.msg); forcePush = true;
    }
  }
}

// ------------------------------------------------------------------ main
char command[128]; unsigned used = 0;
uint32_t radioFailedAt = 0;  // setup() could not start ESP-NOW

void setup() {
  Serial.begin(115200);
#if ARDUINO_USB_CDC_ON_BOOT && ARDUINO_USB_MODE
  Serial.setTxTimeoutMs(0);  // ESP32-S3 USB CDC: never stall the loop when no host is listening
#endif
  delay(500);
  Serial.println("\nSoulBridge starting");
  prefs.begin("soulbridge", false);
  String saved = prefs.isKey("name") ? prefs.getString("name", "Phone") : String("Phone"); snprintf(playerName, sizeof playerName, "%s", saved.c_str());
  if (prefs.isKey("deck")) snprintf(deckName, sizeof deckName, "%s", prefs.getString("deck", "").c_str());
  if (prefs.isKey("couple")) coupleCommander = prefs.getBool("couple", true);
  if (prefs.isKey("apssid")) snprintf(ssidBase, sizeof ssidBase, "%s", prefs.getString("apssid", DEFAULT_SSID).c_str());
  if (prefs.isKey("appass")) snprintf(apPass, sizeof apPass, "%s", prefs.getString("appass", SOULBRIDGE_AP_PASS).c_str());
  inbox = xQueueCreate(InboxSize, sizeof(Inbox));

  WiFi.persistent(false);
  WiFi.mode(WIFI_STA);
#if SOC_WIFI_SUPPORT_5G
  // Soul Dial and the soft AP live on 2.4 GHz channels 1-11; skipping 5 GHz keeps scans short (~2 s, not ~9).
  WiFi.setBandMode(WIFI_BAND_MODE_2G_ONLY);
#endif
#if SOULBRIDGE_PRINTER
  printer::begin();  // Bluetooth before Wi-Fi: with both on, Wi-Fi must allow modem sleep
#endif
  pickSsid(true);
  WiFi.mode(WIFI_AP_STA);
  if (!startAp(1)) Serial.println("softAP failed");
  recheckAt = millis() + 4000 + esp_random() % 3000;
  // ESP-NOW failing to start leaves nothing to serve. Retry, then say so in the network name
  // (NAME-ERR, visible without a serial cable) and restart the board from loop() after 30 s.
  bool radioOk = false;
  for (unsigned i = 0; i < 3 && !radioOk; ++i) if (!(radioOk = radio.begin(1, true))) { Serial.println("Radio failed."); delay(500); }
  if (!radioOk) {
    snprintf(apSsid, sizeof apSsid, "%.28s-ERR", ssidBase); startAp(1); radioFailedAt = millis() | 1;
    logf("Radio failed. Network renamed %s; restarting in 30 s.", apSsid); return;
  }
  radio.hopping = false;
  radio.loopback = true;  // our sessions hear each other (we may host a room our other phones join)
  loadSlots();
  static Session s0(radio.deviceId(0), EspNowRadio::send, &radio), s1(radio.deviceId(1), EspNowRadio::send, &radio),
                 s2(radio.deviceId(2), EspNowRadio::send, &radio), s3(radio.deviceId(3), EspNowRadio::send, &radio);
  sessions[0] = &s0; sessions[1] = &s1; sessions[2] = &s2; sessions[3] = &s3;
  for (unsigned k = 0; k < MaxSlots; ++k) sessions[k]->labels(nameOf(k), deckOf(k));
  use(0);

  loadBook(); loadRoomLabels();
  if (prefs.isKey("ctl")) snprintf(controllerToken, sizeof controllerToken, "%s", prefs.getString("ctl", "").c_str());
  restoreHostRoom();
  for (unsigned k = 0; k < MaxSlots; ++k) { use(k); if (!(k == 0 && sessions[0]->active())) restoreResume(); }
  use(0);
  dns.setErrorReplyCode(DNSReplyCode::NoError);
  dns.start(53, "*", AP_IP);

  ws.onEvent(onWs);
  server.addHandler(&ws);
  server.on("/", HTTP_GET, servePage);
  server.on("/index.html", HTTP_GET, servePage);
  server.on("/hotspot-detect.html", HTTP_ANY, appleOnline);          // Apple
  server.on("/library/test/success.html", HTTP_ANY, appleOnline);
  server.on("/generate_204", HTTP_ANY, android204);                  // Android / Chrome
  server.on("/gen_204", HTTP_ANY, android204);
  server.on("/connecttest.txt", HTTP_ANY, [](AsyncWebServerRequest* r) { text(r, "Microsoft Connect Test"); });  // Windows
  server.on("/ncsi.txt", HTTP_ANY, [](AsyncWebServerRequest* r) { text(r, "Microsoft NCSI"); });
  server.on("/success.txt", HTTP_ANY, [](AsyncWebServerRequest* r) { text(r, "success\n"); });  // Firefox
  // Before "/admin": the library also matches "/admin" for "/admin/...".
  server.on("/admin/status", HTTP_GET, serveAdminStatus);
  server.on("/admin/kick", HTTP_POST, [](AsyncWebServerRequest* r) { adminQueue(r, "kick"); });
  server.on("/admin/reset", HTTP_POST, [](AsyncWebServerRequest* r) { adminQueue(r, "reset"); });
  server.on("/admin", HTTP_GET, [](AsyncWebServerRequest* r) {
    AsyncWebServerResponse* res = r->beginResponse(200, "text/html", AdminPage); res->addHeader("Cache-Control", "no-store"); r->send(res); });
#if SOULBRIDGE_PRINTER
  printer::addRoutes(server);
#endif
  server.onNotFound(notFound);
  server.begin();
  if (MDNS.begin(HOST_NAME)) MDNS.addService("http", "tcp", 80); else Serial.println("mDNS failed");

  logf("dhcp: %s", SOULBRIDGE_NO_GATEWAY ? "no router/DNS offered (phones keep cellular)" : "router + DNS offered");
  logf("AP %s (WPA2) up on channel %u, ip %s, bssid %s; device id %08lX; player name %s", apSsid, radio.channel(),
       WiFi.softAPIP().toString().c_str(), WiFi.softAPmacAddress().c_str(), (unsigned long)radio.deviceId(), playerName);
  help();
}

// Intentional (reviewed for Gitea #15): no loop watchdog yet. A false trip
// reboots the board mid-game; the slowest blocking call is the Wi-Fi rename
// scan (pickSsid, ~2 s). enableLoopWDT() is the one-liner once a hardware
// soak test shows no false trips.
void loop() {
  if (!game) { if (radioFailedAt && millis() - radioFailedAt >= 30000) ESP.restart(); delay(10); return; }
  const uint32_t now = vnow();
  radio.poll(sessions, MaxSlots, now);
  dns.processNextRequest();
  handleInbox();
  runPending(now);
  trackRooms(now);
  runJoinWait(now);
  recheckSsid(millis());
  if (scanning && int32_t(now - scanStepAt) >= 0) {
    if (scanCh < 11) {
      ++scanCh; const bool ok = radio.tune(scanCh); scanStepAt = now + 1000;
      logf("scan: ch %u %s rf %u", scanCh, ok ? "ok" : "FAILED", radioChannel());
    } else {
      scanning = false; applyChannel(homeChannel);
      unsigned found = 0; for (auto& e : seen) found += e.used;
      char m[64]; snprintf(m, sizeof m, "Scan done: %u room(s).", found); setNote(m); forcePush = true;
    }
  }
  while (Serial.available()) {
    char ch = Serial.read(); if (ch == '\r') continue;
    if (ch == '\n') { command[used] = 0; if (used) { use(serialSlot); const Result r = execute(command); use(0); Serial.println(r.msg); } used = 0; }
    else if (used < sizeof command - 1) command[used++] = ch;
  }
  static uint32_t pushedAt = 0, shownAt = 0, cleanAt = 0, saveAt = 0, lastPhase = 255;
  if (game->state.phase != lastPhase) { lastPhase = game->state.phase; logf("phase -> %s", modeName()); forcePush = true; }
  if (now - pushedAt >= 150) { pushedAt = now; pushState(); }
  if (now - saveAt >= 100) { saveAt = now; saveHost(now); }
  if (now - cleanAt >= 1000) { cleanAt = now; ws.cleanupClients(MaxClients + 4); checkClients(now); notePhones(now); buildAdminStatus(); tendNames(now); saveHostClock(now); watchHost(now); }
  if (now - shownAt >= 5000) { shownAt = now; printStatus();
    for (unsigned k = 0; k < MaxSlots; ++k) { use(k); if (game->active()) saveResume(); } use(0); }
  delay(1);
}
