"""Hey Penny: waits for her name on this PC, passes on what you say, and speaks her answer.

What the microphone hears is turned into words on this PC. Only what follows her name is sent,
as text, to the Penny app in Home Assistant. Nothing that is heard is kept.
"""

import ctypes
import hashlib
import json
import logging
import logging.handlers
import os
import queue
import re
import secrets
import subprocess
import sys
import tempfile
import threading
import time
import urllib.error
import urllib.request
import wave
import winreg
import winsound
from pathlib import Path

import numpy as np
import pystray
import sounddevice as sd
from PIL import Image, ImageDraw

from ears import BLOCK, RATE, Ears

HERE = Path(__file__).resolve().parent
SETTINGS = HERE / "settings.json"
DEFAULTS = {
    "address": "http://homeassistant.local:3211",
    "microphone": "",  # part of its name. Empty: the one Windows uses
    "words": ["YouTube"],  # names the recogniser should favour
}
# Inputs that carry the PC's own sound, or are not microphones
NOT_A_MICROPHONE = re.compile(r"stereo mix|what u hear|loopback|line in|line-in|aux|virtual|mapper", re.I)
FORGET_AFTER = 300  # seconds until a new conversation starts
RUN = r"Software\Microsoft\Windows\CurrentVersion\Run"
COLOURS = {
    "ready": "#3fa66a", "listening": "#2f80ed", "thinking": "#e2a03f", "speaking": "#e2a03f",
    "paused": "#8a8a8a", "no microphone": "#8a8a8a", "starting": "#8a8a8a",
}
log = logging.getLogger("penny")


def settings():
    found = {}
    if SETTINGS.is_file():
        found = json.loads(SETTINGS.read_text(encoding="utf-8-sig"))
    now = {**DEFAULTS, **found}
    now.setdefault("token", secrets.token_urlsafe(32))
    if now != found:
        SETTINGS.write_text(json.dumps(now, indent=2), encoding="utf-8")
    return now


def picture(state):
    image = Image.new("RGBA", (64, 64), (0, 0, 0, 0))
    draw = ImageDraw.Draw(image)
    draw.ellipse((2, 2, 62, 62), fill=COLOURS[state])
    draw.rounded_rectangle((25, 12, 39, 38), 7, fill="white")
    draw.arc((18, 22, 46, 46), 0, 180, fill="white", width=4)
    draw.line((32, 46, 32, 53), fill="white", width=4)
    if state in ("paused", "no microphone"):
        draw.line((14, 50, 50, 14), fill="white", width=5)
    return image


def tones(path, *notes):
    """A short, soft sound."""
    parts = []
    for pitch, length in notes:
        t = np.arange(int(44100 * length)) / 44100
        parts.append(np.sin(2 * np.pi * pitch * t) * np.exp(-t * 9) * np.minimum(t * 200, 1))
    with wave.open(str(path), "wb") as file:
        file.setparams((1, 2, 44100, 0, "NONE", ""))
        file.writeframes((np.concatenate(parts) * 6000).astype("<i2").tobytes())
    return str(path)


def play(sound, stop):
    """Play an MP3 with Windows' own player, until it ends or `stop` is set."""
    mci = ctypes.windll.winmm.mciSendStringW
    file = Path(tempfile.gettempdir()) / f"penny-{secrets.token_hex(6)}.mp3"
    file.write_bytes(sound)
    said = ctypes.create_unicode_buffer(64)
    try:
        if mci(f'open "{file}" type mpegvideo alias penny', None, 0, None):
            raise RuntimeError("Windows could not play the answer")
        mci("play penny", None, 0, None)
        while not stop.wait(0.05):
            mci("status penny mode", said, 64, None)
            if said.value != "playing":
                break
    finally:
        mci("close penny", None, 0, None)
        file.unlink(missing_ok=True)


