"""The page inside Home Assistant that shows what the assistant knows, and starts practice."""

import asyncio
import json
import logging
import os
import sys
import time
from datetime import datetime, timedelta
from zoneinfo import ZoneInfo

import httpx
from aiohttp import web

import calendar_sync
import door
import events
import gaps
import harness
import music_server
import pc_server
import pictures
import playlist_server
import rooms
import settings
import speech
import store
import silo_server
import watch_server
import tv_server
from memory_backend import HomeMemory

log = logging.getLogger("page")
HOME_ASSISTANT = os.environ.get("INGRESS_PEER", "172.30.32.2")
practising = None


@web.middleware
async def only_home_assistant(request, handler):
    if request.remote != HOME_ASSISTANT:
        raise web.HTTPForbidden(text="Open this page in Home Assistant")
    return await handler(request)


async def body(request):
    try:
        found = await request.json()
    except ValueError:
        found = None
    if not isinstance(found, dict):
        raise web.HTTPBadRequest(text="Expected a JSON object")
    return found


async def page(request):
    return web.FileResponse(settings.APP / "static" / "index.html", headers={
        "Cache-Control": "no-cache",
    })


async def answers():
    try:
        async with httpx.AsyncClient(timeout=2) as client:
            found = await client.get(f"http://127.0.0.1:{settings.JARVIS_PORT}/health")
        return found.status_code == 200
    except httpx.HTTPError:
        return False


async def silo_check(request):
    """Whether Silo answers, using the assistant's own tool. Changes nothing."""
    def look():
        silo = silo_server.Silo()
        try:
            if request.query.get("latest"):
                return silo.silo_latest(request.query.get("kind"))
            if genre := request.query.get("genre"):
                return silo.silo_browse(genre, request.query.get("kind"))
            return silo.silo_search(request.query.get("q", ""))
        finally:
            silo.client.close()

    if not settings.silo_url():
        return web.json_response({"connected": False, "error": "No Silo address is set"})
    try:
        return web.json_response({"connected": True, **await asyncio.to_thread(look)})
    except Exception as exc:
        return web.json_response({"connected": False, "error": str(exc)})


async def tv_check(request):
    """Whether the TV app answers, using the assistant's own tools. Changes nothing."""
    def look():
        tv = tv_server.Tv()
        try:
            if "channel" in request.query or "title" in request.query:
                return tv.tv_guide(**{
                    k: request.query[k] for k in ("channel", "title", "when") if k in request.query
                })
            return {**tv.tv_players(), **tv.tv_find_channel(request.query.get("q", ""))}
        finally:
            tv.client.close()

    if not settings.tv_app():
        return web.json_response({"connected": False, "error": "No TV app is set"})
    try:
        return web.json_response({"connected": True, **await asyncio.to_thread(look)})
    except Exception as exc:
        return web.json_response({"connected": False, "error": str(exc)})


async def door_check(_):
    """What the assistant sees at the front door, in words only, and how long it takes."""
    began = time.monotonic()
    try:
        found = await asyncio.to_thread(pictures.front_door)
    except Exception as exc:
        found = {"error": str(exc)}
    return web.json_response({**found, "seconds": round(time.monotonic() - began, 1)})


async def music_check(request):
    """What the speakers play, or a search, using the assistant's own tools. Changes nothing."""
    def look():
        music = music_server.Music()
        if words := request.query.get("q"):
            return music.music_search(
                words, request.query.get("kind", "track"), request.query.get("source", "any"))
        return music.music_now()

    try:
        return web.json_response(await asyncio.to_thread(look))
    except Exception as exc:
        return web.json_response({"error": str(exc)})


async def playlists_check(request):
    """The playlists, or the songs in one, using the assistant's own tool. Changes nothing."""
    def look():
        lists = playlist_server.Playlists()
        try:
            return lists.playlists_look(request.query.get("name", ""))
        finally:
            lists.client.close()

    try:
        return web.json_response(await asyncio.to_thread(look))
    except Exception as exc:
        return web.json_response({"error": str(exc)})


