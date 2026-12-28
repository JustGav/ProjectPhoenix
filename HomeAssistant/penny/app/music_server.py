"""An MCP server for playing music on the home's speakers through Music Assistant.

It says that something is playing only once the speaker itself does. Some speakers are reached
through a script, as they ignore Music Assistant while their line-in is on.
"""

import re
import time

import homeassistant
import settings
from tv_server import TEXT, _tool, serve

MOST = 5
QUEUE = "Music Assistant Queue"
LINE_IN = "sendspin://audio_source/"
STARTS = 15  # seconds a speaker gets to start
HOLDS = 3  # and how long it must keep going
YOUTUBE = re.compile(r"(?:[?&]v=|youtu\.be/|/shorts/|^)([\w-]{11})(?![\w-])")
SOURCES = {"youtube": "ytmusic", "soundcloud": "soundcloud", "library": "library"}
NAMES = {"ytmusic": "YouTube Music", "soundcloud": "SoundCloud", "library": "own library"}
ROOMS = {"type": "array", "items": TEXT, "description": "The rooms, such as Kitchen"}

TOOLS = [
    _tool(
        "music_search",
        "Search for music to play on the home's speakers, in YouTube Music, SoundCloud and the"
        " home's own library together. Returns the five best matches, each with a uri.",
        {
            "query": {**TEXT, "description": "The artist, the title, or both"},
            "kind": {
                "type": "string", "enum": ["track", "album", "artist", "playlist", "radio"],
                "description": "track for songs, and also for mixes, mixtapes and DJ sets, as those"
                " are one long track. album only when the person says album. track when unsure",
            },
            "source": {
                "type": "string", "enum": ["any", *SOURCES],
                "description": "any, unless the person names one",
            },
        },
        ["query", "kind"],
    ),
    _tool(
        "music_play",
        "Play music on the speakers of one or more rooms, together. It waits until the speakers"
        " really play, and says in which rooms they do and do not.",
        {
            "rooms": ROOMS,
            "uri": {
                **TEXT, "description": "A uri from music_search, or a youtu.be link",
            },
            "replace_tv": {
                "type": "boolean",
                "description": "True only when the person agreed to lose the TV's sound there",
            },
        },
        ["rooms", "uri"],
    ),
    _tool(
        "pc_sound_in_room",
        "Let a room's speaker play along with the main PC, in time with it, or stop that. For"
        " when the PC is already playing and someone wants it in another room as well.",
        {
            "room": {**TEXT, "description": "The room"},
            "on": {"type": "boolean", "description": "true to start, false to stop"},
        },
        ["room", "on"],
    ),
    _tool("music_stop", "Stop the music in one or more rooms.", {"rooms": ROOMS}, ["rooms"]),
    _tool("music_now", "What each room's speaker is playing now, and how loud.", {}),
]


def plain(name):
    return re.sub(r"[^a-z0-9]", "", str(name).lower())


def _words(text):
    return re.findall(r"\w+", re.sub(r"['\u2019.]|(?<=\b\w)-(?=\w)", "", str(text).lower()))


def closeness(item, query):
    """How well a match fits the words asked for: 2 is the song by its own artist, not a cover."""
    asked = set(_words(query))
    title = _words(re.sub(r"\([^)]*\)|\[[^\]]*\]", "", item["name"]))
    artist = False
    for one in item.get("artists") or []:
        name = [w for w in _words(one["name"]) if w not in ("the", "and")]
        initials = "".join(w[0] for w in name)
        artist = artist or bool(name) and (set(name) <= asked or len(name) > 2 and initials in asked)
    return bool(title and set(title) <= asked) + artist


