#!/usr/bin/env python3
"""A phone without a phone: the PadLink server half, for testing emulator builds from the PC.

  python fake_phone.py [--port 47388] [--demo] [--no-keys]

Listens, answers the handshake, receives and caches the skin (in ./padlink-cache), and sends
INPUT reports: keys on the terminal press buttons, --demo presses a START every few seconds.
It speaks protocol.md exactly; the frame codec here is checked against itself at start-up.

Keys: w a s d = up left down right · j = B · k = A · h = Y · l = X · u/o = L/R
      n = SELECT · ENTER or SPACE = START · q = quit
"""
import hashlib
import json
import os
import socket
import struct
import sys
import threading
import time

PORT = 47388
CACHE = os.path.join(os.path.dirname(os.path.abspath(__file__)), "padlink-cache")

M_HELLO, M_LAY_HEAD, M_LAY_CHUNK, M_LAY_READY, M_LAY_DONE, M_LAY_MAN, M_BYE = 1, 2, 3, 4, 5, 6, 15
M_WELCOME, M_LAY_HAVE, M_INPUT = 32, 33, 34
NAMES = {M_HELLO: "HELLO", M_LAY_HEAD: "LAYOUT_HEADER", M_LAY_CHUNK: "LAYOUT_CHUNK",
         M_LAY_READY: "LAYOUT_READY", M_LAY_DONE: "LAYOUT_DONE", M_LAY_MAN: "LAYOUT_MANIFEST",
         M_BYE: "BYE", M_WELCOME: "WELCOME", M_LAY_HAVE: "LAYOUT_HAVE", M_INPUT: "INPUT"}
ZERO16 = b"\0" * 16


def frame(mt, payload=b""):
    return struct.pack("<HH", mt, len(payload)) + payload


def input_msg(buttons=0, axes=(0, 0, 0, 0), seq=0, pad=False, touch=False):
    flags = (1 if pad else 0) | (2 if touch else 0)
    return struct.pack("<I4hHBB", buttons, *axes, seq & 0xFFFF, flags, 0)


def selftest():
    got = []
    buf = frame(M_HELLO, b'{"proto":1}') + frame(M_INPUT, input_msg(5, (1, -2, 0, 0), 7, True, False)) + b"\x22\00"
    at = 0
    while at + 4 <= len(buf):
        mt, ln = struct.unpack_from("<HH", buf, at)
        if len(buf) < at + 4 + ln:
            break
        got.append((mt, buf[at + 4:at + 4 + ln]))
        at += 4 + ln
    assert got[0][0] == M_HELLO and json.loads(got[0][1])["proto"] == 1
    v = struct.unpack("<I4hHBB", got[1][1])
    assert len(got[1][1]) == 16 and (v[0], v[1:5], v[5], v[6]) == (5, (1, -2, 0, 0), 7, 1)   # pad present, no touch
    assert hashlib.md5(b"ab" + b"c").digest() == hashlib.md5(b"abc").digest()
    print("codec self-test: ok")


class Server(threading.Thread):
    def __init__(self, port):
        super().__init__(daemon=True)
        self.ss = socket.socket()
        self.ss.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
        self.ss.bind(("0.0.0.0", port))
        self.ss.listen(1)
        self.sock = None
        self.lock = threading.Lock()

    def run(self):
        while True:
            c, peer = self.ss.accept()
            print(f"\n--- the unit called from {peer[0]}:{peer[1]} ---")
            if self.sock:
                print("(an old emulator is still on the line: dropping it)")
                try: self.sock.close()
                except OSError: pass
            self.sock = c
            try:
                self.serve(c)
            except OSError:
                pass
            print("--- the line ended ---")
            with self.lock:
                if self.sock is c:
                    self.sock = None
            c.close()

    def send(self, mt, payload=b""):
        with self.lock:
            if self.sock:
                self.sock.sendall(frame(mt, payload))

    def serve(self, c):
        name = os.uname().nodename if hasattr(os, "uname") else os.environ.get("COMPUTERNAME", "PC")
        self.send(M_WELCOME, json.dumps({"proto": 1, "phone": name}).encode())
        cached = read_cache()
        self.send(M_LAY_HAVE, cached[0] if cached else ZERO16)
        print(f"-> WELCOME + LAYOUT_HAVE({'cached ' + cached[0].hex() if cached else 'nothing yet'})")
        head, man, png = None, b"", b""
        buf = b""
        c.settimeout(10)
        while True:
            try:
                data = c.recv(16384)
            except socket.timeout:
                print("(nothing to read for 10 s)")
                continue
            if not data:
                return
            buf += data
            while len(buf) >= 4:
                mt, ln = struct.unpack_from("<HH", buf)
                if len(buf) < 4 + ln:
                    break
                payload, buf = buf[4:4 + ln], buf[4 + ln:]
                show(mt, payload, head)
                if mt == M_LAY_HEAD:
                    head = json.loads(payload)
                elif mt == M_LAY_MAN:
                    man = payload
                elif mt == M_LAY_CHUNK:
                    png += payload
                elif mt == M_LAY_DONE:
                    digest = hashlib.md5(png + man).digest()     # the wire bytes, as protocol.md demands
                    write_cache(digest, png, man)
                    print(f"--- skin: {json.loads(man).get('name')}, {len(png)} bytes of "
                          f"{head['mime']}, hash {digest.hex()} cached ---")
                    head, man, png = None, b"", b""


