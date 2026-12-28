"""An MCP server for picking up on one TV what was on another.

Home Assistant remembers which app a TV had open, and what was cast to it. Silo remembers how far
each title was watched. Together they tell what someone was watching, also when the TV is off now.
"""

import json
import os
import re
import time
from datetime import datetime, timedelta, timezone
from urllib.parse import quote, unquote
from zoneinfo import ZoneInfo

import homeassistant
import settings
from silo_server import about, Silo, link, short
from tv_server import TEXT, _tool, serve

HOURS = 12  # how far back to look
MOST = 4
SILO = "org.siloserver.silo"
APPS = {
    SILO: "Silo", "org.smarttube.stable": "YouTube (SmartTube)", "ar.tvplayer.tv": "TiviMate",
    "com.google.android.youtube.tv": "YouTube", "com.netflix.ninja": "Netflix",
    "com.plexapp.android": "Plex", "org.jellyfin.androidtv": "Jellyfin",
    "com.amazon.amazonvideo.livingroom": "Prime Video", "com.disney.disneyplus": "Disney+",
}
# Shown for a moment, or when nothing is on. What is cast is told by the cast player itself.
NOTHING = re.compile(
    r"tv\.remote\.service|launcher|projengmenu|dreamx|mediashell|backdrop|screensaver|\.settings|tungsten"
)
MEMORY = settings.DATA / "watched.json"
GAP = timedelta(minutes=1)  # a break this short is still the same thing
CLOSE = timedelta(minutes=30)  # Silo's last word on a title this near the end means it was on
STARTS = 60  # seconds that a title gets to start. Silo hears from its app every ten
SETTLES = 13  # so two reports this far apart show whether the picture stands still

TOOLS = [
    _tool(
        "watched_on_tv",
        "What a TV was showing last, also when it is off now: the title, how far it got, and how"
        " long ago. Use it for 'what was on', 'what was I watching' and 'carry on with it on"
        " another TV'.",
        {"room": {**TEXT, "description": "The TV's room. Leave it out for all TVs"}},
    ),
    _tool(
        "line_up_on_tv",
        "Get a film or episode from Silo ready on a room's TV: turn it on, open the title where"
        " it was left, and pause it. It checks that the picture really stands still. This takes"
        " up to two minutes.",
        {
            "room": {**TEXT, "description": "The room the person wants to watch in now, not the room"
                " where it was on before. In 'what was on the living room TV, upstairs', it is"
                " upstairs"},
            "play_link": {
                **TEXT, "description": "The play_link from watched_on_tv or a Silo search",
            },
        },
        ["room", "play_link"],
    ),
]


def plain(name):
    return re.sub(r"[^a-z0-9]", "", str(name).lower())


def moment(text):
    return datetime.fromisoformat(str(text).replace("Z", "+00:00")).astimezone(timezone.utc)


def clock(when):
    try:
        zone = ZoneInfo(os.environ.get("TZ") or "UTC")
    except Exception:
        zone = ZoneInfo("UTC")
    return when.astimezone(zone).strftime("%H:%M")


def length(seconds):
    minutes = round(float(seconds) / 60)
    return f"{minutes // 60} h {minutes % 60} min" if minutes >= 60 else f"{minutes} min"


def remembered():
    """What was found on the TVs before. Silo only keeps when a title was played last, so once
    it is played on another TV, its time no longer tells where it was on earlier."""
    try:
        rows = json.loads(MEMORY.read_text("utf-8"))
        oldest = datetime.now(timezone.utc) - timedelta(hours=HOURS)
        return [r for r in rows if moment(r["at"]) > oldest]
    except (OSError, ValueError, KeyError, TypeError):
        return []


def remember(room, seen):
    rows = [r for r in remembered() if (r["room"], r["id"]) != (room, seen["id"])]
    rows.append({"room": room, "id": seen["id"], "at": seen["at"].isoformat()})
    try:
        fresh = MEMORY.with_suffix(f".{os.getpid()}")
        fresh.write_text(json.dumps(rows), "utf-8")
        fresh.replace(MEMORY)
    except OSError:
        pass  # the answer matters more


