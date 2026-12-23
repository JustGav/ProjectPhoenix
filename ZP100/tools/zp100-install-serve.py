#!/usr/bin/env python3
"""Serve the ZP100 NAND installer payload over HTTP."""
from __future__ import annotations

import argparse
import hashlib
import os
import re
import secrets
import shutil
import struct
import sys
import zlib
import tempfile
import threading
import time
from http.server import BaseHTTPRequestHandler, SimpleHTTPRequestHandler, ThreadingHTTPServer
from pathlib import Path
from urllib.parse import parse_qs, urlsplit

DEFAULT_PAYLOAD = Path("/home/gavan/zp100-br-out-uart/uart")
DEFAULT_LAYOUT = Path(__file__).resolve().parent / "zp100-layout.conf"
DEFAULT_PROFILE = "spare_p1"
KERNEL_NAME = "zp100-uart-kernel.bin"
ROOT_NAME = "zp100-uart-rootfs.bin"
# install0 image for the RECOVERY partition (section 1). It must carry its network
# config (emu/stage0-config.py patch ...), since nobody can give it one when it boots.
RECOVERY_NAME = "zp100-recovery.bin"
RECOVERY_MAX = 4 * 16384 - 512
STAGE0_CFG_MAGIC = 0x5A503030
MANIFEST_NAME = "manifest.txt"
PLAN_NAME = "partition-plan.txt"
READY_NAME = "ready.txt"
ALLOWED = {KERNEL_NAME, ROOT_NAME, RECOVERY_NAME, MANIFEST_NAME, PLAN_NAME, READY_NAME}
PAGE_SIZE = 512
STAGE2_BIN = "stage2.bin"
STAGE2_MANIFEST = "stage2.manifest"
DEFAULT_UPLOAD_DIR = Path(__file__).resolve().parents[1] / "backups" / "firmware" / "zp100"
DEFAULT_CONTROL_PORT = 8081
CONTROL_HOST = "127.0.0.1"
UPLOAD_NAME_RE = re.compile(r"^[a-z0-9][a-z0-9.-]*$")
KEY_RE = re.compile(r"^[A-Za-z0-9_]+$")
SHA256_RE = re.compile(r"^[0-9a-fA-F]{64}$")
ACTIONS = {"nand-id", "bad-blocks", "read-table", "dump", "verify", "repartition", "write-image", "reboot"}
WRITE_ACTIONS = {"repartition", "write-image"}
WRITE_CONFIRM = "WRITE-NAND"
UPLOAD_CHUNK = 1 << 20
STAGE1_BLOCK = 16896
STAGE1_BLOCKS = 2048
STAGE1_RAW = 34603008
STAGE1_CHUNK_BLOCKS = 62
STAGE1_CHUNKS = 34
STAGE1_FULL_CHUNK = STAGE1_BLOCK * STAGE1_CHUNK_BLOCKS
STAGE1_LAST_BLOCKS = STAGE1_BLOCKS - (STAGE1_CHUNKS - 1) * STAGE1_CHUNK_BLOCKS
STAGE1_LAST_CHUNK = STAGE1_BLOCK * STAGE1_LAST_BLOCKS
STAGE1_MAP_BYTES = 8
STAGE1_SESSION_RE = re.compile(r"^[a-z0-9]{1,16}$")
STAGE1_DIR_RE = re.compile(r"^\.stage1-([a-z0-9]{1,16})$")


def sha256_file(path: Path) -> str:
    h = hashlib.sha256()
    with path.open("rb") as fp:
        for chunk in iter(lambda: fp.read(1 << 20), b""):
            h.update(chunk)
    return h.hexdigest()


