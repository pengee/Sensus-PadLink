/* padlink.h - the phone as controller, for every app on the head unit.
 *
 * The unit drops inbound connections, so this library is a TCP client. It dials the phone,
 * introduces itself, hands over the skin (a PNG plus a zone manifest the phone draws), and
 * feeds every change of the unified input report through the callback below. The phone is
 * found on the stick (`PadLink-server.txt` in a USB stick root, one plain a.b.c.d), else in
 * the app's `data\padlink.txt`, else as the default gateway of the network the unit joined.
 * The wire is PadLink v1: see protocol.md next to this file.
 *
 * Nothing in here knows about games: the callback has the shape of the pad entry every port
 * already has (bit = RETRO_DEVICE_ID_JOYPAD_*, as the libretro glue numbers them). */
#pragma once
#ifdef __cplusplus
extern "C" {
#endif

/* bit: 0..15, the libretro ids; down: 1 pressed, 0 released. Called from the padlink thread. */
typedef void (*padlink_button_fn)(int bit, int down);

/* starts the padlink thread; safe to call once, early. app/console go into HELLO ("SensNES"/"nes"). */
void padlink_start(const char *app, const char *console, padlink_button_fn on_button);

/* the skin to offer: paths relative to the app's folder, as in "padlink\\nes.json" and its PNG.
 * The JSON file holds the manifest object (protocol.md). Calling this again swaps the skin;
 * call it between games - a swap that races a running transfer may be skipped and re-sent later. */
void padlink_set_layout(const char *json_file, const char *png_file);

/* what is playing now, for HELLO and for the phone's status line; any thread, may be called often. */
void padlink_set_game(const char *name);

/* 1 while the phone is connected and fresh (a report within the last six seconds); any thread.
 * On the way out the library has already lifted every bit it had pressed. */
int padlink_active(void);

/* 0..3: left x, left y, right x, right y, -32768..32767. Digital stick zones keep them at 0;
 * the values are the phone's last report, untouched - a port that wants analog reads these. */
int padlink_axis(int i);

#ifdef __cplusplus
}
#endif
