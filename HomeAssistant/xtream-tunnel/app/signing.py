"""Signed links, so the proxy only fetches addresses that it handed out."""

import base64
import hashlib
import hmac
import re
from urllib.parse import urlsplit


def _signature(secret, kind, url):
    digest = hmac.new(secret.encode(), f"{kind}:{url}".encode(), hashlib.sha256)
    return digest.hexdigest()[:24]


def sign(secret, kind, url):
    """Return a path such as /img/<signature>/<encoded url>/logo.png"""
    encoded = base64.urlsafe_b64encode(url.encode()).decode().rstrip("=")
    # Players use the file extension to recognise the format.
    match = re.search(r"\.[A-Za-z0-9]{1,5}$", urlsplit(url).path)
    return f"/{kind}/{_signature(secret, kind, url)}/{encoded}/x{match[0] if match else ''}"


def verify(secret, kind, signature, encoded):
    try:
        url = base64.urlsafe_b64decode(encoded + "=" * (-len(encoded) % 4)).decode()
    except ValueError:
        return None
    if not hmac.compare_digest(signature.encode(), _signature(secret, kind, url).encode()):
        return None
    return url


def is_http(value):
    return isinstance(value, str) and value.lower().startswith(("http://", "https://"))
