"""The way in for phones with the Penny app, so that the assistant can speak first.

Open WebUI runs this beside its own pages, as that is the one address the app has. A phone signs in
once to get a key of its own. After that it holds a request open with that key, and gets what the
assistant wants to say the moment there is something. Neither password nor key travels then: both
sides sign with the key, so a phone on somebody else's network gives nothing away, and nobody else
can put words in the assistant's mouth.
"""

import asyncio
import hashlib
import hmac
import json
import os
import secrets
import sqlite3
import time
from contextlib import closing
from pathlib import Path

from fastapi import APIRouter, Depends, HTTPException, Request, Response
from open_webui.utils.auth import get_verified_user, get_verified_user_by_id

DATABASE = Path(os.environ.get("JARVIS_DATA", "/data")) / "jarvis.db"
KEEP = 6 * 3600  # seconds that something is still worth saying
LONGEST_WAIT = 240
CLOCKS = 600  # seconds that the clocks of the phone and the home may differ
MOST_PHONES = 10  # for one person
HELLO = "Hi! It worked, so I can talk to you first now. What are you up to?"
router = APIRouter(prefix="/api/v1/penny")


def _do(sql, *values):
    try:
        with closing(sqlite3.connect(f"file:{DATABASE}?mode=rw", uri=True, timeout=10)) as db, db:
            db.row_factory = sqlite3.Row
            return [dict(row) for row in db.execute(sql, values)]
    except sqlite3.OperationalError:
        raise HTTPException(503, "The assistant is still starting") from None


def sign(key, *parts):
    return hmac.new(key.encode(), "\n".join(parts).encode(), hashlib.sha256).hexdigest()


async def _body(request):
    raw = b""
    async for part in request.stream():
        raw += part
        if len(raw) > 4096:
            raise HTTPException(413, "Too long")
    try:
        found = json.loads(raw)
        if not isinstance(found, dict):
            raise ValueError
        return raw.decode(), found
    except ValueError:
        raise HTTPException(400, "Expected a JSON object") from None


@router.post("/phone")
async def register(request: Request, user=Depends(get_verified_user)):
    """Give a phone its key."""
    _, asked = await _body(request)
    phone, key = secrets.token_hex(8), secrets.token_urlsafe(32)

    def add():
        _do("INSERT INTO phones (id,owner,key,name,created) VALUES (?,?,?,?,?)",
            phone, user.id, key, str(asked.get("name") or "Phone")[:60], time.time())
        _do("DELETE FROM phones WHERE owner=? AND id NOT IN (SELECT id FROM phones WHERE owner=?"
            " ORDER BY MAX(created,COALESCE(seen,0)) DESC LIMIT ?)", user.id, user.id, MOST_PHONES)
        return _do("SELECT COALESCE(MAX(id),0) AS last FROM phone_calls")[0]["last"]

    return {"phone": phone, "key": key, "after": await asyncio.to_thread(add)}


@router.post("/hello")
async def hello(user=Depends(get_verified_user)):
    """Something to say in a few seconds, to try it out."""
    now = time.time()
    await asyncio.to_thread(_do, "INSERT INTO phone_calls (owner,words,at) VALUES (?,?,?)", user.id, HELLO, now + 6)
    return {}


@router.post("/calls")
async def calls(request: Request):
    """Wait until there is something to say to the owner of this phone."""
    raw, asked = await _body(request)
    found = await asyncio.to_thread(_do, "SELECT * FROM phones WHERE id=?", str(asked.get("phone")))
    good = found and hmac.compare_digest(
        sign(found[0]["key"], "ask", raw).encode(), request.headers.get("x-penny-sign", "").encode())
    if not good:
        raise HTTPException(403, "This phone is not known")
    phone, now = found[0], time.time()
    try:
        nonce, after = str(asked["nonce"]), int(asked["after"])
        wait, late = min(max(int(asked["wait"]), 0), LONGEST_WAIT), abs(now - float(asked["time"]))
    except (KeyError, TypeError, ValueError):
        raise HTTPException(400, "Something is missing") from None
    if not late <= CLOCKS:
        raise HTTPException(403, "The phone's clock is wrong")
    if asked.get("stop"):
        await asyncio.to_thread(_do, "DELETE FROM phones WHERE id=?", phone["id"])
        return _signed(phone, nonce, [])
    if await get_verified_user_by_id(phone["owner"]) is None:
        raise HTTPException(403, "This account may not use the assistant")

    def seen():
        _do("UPDATE phones SET seen=? WHERE id=?", time.time(), phone["id"])

    def arrived():
        _do("UPDATE phone_calls SET taken=? WHERE owner=? AND id<=? AND taken IS NULL", now, phone["owner"], after)
        seen()

    def look():
        return _do("SELECT id,words,at FROM phone_calls WHERE owner=? AND id>? AND withdrawn=0 AND at<=? AND at>?"
                   " ORDER BY id LIMIT 10", phone["owner"], after, time.time(), time.time() - KEEP)

    await asyncio.to_thread(arrived)
    until = time.monotonic() + wait
    while not (news := await asyncio.to_thread(look)) and time.monotonic() < until:
        if await request.is_disconnected():
            await asyncio.to_thread(_do, "UPDATE phones SET seen=NULL WHERE id=?", phone["id"])
            return Response(status_code=204)
        await asyncio.sleep(1)
    await asyncio.to_thread(seen)
    return _signed(phone, nonce, news)


def _signed(phone, nonce, news):
    body = json.dumps({"calls": news})
    return Response(body, media_type="application/json",
                    headers={"X-Penny-Sign": sign(phone["key"], "answer", nonce, body), "Cache-Control": "no-store"})


def add(app):
    """Goes before the chat page itself, which answers every address that is left."""
    had = len(app.router.routes)
    app.include_router(router)
    app.router.routes[:] = [*app.router.routes[had:], *app.router.routes[:had]]
