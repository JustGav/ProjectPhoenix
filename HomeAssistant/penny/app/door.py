"""The way in for "Hey Penny" listeners: a program on a PC that asks by voice.

It has a port of its own, which only answers listeners that were paired on the app's page in
Home Assistant. All they can do is talk to the assistant, as the person they were paired for.
"""

import asyncio
import hashlib
import logging
import re
import time
from urllib.parse import quote

import httpx
from aiohttp import web

import easter_egg
import person
import pictures
import settings
import speech
import store

PORT = 3211
log = logging.getLogger("door")
LONGEST = 2000  # characters of one message
SPOKEN = 1200  # characters read aloud


def fingerprint(token):
    return hashlib.sha256(token.encode()).hexdigest()


def pair(name, print_, owner):
    if not re.fullmatch(r"[0-9a-f]{64}", str(print_)) or not str(name).strip():
        raise ValueError("Give a name and the listener's fingerprint")
    store.change("DELETE FROM listeners WHERE fingerprint=?", print_)
    store.change(
        "INSERT INTO listeners (name,fingerprint,owner,created) VALUES (?,?,?,?)",
        str(name).strip()[:60], print_, owner, time.time(),
    )


def listeners():
    return store.query("SELECT id,name,owner,seen FROM listeners ORDER BY id")


@web.middleware
async def only_paired(request, handler):
    kind, _, token = request.headers.get("Authorization", "").partition(" ")
    found = await asyncio.to_thread(
        store.query, "SELECT id,owner FROM listeners WHERE fingerprint=?", fingerprint(token)
    ) if kind == "Bearer" and token else []
    if not found:
        raise web.HTTPForbidden(text="This listener is not paired")
    request["owner"] = found[0]["owner"]
    await asyncio.to_thread(
        store.change, "UPDATE listeners SET seen=? WHERE id=?", time.time(), found[0]["id"]
    )
    return await handler(request)


def aloud(reply):
    """The words of an answer as they should be spoken."""
    words = re.sub(r"<audio>.*?</audio>", " ", reply, flags=re.S)
    words = re.sub(r"!?\[([^\]]*)\]\([^)]*\)", r"\1", words)
    words = re.sub(r"\b(?:https?|silo)://\S+", " ", words)
    words = re.sub(r"^\s*(?:#+|[-*•])\s+", "", words, flags=re.M)
    words = re.sub(r"[*_`#|]+|[\U0001F000-\U0001FAFF\u2600-\u27BF\uFE0F\u200D]", "", words)
    words = re.sub(r"\n+", ". ", words.strip())
    words = re.sub(r"\s+", " ", re.sub(r"([.!?:;,])\s*\.(?=\s|$)", r"\1", words))
    if len(words) > SPOKEN:
        words = words[:SPOKEN].rsplit(". ", 1)[0] + ". The rest is on your screen."
    return words.strip()


async def hello(request):
    return web.json_response({"name": settings.name()})


async def ask(request):
    try:
        kept = [
            {"role": m["role"], "content": str(m["content"])[:LONGEST]}
            for m in (await request.json())["messages"][-20:] if m["role"] in ("user", "assistant")
        ]
        if not kept or kept[-1]["role"] != "user" or not kept[-1]["content"].strip():
            raise ValueError
    except (ValueError, KeyError, TypeError, AttributeError):
        raise web.HTTPBadRequest(text="Expected messages that end with a question") from None
    owner = request["owner"]
    name = (await asyncio.to_thread(store.people)).get(owner, "")
    try:
        async with httpx.AsyncClient(timeout=180) as client:
            answer = await client.post(
                f"http://127.0.0.1:{settings.JARVIS_PORT}/v1/chat/completions",
                json={"model": settings.MODEL, "messages": kept, "stream": False},
                headers={person.ID_HEADER: owner, person.NAME_HEADER: quote(name)},
            )
        answer.raise_for_status()
        reply = pictures.without(answer.json()["choices"][0]["message"]["content"] or "")
    except (httpx.HTTPError, ValueError, KeyError, IndexError) as exc:
        log.warning("The assistant did not answer a listener: %s", type(exc).__name__)
        raise web.HTTPBadGateway(text="The assistant did not answer") from None
    return web.json_response({"reply": reply, "aloud": aloud(reply)})


async def say(request):
    """An answer as sound."""
    try:
        reply = str((await request.json())["reply"])
    except (ValueError, KeyError, TypeError):
        raise web.HTTPBadRequest(text="Expected a reply") from None
    egg = easter_egg.FOLDER / easter_egg.NAME
    if easter_egg.NAME in reply and egg.is_file():
        return web.Response(body=egg.read_bytes(), content_type="audio/mpeg")
    if not settings.speech_model() or not aloud(reply):
        return web.Response(status=204)
    try:
        sound = await asyncio.to_thread(speech.say, aloud(reply))
    except speech.SpeechError as exc:
        raise web.HTTPBadGateway(text=str(exc)) from None
    return web.Response(body=sound, content_type="audio/mpeg")


async def opened(_):
    """Runs beside the app's page."""
    app = web.Application(middlewares=[only_paired], client_max_size=128 << 10)
    app.add_routes([web.get("/hello", hello), web.post("/ask", ask), web.post("/say", say)])
    runner = web.AppRunner(app, access_log=None)
    await runner.setup()
    await web.TCPSite(runner, port=PORT).start()
    yield
    await runner.cleanup()