def parse_layout(layout_conf: Path, profile: str) -> dict[str, object]:
    if not layout_conf.is_file():
        raise SystemExit(f"missing {layout_conf}")
    section = None
    found_profile = False
    global_vals: dict[str, str] = {}
    profile_vals: dict[str, str] = {}
    parts: list[str] = []
    with layout_conf.open(encoding="utf-8") as fp:
        for raw in fp:
            line = raw.split("#", 1)[0].strip()
            if not line:
                continue
            if line.startswith("[") and line.endswith("]"):
                section = line[1:-1].strip()
                if section == profile:
                    found_profile = True
                continue
            if "=" not in line or section is None:
                continue
            key, value = line.split("=", 1)
            key = key.strip()
            value = value.strip()
            if section == "global":
                global_vals[key] = value
            elif section == profile:
                if key == "part":
                    parts.append(value)
                else:
                    profile_vals[key] = value
    if not found_profile or not parts:
        raise SystemExit(f"missing {profile}")
    needed_global = ("pt_magic", "ptf_rel")
    needed_profile = ("section0", "section1", "kernel_slot_bytes", "root_slot_bytes")
    missing = [name for name in needed_global if name not in global_vals]
    missing.extend(name for name in needed_profile if name not in profile_vals)
    if missing:
        raise SystemExit("missing " + ", ".join(missing))
    return {
        "pt_magic": global_vals["pt_magic"],
        "ptf_rel": global_vals["ptf_rel"],
        "parts": parts,
        "section0": profile_vals["section0"],
        "section1": profile_vals["section1"],
        "kernel_slot_bytes": int(profile_vals["kernel_slot_bytes"]),
        "root_slot_bytes": int(profile_vals["root_slot_bytes"]),
        "confirm": profile_vals.get("confirm", ""),
        "badblocks": profile_vals.get("badblocks", ""),
    }


def layout_has_recovery(layout: dict[str, object]) -> bool:
    return any(str(p).split(",")[1:2] == ["RECOVERY"] for p in layout["parts"])  # type: ignore[union-attr]


def check_recovery_image(path: Path) -> None:
    """Refuse a RECOVERY image that could not fetch anything when Rincon boots it."""
    data = path.read_bytes()
    if not 0x44 <= len(data) <= RECOVERY_MAX:
        raise SystemExit(f"{path}: {len(data)} bytes, RECOVERY holds 68..{RECOVERY_MAX}")
    magic, _version, length = struct.unpack_from("<IHH", data, 0x04)
    crc = struct.unpack_from("<I", data, 0x40)[0]
    if magic != STAGE0_CFG_MAGIC or length != 64 or zlib.crc32(data[0x04:0x40]) != crc:
        raise SystemExit(f"{path}: no valid install0 config block")
    host = data[0x0C:0x10]
    port = struct.unpack_from(">H", data, 0x10)[0]
    flags = struct.unpack_from("<H", data, 0x12)[0]
    if host == b"\0\0\0\0" or port == 0 or not flags & 1:
        raise SystemExit(f"{path}: install0 config needs a host and a static address "
                         "(emu/stage0-config.py patch ... --static-ip ...)")


def require_payload_bins(payload_dir: Path) -> tuple[Path, Path]:
    kernel = payload_dir / KERNEL_NAME
    rootfs = payload_dir / ROOT_NAME
    missing = [str(p) for p in (kernel, rootfs) if not p.is_file()]
    if missing:
        raise SystemExit("missing " + ", ".join(missing))
    return kernel, rootfs


def write_partition_plan(payload_dir: Path, layout_conf: Path, profile: str) -> Path:
    layout = parse_layout(layout_conf, profile)
    kernel_slot = int(layout["kernel_slot_bytes"])
    root_slot = int(layout["root_slot_bytes"])
    lines = [
        f"layout={profile}",
        f"pt_magic={layout['pt_magic']}",
        f"ptf_rel={layout['ptf_rel']}",
    ]
    for part in layout["parts"]:
        lines.append(f"part={part}")
    lines.extend(
        [
            f"section0={layout['section0']}",
            f"section1={layout['section1']}",
            f"kernel_slot_bytes={kernel_slot}",
            f"root_slot_bytes={root_slot}",
            f"kernel_usable={kernel_slot - PAGE_SIZE}",
            f"root_usable={root_slot - PAGE_SIZE}",
        ]
    )
    dest = payload_dir / PLAN_NAME
    dest.write_text("\n".join(lines) + "\n", encoding="utf-8", newline="\n")
    return dest


