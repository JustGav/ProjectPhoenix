"""Finds copies of the same channel, and picks the one to show.

Copies are: regional versions of BBC One, BBC Two, ITV1 and STV; the same channel
in several qualities; and the same channel in two groups of the same family
(groups whose names start with the same symbol, such as "★").
"""

import re

LOCAL = {}  # by broadcaster, the names of the wanted region, each as a set of words
REGION_WORDS = set(
    "anglia border cambridge central channel ci e east granada humber i ireland islands"
    " lincolnshire london meridian midlands n ni north northern oxford oxfordshire scot"
    " scotland south tees thames tyne ulster valley w wales west westcountry yorks yorkshire"
    .split()
)
QUALITY = (
    (4, r"uhd|4k"), (3, r"fhd|1080[pi]"), (2, r"hd|720p"), (1, r"sd|576[pi]|480p"),
)
QUALITY_WORDS = re.compile(
    r"\b(?:" + "|".join(p for _, p in QUALITY) + r"|hevc|h\.?26[45]|50fps)\b"
)
REGIONAL = re.compile(r"(bbc) ?(one|two|1|2)\b|(itv) ?1?(?![\w])|(stv)\b")
NUMBERS = {"1": "one", "2": "two"}


def set_local(**regions):
    """Choose the regional versions to keep, such as bbc="South East, Kent"."""
    for brand, names in regions.items():
        LOCAL[brand] = [
            set(re.findall(r"\w+", name)) for name in (names or "").casefold().split(",")
            if name.strip()
        ]
        REGION_WORDS.update(*LOCAL[brand])


def _family(group):
    """Groups that hold one country's channels, as far as names show."""
    return group[0] if group and not group[0].isalnum() else group


def describe(name):
    """Return (key, how local, quality). Copies of a channel share a key."""
    text = re.sub(r"^\s*uk\s*[|:]\s*", "", name.casefold())
    quality = next(
        (rank for rank, words in QUALITY if re.search(rf"\b(?:{words})\b", text)), 1
    )
    text = " ".join(re.sub(r"[()\[\]/*]", " ", QUALITY_WORDS.sub(" ", text)).split())

    match = REGIONAL.match(text)
    if match:
        rest, later = re.subn(r"^\s*\+\s*1\b", "", text[match.end():])
        words = set(re.findall(r"\w+", rest)) - {"tv", "region"}
        if words <= REGION_WORDS:
            brand = match[1] or match[3] or match[4]
            number = NUMBERS.get(match[2], match[2]) or ""
            local = 1 if not words else 2 if words in LOCAL.get(brand, ()) else 0
            return f"region:{brand}{number}{'+1' if later else ''}", local, quality
    return re.sub(r"[^\w+]|_", "", text), 1, quality


def remove(channels, group_names):
    """Drop copies. Returns [(channel, [names of the copies left out])] in order."""
    kept = {}
    order = {gid: n for n, gid in enumerate(group_names)}  # groups come in list order
    for position, channel in enumerate(channels):
        key, local, quality = describe(channel["name"])
        family = _family(group_names[channel["group_id"]])
        score = (
            local, bool(channel["raw"].get("epg_channel_id")), quality,
            -order[channel["group_id"]], -position,
        )
        kept.setdefault((family, key or channel["id"]), []).append((score, channel))
    best = {}
    for copies in kept.values():
        copies.sort(key=lambda c: c[0], reverse=True)
        best[copies[0][1]["id"]] = [c["name"] for _, c in copies[1:]]
    return [(c, best[c["id"]]) for c in channels if c["id"] in best]
