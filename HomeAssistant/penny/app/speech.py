"""Speech for the chat page: OpenRouter's models and voices, in the form Open WebUI asks for.

Voices belong to a model. This lists only those of the model in use, and picks a fitting one
when the chosen voice belongs to another model.
"""

import json
import logging
import re
import sqlite3
import threading
import time
from contextlib import closing

import httpx
import lameenc

import easter_egg
import settings
import store

log = logging.getLogger("speech")
MODEL_KEY, VOICE_KEY = "audio.tts.model", "audio.tts.voice"  # Open WebUI's names for them
# Bright young American women, the best fit first. For when a model lacks the chosen voice.
LIKELY = ("jessica", "laura", "af_heart", "af_bella", "af_sarah", "Aoede", "Leda", "Zephyr")
FRESH = 3600  # seconds
SAMPLE = "Hi! So, I run the house now. Relax, sweetie, I have totally got this. Mostly."
_lock = threading.Lock()
_catalogue = ({}, None)


class SpeechError(Exception):
    def __init__(self, why, status=502):
        super().__init__(why)
        self.status = status


def catalogue():
    """What each speech model can do, or nothing when OpenRouter does not say."""
    global _catalogue
    with _lock:
        found, asked = _catalogue
        if asked is None or time.monotonic() - asked > (FRESH if found else 30):
            try:
                answer = httpx.get(f"{settings.api_url()}/audio/speech/models", timeout=8)
                answer.raise_for_status()
                found = {m["id"]: _abilities(m) for m in answer.json()["data"]}
            except (httpx.HTTPError, ValueError, KeyError, TypeError) as exc:
                log.warning("The list of speech models could not be read: %s", type(exc).__name__)
            _catalogue = (found, time.monotonic())
        return found


def _abilities(model):
    able = next(
        (o.get("supported_parameters") or {} for o in model.get("output_modalities") or []
         if o.get("type") == "speech"), {},
    )
    return {
        "name": model.get("name") or model["id"],
        "voices": (able.get("voice") or {}).get("values") or [],
        "formats": (able.get("response_format") or {}).get("values") or [],
        "style": "instructions" in able,
    }


def chosen():
    """The model and voice in use: from Open WebUI's audio settings, or else the options."""
    found = {MODEL_KEY: settings.speech_model(), VOICE_KEY: settings.speech_voice()}
    try:
        with closing(sqlite3.connect(f"file:{settings.WEBUI_DATABASE}?mode=ro", uri=True)) as db:
            for key, value in db.execute(
                "SELECT key, value FROM config WHERE key IN (?,?)", (MODEL_KEY, VOICE_KEY)
            ):
                found[key] = json.loads(value) or found[key]
    except (sqlite3.Error, ValueError):
        pass
    return found[MODEL_KEY], found[VOICE_KEY]


def fitting(voice, voices):
    """The voice, if the model has it, or the nearest thing."""
    if not voices or voice in voices:
        return voice
    for other in (settings.speech_voice(), *LIKELY):
        if other in voices:
            return other
    return voices[0]


def say(text, model=None, voice=None):
    """The words as MP3."""
    if not isinstance(text, str) or not text.strip():
        raise SpeechError("There is nothing to say", 400)
    if easter_egg.spoken(text):
        return _mp3(b"\0" * 9600, "", "")  # a moment of silence, as the sound itself is playing
    if not settings.chat_key():
        raise SpeechError("Add your OpenRouter API key on the Configuration tab", 400)
    usual_model, usual_voice = chosen()
    model = model or usual_model
    able = catalogue().get(model, {"voices": [], "formats": [], "style": False})
    asked, voice = voice or usual_voice, fitting(voice or usual_voice, able["voices"])
    if voice != asked:
        log.info("%s has no voice called %s, so %s speaks", model, asked, voice)
    body = {
        "model": model, "input": text, "voice": voice,
        "response_format": "mp3" if "mp3" in able["formats"] or not able["formats"] else "pcm",
    }
    if able["style"] and settings.speech_style():
        body["instructions"] = settings.speech_style()
    store.called("speech")
    key = {"Authorization": f"Bearer {settings.chat_key()}", "X-Title": "OpenJarvis"}
    try:
        answer = httpx.post(
            f"{settings.api_url()}/audio/speech", json=body, headers=key, timeout=60
        )
    except httpx.HTTPError as exc:
        raise SpeechError("OpenRouter did not answer") from exc
    kind = answer.headers.get("content-type", "").lower()
    if answer.status_code >= 400 or "json" in kind:
        raise SpeechError(_why(answer), max(answer.status_code, 400))
    if not answer.content:
        raise SpeechError("OpenRouter sent no sound")
    number = answer.headers.get("x-generation-id")
    threading.Thread(
        target=_note_cost, args=(number, model, len(text), key), daemon=True
    ).start()
    if body["response_format"] == "mp3":
        return answer.content
    return _mp3(answer.content, kind, model)


