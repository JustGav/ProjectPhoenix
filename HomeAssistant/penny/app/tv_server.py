"""An MCP server for the TV channels of the Xtream Tunnel app, which casts them to a TV.

That app checks with Home Assistant that it is this app asking, and lets it do only the few
things below. Both are on Home Assistant's internal network.
"""

import json
import os
import sys
from datetime import datetime, timezone
from zoneinfo import ZoneInfo

import httpx

import settings

PORT = 8099

TEXT = {"type": "string"}


def _tool(name, description, properties, required=()):
    return {
        "name": name, "description": description,
        "inputSchema": {
            "type": "object", "properties": properties, "required": list(required),
        },
    }


TOOLS = [
    _tool(
        "tv_find_channel",
        "Find live TV channels by name. Every word must appear in the channel's name, so use"
        " one short word or an abbreviation (GSN, BBC). Returns each channel's id.",
        {"query": {**TEXT, "description": "Part of the channel's name"}}, ["query"],
    ),
    _tool(
        "tv_guide",
        "Read the TV guide: what is on live TV now or later, up to four days ahead. Give a"
        " channel, to see what is on there, or a title, to find when and where it is on."
        " Works while every TV is off.",
        {
            "channel": {**TEXT, "description": "A channel's name, such as ITV or BBC One"},
            "title": {**TEXT, "description": "Words from a programme's title"},
            "when": {
                **TEXT,
                "description": "Local date and time to start from, as 2026-01-31 20:00."
                " Leave it out for now",
            },
            "hours": {
                "type": "number",
                "description": "How long a period to look at. Left out: 3 for a channel, 96 for"
                " a title",
            },
        },
    ),
    _tool(
        "tv_players",
        "List the TVs that channels can be shown on, and what each is showing now.", {},
    ),
    _tool(
        "tv_play",
        "Show a live TV channel on a TV, by casting it. The TV must be on first.",
        {
            "player": {**TEXT, "description": "A player id from tv_players: a media_player"},
            "channel": {**TEXT, "description": "A channel id from tv_find_channel"},
            "instead": {
                **TEXT,
                "description": "Only when every connection is in use and the person has"
                " agreed: the id of the channel to stop",
            },
        },
        ["player", "channel"],
    ),
    _tool("tv_stop", "Stop the channel on a TV.", {"player": TEXT}, ["player"]),
]


def zone():
    try:
        return ZoneInfo(os.environ.get("TZ") or "UTC")
    except (KeyError, ValueError, OSError):
        return timezone.utc


