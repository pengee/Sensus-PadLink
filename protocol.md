# PadLink protocol — version 1

The phone is the controller. One phone app serves every app on the head unit: the app tells it which
skin to show (an image and the button/stick zones on it) and receives one unified input report
back. Nothing here is emulator-specific: a NES core and a game-streaming client are the same kind of
client — buttons, zones, reports.

## Who calls whom

The IHU **drops inbound connections unit-wide**, so the direction is fixed: the **IHU app is a
TCP client** and the **phone runs the TCP server**. The phone opens its hotspot, the car joins it
(Settings, once per hotspot), and the app finds the phone as its **default gateway** — that trick
only spells the phone's address when the phone runs the network. For any other network (a third
hotspot box both joined, say) the address rides on the stick: **`PadLink-server.txt` in the root
of any USB stick, one plain `a.b.c.d`, shared by every PadLink app** and re-read on every retry.
The app's own `data\padlink.txt` is the same one-line override. Priority: stick, app file, gateway.

- Port: **47388** / TCP, fixed, every app and every phone.
- One client at a time on the phone. When a second app connects, the phone drops the first.
- The app retries every 3 s while it has no connection. A different app starting later
  "just works": it connects, introduces itself, and swaps the skin.

## Framing

Every message is `u16 type | u16 length | payload`, all little-endian. `length` counts only the
payload. A message never exceeds 65535 bytes; the skin image travels in chunks. Both sides must
tolerate partial frames (reads return whatever arrived) and must close the connection on a frame
that exceeds its buffers.

| type | name | dir | payload |
|---|---|---|---|
| 1 | `HELLO` | unit → phone | JSON, see below. May be re-sent at any time to restate identity (new game name). |
| 2 | `LAYOUT_HEADER` | unit → phone | JSON, see below. May arrive at any time and always replaces the current skin. |
| 6 | `LAYOUT_MANIFEST` | unit → phone | raw manifest bytes (the JSON object, exactly `manifest` bytes long), sent once after the header. Hashed as sent — the phone must keep these bytes, not a re-serialization. |
| 3 | `LAYOUT_CHUNK` | unit → phone | raw PNG bytes, at most 4096 per message, in order after the manifest. |
| 4 | `LAYOUT_READY` | unit → phone | empty. "Your cache matched, no image is coming." |
| 5 | `LAYOUT_DONE` | unit → phone | empty. Every chunk of the announced image has been sent. |
| 15 | `BYE` | both | empty. Clean good-bye; the other side must not count it as a fault. |
| 32 | `WELCOME` | phone → unit | JSON `{"proto":1,"phone":"<device name>"}`. The phone's first message on every connection. |
| 33 | `LAYOUT_HAVE` | phone → unit | 16 bytes: the MD5 of the layout it has cached, or all zero when it has none. |
| 34 | `INPUT` | phone → unit | 16 bytes, below. The only thing the phone sends during play. |

Types are split by direction: 1–15 unit → phone, 32–63 phone → unit. Unknown types must be
skipped (length is known), unknown `HELLO.proto` or an unsupported version → `BYE` and close.

### Handshake (fast path)

```
unit                                  phone
  |-------- HELLO --------------------->|   immediately after connect
  |<------- WELCOME ---------------------|  immediately
  |<------- LAYOUT_HAVE(hash) -----------|  right after, from the phone's cache
  |  hash matches the unit's layout:    |
  |-------- LAYOUT_READY -------------->|   nothing more, INPUT may start
  |  hash differs (or none was sent     |
  |  within 400 ms of WELCOME):         |
  |-------- LAYOUT_HEADER ------------->|
  |-------- LAYOUT_MANIFEST ----------->|   the zone JSON, raw
  |-------- LAYOUT_CHUNK x N ---------->|
  |-------- LAYOUT_DONE --------------->|
```

A phone from before any cache: `LAYOUT_HAVE` may be the all-zero hash or omitted; the unit sends
the layout 400 ms after `WELCOME`. The unit's layout hash is **MD5 over the image bytes followed
by the manifest bytes as sent on the wire** — the phone caches `{hash, image, manifest}` across
sessions (the hash it replies with is from its own stored pair). This is why the manifest is its
own frame: re-serialized JSON hashes differently and would break the cache.

### `HELLO` JSON

```json
{"proto":1, "app":"SensNES", "console":"nes", "game":"Super Mario Bros"}
```

`app` and `console` are mandatory; `game` may be empty (no game yet). Keep it under 512 bytes.

### `LAYOUT_HEADER` JSON

```json
{"mime":"image/png", "size":98341, "manifest":267}
```

`size` is the image's byte count, `manifest` the byte count of the `LAYOUT_MANIFEST` frame that
follows. The phone decodes the image when `LAYOUT_DONE` arrives (and shows a spinner until then).
Images stay under ~200 KB: they ride over a phone hotspot on a home-built WinCE stack.