def _mp3(sound, kind, model):
    """Browsers cannot play bare samples, which are all that some models send."""
    rate = re.search(r"rate=(\d+)", kind)
    channels = re.search(r"channels=(\d+)", kind)
    encoder = lameenc.Encoder()
    encoder.silence()
    encoder.set_in_sample_rate(
        int(rate[1]) if rate else 44100 if model.startswith("heygen/") else 24000
    )
    encoder.set_channels(int(channels[1]) if channels else 1)
    encoder.set_bit_rate(96)
    encoder.set_quality(5)
    return bytes(encoder.encode(sound[:len(sound) // 2 * 2])) + bytes(encoder.flush())


def _why(answer):
    try:
        error = answer.json()["error"]
        return str(error.get("message") if isinstance(error, dict) else error)[:300]
    except Exception:
        return f"OpenRouter refused (status {answer.status_code})"


def _note_cost(number, model, letters, key):
    """Speech comes without its price. Ask for it, or else work it out from the price list."""
    why = "no number for it"
    for pause in (3, 10) if number else ():
        time.sleep(pause)
        try:
            answer = httpx.get(
                f"{settings.api_url()}/generation", params={"id": number}, headers=key, timeout=10
            )
            why = f"status {answer.status_code}"
            if answer.status_code == 200:
                if cost := answer.json()["data"].get("total_cost"):
                    return store.spent("speech", model, cost)
                why = "no cost given"
        except (httpx.HTTPError, ValueError, KeyError, TypeError) as exc:
            why = type(exc).__name__
    try:
        answer = httpx.get(
            f"{settings.api_url()}/models", params={"output_modalities": "speech"}, timeout=10
        )
        price = next(m["pricing"] for m in answer.json()["data"] if m["id"] == model)
        if float(price.get("completion") or 0):  # charged by the length of the sound instead
            log.info("The cost of speech by %s is not known (%s)", model, why)
        else:
            store.spent("speech", model, float(price["prompt"]) * letters)
            log.info("The cost of speech was worked out from the price list (%s)", why)
    except (httpx.HTTPError, ValueError, KeyError, TypeError, StopIteration):
        log.info("The cost of speech by %s is not known (%s)", model, why)


# For Open WebUI


def _models():
    return {"models": [{"id": i, "name": m["name"]} for i, m in sorted(catalogue().items())]}


def _voices():
    model, voice = chosen()
    voices = catalogue().get(model, {}).get("voices") or [voice]
    first = [v for v in LIKELY if v in voices]
    return {"voices": [
        *({"id": v, "name": f"{v} (suggested)"} for v in first),
        *({"id": v, "name": v} for v in voices if v not in first),
    ]}


class ForTheChat:
    """Answers the chat page's requests about speech, ahead of OpenJarvis' own server."""

    def __init__(self, app):
        self.app = app

    async def __call__(self, scope, receive, send):
        if scope["type"] != "http" or not scope["path"].startswith("/v1/audio/"):
            return await self.app(scope, receive, send)
        from starlette.concurrency import run_in_threadpool
        from starlette.requests import Request
        from starlette.responses import JSONResponse, Response

        what = (scope["method"], scope["path"].removeprefix("/v1/audio/"))
        try:
            if what == ("GET", "models"):
                answer = JSONResponse(await run_in_threadpool(_models))
            elif what == ("GET", "voices"):
                answer = JSONResponse(await run_in_threadpool(_voices))
            elif what == ("POST", "speech"):
                try:
                    body = await Request(scope, receive).json()
                    asked = body.get("input"), body.get("model"), body.get("voice")
                except (ValueError, AttributeError):
                    raise SpeechError("Expected a JSON object", 400) from None
                answer = Response(await run_in_threadpool(say, *asked), media_type="audio/mpeg")
            else:
                answer = JSONResponse({"error": {"message": "Not found"}}, 404)
        except SpeechError as exc:
            log.warning("%s", exc)
            answer = JSONResponse({"error": {"message": str(exc)}}, exc.status)
        await answer(scope, receive, send)


# When the app starts


def let_options_win(database):
    """Forget Open WebUI's own choice of whatever was changed in the options since last time.

    So the latest change counts, wherever it was made.
    """
    file = settings.DATA / "speech.json"
    now = {MODEL_KEY: settings.speech_model(), VOICE_KEY: settings.speech_voice()}
    try:
        before = json.loads(file.read_text(encoding="utf-8"))
    except (OSError, ValueError):
        before = {}
    changed = [key for key, value in now.items() if before.get(key) != value]
    if changed and database.is_file():
        try:
            with closing(sqlite3.connect(database, timeout=10)) as db, db:
                db.executemany("DELETE FROM config WHERE key=?", [(key,) for key in changed])
        except sqlite3.Error as exc:
            if "no such" not in str(exc):  # an older chat page kept its settings differently
                raise
    file.write_text(json.dumps(now), encoding="utf-8")
