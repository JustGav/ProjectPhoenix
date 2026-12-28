"""An MCP server for the playlists in Music Assistant: look, create, fill, tidy, rename and delete.

Home Assistant can only search and play, so this talks to Music Assistant itself, with an access
token the owner made there. Every change is read back before it is called done.
"""

import os
import re
import time
from datetime import datetime
from pathlib import Path

import httpx

import settings
from music_server import LINE_IN, NAMES, Music, plain
from tv_server import TEXT, _tool, serve

OWN = "builtin"  # the provider of playlists that Music Assistant keeps itself
SHOWN = 100  # songs listed at once
SETTLES = 40  # seconds that a change gets to show up
LOOKUP = 40  # seconds to wait for a lookup of artwork
LAGS = 10  # seconds that another service may take to show a finished change
KEPT = Path(os.environ.get("REMOVED_PLAYLISTS", "/config/removed-playlists"))
SERVICES = {**NAMES, OWN: "Music Assistant", "plex": "Plex", "spotify": "Spotify"}
PLAYLIST = {**TEXT, "description": "The playlist's name"}
URIS = {
    "type": "array", "items": TEXT,
    "description": "Uris from music_search, exactly as given. An album's uri adds all its songs",
}
PLAYING = {
    **TEXT, "description": "For 'add this song': the room whose speaker is playing it now",
}
SONGS = {
    "type": "array", "items": TEXT,
    "description": "Each song's title, or its number in the list, from playlists_look",
}

TOOLS = [
    _tool(
        "playlists_look",
        "List the home's playlists, or the songs in one of them with their numbers. Its uri can"
        " go to music_play.",
        {
            "playlist": {**TEXT, "description": "A playlist's name. Leave out to list them all"},
            "from_number": {"type": "integer", "description": "For long lists: the first to show"},
        },
    ),
    _tool(
        "playlist_create",
        "Make a new playlist, with songs in it straight away if you have their uris.",
        {"name": {**TEXT, "description": "What to call it"}, "uris": URIS, "playing_in": PLAYING},
        ["name"],
    ),
    _tool(
        "playlist_add",
        "Add songs to a playlist. Give uris, or the room where the song is playing now. Says"
        " which were really added.",
        {"playlist": PLAYLIST, "uris": URIS, "playing_in": PLAYING},
        ["playlist"],
    ),
    _tool(
        "playlist_remove_songs",
        "Take songs out of a playlist. Look at it with playlists_look first.",
        {"playlist": PLAYLIST, "songs": SONGS}, ["playlist", "songs"],
    ),
    _tool(
        "playlist_change",
        "Rename a playlist, or move one of its songs to another place in it.",
        {
            "playlist": PLAYLIST,
            "new_name": {**TEXT, "description": "Its new name"},
            "move_song": {**TEXT, "description": "The title or number of the song to move"},
            "to_number": {"type": "integer", "description": "The place it should get. 1 is first"},
        },
        ["playlist"],
    ),
    _tool(
        "playlist_delete",
        "Delete a whole playlist. Always ask the person first, naming it and how many songs it"
        " has. To only take songs out, use playlist_remove_songs.",
        {
            "playlist": PLAYLIST,
            "agreed": {
                "type": "boolean",
                "description": "True only when the person said yes to deleting this playlist",
            },
        },
        ["playlist", "agreed"],
    ),
]


def service(item):
    """The service that a playlist or a song comes from."""
    for mapping in item.get("provider_mappings") or []:
        return mapping.get("provider_domain") or ""
    return re.split(r"--|://", item.get("uri") or "")[0]


def listed(value):
    return [value] if isinstance(value, (str, int)) else list(value or [])


class Queued(RuntimeError):
    """A change that Music Assistant has accepted, but has not got round to yet."""


WAITING = (
    "Music Assistant is busy, and does this as soon as it can, often within a few minutes. Do not ask it"
    " again. playlists_look shows when it is done"
)


