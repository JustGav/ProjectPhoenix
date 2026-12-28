"""Cut an XMLTV guide down to the visible channels.

Runs as its own process: guides can be over 100 MB, and parsing one in the
main process would make live streams stutter.

Usage: epg_filter.py RAW OUT  (settings as JSON on stdin)
"""

import gzip
import json
import os
import sys
from xml.etree import ElementTree as ET
from xml.sax.saxutils import quoteattr

from guide_index import EXTRA
from guide_xml import GuideReader
from signing import is_http, sign


def filter_guide(raw_path, out_path, ids, base, secret, proxy_logos, extra=None):
    ids = set(ids)
    counts = {"channel": 0, "programme": 0}
    sources = [
        (GuideReader(path), prefix) for path, prefix in ((raw_path, ""), (extra, EXTRA))
        if path and os.path.exists(path)
    ]
    started = False

    with gzip.open(out_path, "wb", 4) as out:

        def start():
            attrs = "".join(f" {k}={quoteattr(v)}" for k, v in sources[0][0].attributes.items())
            out.write(f'<?xml version="1.0" encoding="UTF-8"?>\n<tv{attrs}>\n'.encode())

        for elem, prefix in ((e, prefix) for r, prefix in sources for e in r):
            if not started:
                start()
                started = True
            key = "id" if elem.tag == "channel" else "channel"
            gid = prefix + elem.get(key, "").lower()
            if gid not in ids:
                continue
            if prefix:
                elem.set(key, gid)
            if proxy_logos:
                for icon in elem.iter("icon"):
                    if is_http(icon.get("src")):
                        icon.set("src", base + sign(secret, "img", icon.get("src")))
            elem.tail = "\n"
            out.write(ET.tostring(elem, encoding="utf-8"))
            counts[elem.tag] += 1
        if not started:
            start()
        out.write(b"</tv>\n")
    return {**counts, "warning": next((r.warning for r, _ in sources if r.warning), None)}


if __name__ == "__main__":
    os.nice(10)
    print(json.dumps(filter_guide(sys.argv[1], sys.argv[2], **json.load(sys.stdin))))