def show(mt, payload, head):
    if mt == M_LAY_CHUNK:
        sys.stdout.write(f"\r  chunks: {len(payload)} more        ")
        sys.stdout.flush()
        return
    text = ""
    if mt == M_HELLO or mt == M_WELCOME:
        text = " " + payload.decode("utf-8", "replace")
    elif mt == M_LAY_HEAD:
        m = json.loads(payload)
        text = f" size={m['size']} manifest={m['manifest']} bytes of {m['mime']}"
    elif mt == M_LAY_MAN:
        try:
            text = f" console={json.loads(payload).get('console')}"
        except ValueError:
            pass
    print(f"<- {NAMES.get(mt, mt)}{text}")


def read_cache():
    try:
        with open(os.path.join(CACHE, "hash"), "rb") as f:
            h = f.read()
        if len(h) == 16:
            return (h,)
    except OSError:
        pass
    return None


def write_cache(digest, png, manifest):
    os.makedirs(CACHE, exist_ok=True)
    with open(os.path.join(CACHE, "hash"), "wb") as f:
        f.write(digest)
    with open(os.path.join(CACHE, "skin.png"), "wb") as f:
        f.write(png)
    with open(os.path.join(CACHE, "manifest.json"), "wb") as f:   # the wire bytes, verbatim
        f.write(manifest)


KEYS = {"w": 4, "a": 6, "s": 5, "d": 7, "j": 0, "k": 8, "h": 1, "l": 9, "u": 10, "o": 11, "n": 2,
        "\r": 3, " ": 3}


def keep_alive(ph):
    while True:
        time.sleep(2)
        ph.send(M_INPUT, input_msg(ph.buttons, ph.axes, ph.next_seq(), pad=ph.pad))


class Phone:
    def __init__(self, server):
        self.server = server
        self.buttons = 0
        self.axes = (0, 0, 0, 0)
        self.pad = False
        self.seq = 0
        threading.Thread(target=keep_alive, args=(self,), daemon=True).start()

    def next_seq(self):
        self.seq = (self.seq + 1) & 0xFFFF
        return self.seq

    def send(self, mt, payload=b""):
        self.server.send(mt, payload)

    def press(self, bit, down):
        new = (self.buttons | (1 << bit)) if down else self.buttons & ~(1 << bit)
        if new == self.buttons:
            return
        self.buttons = new
        self.send(M_INPUT, input_msg(self.buttons, self.axes, self.next_seq(), self.pad, True))


def keys_loop(ph):
    try:
        import msvcrt
        read = msvcrt.getwch
    except ImportError:
        import termios
        import tty
        fd = sys.stdin.fileno()
        old = termios.tcgetattr(fd)
        tty.setraw(fd)
        def read():
            return sys.stdin.read(1)
    print("(keys: wasd dpad · j B · k A · n SELECT · enter/space START · q quit)")
    while True:
        ch = read().lower()
        if ch == "q":
            ph.send(M_BYE)
            os._exit(0)
        if ch in KEYS:
            ph.press(KEYS[ch], True)
            time.sleep(0.08)
            ph.press(KEYS[ch], False)


def demo_loop(ph):
    while True:
        time.sleep(4)
        ph.press(3, True)
        time.sleep(0.1)
        ph.press(3, False)


def main():
    args = sys.argv[1:]
    port = int(args[args.index("--port") + 1]) if "--port" in args else PORT
    selftest()
    srv = Server(port)
    srv.start()
    print(f"PadLink phone: waiting on 0.0.0.0:{port} (cache {CACHE})")
    print("the car must join this PC's network; on a real unit this is the phone's hotspot")
    ph = Phone(srv)
    if "--demo" in args:
        threading.Thread(target=demo_loop, args=(ph,), daemon=True).start()
    if "--no-keys" not in args:
        try:
            keys_loop(ph)
        except Exception as e:
            print("(no key input here:", e, "- keep-alive and --demo still run)")
            threading.Event().wait()


if __name__ == "__main__":
    main()
