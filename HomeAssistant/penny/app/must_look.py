"""Questions that only one tool can answer. The model has to use it, as it may otherwise make something up."""

import re

LEAVING = re.compile(
    r"\b(?:i'm|i am|im|we're|we are)\s+(?:just |now |all |both |about to |gonna |going to )*"
    r"(?:(?:going|heading|popping|nipping|off|go|head|pop) (?:out|away)\b|leaving(?= now| soon| the house| home|\W*$|\W+(?:back|see|bye|for))|off(?= now|\W*$))"
    r"|\b(?:i'll|we'll|i will|we will) be (?:out|away)\b", re.I,
)
LONG = re.compile(
    r"\d|\b(?:two|three|four|five|six|seven|eight|nine|ten|twelve|few|couple)\b"
    r"|\b(?:hours?|minutes?|days?|weeks?|weekend|night|overnight|tonight|tomorrow|morning|afternoon|evening|noon|lunch|midnight|quick)\b"
    r"|\b(?:mon|tues|wednes|thurs|fri|satur|sun)day\b", re.I,
)
STAYS = re.compile(r"\b(?:stay|staying|stays|remain|anyone|anybody|someone|somebody|else|left)\b[^.!?\n]*\b(?:home|house|in|behind)\b[^.!?\n]*\?", re.I)
EMPTY = re.compile(
    r"\b(?:no|nope|nobody|no one|no-one|none|both|we|we're|we'll|us|all|everyone|everybody|too|also|as well|with me|together|empty|yes|yeah|yep|alone)\b", re.I,
)
NEW = r"(?:added|new|newest|latest|recent|recently|came in)"
LIBRARY = r"(?:silo|library|media server)"
ASKS = (
    ("silo_latest", re.compile(rf"\b{NEW}\b[^.!?\n]*\b{LIBRARY}\b|\b{LIBRARY}\b[^.!?\n]*\b{NEW}\b", re.I)),
    ("weather_look", re.compile(
        r"^(?!.*\b(?:every|each|stop|send)\b).*(?:\bweather\b|\bforecast\b|\bumbrella\b"
        r"|\b(?:will|is|does) it (?:going to |gonna |be )?(?:rain|snow|freez|windy|sunny|warm|cold)|\b(?:rain|snow) (?:today|tonight|tomorrow|later)\b)",
        re.I | re.S)),
    ("power_look", re.compile(r"\b(?:how much|how many|what|which)\b[^.!?\n]{0,40}\b(?:power|electricity|watts)\b[^.!?\n]*\b(?:us(?:e|es|ing|ed)|draw(?:s|ing)?|consum\w+|most)\b|\busing the most (?:power|electricity)\b", re.I)),
)


def needed(now, before=""):
    """The tool that this request cannot do without, or nothing."""
    now, before = str(now).replace("\u2019", "'"), str(before).replace("\u2019", "'")
    if LEAVING.search(now) or LEAVING.search(before) and LONG.search(now) and "?" in before:
        return "leaving_home"
    if STAYS.search(before) and EMPTY.search(now) and len(now) < 80 and LONG.search(before):
        return "leaving_home"
    return next((tool for tool, words in ASKS if words.search(now)), None)
