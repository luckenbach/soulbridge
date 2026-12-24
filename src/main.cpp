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
#include <dhcpserver/dhcpserver.h>
#include <Preferences.h>
#include <AsyncTCP.h>
#include <ESPAsyncWebServer.h>
#include <OpenLifeCounterEspNow.h>
#include "ap_secret.h"   // generated at build time from $SOULBRIDGE_AP_PASS
#include "web_index.h"   // generated: gzipped web/index.html
using namespace OpenLifeCounter;

static const char* const AP_SSID = "SoulBridge";
static const IPAddress AP_IP(192, 168, 4, 1);
static const char* const HOST_NAME = "soulbridge";  // http://soulbridge.local/ (mDNS) and http://soulbridge/ (DNS)

EspNowRadio radio;
Session* game = nullptr;
AsyncWebServer server(80);
AsyncWebSocket ws("/ws");
DNSServer dns;
Preferences prefs;
char playerName[16] = "Phone";
char deckName[28] = "";
bool coupleCommander = true;  // commander damage also lowers life (Soul Dial default)

// ---------------------------------------------------------------- web inbox
struct Inbox { uint32_t client; uint8_t kind; char text[96]; };  // kind 0 connect, 1 disconnect, 2 text
QueueHandle_t inbox;
static const unsigned MaxClients = 8;
uint32_t clients[MaxClients] = {};   // connected ws ids, oldest first
uint32_t controller = 0;             // ws id allowed to act as the player; 0 = none
// The player's browser keeps a random token (localStorage) and sends it in
// "hello TOKEN": a phone that slept and reconnects reclaims the player role
// even before its old socket times out. Kept in NVS across reboots.
char controllerToken[24] = "";

// --------------------------------------------------------- deferred actions
// Channel moves drop AP stations, so the UI gets a notice first and the move
// runs a moment later from loop().
enum Action : uint8_t { None, DoJoin, DoHost, DoScan, DoTune };
struct Pending { Action action = None; uint32_t at = 0; unsigned a = 0, b = 0, c = 0; } pending;
bool scanning = false; uint32_t scanStepAt = 0; uint8_t scanCh = 0, homeChannel = 1;
bool forcePush = true;
// Rooms seen recently, kept longer than the radio's 15 s lobby list so rooms
// found by a scan on other channels stay joinable while the phone reconnects.
struct Seen { bool used = false; uint16_t code = 0; uint32_t sender = 0; uint8_t seats = 0, ch = 1; bool inGame = false; uint32_t at = 0; } seen[8];
static const uint32_t SeenKeepMs = 90000;
// A join waits for a fresh beacon on the room's channel, then joins pinned to it.
struct JoinWait { bool on = false, moved = false; uint16_t code = 0; uint32_t sender = 0, since = 0, until = 0; } jw;
char lastState[4096];
char note[96] = "";  // last notable event, shown in the UI

// ------------------------------------------------------------------ helpers
void logf(const char* fmt, ...) {
  char b[192]; va_list ap; va_start(ap, fmt); vsnprintf(b, sizeof b, fmt, ap); va_end(ap);
  Serial.println(b);
}
void setNote(const char* s) { snprintf(note, sizeof note, "%s", s); logf("note: %s", note); }

// JSON string escape for short ASCII labels.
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
  char b[48]; snprintf(b, sizeof b, "{\"t\":\"role\",\"ctl\":%s}", id == controller ? "true" : "false");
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
  const bool ok = WiFi.softAP(AP_SSID, SOULBRIDGE_AP_PASS, ch, 0, 4);
  if (ok) dhcpNoGateway();
  return ok;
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
  if (moving || a == DoScan) broadcastMove(a == DoScan ? 0 : targetCh, why);
  pending.action = a; pending.a = x; pending.b = y; pending.c = z;
  pending.at = millis() + ((moving || a == DoScan) ? 600 : 0);
}

