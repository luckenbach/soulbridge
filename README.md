# SoulBridge

SoulBridge turns a small ESP32 board into a bridge between a phone browser and
ESP-NOW life-counter rooms, including rooms hosted by Soul Dial devices. The board
runs its own Wi-Fi network. Join it from your phone and open
`http://soulbridge.local/` in the browser. That page lets the phone take part in
the game as a player:

- list nearby rooms, host a room (4-hex code, 2-4 seats, 20/30/40 life) or join one
- set your name and deck/commander label, claim a seat, and start the game (host)
- see every seat live: name, deck, life, whose turn it is, and poison, commander
  damage, energy, partner, "out", Monarch, Initiative and City's blessing badges
- every seat of the room is a player: seats without a device appear as "Player N" (as on
  the Dial) with life and counters anyone can edit, and their turns can be passed
- change life (±1/±5) for any seat, and pass the turn. If someone else holds the turn (a
  Dial, another phone, a player who forgot), "Pass for NAME…" overrides it after a confirm
- host a room that Soul Dials join, including Dials that "quick add" extra players
- seat several phones on one board: each extra browser taps "Join as a player" and gets
  its own seat (the board runs one virtual device per player)
- open the per-player sheet for poison, energy, experience, Treasure, Food, Radiation,
  commander tax, Shield, the W/U/B/R/G/C mana pool, commander damage taken from each
  opponent (A and B for partners), and the Monarch, Initiative, City's blessing and K.O
  markers (Monarch and Initiative move to whoever takes them)
- use shared Storm, Day/Night and the game clock in the header, toggle turn tracking, and
  choose whether commander damage also lowers life (on by default, as the Dial does)

The board's first browser is its main player (hosts and joins rooms). Up to three more
browsers can each join the same room as their own player, with their own seat, name and
edits. Each player is a separate virtual device with its own sender id, so the room sees
ordinary players. Any other browser is a read-only viewer, with "Join as a player" and
"Take over". A phone keeps its seat across sleep and reload.

> **Unofficial.** SoulBridge is an independent community project. It is not made,
> endorsed or supported by the maker of Soul Dial. "Soul Dial" is used only to
> describe compatibility.

| Rooms | Game | Player sheet | Commander damage |
| --- | --- | --- | --- |
| ![Rooms, dark](docs/screenshots/rooms-dark.png) | ![Game, dark](docs/screenshots/game-dark.png) | ![Player, dark](docs/screenshots/player-dark.png) | ![Commander, dark](docs/screenshots/commander-dark.png) |
| ![Rooms, light](docs/screenshots/rooms-light.png) | ![Game, light](docs/screenshots/game-light.png) | ![Player, light](docs/screenshots/player-light.png) | ![Commander, light](docs/screenshots/commander-light.png) |

The screenshots come from the desk mock (`tools/mock.py`) at phone size. All names are made up.

## Hardware

| Board | Status | Notes |
| --- | --- | --- |
| **Adafruit HUZZAH32 – ESP32 Feather** (original ESP32, 4 MB flash) | Tested with a Soul Dial | USB-serial (CP2104). PlatformIO env `huzzah32`. |
| **Seeed Studio XIAO ESP32S3 Plus** (ESP32-S3, 16 MB flash, 8 MB PSRAM) | Builds, not yet tested on hardware | Native USB CDC. Env `xiao_s3_plus`, board file in `boards/`. **Fit the U.FL antenna before powering it**; without it the range is poor. |
| **Seeed Studio XIAO ESP32-C5** (ESP32-C5 rev 1.2, single-core RISC-V, 8 MB flash, dual-band Wi-Fi 6) | Tested with a Soul Dial | Native USB (USB-Serial/JTAG). Env `esp32c5`, using the generic `esp32-c5-devkitc-1` board file. Flash it with **esptool 5.7 or newer** (see below). Fit the antenna before powering it. |

Any ESP32, ESP32-S3 or ESP32-C5 with Arduino-ESP32 3.x should work with a matching board entry. On a
single-core chip, build with `-DCONFIG_ASYNC_TCP_RUNNING_CORE=0` as the `esp32c5` env does.
Phones: any modern iOS or Android browser. The page is one self-contained file of about 9.4 KB gzipped.

## Build and flash