def _gap(item):
    return {"id": item["uid"], "what": item["summary"], "notes": item.get("description") or ""}


async def gaps_shown(request):
    """What the assistant cannot do yet, and what it can do since."""
    if not settings.cannot_do_list():
        return web.json_response({"on": False})
    try:
        every = await asyncio.to_thread(gaps.items)
        unseen = len(await asyncio.to_thread(gaps.unseen))
    except Exception as exc:
        log.warning("The list could not be read: %s", type(exc).__name__)
        return web.json_response({"on": True, "error": "Home Assistant did not give the list"})
    return web.json_response({
        "on": True, "unseen": unseen, "looking": looking_back is not None and not looking_back.done(),
        "waiting": [_gap(i) for i in every if i["status"] != "completed"],
        "done": [_gap(i) for i in every if i["status"] == "completed"],
    })


async def gap_check(request):
    """What the check makes of some earlier requests. Puts nothing on the list."""
    try:
        wanted = {int(n) for n in request.query.get("runs", "").split(",")}
    except ValueError:
        raise web.HTTPBadRequest(text="Give the numbers of requests") from None

    def look(run):
        why = []
        try:
            return {"request": run["request"], "lacks": gaps.judge(run, gaps._engine(), why), "why": why}
        except Exception as exc:
            return {"request": run["request"], "error": type(exc).__name__}

    runs = [r for r in await asyncio.to_thread(store.runs, store.KEEP_RUNS) if r["id"] in wanted][:12]
    return web.json_response(await asyncio.gather(*(asyncio.to_thread(look, r) for r in runs)))


async def gap_done(request):
    uid = str((await body(request)).get("id", ""))
    await asyncio.to_thread(gaps.done, uid, "Ticked off by hand")
    return web.json_response({})


looking_back = None


async def look_back(request):
    """Look at older answers that sounded like "I can't"."""
    global looking_back
    if not settings.chat_key() or not settings.cannot_do_list():
        raise web.HTTPConflict(text="This needs an OpenRouter API key and a list")
    if looking_back is None or looking_back.done():
        async def work():
            looked, found = await asyncio.to_thread(lambda: gaps.catch_up(gaps._engine()))
            log.info("Looked at %s older answers, of which %s are on the list", looked, found)
        looking_back = asyncio.create_task(work())
    return web.json_response({})


async def watched_check(request):
    """What the TVs showed last, using the assistant's own tool. Changes nothing."""
    try:
        return web.json_response(await asyncio.to_thread(
            lambda: watch_server.Watch().watched_on_tv(request.query.get("room", ""))))
    except Exception as exc:
        return web.json_response({"error": str(exc)})


async def youtube_check(request):
    """Whether YouTube can be searched, using the assistant's own tool. Opens nothing."""
    def look():
        pc = pc_server.Pc()
        try:
            return pc.youtube_search(request.query.get("q", ""), request.query.get("kind", "any"))
        finally:
            pc.client.close()

    try:
        return web.json_response(await asyncio.to_thread(look))
    except Exception as exc:
        return web.json_response({"error": str(exc)})


async def sample(request):
    """Say a line in the voice in use, to hear what it is like."""
    if not settings.speech_model():
        return web.json_response({"error": "Speech is turned off"}, status=409)
    try:
        sound = await asyncio.to_thread(speech.say, speech.SAMPLE)
    except speech.SpeechError as exc:
        return web.json_response({"error": str(exc)}, status=409)
    return web.Response(body=sound, content_type="audio/mpeg")


def is_practising():
    return practising is not None and not practising.done()


def told(run):
    """A request as the page shows it."""
    return {
        **{k: run[k] for k in ("id", "at", "request", "person", "reply", "outcome", "detail")},
        "steps": [
            {
                "tool": s["tool"], "args": s["args"], "ok": s["ok"],
                "result": "" if s["ok"] else s["result"][:300],
            }
            for s in run["steps"]
        ],
    }