def write_manifest(
    payload_dir: Path, profile: str, layout: dict[str, object] | None = None, keep_settings: bool = False
) -> Path:
    kernel, rootfs = require_payload_bins(payload_dir)
    plan = payload_dir / PLAN_NAME
    if not plan.is_file():
        raise SystemExit(f"missing {plan}")
    text = (
        f"layout={profile}\n"
        f"kernel_len={kernel.stat().st_size}\n"
        f"kernel_sha256={sha256_file(kernel)}\n"
        f"root_len={rootfs.stat().st_size}\n"
        f"root_sha256={sha256_file(rootfs)}\n"
    )
    if layout and layout_has_recovery(layout):
        recovery = payload_dir / RECOVERY_NAME
        if not recovery.is_file():
            raise SystemExit(f"missing {recovery} (patched install0 image for RECOVERY)")
        check_recovery_image(recovery)
        text += f"recovery_len={recovery.stat().st_size}\nrecovery_sha256={sha256_file(recovery)}\n"
    text += f"partition_plan_sha256={sha256_file(plan)}\n"
    if keep_settings:
        # Keep JFFS (settings) and APPS; install0 refuses this if the table would change.
        text += "keep_settings=1\n"
    if layout:
        confirm = str(layout.get("confirm") or "")
        badblocks = str(layout.get("badblocks") or "")
        if confirm:
            text += f"confirm={confirm}\n"
        if badblocks:
            text += f"badblocks={badblocks}\n"
    dest = payload_dir / MANIFEST_NAME
    dest.write_text(text, encoding="utf-8", newline="\n")
    return dest


def prepare_payload(payload_dir: Path, layout_conf: Path, profile: str, keep_settings: bool = False) -> None:
    require_payload_bins(payload_dir)
    layout = parse_layout(layout_conf, profile)
    write_partition_plan(payload_dir, layout_conf, profile)
    write_manifest(payload_dir, profile, layout, keep_settings)


def parse_kv(path: Path) -> dict[str, str]:
    values: dict[str, str] = {}
    for line in path.read_text(encoding="utf-8").splitlines():
        if "=" not in line:
            continue
        key, value = line.split("=", 1)
        values[key] = value
    return values


def payload_ready(payload_dir: Path) -> bool:
    kernel = payload_dir / KERNEL_NAME
    rootfs = payload_dir / ROOT_NAME
    manifest = payload_dir / MANIFEST_NAME
    plan = payload_dir / PLAN_NAME
    if not all(path.is_file() for path in (kernel, rootfs, manifest, plan)):
        return False
    fields = parse_kv(manifest)
    try:
        if "recovery_len" in fields:
            recovery = payload_dir / RECOVERY_NAME
            if not recovery.is_file() or int(fields["recovery_len"]) != recovery.stat().st_size \
                    or fields.get("recovery_sha256") != sha256_file(recovery):
                return False
        return (
            int(fields["kernel_len"]) == kernel.stat().st_size
            and int(fields["root_len"]) == rootfs.stat().st_size
            and fields["kernel_sha256"] == sha256_file(kernel)
            and fields["root_sha256"] == sha256_file(rootfs)
            and fields["partition_plan_sha256"] == sha256_file(plan)
        )
    except (KeyError, ValueError):
        return False


