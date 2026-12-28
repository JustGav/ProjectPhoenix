"""Reads an XMLTV guide piece by piece, tolerating damaged ones."""

import gzip
from xml.etree import ElementTree as ET

# Characters that XML forbids but that turn up in real guides.
CONTROL = bytes(c for c in range(32) if c not in (9, 10, 13))


class GuideReader:
    """Iterate over <channel> and <programme> elements without keeping them."""

    def __init__(self, path):
        self.path = path
        self.attributes = {}
        self.warning = None

    def __iter__(self):
        with open(self.path, "rb") as probe:
            head = probe.read(2)
        opener = gzip.open if head == b"\x1f\x8b" else open
        parser = ET.XMLPullParser(["start", "end"])
        root = None

        def ready():
            nonlocal root
            for event, elem in parser.read_events():
                if root is None:
                    root = elem
                    self.attributes = dict(elem.items())
                if event == "end" and elem.tag in ("channel", "programme"):
                    yield elem
                    root.clear()

        try:
            with opener(self.path, "rb") as raw:
                while chunk := raw.read(1 << 20):
                    if head not in (b"\xff\xfe", b"\xfe\xff"):
                        chunk = chunk.translate(None, CONTROL)
                    parser.feed(chunk)
                    yield from ready()
            parser.close()
            yield from ready()
        except (ET.ParseError, EOFError, OSError) as exc:
            # Half a guide is more use than none.
            self.warning = f"The guide is damaged part way through ({exc})"
        if root is None:
            raise SystemExit("The guide is not XML")