// ------------------------------------------------------------- resume ticket
// A joined seat survives a reboot/reflash: the ticket (room, seat, host MAC,
// channel) is kept in NVS and restored at boot. Leaving clears it.
uint8_t savedTicket[SoulDialProtocol::ResumeSize] = {};
void forgetResume() { memset(savedTicket, 0, sizeof savedTicket); prefs.remove("resume"); }
void saveResume() {
  SoulDialProtocol::ResumeTicket t; uint8_t b[SoulDialProtocol::ResumeSize];
  if (!radio.ticket(*game, t) || !SoulDialProtocol::encodeResume(t, b) || !memcmp(b, savedTicket, sizeof b)) return;
  memcpy(savedTicket, b, sizeof b); prefs.putBytes("resume", b, sizeof b);
  logf("resume: saved seat %u of %04X", t.seat + 1, t.key);
}
void restoreResume() {
  uint8_t b[SoulDialProtocol::ResumeSize]; SoulDialProtocol::ResumeTicket t;
  if (!prefs.isKey("resume") || prefs.getBytesLength("resume") != sizeof b || prefs.getBytes("resume", b, sizeof b) != sizeof b) return;
  if (!SoulDialProtocol::decodeResume(b, sizeof b, t) || t.self != radio.deviceId()) { forgetResume(); return; }
  if (t.channel != radio.channel()) applyChannel(t.channel);
  const bool ok = radio.restore(*game, t, millis());
  memcpy(savedTicket, b, sizeof b);
  char m[96]; snprintf(m, sizeof m, ok ? "Resuming seat %u in %04X..." : "Could not resume %04X.", t.seat + 1, t.key); setNote(m);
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
void help() {
  Serial.println("SerialCounter: l=list rooms; h HEXCODE SEATS=create; j INDEX=join; J INDEX CH=join forcing channel; c SEAT=claim; s=start; "
                 "+/-=own life; L SEAT DELTA=edit any seat life; p=pass; q=leave; t=turn tracking; e/x/m/o=energy/exp/white mana/poison up; k=partner");
  Serial.println("Bridge: name NAME; host CODE SEATS [LIFE]; join IDX [CODE]; claim S; life SEAT DELTA; start; pass; leave; scan; tune CH; status; json; rooms");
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
  cleanLabel(deckName, in, 27); prefs.putString("deck", deckName); game->labels(playerName, deckName);
}
bool setName(const char* in) {
  char n[16]; unsigned k = 0;
  while (*in == ' ') ++in;
  for (; *in && k < 15; ++in) if ((uint8_t)*in >= 32 && (uint8_t)*in < 127 && *in != '"' && *in != '\\') n[k++] = *in;
  while (k && n[k - 1] == ' ') --k;
  n[k] = 0; if (!k) return false;
  memcpy(playerName, n, k + 1); prefs.putString("name", playerName); game->labels(playerName, deckName);
  return true;
}

Result execute(const char* line) {
  const uint32_t now = millis();
  char verb[12] = ""; int n = 0; sscanf(line, "%11s%n", verb, &n);
  const char* args = line + n;
  unsigned a = 0, b = 0, c = 0; int d = 0;
  auto is = [&](const char* w) { return !strcmp(verb, w); };

  if (is("name")) return setName(args) ? res(true, "Name set to %s.", playerName) : res(false, "Enter a name (letters, up to 15).");
  if (is("deck")) { setDeck(args); return res(true, deckName[0] ? "Deck set to %s." : "Deck cleared.", deckName); }
  if (is("couple")) {
    if (sscanf(args, "%u", &a) != 1) return res(false, "couple 0|1");
    coupleCommander = a; prefs.putBool("couple", coupleCommander);
    return res(true, coupleCommander ? "Commander damage also lowers life." : "Commander damage no longer changes life.");
  }
  if (is("ctr")) {
    // ctr SEAT TYPE DELTA [REF]: TYPE per OpenLifeCounter::Counter; REF for commander damage
    unsigned ref = 255;
    if (sscanf(args, "%u %u %d %u", &a, &b, &d, &ref) < 3 || !d || d < -99 || d > 99) return res(false, "ctr SEAT TYPE DELTA [REF]");
    const bool okType = b == Poison || b == Energy || b == Experience || b == Commander || (b >= WhiteMana && b <= ColorlessMana) || b == Storm;
    if (!okType) return res(false, "Unknown counter.");
    if (b == Commander && ref == 255) return res(false, "Commander damage needs a source seat.");
    if (b != Commander) ref = 255;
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
  if (is("json")) { Serial.println(lastState); return res(true, "ok"); }
  if (is("status")) { printStatus(); return res(true, "ok"); }
  if (is("l") || is("rooms")) { printRooms(); forcePush = true; return res(true, "Rooms refreshed."); }
  if (is("scan")) {
    if (game->active()) return res(false, "Leave the room before scanning.");
    if (scanning || pending.action) return res(false, "Busy.");
    schedule(DoScan, 0, 0, 0, 0, "Scanning channels 1-11 (~12 s). Wi-Fi drops; rejoin SoulBridge if it does not reconnect.");
    return res(true, "Scanning all channels.");
  }
  if (is("tune")) {
    if (sscanf(args, "%u", &a) != 1 || a < 1 || a > 11) return res(false, "tune CH (1-11)");
    if (game->active()) return res(false, "Leave the room first.");
    schedule(DoTune, a, a, 0, 0, "Moving to another channel.");
    return res(true, "Moving to channel %u.", a);
  }
  if (is("h") || is("host")) {
    c = 40; const int got = sscanf(args, "%x %u %u", &a, &b, &c);
    if (got < 2 || !a || a > 0xffff || b < 2 || b > 4 || (c != 20 && c != 30 && c != 40)) return res(false, "Use a 4-hex code, 2-4 seats, life 20/30/40.");
    if (game->active()) return res(false, "Leave the current room first.");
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
    if (!is("J")) ch = target->ch;
    schedule(DoJoin, ch, target->code, target->sender, ch, "Joining a room on another channel.");
    return res(true, "Joining %04X on channel %u.", target->code, ch);
  }
  if (is("c") || is("claim")) {
    if (sscanf(args, "%u", &a) != 1) return res(false, "claim SEAT");
    return game->claim(a, now) ? res(true, "Claim sent for seat %u.", a + 1) : res(false, "Can't claim that seat now.");
  }
  if (is("life") || is("L")) {
    if (sscanf(args, "%u %d", &a, &d) != 2 || !d || d < -99 || d > 99) return res(false, "life SEAT DELTA");
    return game->adjustSeat(a, d, now) ? res(true, "Seat %u %+d sent.", a + 1, d) : res(false, SYNC_HINT);
  }
  if (is("q") || is("leave")) { game->leave(now); forgetResume(); return res(true, "Left the room."); }
  if (is("s") || is("start")) return game->start(now) ? res(true, "Game starting.") : res(false, "Only the host can start, once seats are claimed.");
  if (is("p") || is("pass")) return game->pass(now) ? res(true, "Turn passed.") : res(false, "Not your turn (or turn not synced).");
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
    const bool ok = radio.join(*game, i, now);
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
      jw = JoinWait{}; jw.on = true; jw.code = uint16_t(p.a); jw.sender = p.b; jw.since = now; jw.until = now + 12000;
      jw.moved = p.c != radio.channel(); if (jw.moved) applyChannel(uint8_t(p.c));
      char m[96]; snprintf(m, sizeof m, "Looking for room %04X on channel %u...", p.a, radio.channel()); setNote(m);
      break;
    }
    case DoHost: {
      if (radio.channel() != 1) applyChannel(1);
      const bool ok = radio.host(*game, p.b, uint16_t(p.a), int(p.c), true, now);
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
size_t buildState(char* out, size_t cap) {
  const auto& s = game->state; const bool coord = game->isCoordinator(); const bool act = game->active();
  size_t n = 0; char tmp[64];
#define PUT(...) do { int w = snprintf(out + n, n < cap ? cap - n : 0, __VA_ARGS__); if (w > 0) n += size_t(w); } while (0)
  jstr(tmp, sizeof tmp, playerName, 15);
  PUT("{\"t\":\"s\",\"ch\":%u,\"name\":%s,\"mode\":\"%s\",\"coord\":%d,\"busy\":%d,\"scan\":%d,", radio.channel(), tmp, modeName(),
      coord, pending.action != None || jw.on, scanning);
  jstr(tmp, sizeof tmp, note, 90); PUT("\"note\":%s,", tmp);
  jstr(tmp, sizeof tmp, deckName, 27); PUT("\"deck\":%s,\"couple\":%d,", tmp, coupleCommander);
  if (act || s.phase == SoulDialProtocol::Client::Lost) {
    PUT("\"code\":\"%04X\",\"seats\":%u,\"started\":%d,\"sel\":%d,\"claiming\":%d,\"recovering\":%d,\"turnOn\":%d,\"turnKnown\":%d,"
        "\"active\":%u,\"canPass\":%d,\"turns\":%lu,\"rej\":%u,\"conflict\":%d,\"life0\":%d,",
        s.key, s.seats, s.started, s.selected, s.claiming, s.recovering, s.turnEnabled, s.turnKnown, s.activePlayer, s.canPass(),
        (unsigned long)game->totalTurns(), s.rejectReason, s.resumeConflict, s.startingLife);
    if (act) { const auto* st = game->counter(0, Storm, 255); PUT("\"storm\":%d,", st && st->known ? int(st->value) : -1); }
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
      PUT("],\"ca\":[");  // commander A damage received from each source seat
      for (unsigned src = 0; src < s.seats; ++src) PUT("%s%d", src ? "," : "", val(Commander, src));
      PUT("],\"cb\":[");  // commander B (partner) damage, source + 6
      for (unsigned src = 0; src < s.seats; ++src) PUT("%s%d", src ? "," : "", val(Commander, src + 6));
      PUT("]}");
    }
    PUT("],");
  }
  PUT("\"rooms\":[");
  bool first = true; const uint32_t now = millis();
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
void pushState() {
  static char buf[sizeof lastState];
  const size_t n = buildState(buf, sizeof buf);
  if (n >= sizeof buf) { logf("state JSON overflow"); return; }
  static uint32_t clockAt = 0; const uint32_t now = millis();
  if (!forcePush && !strcmp(buf, lastState) && now - clockAt < 10000) return;
  memcpy(lastState, buf, n + 1); forcePush = false; clockAt = now;
  // The game clock is appended after the comparison; the page ticks it locally.
  if (n < 12 || n + 24 >= sizeof buf) return;
  snprintf(buf + n - 1, sizeof buf - n + 1, ",\"clk\":%lu}", (unsigned long)game->elapsed(now));
  if (ws.count()) ws.textAll(buf);
}

// --------------------------------------------------------------- web setup
void onWs(AsyncWebSocket*, AsyncWebSocketClient* c, AwsEventType type, void* arg, uint8_t* data, size_t len) {
  Inbox m{}; m.client = c->id();
  if (type == WS_EVT_CONNECT) m.kind = 0;
  else if (type == WS_EVT_DISCONNECT) m.kind = 1;
  else if (type == WS_EVT_DATA) {
    auto* info = static_cast<AwsFrameInfo*>(arg);
    if (!info->final || info->index || info->len != len || info->opcode != WS_TEXT) return;
    m.kind = 2; const size_t k = len < sizeof m.text - 1 ? len : sizeof m.text - 1; memcpy(m.text, data, k); m.text[k] = 0;
  } else return;
  xQueueSend(inbox, &m, 0);
}
void servePage(AsyncWebServerRequest* r) {
  Serial.printf("http: page for %s\n", r->client()->remoteIP().toString().c_str());
  AsyncWebServerResponse* res = r->beginResponse(200, "text/html", INDEX_GZ, INDEX_GZ_LEN);
  res->addHeader("Content-Encoding", "gzip"); res->addHeader("Cache-Control", "no-store"); r->send(res);
}
// No captive portal: the OS connectivity checks are answered "online", so
// phones treat SoulBridge as a normal network and the page runs in the real
// browser (the captive mini-browser is killed when the phone sleeps).
// These run in the AsyncTCP task: Serial only (no Session access).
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

void handleInbox() {
  Inbox m;
  while (xQueueReceive(inbox, &m, 0) == pdTRUE) {
    if (m.kind == 0) {
      for (auto& id : clients) if (!id) { id = m.client; break; }
      logf("ws: client %lu connected", (unsigned long)m.client);
      sendRole(m.client); forcePush = true;  // role is settled by its hello
    } else if (m.kind == 1) {
      for (auto& id : clients) if (id == m.client) id = 0;
      logf("ws: client %lu left", (unsigned long)m.client);
      if (controller == m.client) {
        // Keep the token: the player's phone reclaims the role when it wakes.
        // Without a token (older page), hand control to the oldest viewer.
        controller = 0; if (!controllerToken[0]) for (auto id : clients) if (id) { controller = id; break; }
        sendRoles();
      }
    } else {
      char tok[24] = ""; const bool hello = !strncmp(m.text, "hello", 5) && (m.text[5] == 0 || m.text[5] == ' ');
      const bool take = !strncmp(m.text, "takeover", 8) && (m.text[8] == 0 || m.text[8] == ' ');
      if (hello || take) { const char* t = m.text + (hello ? 5 : 8); while (*t == ' ') ++t; cleanLabel(tok, t, sizeof tok - 1); }
      if (take) {
        controller = m.client; if (tok[0]) { memcpy(controllerToken, tok, sizeof tok); prefs.putString("ctl", controllerToken); }
        sendRoles(); reply(m.client, true, "takeover", "You are the player now."); continue;
      }
      if (hello) {
        if (tok[0] && !strcmp(tok, controllerToken)) controller = m.client;          // the player is back
        else if (!controller && (!controllerToken[0] || !tok[0])) {                  // first browser becomes the player
          controller = m.client; if (tok[0]) { memcpy(controllerToken, tok, sizeof tok); prefs.putString("ctl", controllerToken); }
        } else if (!controller && tok[0] && controllerToken[0]) {
          // The player's browser is away; another browser joins as viewer and may take over.
        }
        logf("ws: client %lu is %s", (unsigned long)m.client, controller == m.client ? "the player" : "view only");
        sendRoles(); forcePush = true; continue;
      }
      if (m.client != controller) { reply(m.client, false, m.text, "View only: another browser is the player."); continue; }
      logf("ws> %s", m.text);
      const Result r = execute(m.text);
      reply(m.client, r.ok, m.text, r.msg); forcePush = true;
    }
  }
}

// ------------------------------------------------------------------ main
char command[96]; unsigned used = 0;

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
  inbox = xQueueCreate(16, sizeof(Inbox));

  WiFi.persistent(false);
  WiFi.mode(WIFI_AP_STA);
  if (!startAp(1)) Serial.println("softAP failed");
  if (!radio.begin(1, true)) { Serial.println("Radio failed."); return; }
  radio.hopping = false;
  static Session session(radio.deviceId(), EspNowRadio::send, &radio); game = &session;
  game->labels(playerName, deckName);

  loadBook(); loadRoomLabels();
  if (prefs.isKey("ctl")) snprintf(controllerToken, sizeof controllerToken, "%s", prefs.getString("ctl", "").c_str());
  restoreResume();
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
  server.onNotFound(notFound);
  server.begin();
  if (MDNS.begin(HOST_NAME)) MDNS.addService("http", "tcp", 80); else Serial.println("mDNS failed");

  logf("dhcp: %s", SOULBRIDGE_NO_GATEWAY ? "no router/DNS offered (phones keep cellular)" : "router + DNS offered");
  logf("AP %s (WPA2) up on channel %u, ip %s, bssid %s; device id %08lX; player name %s", AP_SSID, radio.channel(),
       WiFi.softAPIP().toString().c_str(), WiFi.softAPmacAddress().c_str(), (unsigned long)radio.deviceId(), playerName);
  help();
}

void loop() {
  if (!game) { delay(10); return; }
  const uint32_t now = millis();
  radio.poll(*game, now);
  dns.processNextRequest();
  handleInbox();
  runPending(now);
  trackRooms(now);
  runJoinWait(now);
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
    if (ch == '\n') { command[used] = 0; if (used) { const Result r = execute(command); Serial.println(r.msg); } used = 0; }
    else if (used < sizeof command - 1) command[used++] = ch;
  }
  static uint32_t pushedAt = 0, shownAt = 0, cleanAt = 0, lastPhase = 255;
  if (game->state.phase != lastPhase) { lastPhase = game->state.phase; logf("phase -> %s", modeName()); forcePush = true; }
  if (now - pushedAt >= 150) { pushedAt = now; pushState(); }
  if (now - cleanAt >= 1000) { cleanAt = now; ws.cleanupClients(); tendNames(now); }
  if (now - shownAt >= 5000) { shownAt = now; printStatus(); if (game->active()) saveResume(); }
  delay(1);
}