class JobQueue:
    """Job queue shared by the device and control listeners."""

    def __init__(self) -> None:
        self._lock = threading.Lock()
        self._next_id = 1
        self._jobs: dict[int, dict[str, object]] = {}

    def add(self, action: str, fields: list[tuple[str, str]]) -> int:
        with self._lock:
            job_id = self._next_id
            self._next_id += 1
            self._jobs[job_id] = {
                "action": action,
                "fields": fields,
                "state": "queued",
                "result": None,
            }
            return job_id

    def next_line(self) -> str | None:
        with self._lock:
            for job_id in sorted(self._jobs):
                job = self._jobs[job_id]
                if job["state"] == "queued":
                    parts = [f"id={job_id}", f"action={job['action']}"]
                    parts.extend(f"{k}={v}" for k, v in job["fields"])  # type: ignore[union-attr]
                    return " ".join(parts)
        return None

    def post_result(self, job_id: int, body: str) -> bool:
        """Store the first result. Returns False for an unknown id."""
        with self._lock:
            job = self._jobs.get(job_id)
            if job is None:
                return False
            if job["state"] == "queued":
                job["state"] = "done"
                job["result"] = body
            return True

    def status_lines(self) -> list[str]:
        with self._lock:
            return [
                f"id={job_id} action={job['action']} state={job['state']}"
                for job_id, job in sorted(self._jobs.items())
            ]

    def result(self, job_id: int) -> str | None:
        with self._lock:
            job = self._jobs.get(job_id)
            if job is None:
                return None
            return job["result"]  # type: ignore[return-value]

    def cancel(self, job_id: int) -> int:
        """Returns an HTTP status: 200, 404 (unknown) or 409 (already done)."""
        with self._lock:
            job = self._jobs.get(job_id)
            if job is None:
                return 404
            if job["state"] == "done":
                return 409
            job["state"] = "cancelled"
            return 200


def parse_queue_body(body: str) -> tuple[str, list[tuple[str, str]]]:
    """Parse `action=A k=v ...`; raises ValueError with a reason on bad input."""
    text = body.strip()
    if not text or "\n" in text or "\r" in text:
        raise ValueError("body must be one line")
    pairs: list[tuple[str, str]] = []
    for token in text.split():
        if "=" not in token:
            raise ValueError(f"malformed field {token!r}")
        key, value = token.split("=", 1)
        if not KEY_RE.match(key):
            raise ValueError(f"bad key {key!r}")
        if any(key == k for k, _ in pairs):
            raise ValueError(f"duplicate key {key!r}")
        pairs.append((key, value))
    if pairs[0][0] != "action":
        raise ValueError("action must be first")
    keys = dict(pairs)
    if "id" in keys:
        raise ValueError("id is assigned by the server")
    action = keys["action"]
    if action not in ACTIONS:
        raise ValueError(f"unknown action {action!r}")
    if action in WRITE_ACTIONS:
        if keys.get("confirm") != WRITE_CONFIRM:
            raise ValueError(f"write action needs confirm={WRITE_CONFIRM}")
        if not keys.get("badblocks"):
            raise ValueError("write action needs badblocks=")
        if not SHA256_RE.match(keys.get("dump_sha256", "")):
            raise ValueError("write action needs dump_sha256= (64 hex)")
    return action, pairs[1:]


def query_int(query: dict[str, list[str]], key: str) -> int | None:
    values = query.get(key)
    if not values or not re.fullmatch(r"[0-9]+", values[0]):
        return None
    return int(values[0])


class TextHandlerMixin:
    def send_text(self, code: int, text: str) -> None:
        body = text.encode("utf-8")
        self.send_response(code)  # type: ignore[attr-defined]
        self.send_header("Content-Type", "text/plain")  # type: ignore[attr-defined]
        self.send_header("Content-Length", str(len(body)))  # type: ignore[attr-defined]
        self.end_headers()  # type: ignore[attr-defined]
        self.wfile.write(body)  # type: ignore[attr-defined]

    def read_body(self) -> bytes:
        length = int(self.headers.get("Content-Length") or 0)  # type: ignore[attr-defined]
        return self.rfile.read(length) if length > 0 else b""  # type: ignore[attr-defined]


