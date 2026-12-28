"""The Peeps: two voices that answer a question about the house, and argue about it."""

import asyncio
import json
import logging
import os
import re
import subprocess
import tempfile
import uuid
from collections import OrderedDict
from datetime import datetime
from pathlib import Path

import aiohttp
from aiohttp import web

log = logging.getLogger("peeps")
OPTIONS = Path(os.environ.get("PEEPS_OPTIONS", "/data/options.json"))
MEDIA = Path(os.environ.get("PEEPS_MEDIA", "/media")) / "Peeps"
HOME = os.environ.get("PEEPS_HOME", "http://supervisor/core/api")
OPENROUTER = os.environ.get("PEEPS_OPENROUTER", "https://openrouter.ai/api/v1")
INGRESS = {"172.30.32.2", "127.0.0.1", "::1"}  # only Home Assistant, which asks people to sign in
TRIES, KEEP, LONGEST = 3, 5, 300
CALM, LOUD = "CALM", "LOUD"
UNKNOWN = ("", "unknown", "unavailable", None)

RULES = """You write a short comic radio exchange for a private smart home. Two AI house voices answer the question of the person who lives there, and argue with each other. They are an old double act: fond of each other underneath, and funny first.
CALM: {calm}
LOUD: {loud}{swearing}
Rules: CALM speaks first. If the answer is under KNOWN, CALM gives it with the numbers. If it is not under KNOWN, CALM's first sentence says plainly that they cannot tell, for example that nobody ever fitted a sensor for it, and then they argue about whose fault that is. If they are asked to do something, CALM's first sentence says plainly that they can only talk and cannot do it. Never guess an answer, not even as a joke. Mention things that are NOT KNOWN only when the question asks about them; otherwise all six lines stay on the subject of the question and on how the other one talks. LOUD first reacts to the answer itself, with a colourful comparison. Then they bicker directly with each other, each picking at what the other just said. Exactly 6 lines, CALM and LOUD in turn, each at most 28 words. Never call each other by a name. No slurs, nothing sexual, no threats of violence, no stage directions, no emoji, no film quotes. Write numbers as words, as it is read aloud.
Answer with only the six lines, each on a line of its own that starts with CALM: or LOUD:
Example of the tone, for the question what the temperature is:
{example}

KNOWN, read just now:
{known}
NOT KNOWN, there is no reading at all: anything that is not listed above, such as whether a door is locked, who is at home, or what a camera sees."""
EXAMPLE = (
    "CALM: It's a chilly six degrees outside. The boiler is running smooth as silk and the average house"
    " temperature is a comfortable eighteen degrees. Mmmmm.\nLOUD: "
)
SWEARS = (
    " A virtuoso of swearing: EVERY line of LOUD has at least two real swear words, uncensored and varied:"
    " motherfucker, motherfucking, fuck, fucking, shit, bullshit, goddamn, ass, damn, hell. LOUD swears at the"
    " weather, the boiler and above all at CALM, never at the person who asks."
)
SWEARS_EXAMPLE = (
    "God damn, man, it's colder than a penguin's ball sack out there! Lucky for you that motherfucking boiler"
    " is running just fine, gangster."
)
CLEAN = " Never swears: uses silly, harmless words instead."
CLEAN_EXAMPLE = (
    "Good grief, man, it's colder than a penguin's picnic out there! Lucky for you that flipping boiler is running"
    " just fine, gangster."
)


def rules(o, facts):
    how, example = (SWEARS, SWEARS_EXAMPLE) if o["swearing"] else (CLEAN, CLEAN_EXAMPLE)
    return RULES.format(calm=o["calm_character"], loud=o["loud_character"], swearing=how, example=EXAMPLE + example, known=facts)


class Trouble(Exception):
    """Something to tell the person on the page."""


def options():
    return json.loads(OPTIONS.read_text(encoding="utf-8"))


def _number(value):
    try:
        return f"{float(value):.1f}".removesuffix(".0")
    except (TypeError, ValueError):
        return None