class Penny:
    def __init__(self):
        self.settings = settings()
        self.state = "starting"
        self.paused = False
        self.quitting, self.hush = threading.Event(), threading.Event()
        self.sound = queue.Queue(maxsize=600)
        self.talk = []
        self.last = 0.0
        self.microphone = None
        self.asked_now = False
        folder = Path(tempfile.gettempdir())
        self.heard_sound = tones(folder / "penny-heard.wav", (660, .09), (880, .16))
        self.done_sound = tones(folder / "penny-done.wav", (660, .09), (495, .16))
        self.tray = pystray.Icon("penny", picture("starting"), "Penny is starting", pystray.Menu(
            pystray.MenuItem("Talk to Penny now", self.talk_now, default=True),
            pystray.MenuItem("Stop talking", lambda: self.hush.set()),
            pystray.MenuItem("Pause listening", self.pause, checked=lambda _: self.paused),
            pystray.MenuItem("Start with Windows", self.start_up, checked=lambda _: starts_up()),
            pystray.Menu.SEPARATOR,
            pystray.MenuItem("Copy pairing code", self.copy_code),
            pystray.MenuItem("Open settings", lambda: subprocess.Popen(["notepad.exe", str(SETTINGS)])),
            pystray.MenuItem("Quit", self.quit),
        ))

    # The tray

    def show(self, state, words=""):
        if state != self.state:
            self.state = state
            self.tray.icon = picture(state)
        self.tray.title = (words or {
            "ready": f"Say “Hey Penny” ({self.microphone})", "listening": "Penny is listening",
            "thinking": "Penny is thinking", "speaking": "Penny is speaking",
            "paused": "Penny is not listening", "no microphone": "Penny has no microphone",
            "starting": "Penny is starting",
        }[state])[:120]

    def tell(self, words):
        try:
            self.tray.notify(words[:250], "Penny")
        except Exception as exc:
            log.warning("No notification: %s", exc)

    def talk_now(self):
        self.asked_now = True

    def pause(self):
        self.paused = not self.paused

    def start_up(self):
        with winreg.CreateKey(winreg.HKEY_CURRENT_USER, RUN) as key:
            if starts_up():
                winreg.DeleteValue(key, "Hey Penny")
            else:
                winreg.SetValueEx(key, "Hey Penny", 0, winreg.REG_SZ, command())

    def copy_code(self):
        subprocess.run("clip", input=code(self.settings), text=True, creationflags=subprocess.CREATE_NO_WINDOW)
        self.tell("Copied. Paste it on Penny's page in Home Assistant, under Listeners, Pair a PC.")

    def quit(self):
        self.quitting.set()
        self.hush.set()
        self.tray.stop()

    # The microphone

    def find(self):
        """The microphone to use, or None."""
        sd._terminate()  # the only way to notice one that was just plugged in
        sd._initialize()
        api = next((a for a in sd.query_hostapis() if "WASAPI" in a["name"]), None)
        if not api:
            return None
        inputs = {
            n: sd.query_devices(n)["name"] for n in api["devices"]
            if sd.query_devices(n)["max_input_channels"] > 0
        }
        if wanted := self.settings["microphone"].lower():
            return next(((n, name) for n, name in inputs.items() if wanted in name.lower()), None)
        real = {n: name for n, name in inputs.items() if not NOT_A_MICROPHONE.search(name)}
        usual = api["default_input_device"]
        n = usual if usual in real else next(iter(real), None)
        return None if n is None else (n, real[n])

    def came(self, data, frames, when, status):
        try:
            self.sound.put_nowait(data[:, 0].copy())
        except queue.Full:
            pass

    def drop(self):
        """Throw away what was heard meanwhile, such as Penny's own voice."""
        while not self.sound.empty():
            self.sound.get_nowait()

    def work(self):
        self.ears = Ears(words=self.settings["words"])
        log.info("Ready")
        self.greet()
        told = False
        while not self.quitting.is_set():
            try:
                found = None if self.paused else self.find()
                if found is None:
                    self.show("paused" if self.paused else "no microphone")
                    if not self.paused and not told:
                        told = True
                        log.info("There is no microphone")
                        self.tell("I can't find a microphone. Plug one in and I'll start listening.")
                    self.quitting.wait(1 if self.paused else 5)
                    continue
                number, self.microphone = found
                with sd.InputStream(
                    device=number, samplerate=RATE, blocksize=BLOCK, channels=1, dtype="float32",
                    callback=self.came, extra_settings=sd.WasapiSettings(auto_convert=True),
                ):
                    log.info("Listening on %s", self.microphone)
                    told = False
                    self.drop()
                    self.ears.rest()
                    self.show("ready")
                    self.hear()
            except Exception:
                log.exception("Listening stopped, and starts again")
                self.quitting.wait(5)

    def hear(self):
        """Listen until paused, or the microphone goes."""
        while not self.quitting.is_set() and not self.paused:
            if self.asked_now:
                self.asked_now = False
                self.begin()
            try:
                block = self.sound.get(timeout=3)
            except queue.Empty:
                log.info("The microphone stopped")
                return
            result = self.ears.feed(block)
            if result == "name":
                log.info("Heard the name")
                winsound.PlaySound(self.heard_sound, winsound.SND_FILENAME | winsound.SND_ASYNC)
                self.show("listening")
            elif result == "nothing":
                winsound.PlaySound(self.done_sound, winsound.SND_FILENAME | winsound.SND_ASYNC)
                self.show("ready")
            elif result:
                self.answer(result[1])

    def begin(self, wait=7.0):
        winsound.PlaySound(self.heard_sound, winsound.SND_FILENAME)
        self.drop()
        self.ears.rest()
        self.ears.listen(wait=wait)
        self.show("listening")

    # Penny

    def post(self, path, body=None, timeout=10):
        request = urllib.request.Request(
            self.settings["address"].rstrip("/") + path, data=None if body is None else json.dumps(body).encode(),
            headers={
                "Authorization": f"Bearer {self.settings['token']}",
                "Content-Type": "application/json",
            },
        )
        with urllib.request.urlopen(request, timeout=timeout) as answer:
            return answer.read()

    def answer(self, words):
        if re.fullmatch(
            r"(no|nope|nothing|never ?mind|cancel|stop|forget it|no thanks?|thanks?|thank you)\W*",
            words, re.I,
        ):
            self.show("ready")
            return
        self.show("thinking", f"You said: {words}")
        if time.monotonic() - self.last > FORGET_AFTER:
            self.talk = []
        self.talk = [*self.talk, {"role": "user", "content": words}][-12:]
        ask_more = False
        try:
            began = time.monotonic()
            reply = json.loads(self.post("/ask", {"messages": self.talk}, 200))
            self.talk.append({"role": "assistant", "content": reply["reply"] or "…"})
            self.last = time.monotonic()
            log.info("Answered in %.1f s", self.last - began)
            if reply["aloud"]:
                self.tell(reply["aloud"])
            self.show("speaking")
            sound = self.post("/say", {"reply": reply["reply"]}, 90)
            self.hush.clear()
            if sound:
                play(sound, self.hush)
            self.last = time.monotonic()
            ask_more = "?" in reply["aloud"][-160:] and not self.hush.is_set()
        except urllib.error.HTTPError as exc:
            self.trouble(
                "I'm not paired with this PC yet." if exc.code == 403
                else "Something went wrong at my end. Please ask again.", exc,
            )
        except (OSError, ValueError, KeyError, RuntimeError) as exc:
            self.trouble("I can't be reached. Is Home Assistant running?", exc)
        self.drop()
        self.ears.rest()
        if ask_more:
            self.begin()
        else:
            self.show("ready")

    def greet(self):
        """Say at the start what still has to be done, rather than after the first question."""
        try:
            self.post("/hello")
        except urllib.error.HTTPError as exc:
            log.warning("Penny said %s", exc.code)
            if exc.code == 403:
                self.tell("This PC is not paired yet. Right-click my picture and choose Copy pairing code.")
        except (OSError, ValueError) as exc:
            log.warning("Penny was not reached: %s", exc)
            self.tell(f"I can't be reached at {self.settings['address']}. Right-click my picture to open the settings.")

    def trouble(self, words, exc):
        log.warning("No answer: %s", exc)
        if self.talk and self.talk[-1]["role"] == "user":
            self.talk.pop()
        winsound.PlaySound(self.done_sound, winsound.SND_FILENAME)
        self.tell(words)

    def run(self):
        threading.Thread(target=self.work, daemon=True).start()
        self.tray.run()


def code(now):
    """What Penny knows this PC by. The token itself stays here."""
    return hashlib.sha256(now["token"].encode()).hexdigest()


def command():
    return f'"{Path(sys.executable).with_name("pythonw.exe")}" "{Path(__file__).resolve()}"'


def starts_up():
    try:
        with winreg.OpenKey(winreg.HKEY_CURRENT_USER, RUN) as key:
            return bool(winreg.QueryValueEx(key, "Hey Penny")[0])
    except OSError:
        return False


def main():
    if "fingerprint" in sys.argv:
        print(code(settings()))
        return
    alone = ctypes.windll.kernel32.CreateMutexW(None, False, "HeyPennyListener")
    if ctypes.windll.kernel32.GetLastError() == 183:
        return
    logging.basicConfig(level=logging.INFO, format="%(asctime)s %(levelname)s %(message)s", handlers=[
        logging.handlers.RotatingFileHandler(
            HERE / "penny.log", maxBytes=200_000, backupCount=1, encoding="utf-8")
    ])
    Penny().run()
    os._exit(0 if alone else 1)


if __name__ == "__main__":
    main()
