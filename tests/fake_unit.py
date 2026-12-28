#!/usr/bin/env python3
"""The car without a car: the PadLink emulator half, to test the phone app from the PC.

  python fake_unit.py <phone-ip> [--skin <dir with nes.json+nes.png>] [--secs 30] [--no-push]

Connects as the unit (TCP client), says HELLO, compares hashes, pushes the skin if the phone does
not have it, then prints every INPUT the phone sends: touch the zones or press a paired pad and
watch the buttons light up here. Re-run it to see the cache work: the phone answers LAYOUT_HAVE
with the stored hash and no PNG follows."""
import hashlib
import json
import os
import socket
import struct
import sys
import time

M_HELLO, M_LAY_HEAD, M_LAY_CHUNK, M_LAY_READY, M_LAY_DONE, M_LAY_MAN, M_BYE = 1, 2, 3, 4, 5, 6, 15
M_WELCOME, M_LAY_HAVE, M_INPUT = 32, 33, 34
NAMES = {M_HELLO: "HELLO", M_LAY_HEAD: "LAYOUT_HEADER", M_LAY_CHUNK: "LAYOUT_CHUNK",
         M_LAY_READY: "LAYOUT_READY", M_LAY_DONE: "LAYOUT_DONE", M_LAY_MAN: "LAYOUT_MANIFEST",
         M_BYE: "BYE", M_WELCOME: "WELCOME", M_LAY_HAVE: "LAYOUT_HAVE", M_INPUT: "INPUT"}
BUTTONS = ["B", "Y", "SELECT", "START", "UP", "DOWN", "LEFT", "RIGHT", "A", "X", "L", "R", "L2", "R2", "L3", "R3"]

HERE = os.path.dirname(os.path.abspath(__file__))
SKIN = os.path.join(HERE, "..", "..", "SensNES", "assets", "padlink")


def frame(t, payload=b""):
    return struct.pack("<HH", t, len(payload)) + payload


def main():
    args = sys.argv[1:]
    host = args[0]
    skin = args[args.index("--skin") + 1] if "--skin" in args else SKIN
    secs = int(args[args.index("--secs") + 1]) if "--secs" in args else 30
    man = open(os.path.join(skin, "nes.json"), "rb").read()
    png = open(os.path.join(skin, "nes.png"), "rb").read()
    digest = hashlib.md5(png + man).digest()

    s = socket.create_connection((host, 47388), timeout=10)
    s.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
    print(f"connected to the phone at {host}:47388")
    s.sendall(frame(M_HELLO, json.dumps({"proto": 1, "app": "SensNES", "console": "nes", "game": "bench"}).encode()))
    print("-> HELLO SensNES/nes")

    buf, seen_input = b"", None
    welcome, have_ok, pushed = False, False, False
    push_deadline = None
    s.settimeout(1.0)
    end = time.time() + secs

    def push_skin():
        nonlocal pushed
        if pushed or "--no-push" in args:
            return
        s.sendall(frame(M_LAY_HEAD, json.dumps({"mime": "image/png", "size": len(png), "manifest": len(man)}).encode()))
        s.sendall(frame(M_LAY_MAN, man))
        for at in range(0, len(png), 4096):
            s.sendall(frame(M_LAY_CHUNK, png[at:at + 4096]))
        s.sendall(frame(M_LAY_DONE))
        pushed = True
        print(f"-> skin: header + manifest + {len(png)} bytes of PNG, hash {digest.hex()}")

    while time.time() < end:
        try:
            data = s.recv(16384)
        except socket.timeout:
            data = b""
        except OSError:
            print("the line ended")
            break
        if data:
            buf += data
        elif welcome and push_deadline is None:               # the LAYOUT_HAVE grace of padlink.c: 400 ms
            push_deadline = time.time() + 0.4
        elif welcome and have_ok is False and time.time() > push_deadline:
            push_skin()                                       # it is not coming: send anyway, as the unit would
        while len(buf) >= 4:
            t, ln = struct.unpack_from("<HH", buf)
            if len(buf) < 4 + ln:
                break
            p, buf = buf[4:4 + ln], buf[4 + ln:]
            if t == M_INPUT:
                v = struct.unpack("<I4hHBB", p)
                b, ax, seq, flags = v[0], v[1:5], v[5], v[6]
                names = [BUTTONS[i] for i in range(16) if b >> i & 1]
                line = f"<- INPUT seq={seq:<5} {' '.join(names) if names else '-':28} axes={ax} flags={flags}"
                if seen_input != (b, ax, seq):
                    print(line)
                seen_input = (b, ax, seq)
            elif t == M_WELCOME:
                welcome = True
                print(f"<- WELCOME {p.decode('utf-8', 'replace')}")
            elif t == M_LAY_HAVE:
                have_ok = p == digest
                print(f"<- LAYOUT_HAVE {p.hex()} {'- our skin, cached!' if have_ok else '- something else or empty'}")
                if have_ok:
                    s.sendall(frame(M_LAY_READY))
                    print("-> LAYOUT_READY (nothing to send: the phone already has the skin)")
                else:
                    push_skin()
            else:
                print(f"<- {NAMES.get(t, t)} {len(p)} bytes")
    try:
        s.sendall(frame(M_BYE))
    except OSError:
        pass
    s.close()
    print(f"done: welcome={welcome} pushed={pushed} cached-hit={have_ok} inputs seen")


if __name__ == "__main__":
    main()