class ControlHandler(TextHandlerMixin, BaseHTTPRequestHandler):
    queue: JobQueue

    def do_GET(self) -> None:
        url = urlsplit(self.path)
        query = parse_qs(url.query)
        if url.path == "/control/status":
            lines = self.queue.status_lines()
            self.send_text(200, "".join(line + "\n" for line in lines))
        elif url.path == "/control/result":
            job_id = query_int(query, "id")
            result = self.queue.result(job_id) if job_id is not None else None
            if result is None:
                self.send_error(404, "no result")
            else:
                self.send_text(200, result)
        else:
            self.send_error(404)

    def do_POST(self) -> None:
        url = urlsplit(self.path)
        query = parse_qs(url.query)
        if url.path == "/control/queue":
            body = self.read_body().decode("utf-8", errors="replace")
            try:
                action, fields = parse_queue_body(body)
            except ValueError as exc:
                self.send_error(400, str(exc))
                return
            self.send_text(200, f"id={self.queue.add(action, fields)}\n")
        elif url.path == "/control/cancel":
            job_id = query_int(query, "id")
            code = self.queue.cancel(job_id) if job_id is not None else 404
            if code == 200:
                self.send_text(200, "cancelled\n")
            else:
                self.send_error(code)
        else:
            self.send_error(404)

    def log_message(self, fmt: str, *args) -> None:
        sys.stderr.write("control %s - %s\n" % (self.address_string(), fmt % args))


