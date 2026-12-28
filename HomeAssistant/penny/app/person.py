"""Who is asking. The chat page names the signed-in account, on the app's own connection only."""

import contextvars
import functools
from typing import NamedTuple
from urllib.parse import unquote

ID_HEADER, NAME_HEADER = "X-Jarvis-Person", "X-Jarvis-Name"


class Person(NamedTuple):
    id: str
    name: str


NOBODY = Person("", "")
asking = contextvars.ContextVar("asking", default=NOBODY)


def from_headers(headers):
    """The person a request came from. `headers` are the pairs of an ASGI request."""
    found = {k.decode("latin-1").lower(): v.decode("latin-1") for k, v in headers}
    number = found.get(ID_HEADER.lower(), "").strip()[:100]
    name = " ".join(unquote(found.get(NAME_HEADER.lower(), "")).split())
    name = "".join(c for c in name if c.isprintable())[:60]
    return Person(number, name or "Someone") if number else NOBODY


def follow_into_tools():
    """Let tools know who is asking: OpenJarvis runs them on threads of their own."""
    from openjarvis.tools._stubs import _BoundedToolRunner

    submit = _BoundedToolRunner.submit

    @functools.wraps(submit)
    def carrying(self, function, **params):
        here = contextvars.copy_context()
        return submit(self, functools.partial(here.run, function), **params)

    _BoundedToolRunner.submit = carrying