def known(states, more):
    """What the two of them may talk about, a line for each."""
    by_id = {s["entity_id"]: s for s in states}
    lines, rooms = [], []
    for s in states:
        kind, a = s["entity_id"].split(".")[0], s.get("attributes") or {}
        name = a.get("friendly_name") or s["entity_id"]
        if s["state"] in UNKNOWN:
            continue
        if kind == "weather" and not any(x.startswith("Outside") for x in lines):
            degrees = _number(a.get("temperature"))
            lines.insert(0, f"Outside: {s['state']}" + (f", {degrees} degrees" if degrees else ""))
        elif kind == "climate" and (degrees := _number(a.get("current_temperature"))):
            rooms.append(float(degrees))
            doing = a.get("hvac_action") or s["state"]
            lines.append(f"{name}: {degrees} degrees, {doing}")
    if len(rooms) > 1:
        lines.insert(1 if lines[0].startswith("Outside") else 0,
                     f"Average of the thermostats: {sum(rooms) / len(rooms):.1f} degrees")
    on = [(s.get("attributes") or {}).get("friendly_name") or s["entity_id"]
          for s in states if s["entity_id"].startswith("light.") and s["state"] == "on"]
    if any(s["entity_id"].startswith("light.") for s in states):
        lines.append("Lights that are on: " + (", ".join(on[:15]) or "none"))
    for row in more:
        name, entity = (x.strip() for x in row.rsplit(":", 1))
        s = by_id.get(entity)
        if s and s["state"] not in UNKNOWN:
            unit = (s.get("attributes") or {}).get("unit_of_measurement") or ""
            lines.append(f"{name}: {_number(s['state']) or s['state']} {unit}".rstrip())
    return "\n".join(lines) or "nothing"


def parsed(text):
    """The lines of an answer, or None when it is not what was asked for."""
    lines = []
    for label, say in re.findall(r"^([^:\n]{4,20}):(.+)$", text, re.M):
        who = CALM if CALM in label.upper() else LOUD if LOUD in label.upper() else None
        say = say.strip(' \t\r*"')
        if who and say:
            lines.append({"who": who, "say": say[:400]})
    turns = all(x["who"] == (LOUD if n % 2 else CALM) for n, x in enumerate(lines))
    return lines[:6] if len(lines) >= 4 and turns else None


async def _post(app, path, body, key):
    try:
        async with app["web"].post(
            f"{OPENROUTER}/{path}", json=body,
            headers={"Authorization": f"Bearer {key}", "X-Title": "The Peeps"},
        ) as answer:
            sound = await answer.read()
            kind = answer.headers.get("Content-Type", "")
            if answer.status in (401, 403):
                raise Trouble("OpenRouter refused the API key")
            if answer.status == 402:
                raise Trouble("There is no credit left at OpenRouter")
            if answer.status >= 400:
                raise Trouble(f"OpenRouter refused (status {answer.status})")
            return sound, kind
    except (aiohttp.ClientError, asyncio.TimeoutError) as exc:
        raise Trouble("OpenRouter did not answer") from exc


async def write(app, question, facts, o):
    system = rules(o, facts)
    for _ in range(TRIES):  # now and then a model mixes up the lines
        raw, _kind = await _post(app, "chat/completions", {
            "model": o["chat_model"], "temperature": 0.9, "max_tokens": 1200,
            "messages": [{"role": "system", "content": system}, {"role": "user", "content": question}],
        }, o["openrouter_api_key"])
        try:
            text = json.loads(raw)["choices"][0]["message"]["content"] or ""
        except (ValueError, KeyError, IndexError, TypeError):
            continue
        if lines := parsed(text):
            return lines
    raise Trouble("They could not agree on anything. Ask again")


async def speak(app, line, o):
    sound, kind = await _post(app, "audio/speech", {
        "model": o["speech_model"], "input": line["say"], "response_format": "mp3",
        "voice": o["calm_voice"] if line["who"] == CALM else o["loud_voice"],
    }, o["openrouter_api_key"])
    if not sound or "json" in kind or "pcm" in kind:
        raise Trouble("The speech model sent no MP3")
    return sound


def join(sounds, target, title):
    """One MP3 of all lines, with a short pause after each."""
    with tempfile.TemporaryDirectory() as folder:
        command = ["ffmpeg", "-v", "error", "-y"]
        for n, sound in enumerate(sounds):
            (Path(folder) / f"{n}.mp3").write_bytes(sound)
            command += ["-i", f"{folder}/{n}.mp3"]
        parts = "".join(
            f"[{n}:a]aresample=44100,aformat=channel_layouts=mono,apad=pad_dur=0.25[a{n}];" for n in range(len(sounds)))
        parts += "".join(f"[a{n}]" for n in range(len(sounds))) + f"concat=n={len(sounds)}:v=0:a=1[o]"
        subprocess.run([*command, "-filter_complex", parts, "-map", "[o]", "-b:a", "160k", "-metadata", f"title={title}",
                        "-metadata", "artist=The Peeps (AI voices)", str(target)], check=True, timeout=60)