class Playlists:
    tools = TOOLS

    def __init__(self):
        self.client = httpx.Client(timeout=60, trust_env=False)

    # Music Assistant

    def ask(self, command, **args):
        token = settings.music_token()
        if not token:
            raise RuntimeError(
                "Playlists are not connected yet. The owner has to add a Music Assistant access"
                " token to this app's options"
            )
        try:
            answer = self.client.post(
                f"{settings.music_url()}/api", headers={"Authorization": f"Bearer {token}"},
                json={"message_id": "1", "command": command, "args": args},
            )
        except httpx.HTTPError as exc:
            raise RuntimeError("Music Assistant could not be reached") from exc
        if answer.status_code == 401:
            raise RuntimeError(
                "Music Assistant did not accept the access token. They last a year. The owner has"
                " to make a new one"
            )
        try:
            said = answer.json() if answer.content else None
        except ValueError:
            said = None
        if answer.status_code >= 400 or (isinstance(said, dict) and said.get("error_code")):
            why = said.get("details") if isinstance(said, dict) else ""
            raise RuntimeError(f"Music Assistant refused: {why or answer.status_code}")
        return said

    def everything(self):
        found = []
        while True:
            page = self.ask("music/playlists/library_items", limit=250, offset=len(found), order_by="name")
            found += page
            if len(page) < 250:
                return found

    def find(self, name):
        """The one playlist with this name. Never a guess, as it may be about to change."""
        every = self.everything()
        wanted = str(name).strip()
        same = (
            [p for p in every if p["name"].strip() == wanted]
            or [p for p in every if p["name"].strip().lower() == wanted.lower()]
            or [p for p in every if plain(wanted) and plain(p["name"]) == plain(wanted)]
        )
        if len(same) == 1:
            return same[0]
        if same:
            raise ValueError(f"There are {len(same)} playlists called {wanted}. Rename one in Music Assistant")
        near = [p["name"] for p in every if plain(wanted) and (
            plain(wanted) in plain(p["name"]) or (plain(p["name"]) and plain(p["name"]) in plain(wanted)))]
        raise ValueError(
            f"There is no playlist called {wanted}."
            + (f" Did they mean {', '.join(near[:8])}? Ask" if near else " playlists_look lists them all")
        )

    def songs(self, playlist):
        found = self.ask(
            "music/playlists/playlist_tracks", item_id=str(playlist["item_id"]),
            provider_instance_id_or_domain="library", force_refresh=True,
        ) or []
        return sorted(found, key=lambda s: s.get("position") or 0)

    @staticmethod
    def row(number, song):
        by = ", ".join(a["name"] for a in song.get("artists") or [])
        title = f"{song['name']} {song.get('version') or ''}".strip()
        return {k: v for k, v in {"number": number, "title": title, "by": by}.items() if v}

    def editable(self, playlist):
        if not playlist.get("is_editable") or playlist.get("is_dynamic"):
            raise RuntimeError(f"{playlist['name']} fills itself, or belongs to somebody else, so its songs cannot be changed")

    def own(self, playlist, what):
        """Only Music Assistant's own playlists. Elsewhere it would come back, or only be hidden."""
        place = service(playlist)
        if place != OWN:
            where = SERVICES.get(place, place or "another service")
            raise RuntimeError(f"{playlist['name']} lives on {where}, so it can only be {what} there")
        self.editable(playlist)

    @staticmethod
    def until(right, seconds=SETTLES):
        end = time.monotonic() + seconds
        while not right():
            if time.monotonic() >= end:
                return False
            time.sleep(1)
        return True

    def finish(self, task):
        """Wait for a queued change. Gives what went wrong, or None when that cannot be seen."""
        end = time.monotonic() + SETTLES
        while (task or {}).get("status") in ("pending", "queued", "running"):
            if time.monotonic() >= end:
                raise Queued(WAITING)
            time.sleep(0.4)
            try:
                task = self.ask("tasks/get", task_id=task["id"])
            except RuntimeError:
                return None  # a token without the right to see tasks
        if (task or {}).get("status") not in ("success", "partial_success"):
            raise RuntimeError(f"Music Assistant could not do it: {(task or {}).get('last_error') or 'it gave no reason'}")
        return task.get("failure_messages") or []

    def looked_up(self, playlist):
        """Whether Music Assistant is looking up a playlist's artwork right now."""
        try:
            tasks = self.ask("tasks/list") or []
        except RuntimeError:
            return False  # a token without the right to see tasks
        uri = f"library://playlist/{playlist['item_id']}"
        return any(t["status"] == "running" and (t.get("metadata") or {}).get("item_uri") == uri for t in tasks)

    def pick(self, songs, wanted):
        """The places of the songs meant, counted from 1. All or nothing."""
        found = []
        for one in listed(wanted):
            words = str(one).strip()
            titles = [self.row(n, s) for n, s in enumerate(songs, 1)]
            same = [r for r in titles if plain(r["title"]) == plain(words) and plain(words)]
            if not same and re.fullmatch(r"#?\d+", words) and 1 <= int(words.strip("#")) <= len(songs):
                same = [titles[int(words.strip("#")) - 1]]
            if not same:
                same = [r for r in titles if plain(words) and (
                    plain(words) in plain(r["title"])
                    or plain(words) in (plain(r["title"] + r.get("by", "")), plain(r.get("by", "") + r["title"])))]
            if not same:
                raise ValueError(f"Nothing was changed: {words} is not in this playlist")
            if len(same) > 1:
                which = "; ".join(f"{r['number']}. {r['title']} by {r.get('by', 'unknown')}" for r in same[:8])
                raise ValueError(f"Nothing was changed: {words} could be {which}. Ask which, then give the number")
            found.append(same[0]["number"])
        if not found:
            raise ValueError("Say which song")
        return sorted(set(found))

    # The tools

    def playlists_look(self, playlist="", from_number=1):
        if not str(playlist or "").strip():
            return {"playlists": [
                {"name": p["name"], "on": SERVICES.get(service(p), service(p)),
                 **({} if p.get("is_editable") and not p.get("is_dynamic") else {"songs_can_change": False})}
                for p in self.everything()
            ]}
        one = self.find(playlist)
        songs = self.songs(one)
        first = max(1, int(from_number or 1))
        rows = [self.row(n, s) for n, s in enumerate(songs, 1)][first - 1:first - 1 + SHOWN]
        answer = {
            "name": one["name"], "uri": f"library://playlist/{one['item_id']}",
            "on": SERVICES.get(service(one), service(one)), "how_many": len(songs), "songs": rows,
        }
        if first - 1 + SHOWN < len(songs):
            answer["hint"] = f"There are more. Use from_number {first + SHOWN}"
        return answer

    def wanted(self, uris, playing_in):
        """The uris to add."""
        music = Music()
        found = [music.address(str(u)) for u in listed(uris)]
        if playing_in:
            room, speaker = music.room(playing_in)
            now = music.look(speaker)
            if now["state"] not in ("playing", "paused") or "://" not in now["id"] or now["source"] == "TV" \
                    or now["id"].startswith(LINE_IN):
                raise RuntimeError(f"The speaker in {room} is not playing a song that can go in a playlist")
            found.append(now["id"])
        return list(dict.fromkeys(found))

    def fill(self, playlist, uris):
        """Add songs, and say what came of it by looking at the playlist again."""
        self.editable(playlist)
        before = len(self.songs(playlist))
        task = self.ask("music/playlists/add_playlist_tracks", db_playlist_id=playlist["item_id"], uris=uris)
        try:
            failed = self.finish(task)
        except Queued:
            return {"playlist": playlist["name"], "really_added": [], "still_to_be_added": len(uris), "note": WAITING}
        now = []

        def grown():
            nonlocal now
            now = self.songs(playlist)
            return len(now) > before

        if failed is None:
            self.until(lambda: grown() and len(now) - before >= len(uris), LAGS)
        elif not grown() and not failed and service(playlist) != OWN:
            self.until(grown, LAGS)
        added = [self.row(n, s) for n, s in enumerate(now, 1)][before:]
        answer = {"playlist": playlist["name"], "really_added": added[:SHOWN], "songs_now": len(now)}
        if failed:
            answer["not_added"] = [str(f)[:200] for f in failed[:10]]
        elif len(added) < len(uris):
            answer["note"] = "Songs that are not in really_added were in this playlist already"
        return answer

    def playlist_create(self, name, uris=None, playing_in=""):
        name = " ".join(str(name).split())
        if not name:
            raise ValueError("Say what to call it")
        if any(plain(p["name"]) == plain(name) and p["name"].strip() for p in self.everything()):
            raise ValueError(f"There already is a playlist called {name}. Ask whether to add to it, or for another name")
        songs = self.wanted(uris, playing_in)  # before anything is made, as this may fail
        made = self.ask("music/playlists/create_playlist", name=name)
        made = self.find(made["name"])
        answer = {"created": made["name"]}
        if not songs:
            return {**answer, "songs_now": 0}
        try:
            return {**answer, **self.fill(made, songs)}
        except RuntimeError as exc:
            return {**answer, "really_added": [], "note": f"The playlist is there, but its songs are not: {exc}"}

    def playlist_add(self, playlist, uris=None, playing_in=""):
        one = self.find(playlist)
        songs = self.wanted(uris, playing_in)
        if not songs:
            raise ValueError("Give the uris from music_search, or the room where the song is playing")
        return self.fill(one, songs)

    def playlist_remove_songs(self, playlist, songs):
        one = self.find(playlist)
        self.editable(one)
        before = self.songs(one)
        places = self.pick(before, songs)
        gone = [before[n - 1] for n in places]
        # With their uris, Music Assistant refuses when the list has changed in the meantime.
        self.finish(self.ask(
            "music/playlists/remove_playlist_tracks", db_playlist_id=one["item_id"],
            positions_to_remove=[s.get("position") or n for n, s in zip(places, gone)],
            uris=[s["uri"] for s in gone],
        ))
        left = []

        def fewer():
            nonlocal left
            left = self.songs(one)
            return len(left) <= len(before) - len(places)

        if not self.until(fewer, LAGS):
            raise RuntimeError(f"Not all of them were removed: {one['name']} now has {len(left)} songs, and had {len(before)}")
        return {"playlist": one["name"], "removed": [self.row(None, s) for s in gone], "songs_now": len(left)}

    def playlist_change(self, playlist, new_name="", move_song="", to_number=None):
        one = self.find(playlist)
        new_name = " ".join(str(new_name or "").split())
        if not new_name and not str(move_song or "").strip():
            raise ValueError("Give a new name, or a song to move")
        answer = {}
        if str(move_song or "").strip():
            self.editable(one)
            songs = self.songs(one)
            places = self.pick(songs, str(move_song))
            if not to_number or not 1 <= int(to_number) <= len(songs):
                raise ValueError(f"Say which place it should get, from 1 to {len(songs)}")
            song = songs[places[0] - 1]
            self.ask(
                "music/playlists/move_playlist_track", db_playlist_id=one["item_id"], uri=song["uri"],
                from_position=song.get("position") or places[0], to_position=int(to_number),
            )
            if not self.until(lambda: self.songs(one)[int(to_number) - 1]["uri"] == song["uri"]):
                raise RuntimeError("The song did not move")
            answer = {"playlist": one["name"], "moved": self.row(int(to_number), song)}
        if new_name:
            self.own(one, "renamed")
            if any(plain(p["name"]) == plain(new_name) and p["item_id"] != one["item_id"] for p in self.everything()):
                raise ValueError(f"There already is a playlist called {new_name}")
            for _ in range(3):
                # A lookup of artwork that has begun puts back everything as it was, the old name as well.
                if not self.until(lambda: not self.looked_up(one), LOOKUP):
                    raise RuntimeError(
                        f"{one['name']} was not renamed, as Music Assistant is still looking up its artwork."
                        " Try again in a minute"
                    )
                whole = self.ask(
                    "music/playlists/get", item_id=str(one["item_id"]), provider_instance_id_or_domain="library",
                    allow_update_metadata=False,  # or this would start such a lookup itself
                )
                self.ask(
                    "music/playlists/update", item_id=one["item_id"], overwrite=True,
                    update={**whole, "name": new_name, "sort_name": None},
                )
                time.sleep(2)
                if any(p["item_id"] == one["item_id"] and p["name"] == new_name for p in self.everything()):
                    break
            else:
                raise RuntimeError("The name did not change")
            answer.update(was_called=one["name"], playlist=new_name)
        return answer

    def playlist_delete(self, playlist, agreed=False):
        one = self.find(playlist)
        self.own(one, "deleted")
        songs = self.songs(one)
        if agreed is not True:
            raise RuntimeError(
                f"Nothing was deleted. Ask the person first: {one['name']} has {len(songs)} songs, and"
                " deleting it cannot be undone from here"
            )
        copy = self.keep(one)
        self.ask("music/library/remove_item", media_type="playlist", library_item_id=one["item_id"])
        if not self.until(lambda: all(p["item_id"] != one["item_id"] for p in self.everything())):
            raise RuntimeError(f"{one['name']} is still there")
        return {"deleted": one["name"], "songs_it_had": len(songs), "copy_for_the_owner": copy}

    def keep(self, playlist):
        """Save a copy that Music Assistant can import again. Without one, nothing is deleted."""
        words = self.ask("music/playlists/export_playlist", db_playlist_id=playlist["item_id"])
        name = re.sub(r"[^\w -]", "", playlist["name"]).strip()[:60] or "playlist"
        try:
            KEPT.mkdir(parents=True, exist_ok=True)
            file = KEPT / f"{name} {datetime.now():%Y-%m-%d %H%M%S}.m3u8"
            file.write_text(str(words), encoding="utf-8")
        except OSError as exc:
            raise RuntimeError("Nothing was deleted, as a copy could not be saved first") from exc
        return file.name


if __name__ == "__main__":
    serve("playlists", Playlists())