Requirements: [PlatformIO](https://platformio.org/) (CLI or VS Code). The pinned
platform is pioarduino `55.03.33` (Arduino-ESP32 3.3.x).

```sh
git clone <this repo> soulbridge && cd soulbridge
scripts/fetch_library.sh                 # The Gathering 0.1.0 + patches -> lib/the-gathering

export SOULBRIDGE_AP_PASS='choose-a-wifi-password'   # 8-63 printable chars, no quotes/backslashes
pio run -e huzzah32 -t upload            # or: -e xiao_s3_plus, -e esp32c5
pio device monitor                       # serial console, 115200
```

### Flashing the ESP32-C5

The esptool bundled with the pinned platform (5.1.0) detects the XIAO ESP32-C5 (chip
revision 1.2) but then fails with `Write timeout`. esptool 5.7.0 works. Build with
PlatformIO, then flash with a newer esptool:

```sh
pio run -e esp32c5
python3 -m venv .esptool && .esptool/bin/pip install -U esptool
B=.pio/build/esp32c5
.esptool/bin/esptool --chip esp32c5 --port /dev/ttyACM0 --before usb-reset --after hard-reset \
  -b 921600 write-flash -z --flash-mode keep --flash-size 8MB \
  0x2000 $B/bootloader.bin 0x8000 $B/partitions.bin \
  0xe000 ~/.platformio/packages/framework-arduinoespressif32/tools/partitions/boot_app0.bin \
  0x10000 $B/firmware.bin
```

After the first flash, only `0x10000 $B/firmware.bin` needs writing. If the board keeps
booting into download mode (`boot:0x28` on the console), unplug it and plug it back in
without holding BOOT.

### Wi-Fi password

The WPA2 password is injected **at build time** from the `SOULBRIDGE_AP_PASS`
environment variable (`scripts/ap_secret.py`). It is written to a generated header
inside `.pio/` only, and is never committed or printed. **There is no default.**
If the variable is unset, the build stops with an error. Load it from your
password manager or secret store in the same shell, for example
`export SOULBRIDGE_AP_PASS="$(pass show soulbridge)"`.
Anyone who has the password can join, view the game and take over the player.

## Using it

1. Power the board. It starts the network **SoulBridge** on Wi-Fi channel 1.
2. Join it from your phone with the password, then open **`http://soulbridge.local/`**
   (or `http://192.168.4.1/`) in **Safari or Chrome**. Use "Add to Home Screen" to get a
   one-tap icon.
   - **Your phone stays on cellular for the internet.** SoulBridge's DHCP offers no router
     and no DNS server, so only the page (192.168.4.x) goes over this Wi-Fi.
     - iOS shows "No Internet Connection" under the network name. That is expected.
     - Android may ask whether to stay connected to a network without internet. Answer **yes**.
     - If `soulbridge.local` doesn't resolve on your phone, use `http://192.168.4.1/`.
     - Build with `-DSOULBRIDGE_NO_GATEWAY=0` (in `platformio.ini`) to offer a router and DNS again.
   - There is deliberately no captive portal. The board answers the phones'
     connectivity checks as "online", so the page runs in the real browser. The captive
     mini-browser is closed whenever the phone sleeps.
   - The page reconnects by itself after the phone sleeps, shows "Reconnecting…" while
     it does, and keeps the player role: the browser remembers a token, so a woken phone
     is the player again and does not become a viewer. A connection attempt that hangs
     (for example while the board restarts) is replaced after 5 s, and the role reads
     "Connecting…" rather than "View only" until the page is connected again.
3. Set your name (and an optional deck), then join a room or host one. Claim a
   seat. The host presses **Start game**.
4. Tap any player to open their counters sheet.

Soul Dial rooms are on channel 1. The board's network and ESP-NOW share one radio
channel. **Scan all channels** turns the network off for about 12 s while it listens on
channels 1-11. Joining a room on another channel moves the network there. Your phone
drops off and normally rejoins on its own.

### Serial console

The serial console accepts the original SerialCounter commands (`l h j J c s + - L p q t e x m o k`)
plus word commands:

```
name NAME | deck TEXT | host CODE SEATS [LIFE] | join CODE | claim SEAT | start | pass | leave
life SEAT DELTA | ctr SEAT TYPE DELTA [REF] | partner SEAT 0|1 | turns 0|1 | couple 0|1
scan | tune CH | rooms | status | cpu | json
```

`cpu` prints each FreeRTOS task's share of CPU time since the previous `cpu` (the first
call covers the time since boot), with its free stack in bytes. The IDLE share is spare
CPU, so busy = 100% - IDLE. Run it once, use the board for a while, then run it again.
On the ESP32-C5, hosting a 4-seat room with a Dial joined measured about 7% busy.

`ctr` types: 0 poison, 1 energy, 2 experience, 10 commander damage (REF = source
seat, or source+6 for the partner commander), 11-16 W/U/B/R/G/C mana, 20 Storm.
Optional (a seat has one only once someone adds it, as on the Dial): 3 Treasure,
4 Radiation, 5 Monarch, 6 Initiative, 7 City's blessing, 8 Day/Night (room-wide),
9 commander tax, 17 Shield, 18 K.O, 21 Food. Markers (5-8, 18) are 0 or 1.

## How it works

```
phone ──Wi-Fi (WPA2 AP, DNS/mDNS)──► ESP32 ──ESP-NOW broadcast, same channel──► Soul Dial / other counters
        HTTP page + WebSocket (JSON)        └── The Gathering Session (one seat)
```

- `src/main.cpp` contains the soft AP, DNS + mDNS (`soulbridge.local`), the connectivity-check
  answers, AsyncWebServer and WebSocket,
  the command parser shared by the WebSocket and serial, and the state push. All
  game logic runs in `loop()`, because the library is single-threaded. Web callbacks
  only enqueue messages.
- `web/index.html` is the whole UI (vanilla JS). It is gzipped into flash at build
  time (`scripts/embed_web.py`).