async def older(request):
    try:
        before = int(request.query.get("before", ""))
    except ValueError:
        raise web.HTTPBadRequest(text="Say before which number")
    return web.json_response([told(r) for r in await asyncio.to_thread(store.runs, 30, before)])


async def state(request):
    now = datetime.now()
    month = now.replace(day=1, hour=0, minute=0, second=0, microsecond=0).timestamp()
    version, place = await asyncio.to_thread(harness.current)
    runs = await asyncio.to_thread(store.runs, 30)
    speaker = await asyncio.to_thread(speech.chosen)
    return web.json_response({
        "name": settings.name(), "has_key": bool(settings.chat_key()), "ready": await answers(),
        "practising": is_practising(), "learning": bool(settings.get("learning", True)),
        "learning_time": settings.get("learning_time", "03:00"),
        "chat_model": settings.chat_model(), "embedding_model": settings.embedding_model(),
        "learning_model": settings.learning_model(),
        "learning_requests_today": store.learning_calls_today(),
        "learning_daily_requests": int(settings.get("learning_daily_requests", 200)),
        "chat_port": int(os.environ.get("CHAT_PORT") or 0),
        "speech": dict(zip(("model", "voice"), speaker)) if settings.speech_model() else None,
        "cost": {
            kind: store.cost_since(month, kind) for kind in ("chat", "embedding", "learning", "speech")
        },
        "memories": store.query("SELECT id,text,source,created,owner FROM memories ORDER BY id DESC"),
        "people": store.people(), "listeners": door.listeners(),
        "version": version, "versions": harness.versions(), "skills": harness.skills(place),
        "runs": [told(r) for r in runs],
    })


async def rooms_check(_):
    """What the motion sensors show now, and how many things people want to be told about."""
    return web.json_response({
        "rooms": await asyncio.to_thread(rooms.now), "alerts": store.query("SELECT COUNT(*) AS n FROM alerts")[0]["n"],
    })


async def add_memory(request):
    text = str((await body(request)).get("text", "")).strip()
    if not text or len(text) > 1000:
        raise web.HTTPBadRequest(text="Write a fact of up to 1000 characters")
    owner = known(await body(request))
    await asyncio.to_thread(HomeMemory().store, text, source="page", owner=owner)
    return web.json_response({})


def known(asked):
    """Whose memory it is to be: someone who has chatted, or everyone's when empty."""
    owner = asked.get("owner", "")
    if owner and owner not in store.people():
        raise web.HTTPBadRequest(text="That person has not used the chat yet")
    return owner or ""


async def give_memory(request):
    """Make a memory someone's own, or everyone's."""
    owner = known(await body(request))
    _, done = await asyncio.to_thread(
        store.change, "UPDATE OR REPLACE memories SET owner=? WHERE id=?",
        owner, int(request.match_info["number"]),
    )
    if not done:
        raise web.HTTPNotFound(text="That memory is already gone")
    return web.json_response({})


async def remove_memory(request):
    if not await asyncio.to_thread(HomeMemory().delete, request.match_info["number"]):
        raise web.HTTPNotFound(text="That memory is already gone")
    return web.json_response({})


async def add_listener(request):
    asked = await body(request)
    owner = known(asked)
    if not owner:
        raise web.HTTPBadRequest(text="Say who the listener is for")
    try:
        await asyncio.to_thread(door.pair, asked.get("name", ""), asked.get("fingerprint"), owner)
    except ValueError as exc:
        raise web.HTTPBadRequest(text=str(exc))
    return web.json_response({})


async def remove_listener(request):
    await asyncio.to_thread(
        store.change, "DELETE FROM listeners WHERE id=?", int(request.match_info["number"])
    )
    return web.json_response({})


