"""Talks to the Xtream provider, always through the tunnel."""

import asyncio
import gzip
import hashlib
import json
import logging
import os
import sys
import time
from pathlib import Path
from urllib.parse import parse_qs, quote, urlsplit

import aiohttp

import guide_index
import guide_match
from store import SyncError

log = logging.getLogger("provider")

DEFAULT_AGENT = "VLC/3.0.21 LibVLC/3.0.21"  # until a player has connected
EXTRA_LIMIT = 200 << 20


class Unavailable(Exception):
    """The tunnel is down, so nothing may be fetched."""


class Provider:
    def __init__(self, options, tunnel, store, data_dir):
        url = options.get("provider_url", "").strip()
        if url and "://" not in url:
            url = "http://" + url
        parts = urlsplit(url)
        # A whole playlist link can be pasted in as the address.
        query = {k: v[0] for k, v in parse_qs(parts.query).items()}
        self.username = (options.get("provider_username") or query.get("username", "")).strip()
        self.password = (options.get("provider_password") or query.get("password", "")).strip()
        path = parts.path.rstrip("/")
        for page in ("/get.php", "/player_api.php", "/xmltv.php"):
            path = path.removesuffix(page)
        self.base = f"{parts.scheme}://{parts.netloc}{path}" if parts.netloc else ""
        self.agent = (options.get("user_agent") or "").strip()
        self.refresh = options.get("refresh_hours", 6) * 3600
        self.proxy_logos = options.get("proxy_logos", True)
        self.tunnel = tunnel
        self.store = store
        self.cache = Path(data_dir, "cache")
        self.cache.mkdir(parents=True, exist_ok=True)
        self.raw_guide = self.cache / "guide.raw"
        self.listings = self.cache / "listings.db"
        self.extra_url = (options.get("extra_guide_url") or "").strip()
        self.extra_groups = [
            g.strip().casefold() for g in (options.get("extra_guide_groups") or "").split(",")
            if g.strip()
        ]
        self.raw_extra = self.cache / "extra.raw"
        if not self.extra_url:
            self.raw_extra.unlink(missing_ok=True)
        self.secret = store.get("secret")
        self.last_agent = store.get("last_agent")
        self.syncing = False
        self.error = None
        self.guide_error = None
        self.guide_counts = None
        self.account = store.get("account")
        self._wake = asyncio.Event()
        self._build_lock = asyncio.Lock()
        self._prebuild_task = None
        self.on_guide = None  # called when there are new listings

    @property
    def configured(self):
        return bool(self.base and self.username and self.password)

    @property
    def session(self):
        session = self.tunnel.session
        if session is None or session.closed:
            raise Unavailable
        return session

    def headers(self, client_agent=None):
        """Pass on the player's own name; some providers check it."""
        if client_agent and client_agent != self.last_agent:
            self.last_agent = client_agent
            self.store.set("last_agent", client_agent)
        return {"User-Agent": self.agent or self.last_agent or DEFAULT_AGENT}

    def path(self, *parts, raw=""):
        """Provider URL with the real credentials where they are needed."""
        return self.base + "/" + "/".join(quote(p, safe="") for p in parts) + raw

    def redact(self, text):
        for value in (self.password, self.username, urlsplit(self.base).hostname):
            if value:
                text = text.replace(quote(value, safe=""), "***").replace(value, "***")
        return text

    async def api(self, params=None, agent=None):
        params = {**(params or {}), "username": self.username, "password": self.password}
        async with self.session.get(
            self.base + "/player_api.php", params=params, headers=self.headers(agent),
            timeout=aiohttp.ClientTimeout(total=180, sock_connect=15, sock_read=60),
        ) as resp:
            if resp.status != 200:
                raise SyncError(f"The provider returned status {resp.status}")
            body = await resp.read()
        try:
            return await asyncio.to_thread(json.loads, body)
        except ValueError:
            raise SyncError("The provider's reply was not valid") from None

    async def load_account(self, agent=None):
        account = await self.api(agent=agent)
        info = account.get("user_info") if isinstance(account, dict) else None
        if not info or str(info.get("auth", 1)) == "0":
            raise SyncError("The provider rejected the username or password")
        self.account = account
        self.store.set("account", account)
        return account

    async def probe(self):
        """Why the provider cannot be reached, or None if it answers at all."""
        if not self.configured:
            return None
        try:
            async with self.session.get(
                self.base + "/", headers=self.headers(), allow_redirects=False,
                timeout=aiohttp.ClientTimeout(total=10),
            ):
                return None
        except TimeoutError:
            return "no reply"
        except aiohttp.ClientConnectorDNSError:
            return "address not found"
        except (aiohttp.ClientError, OSError) as exc:
            code = getattr(exc, "errno", None)
            return os.strerror(code) if code else type(exc).__name__

    # Scheduled refresh

    def wake(self):
        self._wake.set()

    async def run(self):
        if self.raw_guide.exists() and not self.listings.exists():
            # Saved by an earlier run, so it can be shown before the VPN is up.
            try:
                await self._index_guide()
            except SyncError as exc:
                log.error("Saved guide not usable: %s", exc)
        elif self.listings.exists():
            await self._match_extra()
        while True:
            self._wake.clear()
            delay = self.refresh
            if not self.configured:
                self.error = "Add your provider's details in the app's Configuration tab"
            elif self.tunnel.session is None:
                pass  # the tunnel wakes this loop when it connects
            else:
                self.syncing = True
                try:
                    await self._sync()
                except Exception as exc:
                    self.error = self._describe(exc)
                    log.error("Playlist refresh failed: %s", self.error)
                    delay = 300
                    if isinstance(exc, (aiohttp.ClientConnectionError, TimeoutError)):
                        # Get another PIA server; connecting wakes this loop.
                        self.tunnel.reconnect()
                self.syncing = False
            try:
                await asyncio.wait_for(self._wake.wait(), delay)
            except TimeoutError:
                pass

    def _describe(self, exc):
        if isinstance(exc, SyncError):
            return str(exc)
        if isinstance(exc, Unavailable):
            return "The tunnel is down"
        if isinstance(exc, (aiohttp.ClientConnectorError, TimeoutError)):
            return "The provider does not answer PIA. Another region may work"
        return self.redact(f"Could not reach the provider ({type(exc).__name__})")

    async def _sync(self):
        await self.load_account()
        categories = await self.api({"action": "get_live_categories"})
        streams = await self.api({"action": "get_live_streams"})
        self.store.sync(categories, streams)
        self.error = None
        log.info(
            "Playlist refreshed: %d channels, %d visible",
            len(self.store.present), len(self.store.visible()),
        )
        errors = []
        try:
            await self._download_guide()
        except Exception as exc:
            errors.append(self._describe(exc))
        if self.extra_url:
            try:
                await self._download_extra()
            except Exception as exc:
                reason = str(exc) if isinstance(exc, SyncError) else type(exc).__name__
                errors.append(f"The extra guide could not be fetched ({reason})")
        try:
            if self.raw_guide.exists() or self.raw_extra.exists():
                await self._index_guide()
        except Exception as exc:
            errors.append(self._describe(exc))
        self.guide_error = ". ".join(errors) or None
        if errors:
            log.error("Guide refresh failed: %s", self.guide_error)
        self.prebuild(0)

    # Guide

    async def _download_guide(self):
        partial = self.cache / "guide.part"
        async with self.session.get(
            self.base + "/xmltv.php",
            params={"username": self.username, "password": self.password},
            headers=self.headers(),
            timeout=aiohttp.ClientTimeout(total=1800, sock_connect=15, sock_read=120),
        ) as resp:
            if resp.status != 200:
                raise SyncError(f"The provider's guide returned status {resp.status}")
            with partial.open("wb") as out:
                async for chunk in resp.content.iter_chunked(1 << 18):
                    await asyncio.to_thread(out.write, chunk)
        if partial.stat().st_size < 20:
            raise SyncError("The provider's guide is empty")
        os.replace(partial, self.raw_guide)

    async def _download_extra(self):
        """A guide from elsewhere, for channels the provider has no listings for."""
        partial = self.cache / "extra.part"
        size = 0
        async with self.session.get(
            self.extra_url, headers={"User-Agent": "Mozilla/5.0"},
            timeout=aiohttp.ClientTimeout(total=600, sock_connect=15, sock_read=60),
        ) as resp:
            if resp.status != 200:
                raise SyncError(f"status {resp.status}")
            with partial.open("wb") as out:
                async for chunk in resp.content.iter_chunked(1 << 18):
                    size += len(chunk)
                    if size > EXTRA_LIMIT:
                        raise SyncError("too large")
                    await asyncio.to_thread(out.write, chunk)
        with partial.open("rb") as start:
            head = start.read(2)
        try:
            with (gzip.open if head == b"\x1f\x8b" else open)(partial, "rb") as start:
                head = start.read(4096)
        except (OSError, EOFError):
            head = b""
        if b"<tv" not in head:
            raise SyncError("not a TV guide")  # an error page, say: keep the last one
        os.replace(partial, self.raw_extra)

    async def _match_extra(self):
        """Pair channels that have no listings with the extra guide, by name."""
        if self.extra_url:
            await self._find_extra()
        else:
            self.store.extra_ids = {}
        if self.on_guide:
            await self.on_guide()

    async def _find_extra(self):
        groups = {
            gid for gid, g in self.store.groups.items()
            if not self.extra_groups or any(n in g["name"].casefold() for n in self.extra_groups)
        }
        channels = [c for c in self.store.present if c["group_id"] in groups]

        def work():
            listed, extra = guide_index.extra_channels(self.listings)
            wanted = {
                c["id"]: c["name"] for c in channels
                if str(c["raw"].get("epg_channel_id") or "").lower() not in listed
            }
            strip = len(guide_index.EXTRA)
            found = guide_match.match(wanted, [(gid[strip:], names) for gid, names in extra])
            return {cid: guide_index.EXTRA + gid for cid, gid in found.items()}, len(wanted)

        self.store.extra_ids, wanted = await asyncio.to_thread(work)
        log.info(
            "Extra guide: listings for %d of %d channels that had none",
            len(self.store.extra_ids), wanted,
        )

    async def _index_guide(self):
        """Prepare the listings for the guide page."""
        partial = self.cache / "listings.part"
        started = time.time()
        proc = await asyncio.create_subprocess_exec(
            sys.executable, str(Path(__file__).with_name("guide_index.py")),
            str(self.raw_guide), str(partial), str(self.raw_extra),
            stdout=asyncio.subprocess.PIPE, stderr=asyncio.subprocess.PIPE,
        )
        out, err = await proc.communicate()
        if proc.returncode:
            last = err.decode(errors="replace").strip().splitlines()[-1:]
            raise SyncError(last[0] if last else "The guide could not be read")
        os.replace(partial, self.listings)
        log.info(
            "Listings ready: %d programmes, %.1f seconds",
            json.loads(out), time.time() - started,
        )
        await self._match_extra()

    async def guide(self, base):
        """Path of the filtered guide, built again only if something changed."""
        sources = [p for p in (self.raw_guide, self.raw_extra) if p.exists()]
        if not sources:
            return None
        async with self._build_lock:
            ids = self.store.epg_ids()
            stamp = [p.stat().st_mtime_ns for p in sources]
            key = hashlib.sha1(
                json.dumps([ids, base, stamp, self.proxy_logos]).encode()
            ).hexdigest()[:16]
            target = self.cache / f"guide-{key}.xml.gz"
            if target.exists():
                return target
            started = time.time()
            partial = self.cache / "guide.build"
            proc = await asyncio.create_subprocess_exec(
                sys.executable, str(Path(__file__).with_name("epg_filter.py")),
                str(self.raw_guide), str(partial),
                stdin=asyncio.subprocess.PIPE, stdout=asyncio.subprocess.PIPE,
                stderr=asyncio.subprocess.PIPE,
            )
            settings = {
                "ids": ids, "base": base, "secret": self.secret,
                "proxy_logos": self.proxy_logos, "extra": str(self.raw_extra),
            }
            out, err = await proc.communicate(json.dumps(settings).encode())
            if proc.returncode:
                last = err.decode(errors="replace").strip().splitlines()[-1:]
                self.guide_error = last[0] if last else "The guide could not be read"
                log.error("Guide filter failed: %s", self.guide_error)
                return None
            result = json.loads(out)
            # Cleared by the next refresh, so a failed download stays reported.
            self.guide_error = result.pop("warning") or self.guide_error
            self.guide_counts = result
            os.replace(partial, target)
            log.info(
                "Guide ready: %d channels, %d programmes, %.1f seconds",
                result["channel"], result["programme"], time.time() - started,
            )
            for old in sorted(
                self.cache.glob("guide-*.xml.gz"), key=lambda p: p.stat().st_mtime
            )[:-2]:
                old.unlink()
            return target

    def prebuild(self, delay=15):
        """Get the guide ready before the player asks, once changes settle."""
        if self._prebuild_task:
            self._prebuild_task.cancel()
        self._prebuild_task = asyncio.create_task(self._prebuild(delay))

    async def _prebuild(self, delay):
        await asyncio.sleep(delay)
        base = self.store.get("client_base")
        if base:
            # Shielded: cancelling mid-build would leave the process running.
            await asyncio.shield(self.guide(base))
