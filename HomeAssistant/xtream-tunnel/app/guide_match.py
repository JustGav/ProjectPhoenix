"""Matches channels to an extra guide by name, as their ids seldom agree."""

import re
import unicodedata

# Said differently by providers and guides, but no part of a channel's name.
NOISE = re.compile(
    r"\b(?:uhd|4k|fhd|hd|sd|hevc|h\.?26[45]|1080[pi]|720p|576[pi]|50fps|pl|poland|polska)\b"
)

# Renamed channels and common misspellings, as compared below.
RENAMED = {
    "fox": "fx", "foxcomedy": "fxcomedy", "fighklub": "fightklub",
    "tvprepublika": "tvrepublika",
}
# Guides list these under another channel's listings. None is better than wrong.
DOUBTFUL = {"cbsreality", "crimeandinvestigation"}


def names(text):
    """Keys to compare, the most exact first."""
    text = unicodedata.normalize("NFKD", text.casefold().replace("ł", "l"))
    text = "".join(c for c in text if not unicodedata.combining(c))
    text = text.replace("&", " and ")
    prefix = re.sub(r"^\s*[a-z]+\s*[-|:]\s*", "", text)  # "Poland- ", "PL| "
    found = []
    for form in (text, prefix):
        words = re.findall(r"[a-z0-9+!]+", NOISE.sub(" ", form)) or re.findall(r"[a-z0-9+!]+", form)
        key = "".join(words)
        found += [key, key.replace("+", ""), re.sub(r"^tv|tv$", "", key.replace("+", ""))]
    found = [RENAMED.get(k, k) for k in found]
    return [k for k in dict.fromkeys(found) if k]


def match(channels, guide):
    """channels: {id: name}. guide: [(guide id, [names])]. Returns {id: guide id}."""
    levels = {}
    for gid, titles in guide:
        # A guide's main name for a channel counts for more than its other names.
        for alias, title in enumerate([gid, *titles]):
            for level, key in enumerate(names(title)):
                rank = (level, alias > 0, len(levels), gid)
                if key not in levels or rank < levels[key]:
                    levels[key] = rank
    result = {}
    for cid, name in channels.items():
        keys = names(name)
        if DOUBTFUL.intersection(keys):
            continue
        for key in keys:
            if key in levels:
                result[cid] = levels[key][-1]
                break
    return result