class Tv:
    """The Xtream Tunnel app."""

    tools = TOOLS

    def __init__(self):
        host = settings.tv_app().replace("_", "-")  # how Home Assistant names an app's host
        self.client = httpx.Client(
            base_url=f"http://{host}:{PORT}/", timeout=25, trust_env=False,
            # IPv4 only, as that is the address by which the TV app recognises this one.
            transport=httpx.HTTPTransport(local_address="0.0.0.0"),
        )

    def ask(self, method, path, **more):
        try:
            answer = self.client.request(method, path, **more)
        except httpx.ConnectError as exc:
            raise RuntimeError("The TV app cannot be reached. It may not be running") from exc
        except httpx.TimeoutException as exc:
            raise RuntimeError("The TV app took too long to answer") from exc
        if answer.status_code == 403:
            raise RuntimeError(
                "The TV app does not accept requests from this app. Its owner can allow it with"
                " the option Assistant app, in version 0.15 or later"
            )
        try:
            data = answer.json()
        except ValueError:
            data = {}
        if answer.status_code >= 400:
            why = data.get("error") if isinstance(data, dict) else None
            busy = data.get("busy") if isinstance(data, dict) else None
            raise RuntimeError(
                f"{why or f'The TV app answered with status {answer.status_code}'}"
                + (f" In use: {json.dumps(busy)}" if busy else "")
            )
        return data

    def tv_find_channel(self, query):
        for show in ("visible", "all"):
            found = self.ask("GET", "api/channels", params={"q": query, "show": show})
            if found.get("channels"):
                break
        rows = [
            {"id": str(c["id"]), "name": c["name"], "switched_on": bool(c.get("visible"))}
            for c in found.get("channels", [])[:25]
        ]
        if not rows:
            return {"channels": [], "hint": "Try one shorter word, or the abbreviation"}
        return {"total": found.get("total", len(rows)), "channels": rows}

    def tv_guide(self, channel="", title="", when="", hours=None):
        here = zone()
        now = datetime.now(here)
        if not (channel or title):
            raise ValueError("Give a channel or a title")
        start = now
        if when and when.strip().lower() != "now":
            try:
                start = datetime.fromisoformat(when.strip())
            except ValueError as exc:
                raise ValueError("Give `when` as a date and time, such as 2026-01-31 20:00") from exc
            start = start if start.tzinfo else start.replace(tzinfo=here)
        found = self.ask("GET", "api/whats-on", params={
            "channel": channel, "title": title, "start": int(start.timestamp()),
            "hours": hours if hours is not None else 96 if title else 3,
        })
        if not found.get("ready"):
            raise RuntimeError("The TV guide has not been downloaded yet")

        def clock(moment):
            moment = datetime.fromtimestamp(moment, here)
            return moment.strftime("%H:%M" if moment.date() == now.date() else "%a %d %b %H:%M")

        shows = found["programmes"]
        rows = []
        for p in shows:
            row = {
                "channel": p["channel"], "channel_id": str(p["channel_id"]),
                "from": clock(p["start"]), "to": clock(p["stop"]), "title": p["title"],
                "on_now": p["start"] <= now.timestamp() < p["stop"] or None,
                "episode": p["subtitle"], "about": p["about"][:300 if len(shows) <= 12 else 80],
            }
            rows.append({k: v for k, v in row.items() if v})
        answer = {"time_now": now.strftime("%a %d %b %H:%M"), "programmes": rows}
        if found.get("more"):
            answer["hint"] = "There are more. Ask for one channel or a shorter period"
        elif not rows and channel and not found["channels"]:
            answer["hint"] = "No channel has that name. Try a shorter one"
        elif not rows and channel and not title:
            answer["hint"] = "The guide has nothing for this channel at that time"
        elif not rows:
            answer["hint"] = "The guide has no programme with that title. Try one word of it"
        return answer

    def tv_players(self):
        found = self.ask("GET", "api/players")
        return {
            "players": [
                {k: p.get(k) for k in ("id", "name", "kind", "state", "channel")}
                for p in found.get("players", []) if p.get("kind") == "tv"
            ],
            "connections_in_use": found.get("in_use"), "connections": found.get("limit"),
        }

    def tv_play(self, player, channel, instead=None):
        body = {"player": player, "channel": channel}
        if instead:
            body["instead"] = instead
        self.ask("POST", "api/players/play", json=body)
        return {"playing": channel, "on": player}

    def tv_stop(self, player):
        self.ask("POST", "api/players/stop", json={"player": player})
        return {"stopped": player}


def answer(name, does, method, params):
    if method == "initialize":
        return {
            "protocolVersion": params.get("protocolVersion", "2025-06-18"),
            "capabilities": {"tools": {}},
            "serverInfo": {"name": name, "version": "1"},
        }
    if method == "tools/list":
        return {"tools": does.tools}
    if method == "tools/call":
        tool = params.get("name")
        try:
            if tool not in {t["name"] for t in does.tools}:
                raise ValueError(f"There is no tool called {tool}")
            result = getattr(does, tool)(**(params.get("arguments") or {}))
            return {"content": [{"type": "text", "text": json.dumps(result)}]}
        except Exception as exc:
            text = f"{exc}" or type(exc).__name__
            return {"content": [{"type": "text", "text": text}], "isError": True}
    return {}


def serve(name, does):
    """Answer requests for the tools of `does`, one on each line."""
    for line in sys.stdin:
        try:
            request = json.loads(line)
        except ValueError:
            continue
        if request.get("id") is None:
            continue
        reply = {
            "jsonrpc": "2.0", "id": request["id"],
            "result": answer(name, does, request.get("method"), request.get("params") or {}),
        }
        print(json.dumps(reply), flush=True)


if __name__ == "__main__":
    serve("tv", Tv())