def spells(rows, now, what):
    """When a player showed what. `what` names it for a state, or gives None."""
    found = []
    for row, after in zip(rows, [*rows[1:], None]):
        name = what(row["state"], row.get("attributes") or {})
        if not name:
            continue
        start = moment(row["last_updated"])
        end = moment(after["last_updated"]) if after else now
        last = found[-1] if found else None
        if last and last["name"] == name and start - last["to"] <= GAP:
            last["to"] = end
        else:
            found.append({"name": name, "from": start, "to": end, "on_now": False})
        found[-1]["on_now"] = after is None
    return [f for f in found if f["to"] - f["from"] >= GAP or f["on_now"]]


def app(state, more):
    name = str(more.get("app_id") or "")
    return name if state not in ("off", "unavailable", "unknown") and name and not NOTHING.search(name) else None


def cast(state, more):
    return more.get("media_title") if state in ("playing", "paused", "buffering") else None


class Watch:
    tools = TOOLS

    def __init__(self):
        self.tvs = settings.tv_rooms()
        self.silo = Silo()

    def tv(self, room):
        for known, players in self.tvs.items():
            if plain(room) == plain(known):
                return known, players
        raise ValueError(f"There is no TV known in {room}. The rooms are {', '.join(self.tvs)}")

    def begun(self):
        """The titles that someone in this home has begun, with their place, newest first."""
        rows = {}
        self.silo.look("profiles")  # chooses the main profile
        main = self.silo.profile
        try:
            for person in self.silo.ask("profiles").get("items") or []:
                self.silo.profile = person["id"]
                try:
                    pages = [
                        self.silo.ask(f"home/sections/{quote(part['id'], safe='')}/items")
                        for part in self.silo.ask("home/layout").get("sections") or []
                        if part.get("section_type") == "continue_watching"
                    ]
                except RuntimeError:
                    if person["id"] == main:
                        raise
                    continue  # another person's profile may be closed to this key
                for page in pages:
                    for item in page.get("items") or []:
                        at = item.get("progress_updated_at")
                        kind = item.get("type") or ""
                        if not at or item.get("position_seconds") is None or "book" in kind:
                            continue
                        if item.get("item_source") == "next_up":
                            continue
                        rows[person["id"], item["content_id"]] = {
                            "id": item["content_id"], "item": item, "at": moment(at),
                            "position": float(item["position_seconds"]),
                            "profile": None if person["id"] == main else person.get("name"),
                        }
        finally:
            self.silo.profile = main
        return sorted(rows.values(), key=lambda r: r["at"], reverse=True)

    @staticmethod
    def title(item):
        name = item.get("title") or ""
        if series := item.get("series_title"):
            place = ""
            if item.get("season_number") is not None and item.get("episode_number") is not None:
                place = f" S{item['season_number']}E{item['episode_number']}"
            return f"{series}{place}, {name}" if name and name != series else f"{series}{place}"
        return name

    def watched_on_tv(self, room=""):
        now = datetime.now(timezone.utc)
        rooms = dict([self.tv(room)]) if room else self.tvs
        begun, trouble, answer = None, None, []
        for name, players in rooms.items():
            past = homeassistant.history(players, now - timedelta(hours=HOURS))
            shown = [
                *({**s, "app": True} for s in spells(past.get(players[0], []), now, app)),
                *(s for p in players[1:] for s in spells(past.get(p, []), now, cast)),
            ]
            rows = []
            for spell in sorted(shown, key=lambda s: s["to"], reverse=True)[:MOST]:
                row = {"what": APPS.get(spell["name"], spell["name"])}
                if spell["on_now"]:
                    row["on_now"] = True
                else:
                    row["ended"] = clock(spell["to"])
                    row["minutes_ago"] = round((now - spell["to"]).total_seconds() / 60)
                if not spell.get("app"):
                    row["kind"] = "cast to the TV, such as a live channel, which cannot be paused"
                elif spell["name"] == SILO:
                    if begun is None and not trouble:
                        try:
                            begun = self.begun()
                        except Exception as exc:
                            trouble = str(exc)
                    def then(at):
                        return spell["from"] - GAP <= at <= spell["to"] + 3 * GAP

                    seen = next((b for b in begun or [] if then(b["at"])), None)
                    at = seen["at"] if seen else None
                    if seen:
                        remember(name, seen)
                    else:
                        known = {b["id"]: b for b in reversed(begun or [])}
                        old = [r for r in remembered() if r["room"] == name and r["id"] in known
                               and then(moment(r["at"]))]
                        if old:
                            newest = max(old, key=lambda r: moment(r["at"]))
                            seen, at = known[newest["id"]], moment(newest["at"])
                            row["played_since"] = "On another TV, so the place is from there"
                    if seen:
                        item = seen["item"]
                        row.update(short({
                            "title": self.title(item), "about": about(item), "last_played": clock(at),
                            "watched": length(seen["position"]),
                            "of": length(item["duration_seconds"]) if item.get("duration_seconds") else None,
                            "was_on_at_the_end": spell["to"] - at <= CLOSE,
                            "play_link": link(seen["id"], item.get("type") or "movie"),
                            "silo_profile": seen["profile"],
                        }))
                    else:
                        row["note"] = trouble or "Silo has no unfinished title from that time"
                        since = next((b for b in begun or [] if b["at"] > spell["to"]), None)
                        if since:
                            row.update({
                                "maybe": self.title(since["item"]),
                                "play_link": link(since["id"], since["item"].get("type") or "movie"),
                                "note": "This title was played after that, perhaps on another TV."
                                " Ask whether it is the one",
                            })
                else:
                    row["note"] = "Only the app is known, not what it was showing"
                rows.append(row)
            answer.append({"room": name, "newest_first": rows} if rows else {
                "room": name, "note": f"Nothing was seen on this TV in the last {HOURS} hours",
            })
        return {"now": clock(now), "tvs": answer}

    # Getting something ready

    def open_app(self, player):
        now = homeassistant.state(player)
        if now is None:
            raise RuntimeError(f"Home Assistant has no TV called {player}")
        return now["state"], (now.get("attributes") or {}).get("app_id")

    def places(self, content):
        return {b["profile"]: (b["at"], b["position"]) for b in self.begun() if b["id"] == content}

    def line_up_on_tv(self, room, play_link):
        name, players = self.tv(room)
        player = players[0]
        wanted = re.fullmatch(r"silo://play/([^?/]+)(?:\?.*)?", play_link.strip())
        if not wanted:
            raise ValueError("That is not a play_link from Silo. Only titles in Silo can be lined up")
        content = unquote(wanted[1])
        before = self.places(content)
        state, _ = self.open_app(player)
        if state == "unavailable":
            raise RuntimeError(
                f"The TV in {name} cannot be reached. Turn it on first, wait until it is ready,"
                " and try again. But if this is where it was on before, leave that TV alone and"
                " give the room the person wants to watch in now"
            )
        if state == "off":
            homeassistant.act("media_player", "turn_on", {"entity_id": player})
            end = time.monotonic() + 30
            while self.open_app(player)[0] in ("off", "unavailable"):
                if time.monotonic() > end:
                    raise RuntimeError(f"The TV in {name} did not turn on")
                time.sleep(1)
            time.sleep(3)
        homeassistant.act("media_player", "play_media", {
            "entity_id": player, "media_content_type": "url", "media_content_id": play_link.strip(),
        }, timeout=30)

        # In Silo's app the pause button also starts what is paused. So it is pressed once, and
        # only when Silo has heard that the title plays.
        def moved():
            return next((p for p, now in self.places(content).items() if now != before.get(p)), False)

        end = time.monotonic() + STARTS
        while (who := moved()) is False:
            if time.monotonic() > end:
                open_now = self.open_app(player)[1] == SILO
                raise RuntimeError(
                    f"The title was sent to the TV in {name}, but Silo did not hear that it plays."
                    + (" Silo is open there, and may be asking who is watching" if open_now
                       else " Silo did not open there")
                    + ". It was not paused"
                )
            time.sleep(2)
        for _ in range(2):
            homeassistant.act("media_player", "media_pause", {"entity_id": player})
            time.sleep(SETTLES)  # the report from before, or of, the pause
            first = self.places(content).get(who)
            time.sleep(SETTLES)
            last = self.places(content).get(who)
            if first and last and abs(last[1] - first[1]) < 2 and self.open_app(player)[1] == SILO:
                return {
                    "ready_in": name, "paused_at": length(last[1]),
                    "to_start": "Press play on the remote",
                    "note": "Silo closes a title that stays paused for long, usually after 15"
                    " minutes. Its place is kept",
                }
        raise RuntimeError(f"The title plays on the TV in {name}, but it could not be paused")


if __name__ == "__main__":
    serve("watch", Watch())
