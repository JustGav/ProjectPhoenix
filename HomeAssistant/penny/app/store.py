"""The app's own database: memories, what was asked and done, and what it cost."""

import json
import sqlite3
import time
from contextlib import closing

import settings

SCHEMA = """
CREATE TABLE IF NOT EXISTS memories (
    id INTEGER PRIMARY KEY, text TEXT NOT NULL, source TEXT NOT NULL DEFAULT '',
    created REAL NOT NULL, model TEXT, vector BLOB,
    owner TEXT NOT NULL DEFAULT '', UNIQUE (owner, text));
CREATE TABLE IF NOT EXISTS people (id TEXT PRIMARY KEY, name TEXT NOT NULL, seen REAL NOT NULL);
CREATE TABLE IF NOT EXISTS runs (
    id INTEGER PRIMARY KEY, at REAL NOT NULL, request TEXT NOT NULL, history TEXT NOT NULL,
    reply TEXT NOT NULL, steps TEXT NOT NULL, followup TEXT, version INTEGER NOT NULL,
    person TEXT NOT NULL DEFAULT '');
CREATE TABLE IF NOT EXISTS practice (
    run_id INTEGER PRIMARY KEY, at REAL NOT NULL, outcome TEXT NOT NULL,
    detail TEXT NOT NULL, version INTEGER, usd REAL NOT NULL);
CREATE TABLE IF NOT EXISTS spend (
    at REAL NOT NULL, kind TEXT NOT NULL, model TEXT NOT NULL, usd REAL NOT NULL);
CREATE TABLE IF NOT EXISTS calls (at REAL NOT NULL, kind TEXT NOT NULL);
CREATE TABLE IF NOT EXISTS listeners (
    id INTEGER PRIMARY KEY, name TEXT NOT NULL, fingerprint TEXT NOT NULL UNIQUE,
    owner TEXT NOT NULL, created REAL NOT NULL, seen REAL
);
CREATE TABLE IF NOT EXISTS movement (
    entity TEXT PRIMARY KEY, moving INTEGER NOT NULL, at REAL, working INTEGER NOT NULL);
CREATE TABLE IF NOT EXISTS alerts (
    id INTEGER PRIMARY KEY, owner TEXT NOT NULL, room TEXT NOT NULL, entity TEXT NOT NULL,
    want TEXT NOT NULL, words TEXT NOT NULL, start TEXT NOT NULL, stop TEXT NOT NULL,
    every INTEGER NOT NULL, created REAL NOT NULL, armed INTEGER, sent REAL);
CREATE TABLE IF NOT EXISTS routines (
    id INTEGER PRIMARY KEY AUTOINCREMENT, owner TEXT NOT NULL, kind TEXT NOT NULL, clock TEXT NOT NULL,
    days TEXT NOT NULL, words TEXT NOT NULL, due REAL NOT NULL);
CREATE TABLE IF NOT EXISTS ringing (
    id INTEGER PRIMARY KEY AUTOINCREMENT, owner TEXT NOT NULL, words TEXT NOT NULL,
    rung INTEGER NOT NULL, last REAL NOT NULL);
CREATE TABLE IF NOT EXISTS phones (
    id TEXT PRIMARY KEY, owner TEXT NOT NULL, key TEXT NOT NULL, name TEXT NOT NULL,
    created REAL NOT NULL, seen REAL);
CREATE TABLE IF NOT EXISTS phone_calls (
    id INTEGER PRIMARY KEY AUTOINCREMENT, owner TEXT NOT NULL, words TEXT NOT NULL, at REAL NOT NULL,
    taken REAL, withdrawn INTEGER NOT NULL DEFAULT 0);
CREATE TABLE IF NOT EXISTS gaps (
    run_id INTEGER PRIMARY KEY, uid TEXT NOT NULL, at REAL NOT NULL, tried REAL, able TEXT, strict INTEGER);
CREATE TABLE IF NOT EXISTS seeded (text TEXT PRIMARY KEY);
"""
KEEP_RUNS = 2000


def connect():
    settings.DATA.mkdir(parents=True, exist_ok=True)
    db = sqlite3.connect(settings.DATABASE, timeout=30)
    db.row_factory = sqlite3.Row
    return db


def prepare():
    with closing(connect()) as db, db:
        db.execute("PRAGMA journal_mode=WAL")
        if _has(db, "gaps", "run_id") and not _has(db, "gaps", "strict"):
            db.execute("DROP TABLE gaps")  # from 0.20.0, which put too much on the list
        db.executescript(SCHEMA)
        if not _has(db, "memories", "owner") or not _has(db, "runs", "person"):
            _add_people(db)


