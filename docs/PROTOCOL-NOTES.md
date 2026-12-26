# Protocol and radio notes

This is a summary for people extending SoulBridge. The normative description of
the room protocol is the library's `docs/PROTOCOL.md` (The Gathering). Everything
here comes from that document, the library's tests and SoulBridge's own testing
over the air.

## Room protocol (via The Gathering)

- **Transport:** ESP-NOW broadcast, 28-byte frames (an optional 52-byte coordinator
  lease frame exists for Didget rooms). Integers are little endian. Totals are signed 16-bit.
- **Discovery:** hosts beacon with type 2 in the lobby and type 7 (heartbeat) in game. Soul Dial
  firmware 674f32b9 rooms are in game from creation. Their heartbeat comes roughly every 8 s,
  and stamped types 24/25 come more often. A joiner learns the room stamp/term from those.
- **Join and seats:** the host owns seat 0. A joiner claims a free seat. Names (≤15 bytes)
  and deck labels (≤27 bytes) travel in five-byte chunks (type 13).
- **Counters:** revisioned domain values (types 16/17). Byte 0 is the target seat, 1/2 are
  type/reference, 3/4 the revision, and 5/6 the absolute value. The host commits.

  | Type | Meaning | Reference |
  | --- | --- | --- |
  | 0 / 1 / 2 | Poison / Energy / Experience | 255 |
  | 10 | Commander damage received from a source seat | source (A) or source+6 (B, partner) |
  | 11-16 | W, U, B, R, G, C mana | 255 |
  | 20 | Storm, shared (stored on seat 0, reset when the turn passes) | 255 |

  Commander damage with flag 128 ("coupled") also lowers the target's life. Soul Dial
  sends it coupled, and SoulBridge does by default (toggle under "You").
  Values are 0-999 (life -999..999). Any seated player may edit any seat. The host
  accepts this, matching Soul Dial behaviour.
- **Partner:** type 12 / flags 8 sets a seat's commander count (1 or 2).
- **Turns:** pass intent is type 11 / flags 32. The host commits the active seat and
  round. Turn tracking is a separate configuration domain (on/off). Any seated player
  may move the turn on: the native turn proposal (16 / kind 4: next seat, direction 1,
  round) is what SoulBridge sends to pass for another device.
  A Soul Dial passes with that same proposal (static analysis; not yet captured on air),
  also to a seat without a device. The host accepts that; it used to drop it silently, so the
  Dial moved on and SoulBridge's page did not.
- **Seats without a device and several seats per device:** after the start every seat is a
  player. Unclaimed seats show as "Player N" and anyone edits them. A Soul Dial can "quick add"
  players: it claims more seats under its own id, and each seat has its own label, often
  empty. As host, SoulBridge records each peer's PEER_CAPS. A peer with native capability
  bits (beyond 0x0101) keeps its seats when it claims another; library peers move seats
  in the lobby.
- **Baselines:** a native host answers baseline requests (11/16, delta 0) and peer joins
  with a DOMAIN_REPAIR sweep (19 / kind 1 life, kind 2/3 counters) carrying its revision
  and value. Untouched counters come at revision 0 with value 0. SoulBridge seeds unknown
  values from it. The sweep runs about a minute after a device (re)joins, then stops.
  A native host stays silent to a life repair whose revision and value already match.
- **Room stamp:** a native host moves the room stamp at game start. A resume ticket saved
  in the lobby still rejoins when the term matches, and the new stamp is adopted.
- **Host restore and the Dial's start screen:** a joined Soul Dial rides out a host gap of
  about 2 s without rejoining. Two things made it re-run its game-start ("pick a face")
  screen mid-game. One was a full state snapshot (legacy counter inits, per-player totals,
  'S' seed, game-ID frames), the same burst it gets at game start. The other may have been
  a game timer going backwards. SoulBridge restores quietly and keeps the clock moving
  forward. The Dial sometimes sends a forced full-resync request (type 9, marker 0xa5)
  after a gap; a plain reset with a quiet restore did not trigger one.
