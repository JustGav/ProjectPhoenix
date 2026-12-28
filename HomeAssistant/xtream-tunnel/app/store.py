"""Channel list, and which channels are switched on.

A channel is visible if, in order of precedence:
1. it was switched on or off by hand (`override`), else
2. its name does not match an "always hide" phrase, and its group is on.

So a new channel follows its group, and choices survive playlist updates.
"""

import json
import sqlite3
import time

import duplicates

SCHEMA = """
CREATE TABLE IF NOT EXISTS groups (
    id TEXT PRIMARY KEY, name TEXT, position INTEGER,
    enabled INTEGER, present INTEGER
);
CREATE TABLE IF NOT EXISTS channels (
    id TEXT PRIMARY KEY, name TEXT, group_id TEXT, position INTEGER,
    override INTEGER, first_seen REAL, present INTEGER, raw TEXT
);
CREATE TABLE IF NOT EXISTS meta (key TEXT PRIMARY KEY, value TEXT);
CREATE TABLE IF NOT EXISTS favourites (
    user TEXT, channel TEXT, PRIMARY KEY (user, channel)
);
CREATE TABLE IF NOT EXISTS recordings (
    id INTEGER PRIMARY KEY AUTOINCREMENT, channel TEXT, channel_name TEXT,
    title TEXT, subtitle TEXT, about TEXT, start INTEGER, stop INTEGER,
    state TEXT,  -- upcoming, recording, done, failed, skipped or deleted
    rule INTEGER, note TEXT, file TEXT, began INTEGER, seconds INTEGER,
    size INTEGER, watched INTEGER DEFAULT 0
);
CREATE TABLE IF NOT EXISTS rules (
    id INTEGER PRIMARY KEY AUTOINCREMENT, channel TEXT, channel_name TEXT,
    title TEXT, usual INTEGER,  -- minute of the day it was on when chosen
    around INTEGER, only_new INTEGER, keep INTEGER
);
"""
NEW_FOR = 7 * 86400
UNGROUPED = "0"


class SyncError(Exception):
    pass