def _has(db, table, column):
    return any(row["name"] == column for row in db.execute(f"PRAGMA table_info({table})"))


def _add_people(db):
    """Bring a database from before 0.2.0 up to date. Its memories become everyone's."""
    db.execute("BEGIN IMMEDIATE")  # the app's programs start together, so only one does this
    if not _has(db, "runs", "person"):
        db.execute("ALTER TABLE runs ADD COLUMN person TEXT NOT NULL DEFAULT ''")
    if not _has(db, "memories", "owner"):
        db.execute(
            "CREATE TABLE memories_new (id INTEGER PRIMARY KEY, text TEXT NOT NULL,"
            " source TEXT NOT NULL DEFAULT '', created REAL NOT NULL, model TEXT, vector BLOB,"
            " owner TEXT NOT NULL DEFAULT '', UNIQUE (owner, text))"
        )
        db.execute(
            "INSERT INTO memories_new (id,text,source,created,model,vector)"
            " SELECT id,text,source,created,model,vector FROM memories"
        )
        db.execute("DROP TABLE memories")
        db.execute("ALTER TABLE memories_new RENAME TO memories")


def query(sql, *values):
    with closing(connect()) as db:
        return [dict(row) for row in db.execute(sql, values)]


def change(sql, *values):
    """Run one change. Returns the new row's id and how many rows changed."""
    with closing(connect()) as db, db:
        done = db.execute(sql, values)
        return done.lastrowid, done.rowcount


# Cost


def spent(kind, model, usd):
    if usd:
        change("INSERT INTO spend VALUES (?,?,?,?)", time.time(), kind, model, float(usd))


def cost_since(moment, kind=None):
    where, values = ("AND kind=?", (kind,)) if kind else ("", ())
    return query(
        f"SELECT COALESCE(SUM(usd),0) AS usd FROM spend WHERE at>=? {where}", moment, *values
    )[0]["usd"]


def called(kind):
    """Count a request to OpenRouter, whatever comes of it, as its own limits do."""
    now = time.time()
    change("INSERT INTO calls VALUES (?,?)", now, kind)
    change("DELETE FROM calls WHERE at<?", now - 2 * 86400)


def calls_since(moment, kind=None):
    where, values = ("AND kind=?", (kind,)) if kind else ("", ())
    return query(f"SELECT COUNT(*) AS n FROM calls WHERE at>=? {where}", moment, *values)[0]["n"]


def learning_calls_today():
    """Counted from midnight UTC, when OpenRouter starts a new day."""
    return calls_since(time.time() // 86400 * 86400, "learning")


# People


def met(person):
    """Note someone who chats, under the name their account has now."""
    if person.id:
        change(
            "INSERT INTO people VALUES (?,?,?) ON CONFLICT(id) DO UPDATE SET"
            " name=excluded.name, seen=excluded.seen", person.id, person.name, time.time(),
        )


def people():
    """Everyone who has chatted, as names by id."""
    return {r["id"]: r["name"] for r in query("SELECT id,name FROM people ORDER BY name")}


# What was asked and done


def add_run(request, history, reply, steps, version, person=""):
    run_id, _ = change(
        "INSERT INTO runs (at,request,history,reply,steps,version,person)"
        " VALUES (?,?,?,?,?,?,?)",
        time.time(), request, json.dumps(history), reply, json.dumps(steps), version, person,
    )
    change("DELETE FROM runs WHERE id<=?", run_id - KEEP_RUNS)
    return run_id


def add_followup(request, reply, followup, person=""):
    """Note what the person said next, as it often tells whether the answer was right."""
    change(
        "UPDATE runs SET followup=? WHERE followup IS NULL AND id="
        "(SELECT MAX(id) FROM runs WHERE request=? AND reply=? AND person=?)",
        followup, request, reply, person,
    )


def runs(limit=50, before=None):
    """The newest requests, or the newest of those before a number."""
    found = query(
        "SELECT r.*, p.outcome, p.detail FROM runs r LEFT JOIN practice p ON p.run_id=r.id"
        " WHERE ? IS NULL OR r.id<? ORDER BY r.id DESC LIMIT ?", before, before, limit,
    )
    for run in found:
        run["steps"], run["history"] = json.loads(run["steps"]), json.loads(run["history"])
    return found
