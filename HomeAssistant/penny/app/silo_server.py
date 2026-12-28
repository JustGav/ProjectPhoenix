"""An MCP server for finding films and series in Silo, the home's own media library.

It only reads the catalogue. What it finds comes with a link that opens the title in the Silo
app on a TV, which Home Assistant sends there.
"""

import random
import re
from urllib.parse import quote

import httpx

import settings
from tv_server import TEXT, _tool, serve

MOST = 12
ABOUT = 400  # characters kept of what a title is about
RATINGS = ("rating_imdb", "rating_tmdb")
# Without ratings, a different end of the library each time.
ORDERS = ("-release_date", "-added_at", "-runtime", "release_date", "added_at", "title", "-title")
KINDS = {"film": "movie", "series": "series"}
# Names people use, and what a genre's name may hold instead.
ALSO = {
    "scifi": ("sciencefiction", "scifi"), "sciencefiction": ("sciencefiction", "scifi"),
    "romcom": ("romance",), "romantic": ("romance",), "funny": ("comedy",), "scary": ("horror",),
    "kids": ("kids", "children", "family"), "childrens": ("kids", "children", "family"),
    "cartoon": ("animation",), "animated": ("animation",), "whodunnit": ("mystery",),
}

TOOLS = [
    _tool(
        "silo_search",
        "Search Silo, the home's own library of films and series, by title. Returns what is"
        " there, with a play_link for each. For a series that is the next episode to watch.",
        {"title": {**TEXT, "description": "The title, or part of it"}}, ["title"],
    ),
    _tool(
        "silo_browse",
        "Suggest films or series in Silo of one genre, such as science fiction, comedy or crime."
        " Use it when the person names a kind of thing to watch and no title. It gives"
        " well-rated ones where it can, different each time, with a play_link for each.",
        {
            "genre": {**TEXT, "description": "One genre"},
            "kind": {
                "type": "string", "enum": ["film", "series"],
                "description": "Leave it out for both",
            },
        },
        ["genre"],
    ),
    _tool(
        "silo_latest",
        "The newest additions to Silo, the home's own library: what was added last, newest first."
        " For what is new, or what came in lately.",
        {"kind": {"type": "string", "enum": ["film", "series"], "description": "Leave it out for both"}},
    ),
    _tool(
        "silo_episodes",
        "List the episodes of one season of a series in Silo, with what each is about and a play_link"
        " for each. Give the episode's number when only one is wanted.",
        {
            "series": {**TEXT, "description": "The id of the series, from silo_search"},
            "season": {"type": "integer", "description": "The season's number"},
            "episode": {"type": "integer", "description": "The episode's number, for only that one"},
        },
        ["series", "season"],
    ),
]


def link(content, kind):
    return f"silo://play/{quote(content, safe='')}?type={quote(kind, safe='')}"


def plain(name):
    return re.sub(r"[^a-z0-9]", "", str(name).lower())


def alike(wanted, genres):
    """The genres that a person's word can mean."""
    word = plain(wanted)
    if same := [g for g in genres if plain(g) == word and word not in ALSO]:
        return same
    words = ALSO.get(word) or ((word,) if word else ())
    return [g for g in genres if any(w in plain(g) for w in words)]


def about(item):
    words = " ".join(str(item.get("overview") or "").split())
    return words if len(words) <= ABOUT else words[:ABOUT].rsplit(" ", 1)[0] + "..."


def short(row):
    return {k: v for k, v in row.items() if v not in (None, "", [])}