class Store:
    def __init__(self, path, show_new_groups=True, hide_duplicates=True):
        self.hide_duplicates = hide_duplicates
        self.show_new_groups = show_new_groups
        self.db = sqlite3.connect(path)
        self.db.row_factory = sqlite3.Row
        self.db.execute("PRAGMA journal_mode=WAL")
        self.db.executescript(SCHEMA)
        self.extra_ids = {}  # channel id: its id in the extra guide
        self._undo = None
        self._load()

    def _load(self):
        self.groups = {
            r["id"]: dict(r)
            for r in self.db.execute("SELECT * FROM groups ORDER BY position")
        }
        self.channels = {}
        for row in self.db.execute("SELECT * FROM channels ORDER BY position"):
            channel = dict(row)
            channel["raw"] = json.loads(channel["raw"])
            self.channels[channel["id"]] = channel
        self.phrases = self.get("phrases", [])
        self._first_sync = self.get("first_sync", 0)
        self._refresh()

    def get(self, key, default=None):
        row = self.db.execute("SELECT value FROM meta WHERE key=?", (key,)).fetchone()
        return json.loads(row[0]) if row else default

    def set(self, key, value):
        with self.db:
            self._set(key, value)

    def _set(self, key, value):
        self.db.execute(
            "INSERT OR REPLACE INTO meta VALUES (?, ?)", (key, json.dumps(value))
        )

    # Visibility

    def _inherited(self, channel):
        name = channel["name"].casefold()
        if any(p.casefold() in name for p in self.phrases):
            return False
        group = self.groups.get(channel["group_id"])
        return bool(group and group["enabled"])

    def _refresh(self):
        """Work out visibility once per change, not once per request."""
        cutoff = time.time() - NEW_FOR
        for channel in self.channels.values():
            channel["visible"] = (
                bool(channel["override"])
                if channel["override"] is not None
                else self._inherited(channel)
            )
            channel["new"] = (
                channel["first_seen"] > max(cutoff, self._first_sync)
            )
        self.present = [c for c in self.channels.values() if c["present"]]
        self._lineup = None

    def visible(self):
        return [c for c in self.present if c["visible"]]

    def lineup(self):
        """What the player gets: the visible channels, less any duplicates."""
        if self._lineup is None:
            self._lineup = self.visible()
            if self.hide_duplicates:
                names = {gid: g["name"] for gid, g in self.groups.items()}
                self._lineup = [c for c, _ in duplicates.remove(self._lineup, names)]
        return self._lineup

    def lineup_groups(self):
        used = {c["group_id"] for c in self.lineup()}
        return [g for g in self.groups.values() if g["present"] and g["id"] in used]

    def guide_id(self, channel):
        return self.extra_ids.get(channel["id"]) or str(
            channel["raw"].get("epg_channel_id") or ""
        )

    def epg_ids(self):
        ids = {self.guide_id(c).lower() for c in self.lineup()}
        return sorted(ids - {""})

    # Favourites, separate for each Home Assistant user

    def favourites(self, user):
        return {r[0] for r in self.db.execute(
            "SELECT channel FROM favourites WHERE user=?", (user,)
        )}

    def set_favourite(self, user, channel_id, on):
        with self.db:
            self.db.execute(
                "INSERT OR IGNORE INTO favourites VALUES (?, ?)" if on
                else "DELETE FROM favourites WHERE user=? AND channel=?",
                (user, channel_id),
            )

    # Sync

    def sync(self, categories, streams):
        """Merge a fresh provider list, keeping the choices already made."""
        if not isinstance(streams, list) or not isinstance(categories, list):
            raise SyncError("The provider did not return a channel list")
        streams = [
            s for s in streams if isinstance(s, dict) and s.get("stream_id") is not None
        ]
        if not streams:
            raise SyncError("The provider returned an empty channel list")
        now = time.time()
        first = not self._first_sync

        old_groups, groups = self.groups, {}
        gone_groups = {
            g["name"]: g for g in old_groups.values()
        }
        for category in categories:
            if not isinstance(category, dict) or category.get("category_id") is None:
                continue
            gid = str(category["category_id"])
            name = str(category.get("category_name") or gid)
            # Same id, or the same name if the provider renumbered its groups.
            known = old_groups.get(gid)
            if not known or known["name"] != name:
                known = gone_groups.get(name) or known
            groups[gid] = {
                "id": gid, "name": name, "position": len(groups), "present": 1,
                "enabled": known["enabled"] if known
                else int(first or self.show_new_groups),
            }

        old, channels = self.channels, {}
        for stream in streams:
            cid = str(stream["stream_id"])
            gid = str(stream.get("category_id") or UNGROUPED)
            if gid not in groups:
                known = old_groups.get(gid)
                groups[gid] = {
                    "id": gid, "name": "Ungrouped" if gid == UNGROUPED else f"Group {gid}",
                    "position": len(groups), "present": 1,
                    "enabled": known["enabled"] if known
                    else int(first or self.show_new_groups),
                }
            known = old.get(cid)
            channels[cid] = {
                "id": cid, "name": str(stream.get("name") or cid), "group_id": gid,
                "position": len(channels), "present": 1, "raw": stream,
                "override": known["override"] if known else None,
                "first_seen": known["first_seen"] if known else now,
            }

        # Providers sometimes renumber channels. Move a choice from an id that
        # vanished to a new id with the same name and group name.
        def identity(channel, group_map):
            group = group_map.get(channel["group_id"])
            return channel["name"], group["name"] if group else ""

        arrived, moved = {}, []
        for cid, channel in channels.items():
            if cid not in old:
                arrived.setdefault(identity(channel, groups), []).append(channel)
        for cid, channel in old.items():
            if cid in channels:
                continue
            matches = arrived.get(identity(channel, old_groups))
            if matches:
                match = matches.pop(0)
                match["override"] = channel["override"]
                match["first_seen"] = channel["first_seen"]
                moved.append((match["id"], cid))
            elif channel["override"] is not None:
                # Keep the choice in case the channel comes back.
                channels[cid] = {**channel, "present": 0}
        for gid, group in old_groups.items():
            if gid not in groups:
                groups[gid] = {**group, "present": 0}

        with self.db:
            self.db.execute("DELETE FROM groups")
            self.db.execute("DELETE FROM channels")
            self.db.executemany(
                "INSERT INTO groups VALUES (:id,:name,:position,:enabled,:present)",
                groups.values(),
            )
            self.db.executemany(
                "INSERT INTO channels VALUES (:id,:name,:group_id,:position,"
                ":override,:first_seen,:present,:raw)",
                ({**c, "raw": json.dumps(c["raw"])} for c in channels.values()),
            )
            self.db.executemany(
                "UPDATE OR REPLACE favourites SET channel=? WHERE channel=?", moved
            )
            for table in ("recordings", "rules"):
                self.db.executemany(f"UPDATE {table} SET channel=? WHERE channel=?", moved)
            if first:
                self._set("first_sync", now)
            self._set("last_sync", now)
        self._undo = None
        self._load()

    # Changes from the channel page

    def _remember(self):
        self._undo = (
            {g["id"]: g["enabled"] for g in self.groups.values()},
            {c["id"]: c["override"] for c in self.channels.values()},
            list(self.phrases),
        )

    def _save(self):
        with self.db:
            self.db.executemany(
                "UPDATE groups SET enabled=:enabled WHERE id=:id", self.groups.values()
            )
            self.db.executemany(
                "UPDATE channels SET override=? WHERE id=?",
                [(c["override"], c["id"]) for c in self.channels.values()],
            )
            self._set("phrases", self.phrases)
        self._refresh()

    def undo(self):
        if not self._undo:
            return False
        groups, channels, self.phrases = self._undo
        self._undo = None
        for gid, enabled in groups.items():
            self.groups[gid]["enabled"] = enabled
        for cid, override in channels.items():
            self.channels[cid]["override"] = override
        self._save()
        return True

    def set_groups(self, ids, enabled):
        """Switch whole groups. Clears choices made inside them."""
        self._remember()
        ids = set(ids) & self.groups.keys()
        for gid in ids:
            self.groups[gid]["enabled"] = int(enabled)
        for channel in self.channels.values():
            if channel["group_id"] in ids:
                channel["override"] = None
        self._save()

    def set_channels(self, ids, enabled):
        self._remember()
        for cid in ids:
            channel = self.channels.get(cid)
            if channel:
                same = self._inherited(channel) == bool(enabled)
                channel["override"] = None if same else int(enabled)
        self._save()

    def set_phrases(self, phrases):
        self._remember()
        self.phrases = list(dict.fromkeys(p.strip() for p in phrases if p.strip()))
        self._save()

    def search(self, group=None, query="", show="all"):
        words = query.casefold().split()
        return [
            c for c in self.present
            if (not group or c["group_id"] == group)
            and all(w in c["name"].casefold() for w in words)
            and (
                show == "all"
                or (show == "visible" and c["visible"])
                or (show == "hidden" and not c["visible"])
                or (show == "new" and c["new"])
            )
        ]

    def group_summary(self):
        counts = {}
        for c in self.present:
            total = counts.setdefault(c["group_id"], [0, 0, 0])
            total[0] += 1
            total[1] += c["visible"]
            total[2] += c["new"]
        return [
            {
                "id": g["id"], "name": g["name"], "enabled": bool(g["enabled"]),
                "total": counts[g["id"]][0], "visible": counts[g["id"]][1],
                "new": counts[g["id"]][2],
            }
            for g in self.groups.values() if g["present"] and g["id"] in counts
        ]
