# Verification and known limitations

- **Verified with a Soul Dial (firmware 674f32b9) on the HUZZAH32:**
  - joining a Dial-hosted room: seats, names, life, counters, commander damage, Storm,
    mana, partner and turns, both ways
  - hosting a room a Dial joins, including a Dial quick-adding a player
  - two players on one board, and passing the turn for another device's seat
- The optional counters (Treasure, Monarch, Day/Night and the rest) follow the Dial
  firmware's counter table and pass the library tests, but have not been checked
  against a Dial yet. Custom counters (type 19) are not supported.
- **Host resume:** while the board hosts, it saves the room (about 2 KB) to flash when the
  game changes (once edits pause for 300 ms, at least every 2 s while they go on, plus every
  60 s) and saves its game clock every 5 s. Edits made after the last save are not lost:
  a joined Dial reports the values it holds (DOMAIN_DIGEST), and the restored board takes
  any newer ones, by majority when several Dials report; a turn the Dials saw but the image
  missed is moved forward the same way. Verified on hardware: a lost life, poison or pass
  came back within about 3–5 s of the Dial rejoining.
  After a reboot or an app update (`pio run -t upload`) it restores the room within about a second, with the same
  code, room ID and revisions. Joined Dials and this board's other phones carry on
  (verified with a Soul Dial and a quick-added player). The restore is quiet: no full-state
  burst, because a Dial treated that mid-game burst as a game start and showed its "pick
  a face" screen. The clock never runs backwards across a restore. A restored room that
  no other device or player rejoins within 45 s ends itself; leaving or hosting a new
  room clears it.
- Up to four players per board, all in the same room (one radio). Only Player 1 hosts, and host
  resume covers Player 1's room. There is no Wi-Fi client mode, and the page is HTTP only.
- Up to four browsers at once. The next one is turned away rather than the oldest (often the
  phone of a player in the game) being dropped. A browser that stops reading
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
- "Damage from your own commander" is not tracked; the protocol does not carry it.
- Edits need the value synced first. Unsynced values show "…" and their buttons are disabled.
- Scanning and moving channels drop the phone off the network briefly.
- The XIAO ESP32S3 Plus build is compile-tested only.
- **TODO: turn view after a joiner resume.** Seen 2026-12-30 on the XIAO ESP32S3 in a Dial-hosted
  room: after the board restarted mid-game and resumed its seat, its turn view stayed on the
  seat that was active at the resume while the Dial passed on (including passes the board sent
  with "Pass for…"). It caught up only when the Dial broadcast a turn-domain change (type 17,
  kind 4). The Dial also names the active seat in its turn-setting frames (kind 6, body 0), which
  the library only reads for turn tracking on/off. Likely fix: when the host's frames name another
  active seat for a few seconds, take the host's. Reproduce with `rxlog 1`: restart the board
  mid-game, then pass once.
- **Printer builds (`xiao_s3_printer`):** verified with a Munbyn IMP001 on the XIAO ESP32S3,
  including two image prints during a live game with a Soul Dial (life changed on the Dial
  mid-print) with no dropped or failed frames. Bluetooth costs about 95 KB of RAM. Other BLE
  ESC/POS printers on service 18F0 should work; only the IMP001 is tested.
- **Verified with a Soul Dial on the XIAO ESP32-C5:**
  - hosting a 4-seat room a Dial joined: life edits both ways, passing the turn, and
    resuming the room after a reflash
  - in a Dial-hosted room, "Pass for…" taking the turn from another device (the native
    turn proposal)
- The C5 is dual-band, but the bridge only uses channels 1-11, which are 2.4 GHz. Its Wi-Fi
  driver logs one harmless "can not get wifi protocol under WiFi band mode
  WIFI_BAND_MODE_AUTO" line during a scan.
