"""An MCP server for the main PC: YouTube on it, and hibernating, sleeping or locking it.

HASS.Agent on the PC opens the page, asked through Home Assistant's MQTT. Its command there
starts every address with ADDRESS, so all it can ever open is a YouTube page.
"""

import re
import time

import httpx

import homeassistant
import settings
from tv_server import TEXT, _tool, serve

COMMAND = "youtube"  # the name of the command in HASS.Agent
ADDRESS = "https://www.youtube.com/watch?x="  # and the address it has there
MOST = 5
GONE = 45  # seconds the PC gets to go off
TRACK = 600  # seconds. Anything longer is a mix, a live set or an album
VIDEOS, SHORT, MEDIUM = "EgIQAQ==", "EgQQARgB", "EgQQARgD"  # YouTube's own search filters
VIDEO = re.compile(r"(?:^|[?&]v=|youtu\.be/|/shorts/)([\w-]{11})(?![\w-])")

TOOLS = [
    _tool(
        "youtube_search",
        "Search YouTube. Returns the five best matches, with a link for each.",
        {
            "query": {**TEXT, "description": "The artist, the title, or both"},
            "kind": {
                "type": "string", "enum": ["track", "mix", "any"],
                "description": "track: single songs only. mix: long sets and albums only."
                " any: every sort of video",
            },
        },
        ["query", "kind"],
    ),
    _tool(
        "pc_play_youtube",
        "Open a YouTube video in the browser on the main PC, where it starts playing.",
        {"link": {**TEXT, "description": "The link of the video, from youtube_search"}},
        ["link"],
    ),
    _tool(
        "pc_power",
        "Hibernate the main PC (the computer), put it to sleep, or lock it. Nothing open on it"
        " is lost. It checks that the PC really went off.",
        {"action": {"type": "string", "enum": ["hibernate", "sleep", "lock"]}},
        ["action"],
    ),
]


def seconds(length):
    """A length such as 1:02:03 in seconds, or None for a live stream."""
    if not re.fullmatch(r"\d+(:\d\d){1,2}", length or ""):
        return None
    total = 0
    for part in length.split(":"):
        total = total * 60 + int(part)
    return total


def words(value):
    value = value or {}
    return value.get("simpleText") or "".join(r.get("text", "") for r in value.get("runs") or [])


def videos(value):
    """Every video in an answer from YouTube, in order, wherever it is."""
    if isinstance(value, dict):
        if isinstance(value.get("videoRenderer"), dict):
            yield value["videoRenderer"]
            return
        value = value.values()
    elif not isinstance(value, list):
        return
    for part in value:
        yield from videos(part)


class Pc:
    """YouTube, and the PC that plays it."""

    tools = TOOLS

    def __init__(self):
        self.client = httpx.Client(
            timeout=15, trust_env=False, headers={"User-Agent": "Mozilla/5.0"},
        )

    def page(self, query, only):
        try:
            answer = self.client.post(
                "https://www.youtube.com/youtubei/v1/search?prettyPrint=false",
                json={
                    "context": {"client": {
                        "clientName": "WEB", "clientVersion": "2.20260101.00.00", "hl": "en",
                    }},
                    "query": query, "params": only,
                },
            )
            answer.raise_for_status()
            found = answer.json()
        except (httpx.HTTPError, ValueError) as exc:
            raise RuntimeError("YouTube could not be searched just now") from exc
        return [v for v in videos(found) if VIDEO.fullmatch(str(v.get("videoId")))]

    def youtube_search(self, query, kind="any"):
        if not query.strip():
            raise ValueError("Say what to search for")

        def wanted(video):
            length = seconds(words(video.get("lengthText")))
            if kind == "track":
                return length is not None and length <= TRACK
            return kind != "mix" or (length is not None and length > TRACK)

        found = {}
        for only in (VIDEOS, SHORT, MEDIUM) if kind == "track" else (VIDEOS,):
            for video in self.page(query, only):
                if wanted(video):
                    found.setdefault(video["videoId"], video)
            if len(found) >= MOST:
                break
        rows = [
            {
                "number": n, "title": words(v.get("title")), "by": words(v.get("ownerText")),
                "length": words(v.get("lengthText")) or "live",
                "views": words(v.get("viewCountText")), "link": f"https://youtu.be/{key}",
            }
            for n, (key, v) in enumerate(list(found.items())[:MOST], 1)
        ]
        return {"found": rows} if rows else {
            "found": [], "hint": "Nothing found. Try other words, or kind any",
        }

    @staticmethod
    def is_off():
        now = homeassistant.state(settings.pc_sensor()) if settings.pc_sensor() else None
        return None if now is None else now["state"] == "off"

    def pc_power(self, action):
        if action not in ("hibernate", "sleep", "lock"):
            raise ValueError("The action is hibernate, sleep or lock")
        if self.is_off():
            return {"note": "The PC is already off or asleep"}
        entity = f"button.{re.sub(r'[^a-z0-9]+', '_', settings.pc_name().lower())}_{action}"
        button = homeassistant.state(entity)
        if button is None:
            raise RuntimeError(f"HASS.Agent on the PC has no command called {action}")
        if button["state"] == "unavailable":
            raise RuntimeError("HASS.Agent is not running on the PC, so it cannot be reached")
        homeassistant.act("button", "press", {"entity_id": entity})
        if action == "lock" or self.is_off() is None:
            return {"asked_pc_to": action, "note": "Home Assistant cannot show whether it did"}
        end = time.monotonic() + GONE
        while not self.is_off():
            if time.monotonic() > end:
                raise RuntimeError(f"The PC was asked to {action}, but it is still on")
            time.sleep(1)
        return {"the_pc_is_off": True, "how": action}

    def pc_play_youtube(self, link):
        video = VIDEO.search(link.strip())
        if not video:
            raise ValueError("That is not a link to a YouTube video")
        name = settings.pc_name()
        sensor = settings.pc_sensor()
        now = homeassistant.state(sensor) if sensor else None
        if now and now["state"] == "off":
            raise RuntimeError("The PC is off. Ask the person whether to turn it on")
        button = homeassistant.state(f"button.{re.sub(r'[^a-z0-9]+', '_', name.lower())}_{COMMAND}")
        if button is None:
            raise RuntimeError(f"HASS.Agent on the PC has no command called {COMMAND} yet")
        if button["state"] == "unavailable":
            raise RuntimeError("HASS.Agent is not running on the PC, so it cannot be reached")
        homeassistant.act("mqtt", "publish", {
            "topic": f"homeassistant/button/{name}/{COMMAND}/action",
            "payload": f"&v={video[1]}",
        })
        return {"sent_to_pc": f"https://youtu.be/{video[1]}"}


if __name__ == "__main__":
    serve("pc", Pc())
