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
  round. Turn tracking is a separate configuration domain (on/off).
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

## WebSocket API (page <-> firmware)

Text commands, the same as the serial word commands (`join CODE`, `claim S`,
`life SEAT DELTA`, `ctr SEAT TYPE DELTA [REF]`, `partner SEAT 0|1`, `turns 0|1`, ...).
The firmware pushes JSON:

- `{"t":"s", ...}`: full state, sent on every change and every 10 s. Holds the rooms, the
  seats (life, counters `p/e/x`, mana `m[6]`, commander `ca[]`/`cb[]` per source,
  `pc` commander count, deck `d`), storm, the turn and `clk` (ms of game time).
  A value of -1 means not synced yet.
- `{"t":"role","ctl":true|false}`: whether this browser is the player or a viewer.
- `{"t":"r","ok":...,"msg":...}`: the result of a command.
- `{"t":"move","ch":N}`: the network is about to change channel (clients will drop).
