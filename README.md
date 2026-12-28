# PadLink — your phone is the controller

One phone app, every emulator. The head unit cannot pair Bluetooth pads (its stack has no HID
host), and it drops inbound network connections — but it happily dials **out** to a phone over the
phone's own hotspot. PadLink is the small protocol that makes that dial-back into a controller:

- the emulator **pushes its skin** to the phone (a PNG plus a JSON map of button/stick zones),
- the phone **draws it** and becomes a touch controller,
- a physical Bluetooth/USB pad paired to the phone is passed through in the same report
  (*next release* — the current APK is touch-only and keeps `flags` bit0 at 0),
- button ids on the wire are the libretro ids (B=0 … R3=15, axes for analog), so a NES, a SNES and
  an N64 port all speak one protocol without changing the phone app.

Full contract: [protocol.md](protocol.md).

```
┌──────────────┐  TCP, port 47388, over the phone's hotspot  ┌────────────────┐
│  IHU (car)   │ ──────────── HELLO / skin ────────────────▶ │  Android       │
│  emulator    │                                             │  "PadLink"     │
│  (client)    │ ◀────────── INPUT (16 bytes) ────────────── │  (server)      │
└──────────────┘        finds the phone as default gateway   └──────┬─────────┘
                                                             Bluetooth / USB pads
```

## Layout

| path | what |
|---|---|
| `protocol.md` | the versioned wire spec — the only contract |
| `unit/padlink.c|h` | the client library for WinCE IHU apps; vendor it into each emulator, like `ihu/` |
| `android/` | the phone app (Kotlin, sideloaded APK) |
| `tests/fake_phone.py` | a phone emulator for the PC: watch/test any PadLink client without a phone |

## Using it from an emulator

```c
padlink_start("SensNES", "nes", game_pad);            /* your pad entry: (bit, down), libretro ids */
padlink_set_layout("padlink\\nes.json", "padlink\\nes.png");
padlink_set_game(name);                                /* for the phone's status line */
int on = padlink_active();                             /* hide your touch pad while it is up */
int ax = padlink_axis(0);                              /* analog, for cores that have sticks */
```

The library needs nothing but the OpenIHU imports (it loads `ws2.dll`, `iphlpapi.dll`,
`fwpuclnt.dll` while running) and a `padlink` folder next to the exe. See SensNES for the working
integration; the `car` build ships the skin.

## Building the app

Android Studio, or on the command line (JDK 17+, Android SDK 34; `android/local.properties` points at the SDK):

```sh
cd android
./gradlew assembleDebug        # app/build/outputs/apk/debug/app-debug.apk - sideloadable as it is
```

## Playing

1. Phone: hotspot on, install and open **PadLink** (it shows the address it waits on).
2. Car: join that hotspot in Settings (once per hotspot).
3. Start the emulator: a toast says the controller is connected; the skin appears on the phone;
   the emulator's own touch pad steps back. Pair any pad to the phone and play.
4. No phone? Everything keeps working on the unit's touchscreen.