class PayloadHandler(TextHandlerMixin, SimpleHTTPRequestHandler):
    payload_dir: Path
    stage2: Path | None = None
    queue: JobQueue
    upload_dir: Path
    stage1_lock: threading.Lock

    def translate_path(self, path: str) -> str:
        name = path.split("?", 1)[0].lstrip("/")
        if name not in ALLOWED:
            return str(self.payload_dir / ".missing")
        return str(self.payload_dir / name)

    def do_GET(self) -> None:
        name = self.path.split("?", 1)[0].lstrip("/")
        if name == READY_NAME:
            if payload_ready(self.payload_dir):
                body = b"ready\n"
                self.send_response(200)
                self.send_header("Content-Type", "text/plain")
                self.send_header("Content-Length", str(len(body)))
                self.end_headers()
                self.wfile.write(body)
            else:
                self.send_error(503, "not ready")
            return
        if name in (STAGE2_BIN, STAGE2_MANIFEST):
            self.serve_stage2(name)
            return
        if name == "job":
            line = self.queue.next_line()
            self.send_text(200, "none\n" if line is None else line + "\n")
            return
        super().do_GET()

    def serve_stage2(self, name: str) -> None:
        if self.stage2 is None or not self.stage2.is_file():
            self.send_error(404)
            return
        if name == STAGE2_BIN:
            data = self.stage2.read_bytes()
            self.send_response(200)
            self.send_header("Content-Type", "application/octet-stream")
            self.send_header("Content-Length", str(len(data)))
            self.end_headers()
            self.wfile.write(data)
            return
        data = self.stage2.read_bytes()
        digest = hashlib.sha256(data).hexdigest()
        self.send_text(200, f"size={len(data)}\nsha256={digest}\n")

    def do_POST(self) -> None:
        url = urlsplit(self.path)
        query = parse_qs(url.query)
        if url.path == "/result":
            self.handle_result(query)
        elif url.path == "/upload":
            self.handle_upload(query)
        elif url.path == "/stage1/begin":
            self.handle_stage1_begin(query)
        elif url.path == "/stage1/status":
            self.handle_stage1_status(query)
        elif url.path == "/stage1/chunk":
            self.handle_stage1_chunk(query)
        elif url.path == "/stage1/finish":
            self.handle_stage1_finish(query)
        else:
            self.send_error(404)

    def handle_result(self, query: dict[str, list[str]]) -> None:
        job_id = query_int(query, "id")
        body = self.read_body().decode("utf-8", errors="replace")
        if job_id is None or not self.queue.post_result(job_id, body):
            self.send_error(404, "unknown id")
            return
        first = body.splitlines()[0] if body.strip() else ""
        print(f"result id={job_id} {first}", flush=True)
        self.send_text(200, "ok\n")

    def handle_upload(self, query: dict[str, list[str]]) -> None:
        job_id = query_int(query, "id")
        name = (query.get("name") or [""])[0]
        if job_id is None or not UPLOAD_NAME_RE.match(name) or ".." in name:
            self.send_error(400, "bad id or name")
            return
        raw_length = self.headers.get("Content-Length")
        if raw_length is None:
            self.send_error(411)
            return
        if not re.fullmatch(r"[0-9]+", raw_length.strip()):
            self.send_error(400, "bad Content-Length")
            return
        length = int(raw_length)
        self.upload_dir.mkdir(parents=True, exist_ok=True)
        dest = self.upload_dir / name
        if dest.exists():
            self.close_connection = True
            self.send_error(409, "exists")
            return
        fd, tmp_name = tempfile.mkstemp(prefix=".upload-", dir=self.upload_dir)
        h = hashlib.sha256()
        received = 0
        try:
            with os.fdopen(fd, "wb") as fp:
                while received < length:
                    chunk = self.rfile.read(min(UPLOAD_CHUNK, length - received))
                    if not chunk:
                        break
                    fp.write(chunk)
                    h.update(chunk)
                    received += len(chunk)
            if received != length:
                self.close_connection = True
                self.send_error(400, "short body")
                return
            try:
                os.link(tmp_name, dest)  # fails if dest appeared meanwhile
            except FileExistsError:
                self.send_error(409, "exists")
                return
        finally:
            os.unlink(tmp_name)
        digest = h.hexdigest()
        print(f"upload id={job_id} name={name} bytes={received} sha256={digest}", flush=True)
        self.send_text(200, f"ok sha256={digest}\n")

    def stage1_chunk_blocks(self, n: int) -> int:
        return STAGE1_LAST_BLOCKS if n == STAGE1_CHUNKS - 1 else STAGE1_CHUNK_BLOCKS

    def stage1_chunk_size(self, n: int) -> int:
        return STAGE1_BLOCK * self.stage1_chunk_blocks(n)

    def stage1_block_complete(self, image_dir: Path, n: int) -> bool:
        path = image_dir / f"block-{n:04d}"
        try:
            return path.is_file() and path.stat().st_size == STAGE1_BLOCK
        except OSError:
            return False

    def stage1_chunk_complete(self, image_dir: Path, n: int) -> bool:
        path = image_dir / f"chunk-{n:02d}"
        try:
            return path.is_file() and path.stat().st_size == self.stage1_chunk_size(n)
        except OSError:
            return False

    def stage1_pack_blocks(self, image_dir: Path) -> None:
        for chunk in range(STAGE1_CHUNKS):
            if self.stage1_chunk_complete(image_dir, chunk):
                continue
            first = chunk * STAGE1_CHUNK_BLOCKS
            count = self.stage1_chunk_blocks(chunk)
            if any(not self.stage1_block_complete(image_dir, first + i) for i in range(count)):
                continue
            dest = image_dir / f"chunk-{chunk:02d}"
            fd, tmp_name = tempfile.mkstemp(prefix=f".chunk-{chunk:02d}-", dir=image_dir)
            try:
                with os.fdopen(fd, "wb") as fp:
                    for i in range(count):
                        fp.write((image_dir / f"block-{first + i:04d}").read_bytes())
                    fp.flush()
                    os.fsync(fp.fileno())
                os.replace(tmp_name, dest)
            finally:
                if os.path.exists(tmp_name):
                    os.unlink(tmp_name)

    def stage1_sessions(self) -> list[tuple[str, Path, float]]:
        found: list[tuple[str, Path, float]] = []
        try:
            entries = list(self.upload_dir.iterdir())
        except OSError:
            return found
        for path in entries:
            match = STAGE1_DIR_RE.match(path.name)
            if match is None or not path.is_dir():
                continue
            try:
                mtime = path.stat().st_mtime
            except OSError:
                continue
            found.append((match.group(1), path, mtime))
        found.sort(key=lambda item: item[2], reverse=True)
        return found

    def stage1_open(self, requested: str) -> tuple[str, Path]:
        self.upload_dir.mkdir(parents=True, exist_ok=True)
        if STAGE1_SESSION_RE.match(requested):
            path = self.upload_dir / f".stage1-{requested}"
            if path.is_dir():
                self.stage1_pack_blocks(path)
                return requested, path
        sessions = self.stage1_sessions()
        if sessions:
            session_id, path, _ = sessions[0]
            self.stage1_pack_blocks(path)
            return session_id, path
        while True:
            session_id = secrets.token_hex(4)
            path = self.upload_dir / f".stage1-{session_id}"
            if path.exists():
                continue
            path.mkdir(parents=True)
            return session_id, path

    def stage1_status_text(self, session_id: str, image_dir: Path) -> str:
        bits = bytearray(STAGE1_MAP_BYTES)
        have = 0
        for n in range(STAGE1_CHUNKS):
            if self.stage1_chunk_complete(image_dir, n):
                bits[n >> 3] |= 1 << (n & 7)
                have += 1
        return f"session={session_id}\nhave={have}\n{bits.hex()}\n"

    def handle_stage1_begin(self, query: dict[str, list[str]]) -> None:
        self.read_body()
        requested = (query.get("session") or [""])[0]
        with self.stage1_lock:
            session_id, image_dir = self.stage1_open(requested)
            text = self.stage1_status_text(session_id, image_dir)
        self.send_text(200, text)

    def handle_stage1_status(self, query: dict[str, list[str]]) -> None:
        self.read_body()
        session = (query.get("session") or [""])[0]
        with self.stage1_lock:
            if not STAGE1_SESSION_RE.match(session):
                self.send_error(400, "bad session")
                return
            image_dir = self.upload_dir / f".stage1-{session}"
            if not image_dir.is_dir():
                self.send_error(404, "unknown session")
                return
            self.stage1_pack_blocks(image_dir)
            text = self.stage1_status_text(session, image_dir)
        self.send_text(200, text)

    def handle_stage1_chunk(self, query: dict[str, list[str]]) -> None:
        session = (query.get("session") or [""])[0]
        chunk = query_int(query, "chunk")
        body = self.read_body()
        with self.stage1_lock:
            if not STAGE1_SESSION_RE.match(session):
                self.send_error(400, "bad session")
                return
            image_dir = self.upload_dir / f".stage1-{session}"
            if not image_dir.is_dir():
                self.send_error(404, "unknown session")
                return
            if chunk is None or chunk < 0 or chunk >= STAGE1_CHUNKS or len(body) != self.stage1_chunk_size(chunk):
                self.send_error(400, "bad chunk")
                return
            dest = image_dir / f"chunk-{chunk:02d}"
            if self.stage1_chunk_complete(image_dir, chunk):
                if dest.read_bytes() == body:
                    self.send_text(200, "ok\n")
                else:
                    self.send_error(409, "chunk differs")
                return
            fd, tmp_name = tempfile.mkstemp(prefix=f".chunk-{chunk:02d}-", dir=image_dir)
            try:
                with os.fdopen(fd, "wb") as fp:
                    fp.write(body)
                    fp.flush()
                    os.fsync(fp.fileno())
                os.replace(tmp_name, dest)
            finally:
                if os.path.exists(tmp_name):
                    os.unlink(tmp_name)
        self.send_text(200, "ok\n")

    def stage1_dest_name(self) -> str:
        stamp = time.strftime("%Y%m%d-%H%M%S")
        name = f"stage1-{stamp}"
        dest = self.upload_dir / name
        suffix = 2
        while dest.exists():
            name = f"stage1-{stamp}-{suffix}"
            dest = self.upload_dir / name
            suffix += 1
        return name

    def handle_stage1_finish(self, query: dict[str, list[str]]) -> None:
        self.read_body()
        session = (query.get("session") or [""])[0]
        if not STAGE1_SESSION_RE.match(session):
            self.send_error(400, "bad session")
            return
        with self.stage1_lock:
            image_dir = self.upload_dir / f".stage1-{session}"
            if not image_dir.is_dir():
                self.send_error(404, "unknown session")
                return
            self.stage1_pack_blocks(image_dir)
            for n in range(STAGE1_CHUNKS):
                if not self.stage1_chunk_complete(image_dir, n):
                    self.send_error(400, "incomplete")
                    return
            self.upload_dir.mkdir(parents=True, exist_ok=True)
            fd, tmp_name = tempfile.mkstemp(prefix=".stage1-", dir=self.upload_dir)
            h = hashlib.sha256()
            size = 0
            try:
                with os.fdopen(fd, "wb") as fp:
                    for n in range(STAGE1_CHUNKS):
                        data = (image_dir / f"chunk-{n:02d}").read_bytes()
                        fp.write(data)
                        h.update(data)
                        size += len(data)
                if size != STAGE1_RAW:
                    self.send_error(500, "bad size")
                    return
                while True:
                    name = self.stage1_dest_name()
                    dest = self.upload_dir / name
                    try:
                        os.link(tmp_name, dest)
                        break
                    except FileExistsError:
                        continue
            finally:
                if os.path.exists(tmp_name):
                    os.unlink(tmp_name)
            digest = h.hexdigest()
            shutil.rmtree(image_dir)
        print(f"stage1 saved {name} session={session} bytes=34603008 sha256={digest}", flush=True)
        self.send_text(200, f"ok sha256={digest}\n")

    def log_message(self, fmt: str, *args) -> None:
        sys.stderr.write("%s - %s\n" % (self.address_string(), fmt % args))


