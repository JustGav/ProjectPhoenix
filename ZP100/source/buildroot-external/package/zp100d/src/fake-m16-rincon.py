#!/usr/bin/env python3
"""Fake ZP100 M16 + R8 front-panel MCUs speaking the stock Sonos link.

Host-test stand-in for zp100d --m16-proto rincon. Framing (recovered from
stock audiodev.o):

  host requests with RTS# low (+ CTS# high = M16, low = R8)
  MCU  -> 0xC0                       clear to send
  host -> [n+1][cmd][n data bytes]   data MSB first
  MCU  -> [hdr][hdr & 0x3f bytes]    hdr bit 7 = valid, data LSB first
  host releases the lines
  MCU  -> 0x7F at any time           event pending (buttons)

A socket cannot carry modem lines, so zp100d sends line changes in-band on
non-tty links as [0xFE][mctrl] (TIOCM_RTS = 0x004, TIOCM_DTR = 0x002).

Control socket (one line per connection): press <volup|voldn|mute>,
down <key>, up <key>, lostup <key> (release without an event),
jack <sub|linein> <0|1>, silent <0|1>, state  -> JSON reply.
"""
import argparse, json, os, select, socket, threading

GO, ATTN, MARK = 0xC0, 0x7F, 0xFE
TIOCM_DTR, TIOCM_RTS = 0x002, 0x004
KEYS = {"volup": 0x01, "voldn": 0x02, "mute": 0x04}


class Mcu:
    def __init__(self):
        self.lock = threading.Lock()
        self.amp_pwr = 0
        self.amp_mute = 1
        self.codec_mute = [1, 1, 1]
        self.sub = False
        self.linein = False
        self.silent = False
        self.keyq = []
        self.held = 0
        self.log = []

    def status_bits(self):
        v = 0
        if self.amp_pwr: v |= 0x100
        if self.amp_mute: v |= 0x200
        if self.sub: v |= 0x800
        if self.linein: v |= 0x1000
        return v

    @staticmethod
    def reply(data, valid=True):
        return bytes([(0x80 if valid else 0) | len(data)]) + bytes(data)

    def handle(self, target, cmd, data):
        with self.lock:
            self.log.append([target, cmd, list(data)])
            if target == "r8":
                if cmd == 3:
                    return self.reply(b"1.2-3")
                if cmd == 15:
                    # Keys are active-low like the real R8: idle 0x7, a held
                    # key clears its bit.
                    if self.keyq:
                        km = 0x7 & ~self.keyq.pop(0)
                        return self.reply([1, km & 0xFF, km >> 8])
                    return self.reply([0, 0, 0])
                if cmd == 4:
                    return self.reply([0x7 & ~self.held, 0])
                return self.reply([], valid=False)
            if cmd == 29:
                return self.reply(b"3.4-12")
            if cmd == 27:
                v = self.status_bits()
                return self.reply([v & 0xFF, v >> 8])
            if cmd == 28 and len(data) == 1:
                self.amp_pwr = data[0]
                return self.reply([])
            if cmd == 12 and len(data) == 1:
                self.amp_mute = data[0]
                return self.reply([])
            if cmd == 16 and len(data) == 2 and data[0] < 3:
                self.codec_mute[data[0]] = data[1]
                return self.reply([])
            if cmd in (19, 20) and not data:
                self.dsp_run = 1 if cmd == 20 else 0  # DSP reset / enable
                return self.reply([])
            if cmd in (9, 10, 33):
                return self.reply([0])
            if cmd == 30:
                return self.reply([0x2C, 0x01])
            return self.reply([], valid=False)


def recv_exact(conn, n):
    buf = b""
    while len(buf) < n:
        chunk = conn.recv(n - len(buf))
        if not chunk:
            raise EOFError
        buf += chunk
    return buf


def serve_link(conn, mcu, attn_event):
    conn.setblocking(True)
    while True:
        r, _, _ = select.select([conn], [], [], 0.05)
        if attn_event.is_set():
            attn_event.clear()
            conn.sendall(bytes([ATTN]))
        if not r:
            continue
        b = recv_exact(conn, 1)[0]
        if b != MARK:
            continue                      # stray byte while idle
        mctrl = recv_exact(conn, 1)[0]
        if not (mctrl & TIOCM_RTS):
            continue                      # release
        target = "m16" if mctrl & TIOCM_DTR else "r8"
        if mcu.silent:
            continue
        conn.sendall(bytes([GO]))
        n = recv_exact(conn, 1)[0]
        body = recv_exact(conn, n)
        conn.sendall(mcu.handle(target, body[0], body[1:]))


def serve_ctl(path, mcu, attn_event):
    srv = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
    if os.path.exists(path):
        os.unlink(path)
    srv.bind(path)
    srv.listen(4)
    while True:
        c, _ = srv.accept()
        words = c.recv(256).decode().split()
        out = {"ok": True}
        with mcu.lock:
            if words[:1] == ["press"] and words[1] in KEYS:
                mcu.keyq += [KEYS[words[1]], 0]   # press, release
                attn_event.set()
            elif words[:1] == ["down"] and words[1] in KEYS:
                mcu.held |= KEYS[words[1]]
                mcu.keyq.append(mcu.held)
                attn_event.set()
            elif words[:1] in (["up"], ["lostup"]) and words[1] in KEYS:
                mcu.held &= ~KEYS[words[1]]
                if words[0] == "up":
                    mcu.keyq.append(mcu.held)
                    attn_event.set()
            elif words[:1] == ["jack"]:
                setattr(mcu, words[1], words[2] == "1")
            elif words[:1] == ["silent"]:
                mcu.silent = words[1] == "1"
            elif words[:1] == ["state"]:
                out.update(amp_pwr=mcu.amp_pwr, amp_mute=mcu.amp_mute,
                           codec_mute=mcu.codec_mute, log=mcu.log[-40:])
            else:
                out = {"ok": False}
        c.sendall((json.dumps(out) + "\n").encode())
        c.close()


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--link", required=True, help="UNIX socket zp100d connects to")
    ap.add_argument("--ctl", required=True, help="control UNIX socket")
    a = ap.parse_args()
    mcu, attn = Mcu(), threading.Event()
    threading.Thread(target=serve_ctl, args=(a.ctl, mcu, attn), daemon=True).start()
    srv = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
    if os.path.exists(a.link):
        os.unlink(a.link)
    srv.bind(a.link)
    srv.listen(1)
    while True:
        conn, _ = srv.accept()
        try:
            serve_link(conn, mcu, attn)
        except (EOFError, OSError):
            conn.close()


if __name__ == "__main__":
    main()