async def show_version(request):
    place = harness.folder(int(request.match_info["number"]))
    if not place.is_dir():
        raise web.HTTPNotFound(text="There is no such version")
    names = [*harness.ALWAYS_ON, *(f"skills/{s}/SKILL.md" for s in harness.skills(place))]
    return web.json_response({
        n: (place / n).read_text(encoding="utf-8") for n in names if (place / n).is_file()
    })


async def use_version(request):
    try:
        harness.use(int(request.match_info["number"]))
    except ValueError as exc:
        raise web.HTTPNotFound(text=str(exc))
    return web.json_response({})


async def practise(request):
    if not settings.chat_key():
        raise web.HTTPConflict(text="Add your OpenRouter API key first")
    begin()
    return web.json_response({})


def begin():
    global practising
    if not is_practising():
        practising = asyncio.create_task(_practise())


async def _practise():
    process = await asyncio.create_subprocess_exec(
        sys.executable, str(settings.APP / "learner.py")
    )
    try:
        await asyncio.wait_for(process.wait(), 3 * 3600)
    except asyncio.TimeoutError:
        log.warning("Practice took too long, so it was stopped")
    finally:
        if process.returncode is None:
            process.kill()
            await process.wait()


def until(clock):
    """Seconds until the next time the clock shows this."""
    try:
        zone = ZoneInfo(os.environ.get("TZ") or "UTC")
    except Exception:
        zone = ZoneInfo("UTC")
    hour, minute = (int(p) for p in clock.split(":")[:2])
    now = datetime.now(zone)
    then = now.replace(hour=hour, minute=minute, second=0, microsecond=0)
    if then <= now:
        then += timedelta(days=1)
    return then.timestamp() - time.time()


async def every_night(app):
    async def loop():
        while True:
            await asyncio.sleep(until(settings.get("learning_time", "03:00")))
            begin()
            await asyncio.sleep(61)

    task = None
    if settings.get("learning", True) and settings.chat_key():
        task = asyncio.create_task(loop())
    yield
    for job in (task, practising):
        if job:
            job.cancel()
    await asyncio.gather(*(j for j in (task, practising) if j), return_exceptions=True)


def main():
    logging.basicConfig(level=logging.INFO, format="[page] %(levelname)s: %(message)s")
    logging.getLogger("httpx").setLevel(logging.WARNING)
    store.prepare()
    app = web.Application(middlewares=[only_home_assistant])
    app.cleanup_ctx.append(every_night)
    app.cleanup_ctx.append(door.opened)
    app.cleanup_ctx.append(calendar_sync.every_minute)
    app.cleanup_ctx.append(events.followed)
    app.add_routes([
        web.get("/", page), web.get("/api/state", state),
        web.get("/api/runs", older),
        web.get("/api/tv", tv_check), web.get("/api/silo", silo_check),
        web.get("/api/youtube", youtube_check), web.get("/api/watched", watched_check), web.get("/api/music", music_check), web.get("/api/playlists", playlists_check), web.get("/api/door", door_check),
        web.get("/api/rooms", rooms_check),
        web.get("/api/gaps", gaps_shown), web.get("/api/gaps/check", gap_check), web.post("/api/gaps/done", gap_done),
        web.post("/api/gaps/look-back", look_back),
        web.post("/api/voice", sample),
        web.post("/api/memories", add_memory),
        web.put(r"/api/memories/{number:\d+}", give_memory),
        web.delete(r"/api/memories/{number:\d+}", remove_memory),
        web.post("/api/listeners", add_listener),
        web.delete(r"/api/listeners/{number:\d+}", remove_listener),
        web.get(r"/api/versions/{number:\d+}", show_version),
        web.post(r"/api/versions/{number:\d+}/use", use_version),
        web.post("/api/practise", practise),
    ])
    web.run_app(app, port=settings.PAGE_PORT, access_log=None, print=None)


if __name__ == "__main__":
    main()