def serve(
    payload_dir: Path,
    host: str,
    port: int,
    layout_conf: Path = DEFAULT_LAYOUT,
    profile: str = DEFAULT_PROFILE,
    stage2: Path | None = None,
    control_port: int = DEFAULT_CONTROL_PORT,
    upload_dir: Path = DEFAULT_UPLOAD_DIR,
    keep_settings: bool = False,
) -> None:
    if stage2 is not None and not stage2.is_file():
        raise SystemExit(f"missing {stage2}")
    prepare_payload(payload_dir, layout_conf, profile, keep_settings)
    queue = JobQueue()
    handler = type(
        "Handler",
        (PayloadHandler,),
        {
            "payload_dir": payload_dir,
            "stage2": stage2,
            "queue": queue,
            "upload_dir": upload_dir,
            "stage1_lock": threading.Lock(),
        },
    )
    control_handler = type("Control", (ControlHandler,), {"queue": queue})
    httpd = ThreadingHTTPServer((host, port), handler)
    control = ThreadingHTTPServer((CONTROL_HOST, control_port), control_handler)
    control.daemon_threads = True
    threading.Thread(target=control.serve_forever, daemon=True).start()
    print(f"http://{host}:{httpd.server_address[1]}/", flush=True)
    print(f"control http://{CONTROL_HOST}:{control.server_address[1]}/", flush=True)
    httpd.serve_forever()


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--payload", default=str(DEFAULT_PAYLOAD))
    ap.add_argument("--layout", default=str(DEFAULT_LAYOUT))
    ap.add_argument("--profile", default=DEFAULT_PROFILE)
    ap.add_argument("--bind", default="0.0.0.0")
    ap.add_argument("--port", type=int, default=8080)
    ap.add_argument("--write-manifest", action="store_true")
    ap.add_argument("--stage2", help="second-stage installer RAM image to serve as /stage2.bin")
    ap.add_argument("--control-port", type=int, default=DEFAULT_CONTROL_PORT)
    ap.add_argument("--upload-dir", default=str(DEFAULT_UPLOAD_DIR))
    ap.add_argument("--keep-settings", action="store_true",
                    help="tell install0 to keep JFFS (settings) and APPS; only for the same layout")
    args = ap.parse_args()
    payload = Path(args.payload)
    layout = Path(args.layout)
    if args.write_manifest:
        prepare_payload(payload, layout, args.profile, args.keep_settings)
        return 0
    stage2 = Path(args.stage2) if args.stage2 else None
    serve(
        payload,
        args.bind,
        args.port,
        layout,
        args.profile,
        stage2,
        args.control_port,
        Path(args.upload_dir),
        args.keep_settings,
    )
    return 0


if __name__ == "__main__":
    sys.exit(main())