class Music:
    tools = TOOLS

    def __init__(self):
        self.speakers = settings.music_speakers()

    # The speakers

    def room(self, name):
        """A room's proper name and its speaker."""
        for known, speaker in self.speakers.items():
            if plain(name) == plain(known):
                return known, speaker
        raise ValueError(f"There is no speaker in {name}. The rooms are {', '.join(self.speakers)}")

    @staticmethod
    def look(speaker):
        now = homeassistant.state(speaker)
        if now is None:
            raise RuntimeError(f"Home Assistant has no speaker called {speaker}")
        more = now.get("attributes") or {}
        return {
            "state": now["state"], "id": more.get("media_content_id") or "",
            "title": more.get("media_title") or "", "by": more.get("media_artist") or "",
            "source": more.get("source") or "", "volume": more.get("volume_level"),
            "group": more.get("group_members") or [],
        }

    @staticmethod
    def until(right, seconds):
        end = time.monotonic() + seconds
        while not right():
            if time.monotonic() >= end:
                return False
            time.sleep(0.5)
        return True

    def plays(self, speaker, right):
        """Whether a speaker starts, and keeps going. Some say so just before they fail."""
        def going():
            now = self.look(speaker)
            return now["state"] == "playing" and right(now)

        if not self.until(going, STARTS):
            return False
        time.sleep(HOLDS)
        return going()

    @staticmethod
    def script(name, data):
        """Run a script, and raise what it says went wrong."""
        said = homeassistant.act("script", name, data, timeout=50, answers=True) or {}
        if isinstance(said, dict) and said.get("error"):
            raise RuntimeError(said["error"])

    # The tools

    def music_search(self, query, kind="track", source="any"):
        found = homeassistant.act("music_assistant", "search", {
            "config_entry_id": settings.music_entry(), "name": query, "media_type": [kind],
            "limit": 10 if source == "any" else 25,
        }, timeout=30, answers=True) or {}
        rows = []
        matches = found.get("radio" if kind == "radio" else f"{kind}s") or []
        for item in sorted(matches, key=lambda m: -closeness(m, query)):  # otherwise as they came
            place = re.split(r"--|://", item["uri"])[0]
            if source != "any" and place != SOURCES.get(source):
                continue
            row = {
                "number": len(rows) + 1,
                "title": f"{item['name']} {item.get('version') or ''}".strip(),
                "by": ", ".join(a["name"] for a in item.get("artists") or []),
                "source": NAMES.get(place, place), "uri": item["uri"],
            }
            rows.append({k: v for k, v in row.items() if v})
            if len(rows) == MOST:
                break
        return {"found": rows} if rows else {
            "found": [], "hint": "Nothing found. Try fewer words, another kind, or any source",
        }

    def address(self, uri):
        """What Music Assistant calls this. It also takes YouTube links."""
        uri = uri.strip()
        if "://" in uri and not uri.startswith("http"):
            return uri
        if (video := YOUTUBE.search(uri)) and settings.music_youtube():
            return f"{settings.music_youtube()}://track/{video[1]}"
        raise ValueError("That is not a uri from music_search, nor a YouTube link")

    def music_play(self, rooms, uri, replace_tv=False):
        rooms = dict(self.room(r) for r in ([rooms] if isinstance(rooms, str) else rooms))
        if not rooms:
            raise ValueError("Say in which room")
        uri = self.address(uri)
        before = {speaker: self.look(speaker) for speaker in rooms.values()}
        off, tv = [], []
        for name, speaker in rooms.items():
            if before[speaker]["state"] == "unavailable":
                off.append(name)
            elif before[speaker]["state"] == "playing" and before[speaker]["source"] == "TV":
                tv.append(name)
        if tv and not replace_tv:
            raise RuntimeError(
                f"Nothing was changed: the speaker in {' and '.join(tv)} is playing the TV's"
                " sound. Ask the person whether to replace it"
            )
        left = {n: s for n, s in rooms.items() if n not in off}
        wrong = dict.fromkeys(off, "The speaker is switched off or not connected")
        special = settings.music_scripts()
        # A speaker with a script of its own leads, as only the script can start it.
        order = sorted(left, key=lambda n: left[n] not in special)
        playing, lead = [], None
        for name in order:
            speaker = left[name]
            if len(before[speaker]["group"]) > 1:
                homeassistant.act("media_player", "unjoin", {"entity_id": speaker})
                time.sleep(1)
            was = before[speaker]

            def right(now, was=was):
                if now["source"] != QUEUE or now["id"].startswith(LINE_IN):
                    return False
                # An album or a library uri plays under another id, so then it must have changed.
                return now["id"] == uri or was["state"] != "playing" or now["id"] != was["id"]

            try:
                if lead:
                    homeassistant.act(
                        "media_player", "join", {"entity_id": lead, "group_members": [speaker]},
                        timeout=30,
                    )
                    leads = self.look(lead)
                    good = self.plays(speaker, lambda now: (
                        now["id"] == leads["id"] or now["title"] == leads["title"] != ""))
                elif speaker in special:
                    self.script(special[speaker], {"media_id": uri})
                    good = self.plays(speaker, right)
                else:
                    homeassistant.act("music_assistant", "play_media", {
                        "entity_id": speaker, "media_id": uri, "enqueue": "replace",
                    }, timeout=30)
                    good = self.plays(speaker, right)
                if not good:
                    raise RuntimeError("The speaker did not start. It may be on its line-in")
            except RuntimeError as exc:
                wrong[name] = str(exc)
                continue
            lead = lead or speaker
            playing.append(name)
        if not playing:
            raise RuntimeError("Nothing is playing. " + ". ".join(f"{n}: {w}" for n, w in wrong.items()))
        now = self.look(lead)
        answer = {
            "really_playing_in": playing, "title": now["title"], "by": now["by"],
            "volume_percent": {n: self.percent(self.look(rooms[n])) for n in playing},
        }
        if wrong:
            answer["not_playing_in"] = wrong
        return answer

    @staticmethod
    def percent(now):
        return None if now["volume"] is None else round(now["volume"] * 100)

    def pc_sound_in_room(self, room, on):
        name, speaker = self.room(room)
        source = settings.pc_sound()
        if not source:
            raise RuntimeError("The PC's sound is not connected to the speakers")
        self.script("audio_matrix", {"source": source, "player": speaker, "power": "on" if on else "off"})

        def along(now):
            return now["state"] == "playing" and now["id"] == source

        if on and not self.plays(speaker, along):
            raise RuntimeError(f"The speaker in {name} did not start playing the PC's sound")
        if not on and not self.until(lambda: not along(self.look(speaker)), STARTS):
            raise RuntimeError(f"The speaker in {name} is still playing the PC's sound")
        return {"room": name, "plays_the_pc": bool(on), "note": "Silent while the PC plays nothing"}

    def music_stop(self, rooms):
        stopped, wrong = [], {}
        for name, speaker in dict(
            self.room(r) for r in ([rooms] if isinstance(rooms, str) else rooms)
        ).items():
            try:
                now = self.look(speaker)
                if now["state"] == "playing" and now["source"] == "TV":
                    raise RuntimeError("It is playing the TV's sound, not music, so it was left on")
                if now["id"].startswith(LINE_IN) and now["state"] == "playing":
                    self.script("audio_matrix", {"source": now["id"], "player": speaker, "power": "off"})
                elif now["state"] in ("playing", "paused", "buffering"):
                    homeassistant.act("media_player", "media_stop", {"entity_id": speaker})
                if not self.until(lambda s=speaker: self.look(s)["state"] != "playing", 8):
                    raise RuntimeError("The speaker is still playing")
                stopped.append(name)
            except RuntimeError as exc:
                wrong[name] = str(exc)
        if not stopped:
            raise RuntimeError(". ".join(f"{n}: {w}" for n, w in wrong.items()) or "Say in which room")
        return {"stopped_in": stopped, **({"not_stopped": wrong} if wrong else {})}

    def music_now(self):
        rows = []
        for name, speaker in self.speakers.items():
            now = self.look(speaker)
            row = {"room": name, "state": now["state"], "volume_percent": self.percent(now)}
            if now["state"] in ("playing", "paused", "buffering"):
                line = now["id"].startswith(LINE_IN)
                row["playing"] = (
                    "the main PC's sound" if line and now["id"] == settings.pc_sound()
                    else "another speaker's line-in" if line
                    else "the TV's sound" if now["source"] == "TV" else now["title"]
                )
                row["by"] = "" if line else now["by"]
            rows.append({k: v for k, v in row.items() if v not in (None, "")})
        return {"rooms": rows}


if __name__ == "__main__":
    serve("music", Music())