- **Digests after a host restart:** a joined Dial that receives a host commit while its copy
  of the room differs sends DOMAIN_DIGEST frames (type 18, flags 0x10|kind 1/2/3: seat,
  type, ref, revision, value) for every value it has touched, then repeats them about every
  12 s, together with its turn setting (17, flags 0x16, body 0 = its active seat) about every
  5 s. A restored SoulBridge nudges it by repeating its own seat's life commit unchanged, then
  takes newer values (and, for 30 s, a lost turn) from those reports. Serial `rxlog 1`
  prints every received room frame.
- **Labels:** a Soul Dial announces its own name around a fresh join and the game start,
  not on rejoin. Quick-add labels are sent before the seat is claimed and again after.
- **Clock:** the host sends timer frames (type 15) with elapsed game time. SoulBridge
  shows that clock and ticks it locally between updates.

## Radio findings (ESP32 soft AP + ESP-NOW)

- The soft AP and ESP-NOW share one radio and therefore one channel. SoulBridge
  keeps both on the room's channel (1 by default) and turns the library's idle
  channel hopping off.
- ESP-IDF does not allow `esp_wifi_set_channel` while the soft AP has stations.
  To move channel, SoulBridge deauthenticates the stations and reconfigures the soft
  AP on the new channel. Beacons were observed following it.
- The library's idle hop lingers on a channel while it hears an in-game room
  (types 24/25). It therefore never left channel 1 next to a live Soul Dial game.
  SoulBridge's scan takes the AP down and steps channels 1-11 itself, 1 s each.
- On the original ESP32, `rx_ctrl->channel` labelled some channel-1 frames as
  channel 2 or 3 while hopping. The patched library labels frames with the channel
  the radio was tuned to and picks a lobby's channel by strongest RSSI. This is
  harmless on ESP32-S3.
- ESP-NOW uses the STA interface (unconnected) in `WIFI_AP_STA` mode. The device ID
  is derived from the STA MAC.

- **Several sessions per radio:** each extra player on a board is its own Session with a
  derived sender id. The radio delivers every frame to all of them and loops our own
  sent frames back, because ESP-NOW never returns a device's own broadcasts. That lets
  one player join a room another player on the same board hosts.
- **DHCP:** the soft AP offers no router, so phones keep cellular. The ESP32 DHCP server
  still lists itself as DNS, which is harmless without a router.

## WebSocket API (page <-> firmware)

Text commands, the same as the serial word commands (`join CODE`, `claim S`,
`life SEAT DELTA`, `ctr SEAT TYPE DELTA [REF]`, `partner SEAT 0|1`, `turns 0|1`, ...).
The firmware pushes JSON:

- `{"t":"s", ...}`: full state, sent on every change and every 10 s. Holds the rooms, the
  seats (life, counters `p/e/x`, mana `m[6]`, commander `ca[]`/`cb[]` per source,
  `pc` commander count, deck `d`), storm, the turn and `clk` (ms of game time).
  A value of -1 means not synced yet.
- `{"t":"role","ctl":true|false,"slot":N}`: whether this browser is a player (and which
  of the board's players, 0 = main) or a viewer. The state carries `slot`, `extra` (a
  free player slot exists) and `canPassAny`.
- Commands added for several players: `hello TOKEN` (reclaims this browser's seat),
  `joinplayer` (a viewer becomes another player), `takeover TOKEN`, and `passfor` (pass the
  turn for whoever holds it).
- `{"t":"r","ok":...,"msg":...}`: the result of a command. Every command gets one, or
  "Busy: too many commands at once" when the board's queue is nearly full (space is kept
  for connect/disconnect events).
- `{"t":"full","msg":...}`: sent to an 11th browser just before the board closes it.
  A backstop: the soft AP accepts four stations, so a fifth browser is turned away at
  association and never reaches this frame.
- `{"t":"move","ch":N}`: the network is about to change channel (clients will drop).