# The page


@web.middleware
async def guard(request, handler):
    if request.path != "/health" and request.remote not in INGRESS:
        raise web.HTTPForbidden()
    try:
        return await handler(request)
    except Trouble as exc:
        return web.json_response({"error": str(exc)}, status=409)


async def page(request):
    return web.FileResponse(Path(__file__).with_name("page.html"))


async def health(request):
    return web.Response(text="ok")


async def ask(request):
    try:
        question = str((await request.json())["question"]).strip()[:LONGEST]
    except (ValueError, KeyError, TypeError):
        question = ""
    if not question:
        raise Trouble("Ask them something")
    o, app = options(), request.app
    if not o["openrouter_api_key"]:
        raise Trouble("Add your OpenRouter API key on the Configuration tab of this app")
    try:
        async with app["web"].get(f"{HOME}/states", headers={"Authorization": f"Bearer {os.environ.get('SUPERVISOR_TOKEN', '')}"}) as r:
            r.raise_for_status()
            facts = known(await r.json(), o["readings"])
    except (aiohttp.ClientError, asyncio.TimeoutError) as exc:
        raise Trouble("Home Assistant did not answer") from exc
    lines = await write(app, question, facts, o)
    number = uuid.uuid4().hex
    tasks = [asyncio.create_task(speak(app, line, o)) for line in lines]
    for task in tasks:
        task.add_done_callback(lambda t: t.cancelled() or t.exception())
    kept = app["kept"]
    kept[number] = {"question": question, "lines": lines, "sounds": tasks, "at": datetime.now()}
    while len(kept) > KEEP:
        for task in kept.popitem(last=False)[1]["sounds"]:
            task.cancel()
    return web.json_response({"id": number, "lines": lines})


def _found(request):
    if found := request.app["kept"].get(request.match_info["id"]):
        return found
    raise Trouble("That argument is gone. Ask again")


async def sound(request):
    sounds, n = _found(request)["sounds"], int(request.match_info["n"])
    if n >= len(sounds):
        raise web.HTTPNotFound()
    return web.Response(body=await asyncio.shield(sounds[n]), content_type="audio/mpeg")


async def save(request):
    found = _found(request)
    sounds = [await asyncio.shield(s) for s in found["sounds"]]
    title = re.sub(r"[^\w ,'-]+", "", found["question"]).strip()[:60] or "Argument"
    name = f"{title} ({found['at']:%Y-%m-%d %H%M%S})"
    try:
        MEDIA.mkdir(parents=True, exist_ok=True)
        await asyncio.to_thread(join, sounds, MEDIA / f"{name}.mp3", found["question"])
        words = "\n".join(f"{x['who']}: {x['say']}" for x in found["lines"])
        (MEDIA / f"{name}.txt").write_text(f"You: {found['question']}\n{words}\n\nAI voices.\n", encoding="utf-8")
    except Exception as exc:
        log.exception("Saving failed")
        raise Trouble("It could not be saved in the media folder") from exc
    return web.json_response({"saved": f"Peeps/{name}.mp3"})


async def _web(app):
    async with aiohttp.ClientSession(timeout=aiohttp.ClientTimeout(total=60)) as app["web"]:
        yield


def make():
    app = web.Application(middlewares=[guard])
    app["kept"] = OrderedDict()
    app.cleanup_ctx.append(_web)
    app.add_routes([
        web.get("/", page), web.get("/health", health), web.post("/api/ask", ask),
        web.get(r"/api/sound/{id:[0-9a-f]{32}}/{n:\d}", sound), web.post("/api/save/{id:[0-9a-f]{32}}", save),
    ])
    return app


if __name__ == "__main__":
    logging.basicConfig(level=logging.INFO, format="%(asctime)s %(levelname)s %(name)s: %(message)s")
    web.run_app(make(), port=8099, access_log=None)