- `tools/mock.py` is a desk mock of the WebSocket API (`python3 tools/mock.py`,
  then open `http://localhost:8787/`). `tools/bridgecon.py` is a serial logger with
  a command FIFO.
- [`docs/PROTOCOL-NOTES.md`](docs/PROTOCOL-NOTES.md) summarizes the room protocol
  and the radio findings behind SoulBridge.

## Library: The Gathering

SoulBridge drives **The Gathering (Open Life Counter Multiplayer) 0.1.0** by the
Didget contributors (MIT). It is fetched into `lib/the-gathering`, and
`patches/the-gathering-0.1.0-soulbridge.diff` is applied on top. The commits are
listed in `patches/commits.txt`, and the library's own tests cover them
(`node tests/run.mjs`). They are:

- interoperability with Soul Dial firmware 674f32b9 rooms: in-game beacons, stamp/term
  admission, revision follow, and strongest-signal plus tuned-channel lobby labelling
- any seated player may edit any seat's life and counters, including seats without a
  device, as Soul Dial allows; the host may start with free seats; deviceless seats'
  turns can be passed, and a Dial's own pass (native turn proposal) may hand the turn to one
- counter baselines for every seat, including the native host's repair sweep
- `adjustCounter`, `setPartnerFor`, `elapsed`, and deck labels up to 27 bytes
- `EspNowRadio::begin(channel, withAp)` alongside a soft AP, a hop on/off switch
  and `tune()`

These patches are meant to go upstream. Once they land there, the patch file goes
away and the library can be a plain dependency or submodule.

## Known limitations

- **Verified with a Soul Dial (firmware 674f32b9) on the HUZZAH32:**
  - joining a Dial-hosted room: seats, names, life, counters, commander damage, Storm,
    mana, partner and turns, both ways
  - hosting a room a Dial joins, including a Dial quick-adding a player
  - two players on one board, and passing the turn for another device's seat
- The optional counters (Treasure, Monarch, Day/Night and the rest) follow the Dial
  firmware's counter table and pass the library tests, but have not been checked
  against a Dial yet. Custom counters (type 19) are not supported.
- Passing the turn for another device while a Dial hosts uses the native turn proposal
  and has not been checked live yet.
- **Host resume:** while the board hosts, it saves the room (about 2 KB) to flash when the
  game changes (once edits pause for 300 ms, at least every 2 s while they go on, plus every
  60 s) and saves its game clock every 5 s. Edits made after the last save are not lost:
  a joined Dial reports the values it holds (DOMAIN_DIGEST), and the restored board takes
  any newer ones, by majority when several Dials report; a turn the Dials saw but the image
  missed is moved forward the same way. Verified on hardware: a lost life, poison or pass
  came back within about 3–5 s of the Dial rejoining.
  After a reboot or reflash it restores the room within about a second, with the same
  code, room ID and revisions. Joined Dials and this board's other phones carry on
  (verified with a Soul Dial and a quick-added player). The restore is quiet: no full-state
  burst, because a Dial treated that mid-game burst as a game start and showed its "pick
  a face" screen. The clock never runs backwards across a restore. A restored room that
  no other device or player rejoins within 45 s ends itself; leaving or hosting a new
  room clears it.
- Up to four players per board. There is no Wi-Fi client mode, and the page is HTTP only.
- Up to four browsers at once. The next one is turned away rather than the oldest (often the
  main player's phone) being dropped. A browser that stops reading
  for 10 s is closed. A burst of commands beyond what the board can queue is answered
  "Busy", never dropped silently.
- After a reboot the board resumes its seat from a saved ticket. Leaving the room clears it.
- A Soul Dial can own several seats ("quick add" players on the Dial). Those seats show
  the Dial's per-seat labels, or "Player N" when a label is empty, and are tagged
  "host dial".
- Soul Dial hosts announce their own name only around a fresh join and the game start.
  SoulBridge remembers labels per room and seat (and per device for single-seat devices),
  so a rejoin or resume keeps the labels it has already seen. A Dial seen only after a rejoin may stay "Player N" until it
  re-announces.
- When a device (re)joins a Soul Dial-hosted game, the Dial broadcasts a counter-repair
  sweep (type 19) for a minute or two, up to about 30 frames/s, then stops on its own.
- Only player counters the protocol carries are supported: no commander tax,
  monarch/initiative, or "damage from your own commander".
- Edits need the value synced first. Unsynced values show "…" and their buttons are disabled.
- Scanning and moving channels drop the phone off the network briefly.
- The XIAO ESP32S3 Plus build is compile-tested only.
- **Verified with a Soul Dial on the XIAO ESP32-C5:** hosting a 4-seat room a Dial joined,
  life edits both ways, passing the turn, and resuming the room after a reflash. The C5 is
  dual-band, but the bridge only uses channels 1-11, which are 2.4 GHz; its Wi-Fi driver logs
  one harmless "can not get wifi protocol under WiFi band mode WIFI_BAND_MODE_AUTO" line
  during a scan.

## License

MIT, see [LICENSE](LICENSE). The bundled protocol library is MIT, © Didget
contributors, see [NOTICE](NOTICE).