class Silo:
    tools = TOOLS

    def __init__(self):
        self.client = httpx.Client(
            base_url=f"{settings.silo_url()}/api/v2/", timeout=20, trust_env=False,
            headers={"Authorization": f"Bearer {settings.silo_key()}"},
        )
        self.profile = None

    def ask(self, path, **params):
        if not settings.silo_key():
            raise RuntimeError(
                "Silo cannot be searched yet: its owner has to add a Silo API key in this app's"
                " options in Home Assistant"
            )
        try:
            answer = self.client.get(
                path, params=params, headers={"X-Profile-Id": self.profile} if self.profile else {},
            )
        except httpx.TimeoutException as exc:
            raise RuntimeError("Silo took too long to answer. It may still be starting") from exc
        except httpx.TransportError as exc:
            raise RuntimeError(
                "Silo cannot be reached. The server it runs on may be off or still starting"
            ) from exc
        if answer.status_code in (401, 403):
            raise RuntimeError(
                "Silo refused the API key in this app's options. It may be wrong, revoked, or"
                " without the permission to read the catalogue"
            )
        if answer.status_code != 200:
            raise RuntimeError(f"Silo answered with status {answer.status_code}")
        try:
            return answer.json()
        except ValueError as exc:
            raise RuntimeError("Silo's answer could not be read. Is its address right?") from exc

    def look(self, path, **params):
        """Ask as the household's main profile, or as the only one that the key is for."""
        if not self.profile:
            found = self.ask("profiles").get("items") or []
            if not found:
                raise RuntimeError("Silo has no profile for this API key")
            self.profile = next((p for p in found if p.get("is_primary")), found[0])["id"]
        return self.ask(path, **params)

    @staticmethod
    def row(item, **more):
        series = item.get("type") == "series"
        play = item.get("play_content_id") if series else item["content_id"]
        return short({
            "id": item["content_id"], "title": item.get("title"), "year": item.get("year"),
            "type": item.get("type"), **more,
            "play_link": link(play, "episode" if series else item.get("type") or "movie")
            if play else None,
        })

    def best_of(self, genre, scope):
        """Well-rated titles of a genre, or a mix when Silo has few ratings for it."""
        for field in RATINGS:
            page = self.look("catalog", genre=genre, type=scope, sort=f"-{field}", limit=60)
            items = page.get("items") or []
            rated = [i for i in items if i.get(field)]
            if len(rated) * 2 >= len(items):  # also when there is nothing at all
                return rated
        mixed = {}
        for order in random.sample(ORDERS, 3):
            page = self.look("catalog", genre=genre, type=scope, sort=order, limit=60)
            mixed.update({i["content_id"]: i for i in page.get("items") or []})
        return list(mixed.values())

    def silo_browse(self, genre, kind=None):
        scope = KINDS.get(kind, "video")
        genres = self.look("catalog/filters", type=scope, skip_technical="true").get("genres") or []
        chosen = alike(genre, genres)
        if not chosen:
            return {"found": [], "genres": genres, "hint": "Silo has no such genre. Pick from these"}
        items = {}
        for name in chosen[:3]:
            items.update({i["content_id"]: i for i in self.best_of(name, scope)})

        def seen(item):
            return (item.get("user_state") or {}).get("played") is True

        # Silo cannot shuffle, so pick from its best rated. Those already seen only fill up.
        some = random.sample(list(items.values()), len(items))
        best = sorted(some, key=seen)[:MOST]

        def rating(item):
            return next((float(item[f]) for f in RATINGS if item.get(f)), 0)

        best.sort(key=rating, reverse=True)
        return {"genres": chosen[:3], "found": [
            self.row(
                i, genres=(i.get("genres") or [])[:3],
                seen=seen(i) or None,
                rating=rating(i) or None,
            ) for i in best
        ]}

    def silo_latest(self, kind=None):
        found = self.look("catalog", type=KINDS.get(kind, "video"), sort="-added_at", limit=MOST)
        return {"newest_first": [
            self.row(item, added=str(item.get("added_at") or "")[:10], genres=(item.get("genres") or [])[:3])
            for item in found.get("items") or []
        ]}

    def silo_search(self, title):
        found = self.look("catalog", q=title, type="video", limit=MOST)
        rows = [self.row(item, about=about(item)) for item in found.get("items") or []]
        if not rows:
            return {"found": [], "hint": "Silo has nothing by that name. Try fewer words"}
        return {"found": rows}

    def silo_episodes(self, series, season, episode=None):
        found = self.look(f"catalog/series/{quote(series, safe='')}/seasons/{int(season)}/episodes")
        return {"episodes": [
            short({
                "episode": e.get("episode_number"), "title": e.get("title"),
                "about": about(e), "play_link": link(e["content_id"], "episode"),
            })
            for e in found.get("items") or []
            if episode is None or e.get("episode_number") == int(episode)
        ]}


if __name__ == "__main__":
    serve("silo", Silo())
