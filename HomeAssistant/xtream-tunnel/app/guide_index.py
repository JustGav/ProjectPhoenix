"""Programme listings in SQLite, for the guide page.

Run as its own process to build the index: guide_index.py RAW OUT [EXTRA]
It covers every channel, so switching channels on or off needs no rebuild.
"""

import json
import os
import sqlite3
import sys
import time
from datetime import datetime, timedelta, timezone
from itertools import islice

from guide_xml import GuideReader

EXTRA = "extra-"  # starts the ids of channels from the extra guide
KEEP_BEFORE = 6 * 3600
KEEP_AFTER = 4 * 86400


def parse_time(text):
    """XMLTV time, such as "20261224200000 +0000", as a Unix time."""
    digits, _, offset = (text or "").strip().partition(" ")
    digits = digits[:14].ljust(14, "0")
    try:
        moment = datetime(
            *(int(digits[a:b]) for a, b in
              ((0, 4), (4, 6), (6, 8), (8, 10), (10, 12), (12, 14))),
            tzinfo=timezone.utc,
        )
        offset = offset.strip()
        if len(offset) == 5 and offset[0] in "+-":
            shift = timedelta(hours=int(offset[1:3]), minutes=int(offset[3:]))
            moment += shift if offset[0] == "-" else -shift
        return int(moment.timestamp())
    except ValueError:
        return None


def build(raw_path, out_path, now=None, extra_path=None):
    now = now or time.time()
    if os.path.exists(out_path):
        os.unlink(out_path)
    db = sqlite3.connect(out_path)
    db.execute("PRAGMA journal_mode=OFF")
    db.execute("PRAGMA synchronous=OFF")
    db.execute(
        "CREATE TABLE programme (channel TEXT, start INTEGER, stop INTEGER,"
        " title TEXT, subtitle TEXT, about TEXT)"
    )
    db.execute("CREATE TABLE extra (id TEXT, names TEXT)")
    extra = []

    def rows(path, prefix=""):
        for elem in GuideReader(path):
            if elem.tag != "programme":
                if prefix:
                    titles = [n.text or "" for n in elem.iter("display-name")]
                    extra.append((prefix + elem.get("id", "").lower(), json.dumps(titles)))
                continue
            start, stop = parse_time(elem.get("start")), parse_time(elem.get("stop"))
            if start is None or start > now + KEEP_AFTER:
                continue
            if stop is None or stop <= start:
                stop = start + 1800
            if stop < now - KEEP_BEFORE:
                continue
            text = [(elem.findtext(t) or "").strip() for t in ("title", "sub-title", "desc")]
            yield (
                prefix + elem.get("channel", "").lower(), start, stop,
                text[0] or "No title", text[1][:200], text[2][:800],
            )

    for path, prefix in ((raw_path, ""), (extra_path, EXTRA)):
        if path and os.path.exists(path):
            db.executemany("INSERT INTO programme VALUES (?,?,?,?,?,?)", rows(path, prefix))
    db.executemany("INSERT INTO extra VALUES (?,?)", extra)
    db.execute("CREATE INDEX by_channel ON programme (channel, start)")
    count = db.execute("SELECT COUNT(*) FROM programme").fetchone()[0]
    db.commit()
    db.close()
    return count


def _open(path):
    return sqlite3.connect(f"file:{path}?mode=ro", uri=True)


def extra_channels(path):
    """Ids with listings, and the extra guide's channels that have some."""
    db = _open(path)
    try:
        listed = {row[0] for row in db.execute("SELECT DISTINCT channel FROM programme")}
        rows = db.execute("SELECT id, names FROM extra").fetchall()
        return listed, [(gid, json.loads(names)) for gid, names in rows if gid in listed]
    except sqlite3.OperationalError:
        return set(), []  # made by an earlier version
    finally:
        db.close()


def on_air(path, start, stop, words=()):
    """Guide ids with listings in this period, optionally matching a search."""
    sql = "SELECT DISTINCT channel FROM programme WHERE start < ? AND stop > ?"
    matching, words = _like(words)
    db = _open(path)
    try:
        return {row[0] for row in db.execute(sql + matching, [stop, start, *words])}
    finally:
        db.close()


def _like(words):
    sql, values = "", []
    for word in words:
        sql += " AND title LIKE ? ESCAPE '\\'"
        word = word.replace("\\", "\\\\").replace("%", "\\%").replace("_", "\\_")
        values.append(f"%{word}%")
    return sql, values


def titled(path, words, ids, start, stop, most):
    """The first programmes, by time, whose title has these words, on these guide ids."""
    sql, values = _like(words)
    db = _open(path)
    try:
        rows = db.execute(
            "SELECT channel, start, stop, title, subtitle, about FROM programme"
            f" WHERE start < ? AND stop > ?{sql} ORDER BY start", [stop, start, *values],
        )
        return list(islice((row for row in rows if row[0] in ids), most))
    finally:
        db.close()


def listings(path, ids, start, stop):
    db = _open(path)
    try:
        return {
            gid: [
                list(row) for row in db.execute(
                    "SELECT start, stop, title, subtitle, about FROM programme"
                    " WHERE channel = ? AND start < ? AND stop > ? ORDER BY start",
                    (gid, stop, start),
                )
            ]
            for gid in ids
        }
    finally:
        db.close()


if __name__ == "__main__":
    os.nice(10)
    print(json.dumps(build(sys.argv[1], sys.argv[2], extra_path=(sys.argv[3:] or [None])[0])))