The manifest frame holds a JSON object:

```json
{ "proto":1, "console":"nes", "name":"NES",
  "zones":[
    {"kind":"stick","mode":"digital","x":30,"y":130,"w":220,"h":220,"dead":0.16,
     "up":4,"down":5,"left":6,"right":7},
    {"kind":"button","id":0,"label":"B","shape":"circle","x":645,"y":245,"w":110,"h":110},
    {"kind":"button","id":8,"label":"A","shape":"circle","x":775,"y":185,"w":110,"h":110},
    {"kind":"button","id":2,"label":"SELECT","x":375,"y":392,"w":110,"h":56},
    {"kind":"button","id":3,"label":"START","x":505,"y":392,"w":110,"h":56} ]}
```

### The manifest (what the skin means)

- The **image** is the skin: the phone shows it scaled with contain-fit on a black background,
  kept horizontal, screen-on.
- **Zone coordinates are image pixels** — the phone scales them by the same factor and offset as
  the image.
- Every button a zone produces is addressed by its **libretro id**: the `RETRO_DEVICE_ID_JOYPAD_*`
  numbers, which every core already speaks:
  `B=0 Y=1 SELECT=2 START=3 UP=4 DOWN=5 LEFT=6 RIGHT=7 A=8 X=9 L=10 R=11 L2=12 R2=13 L3=14 R3=15`.
  A NES simply uses a subset; a SNES adds 1/9/10/11; analog systems add axes. The protocol never
  changes per console.
- Zone kinds:
  - `button` — rect `x,y,w,h` (or `shape:"circle"` inscribed in it) presses `id` while touched.
  - `dpad` — rect (or `shape:"cross"`): from the centre, the four 90° sectors press `up/down/left/right`.
  - `stick` — square `x,y,w,h` around a centre; `mode:"digital"` presses the `up/down/left/right`
    bits (dead circle `dead` × half-size, the 45° split as a thumb expects); `mode:"analog"` moves
    axes `axes:[i0,i1]` with values −32768..32767 and the same dead circle (linear outside it).
- Zones may overlap; the pressed-button set is the **union** over all pointers and the physical
  pad. A pointer keeps the zone it *began* on (a stick stays the stick when the finger slides).
- The skin image may draw more than the zones (artwork, labels); only zones are live.

### `INPUT` — 16 bytes, exactly

```
u32 buttons        bit per libretro id, bit0 = B ... bit15 = R3
i16 axes[4]        left x, left y, right x, right y; 0 unused/-digital; -32768..32767
u16 seq            +1 every message, wraps
u8  flags          bit0: a physical pad is connected · bit1: the last change came from touch
u8  reserved       0
```

Sent **on every change and at least every 2 s** (that doubles as the keep-alive). The unit applies
`buttons` by diffing against its own held set — the report is state, not events, so a lost message
heals on the next one.

### Liveness

- No message from the phone for **6 s** → the unit calls the controller gone: it releases every
  bit it holds, marks `padlink_active` false, closes the socket and retries.
- `BYE` or a closed socket → the same, without a fault.
- The phone likewise drops a client silent for 6 s.

### Versioning

`proto` in `HELLO`/`WELCOME` is the highest both may speak; v1 only knows `1`. A newer phone
answers with its own `proto`; an app that cannot speak it sends `BYE` and keeps trying (the
phone shows why). Additive changes (new optional fields, new zone kinds ignored by old readers) do
not bump the version; changing any byte above does.

## The phone's physical pad

*Release note: the Android app ships this path dark for now — current builds keep `flags` bit0 at 0
and never set pad bits. The wire meaning below is frozen for when the path turns on.*

While a physical pad (Bluetooth/USB) is connected, the phone maps it — in addition to any touch —
into the same report, following the standard RetroArch-style mapping so a pad feels the same
across apps:

| Android | bit | Android | bit |
|---|---|---|---|
| SOUTH (`BUTTON_A`, bottom) | 0 B | EAST (`BUTTON_B`, right) | 8 A |
| WEST (`BUTTON_X`, left) | 1 Y | NORTH (`BUTTON_Y`, top) | 9 X |
| SELECT | 2 | START | 3 |
| dpad | 4–7 | L1 / R1 | 10 L / 11 R |
| L2 / R2 | 12 / 13 | L3 / R3 | 14 / 15 |
| left stick | axes 0,1 | right stick | axes 2,3 (or 14/15 when digital) |

Pads without labels map by position; `flags` bit0 tells the app a pad is present so it can
say so on screen. The phone ORs pad and touch into one bitmask.

## Security

Plain TCP inside the phone's own hotspot: anyone who joins that hotspot is the driver. No
authentication in v1; never put anything sensitive on the link.
