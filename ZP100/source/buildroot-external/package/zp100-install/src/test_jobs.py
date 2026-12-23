#!/usr/bin/env python3
"""Host tests for zp100-install --jobs against a mock NAND and an in-process job server."""
from __future__ import annotations

import hashlib
import http.server
import struct
import subprocess
import tempfile
import threading
import unittest
import zlib
from pathlib import Path
from urllib.parse import parse_qs, urlparse

SRC = Path(__file__).resolve().parent
BIN = SRC / "zp100-install"
NAND_BYTES = 34603008
RAW = 528
BLOCK_RAW = 32 * RAW
HANDOFF_MAGIC = 0x5A504831
HANDOFF_URL_MAX = 128
PT_MAGIC = 0x653503E4
RUN_TIMEOUT = 120

KERNEL = b"K" * 1024
ROOTFS = b"R" * 2048
PLAN = (
    "layout=spare_p1\n"
    "pt_magic=0x653503e4\n"
    "ptf_rel=1\n"
    "part=0,DIAGS,1,0,16\n"
    "part=1,KERNEL0,16,16,128\n"
    "part=2,ROOT0,17,144,320\n"
    "part=3,JFFS,64,464,1101\n"
    "part=4,KERNEL1,16,1565,128\n"
    "part=5,ROOT1,17,1693,320\n"
    "section0=1,2\n"
    "section1=4,5\n"
    "kernel_slot_bytes=2097152\n"
    "root_slot_bytes=5242880\n"
    "kernel_usable=2096640\n"
    "root_usable=5242368\n"
)
SPARE_P1_PARTS = [
    "1,0,16",
    "16,16,128",
    "17,144,320",
    "64,464,1101",
    "16,1565,128",
    "17,1693,320",
]


def make_payload(payload: Path) -> None:
    payload.mkdir()
    (payload / "zp100-uart-kernel.bin").write_bytes(KERNEL)
    (payload / "zp100-uart-rootfs.bin").write_bytes(ROOTFS)
    (payload / "partition-plan.txt").write_text(PLAN, encoding="utf-8")
    (payload / "manifest.txt").write_text(
        "layout=spare_p1\n"
        f"kernel_len={len(KERNEL)}\n"
        f"kernel_sha256={hashlib.sha256(KERNEL).hexdigest()}\n"
        f"root_len={len(ROOTFS)}\n"
        f"root_sha256={hashlib.sha256(ROOTFS).hexdigest()}\n"
        f"partition_plan_sha256={hashlib.sha256(PLAN.encode('utf-8')).hexdigest()}\n",
        encoding="utf-8",
    )
    (payload / "ready.txt").write_bytes(b"ready\n")


def make_nand(path: Path) -> None:
    nand = bytearray(b"\xff" * NAND_BYTES)
    nand[0:4] = (0xCE10E47D).to_bytes(4, "little")
    nand[123 * BLOCK_RAW + 512 + 5] = 0x00
    path.write_bytes(nand)


def make_handoff(url: str, crc: int | None = None) -> bytes:
    raw = url.encode("ascii")
    if crc is None:
        crc = zlib.crc32(raw) & 0xFFFFFFFF
    blob = struct.pack(f"<II4sI{HANDOFF_URL_MAX}s", HANDOFF_MAGIC, len(raw), bytes([127, 0, 0, 1]), crc, raw)
    assert len(blob) == 16 + HANDOFF_URL_MAX
    return blob


def lines(body: bytes) -> list[tuple[str, str]]:
    out = []
    for line in body.decode("utf-8").splitlines():
        key, _, val = line.partition("=")
        out.append((key, val))
    return out


def field(body: bytes, key: str) -> str | None:
    for k, v in lines(body):
        if k == key:
            return v
    return None


class JobServer:
    def __init__(self, payload: Path, jobs: list[str], not_ready: int = 0) -> None:
        self.payload = payload
        self.jobs = list(jobs)
        self.not_ready = not_ready
        self.results: list[tuple[int, bytes]] = []
        self.uploads: list[tuple[int, str, bytes]] = []
        self.ready_gets = 0
        self.job_gets = 0
        server = self

        class Handler(http.server.BaseHTTPRequestHandler):
            def log_message(self, fmt, *args):
                pass

            def reply(self, code: int, body: bytes) -> None:
                self.send_response(code)
                self.send_header("Content-Length", str(len(body)))
                self.end_headers()
                self.wfile.write(body)

            def do_GET(self):
                path = urlparse(self.path).path
                if path == "/job":
                    server.job_gets += 1
                    body = server.jobs.pop(0) + "\n" if server.jobs else "none\n"
                    self.reply(200, body.encode("utf-8"))
                    return
                if path == "/ready.txt":
                    server.ready_gets += 1
                    if server.ready_gets <= server.not_ready:
                        self.reply(200, b"not-ready\n")
                        return
                name = path.lstrip("/")
                f = server.payload / name
                if "/" in name or not f.is_file():
                    self.reply(404, b"missing\n")
                    return
                self.reply(200, f.read_bytes())

            def do_POST(self):
                url = urlparse(self.path)
                qs = parse_qs(url.query)
                length = int(self.headers.get("Content-Length", "0"))
                chunks = []
                remaining = length
                while remaining > 0:
                    chunk = self.rfile.read(min(remaining, 1 << 20))
                    if not chunk:
                        break
                    chunks.append(chunk)
                    remaining -= len(chunk)
                body = b"".join(chunks)
                job_id = int(qs.get("id", ["0"])[0])
                if url.path == "/result":
                    server.results.append((job_id, body))
                elif url.path == "/upload":
                    server.uploads.append((job_id, qs.get("name", [""])[0], body))
                else:
                    self.reply(404, b"missing\n")
                    return
                self.reply(200, b"ok\n")

        self.httpd = http.server.HTTPServer(("127.0.0.1", 0), Handler)
        self.url = f"http://127.0.0.1:{self.httpd.server_address[1]}/"
        self.thread = threading.Thread(target=self.httpd.serve_forever, daemon=True)
        self.thread.start()

    def close(self) -> None:
        self.httpd.shutdown()
        self.httpd.server_close()


def setUpModule() -> None:
    subprocess.run(["make", "-C", str(SRC)], check=True, capture_output=True)


class JobTests(unittest.TestCase):
    def setUp(self) -> None:
        self.tmpdir = tempfile.TemporaryDirectory()
        self.tmp = Path(self.tmpdir.name)
        self.payload = self.tmp / "payload"
        make_payload(self.payload)
        self.nand = self.tmp / "nand.bin"
        make_nand(self.nand)

    def tearDown(self) -> None:
        self.tmpdir.cleanup()

    def run_jobs(self, jobs: list[str], max_jobs: int, extra: list[str] | None = None,
                 host: bool = True, not_ready: int = 0):
        srv = JobServer(self.payload, jobs, not_ready=not_ready)
        args = [str(BIN), "--mock-nand", str(self.nand), "--jobs"]
        if host:
            args += ["--host", srv.url]
        args += extra or []
        args += ["--max-jobs", str(max_jobs), "--poll-ms", "50", "--no-reboot"]
        try:
            proc = subprocess.run(args, capture_output=True, text=True, timeout=RUN_TIMEOUT,
                                  stdin=subprocess.DEVNULL)
        finally:
            srv.close()
        return proc, srv

    def gate(self) -> str:
        sha = hashlib.sha256(self.nand.read_bytes()[:NAND_BYTES]).hexdigest()
        return f"confirm=WRITE-NAND badblocks=123 dump_sha256={sha}"

    def assert_ok(self, proc) -> None:
        self.assertEqual(proc.returncode, 0, proc.stdout + proc.stderr)

    def test_nand_id(self) -> None:
        proc, srv = self.run_jobs(["id=1 action=nand-id"], 1)
        self.assert_ok(proc)
        self.assertEqual(len(srv.results), 1)
        job_id, body = srv.results[0]
        self.assertEqual(job_id, 1)
        self.assertEqual(field(body, "status"), "ok")
        self.assertEqual(field(body, "nand_id"), "mock")
        self.assertEqual(field(body, "accepted"), "1")

    def test_bad_blocks(self) -> None:
        proc, srv = self.run_jobs(["id=1 action=bad-blocks"], 1)
        self.assert_ok(proc)
        body = srv.results[0][1]
        self.assertEqual(field(body, "status"), "ok")
        self.assertEqual(field(body, "bad_blocks"), "123")
        self.assertEqual(field(body, "ngood"), "2047")

    def test_waits_for_ready_before_jobs(self) -> None:
        before = self.nand.read_bytes()
        proc, srv = self.run_jobs(["id=1 action=nand-id"], 1, not_ready=3)
        self.assert_ok(proc)
        self.assertGreaterEqual(srv.ready_gets, 4)
        self.assertEqual(len(srv.results), 1)
        self.assertEqual(self.nand.read_bytes(), before)

    def test_read_table_and_verify_after_install(self) -> None:
        one = subprocess.run(
            [str(BIN), "--mock-nand", str(self.nand), "--payload", str(self.payload), "--no-reboot"],
            capture_output=True, text=True, timeout=RUN_TIMEOUT,
        )
        self.assertEqual(one.returncode, 0, one.stdout + one.stderr)
        self.assertIn("install ok", one.stdout)
        before = self.nand.read_bytes()
        proc, srv = self.run_jobs(["id=1 action=read-table", "id=2 action=verify"], 2)
        self.assert_ok(proc)
        self.assertEqual(len(srv.results), 2)
        body = srv.results[0][1]
        self.assertEqual(field(body, "status"), "ok")
        self.assertEqual(field(body, "mdp_magic"), "0xce10e47d")
        self.assertEqual(field(body, "pt_magic"), "0x653503e4")
        self.assertEqual(field(body, "ptf_rel"), "1")
        self.assertEqual([v for k, v in lines(body) if k == "part"], SPARE_P1_PARTS)
        verify = srv.results[1][1]
        self.assertEqual(field(verify, "status"), "ok", verify)
        self.assertEqual(field(verify, "message"), "verify ok")
        self.assertEqual(self.nand.read_bytes(), before)

    def test_verify_fresh_chip_fails(self) -> None:
        proc, srv = self.run_jobs(["id=1 action=verify"], 1)
        self.assert_ok(proc)
        self.assertEqual(field(srv.results[0][1], "status"), "error")

    def test_dump_uploads_raw_chip(self) -> None:
        data = self.nand.read_bytes()
        proc, srv = self.run_jobs(["id=7 action=dump"], 1)
        self.assert_ok(proc)
        self.assertEqual(len(srv.uploads), 1)
        job_id, name, body = srv.uploads[0]
        self.assertEqual(job_id, 7)
        self.assertEqual(name, "nand-full-oob.bin")
        self.assertEqual(len(body), NAND_BYTES)
        self.assertTrue(body == data, "upload differs from mock NAND")
        result = srv.results[0][1]
        self.assertEqual(field(result, "status"), "ok")
        self.assertEqual(field(result, "bytes"), str(NAND_BYTES))
        self.assertEqual(field(result, "sha256"), hashlib.sha256(data).hexdigest())
        self.assertEqual(self.nand.read_bytes(), data)

    def test_dump_custom_name(self) -> None:
        proc, srv = self.run_jobs(["id=1 action=dump name=chip-a.bin"], 1)
        self.assert_ok(proc)
        self.assertEqual(srv.uploads[0][1], "chip-a.bin")

    def test_write_image_without_confirm_refused(self) -> None:
        before = self.nand.read_bytes()
        gate = self.gate().replace("confirm=WRITE-NAND ", "")
        proc, srv = self.run_jobs([f"id=1 action=write-image {gate}"], 1)
        self.assert_ok(proc)
        body = srv.results[0][1]
        self.assertEqual(field(body, "status"), "error")
        self.assertIn("confirm", field(body, "message"))
        self.assertEqual(self.nand.read_bytes(), before)

    def test_write_image_wrong_dump_sha_refused(self) -> None:
        before = self.nand.read_bytes()
        gate = f"confirm=WRITE-NAND badblocks=123 dump_sha256={'00' * 32}"
        proc, srv = self.run_jobs([f"id=1 action=write-image {gate}"], 1)
        self.assert_ok(proc)
        body = srv.results[0][1]
        self.assertEqual(field(body, "status"), "error")
        self.assertIn("dump_sha256", field(body, "message"))
        self.assertEqual(self.nand.read_bytes(), before)

    def test_write_image_wrong_badblocks_refused(self) -> None:
        before = self.nand.read_bytes()
        gate = self.gate().replace("badblocks=123", "badblocks=none")
        proc, srv = self.run_jobs([f"id=1 action=write-image {gate}"], 1)
        self.assert_ok(proc)
        body = srv.results[0][1]
        self.assertEqual(field(body, "status"), "error")
        self.assertIn("badblocks", field(body, "message"))
        self.assertEqual(self.nand.read_bytes(), before)

    def test_write_image_with_gate(self) -> None:
        mdp0 = self.nand.read_bytes()[:RAW]
        proc, srv = self.run_jobs([f"id=1 action=write-image {self.gate()}"], 1)
        self.assert_ok(proc)
        body = srv.results[0][1]
        self.assertEqual(field(body, "status"), "ok", body)
        self.assertEqual(field(body, "message"), "install ok")
        after = self.nand.read_bytes()
        self.assertEqual(after[:RAW], mdp0)
        self.assertEqual(after[BLOCK_RAW:BLOCK_RAW + 4], PT_MAGIC.to_bytes(4, "little"))
        self.assertEqual(after[123 * BLOCK_RAW + 512 + 5], 0x00)

    def test_repartition_writes_only_block1(self) -> None:
        before = self.nand.read_bytes()
        proc, srv = self.run_jobs([f"id=1 action=repartition {self.gate()}"], 1)
        self.assert_ok(proc)
        body = srv.results[0][1]
        self.assertEqual(field(body, "status"), "ok", body)
        self.assertEqual(field(body, "message"), "repartition ok")
        after = self.nand.read_bytes()
        self.assertEqual(after[:RAW], before[:RAW])
        self.assertTrue(after[:BLOCK_RAW] == before[:BLOCK_RAW], "block 0 changed")
        self.assertTrue(after[2 * BLOCK_RAW:] == before[2 * BLOCK_RAW:], "outside block 1 changed")
        self.assertEqual(after[BLOCK_RAW:BLOCK_RAW + 4], PT_MAGIC.to_bytes(4, "little"))
        page0_oob = after[BLOCK_RAW + 512:BLOCK_RAW + RAW]
        self.assertEqual(page0_oob[8:12], bytes([0x19, 0x74, 0x01, 0x00]))
        self.assertTrue(after[BLOCK_RAW + RAW:2 * BLOCK_RAW] == b"\xff" * (31 * RAW))

    def test_duplicate_job_id_runs_once(self) -> None:
        job = f"id=5 action=write-image {self.gate()}"
        proc, srv = self.run_jobs([job, job, "id=6 action=nand-id"], 2)
        self.assert_ok(proc)
        ids = [i for i, _ in srv.results]
        self.assertEqual(ids, [5, 5, 6])
        self.assertEqual(srv.results[0][1], srv.results[1][1])
        self.assertEqual(field(srv.results[0][1], "message"), "install ok")
        self.assertEqual(proc.stdout.count("job 5 write-image"), 1)

    def test_unknown_action_and_reboot(self) -> None:
        proc, srv = self.run_jobs(["id=1 action=frobnicate", "id=2 action=reboot"], 2)
        self.assert_ok(proc)
        first, second = srv.results[0][1], srv.results[1][1]
        self.assertEqual(field(first, "status"), "error")
        self.assertEqual(field(first, "message"), "unknown action")
        self.assertEqual(field(second, "status"), "ok")
        self.assertEqual(field(second, "message"), "rebooting")
        self.assertIn("reboot skipped", proc.stdout)

    def test_handoff_supplies_host(self) -> None:
        handoff = self.tmp / "handoff.bin"
        srv = JobServer(self.payload, ["id=1 action=nand-id"])
        handoff.write_bytes(make_handoff(srv.url))
        try:
            proc = subprocess.run(
                [str(BIN), "--mock-nand", str(self.nand), "--jobs", "--handoff", str(handoff),
                 "--max-jobs", "1", "--poll-ms", "50", "--no-reboot"],
                capture_output=True, text=True, timeout=RUN_TIMEOUT, stdin=subprocess.DEVNULL,
            )
        finally:
            srv.close()
        self.assert_ok(proc)
        self.assertIn(f"installer host {srv.url} (from stage0)", proc.stdout)
        self.assertEqual(len(srv.results), 1)

    def test_handoff_bad_crc_falls_back_to_host(self) -> None:
        handoff = self.tmp / "handoff.bin"
        handoff.write_bytes(make_handoff("http://127.0.0.1:1/", crc=0x12345678))
        proc, srv = self.run_jobs(["id=1 action=nand-id"], 1, extra=["--handoff", str(handoff)])
        self.assert_ok(proc)
        self.assertIn("(from cli)", proc.stdout)
        self.assertIn("handoff crc mismatch", proc.stderr)
        self.assertEqual(len(srv.results), 1)

    def test_handoff_bad_crc_without_host_fails(self) -> None:
        before = self.nand.read_bytes()
        handoff = self.tmp / "handoff.bin"
        handoff.write_bytes(make_handoff("http://127.0.0.1:1/", crc=0x12345678))
        proc = subprocess.run(
            [str(BIN), "--mock-nand", str(self.nand), "--jobs", "--handoff", str(handoff),
             "--max-jobs", "1", "--poll-ms", "50", "--no-reboot"],
            capture_output=True, text=True, timeout=30, stdin=subprocess.DEVNULL,
        )
        self.assertNotEqual(proc.returncode, 0)
        self.assertIn("handoff", proc.stderr)
        self.assertEqual(self.nand.read_bytes(), before)

    def test_handoff_bad_url_rejected(self) -> None:
        handoff = self.tmp / "handoff.bin"
        handoff.write_bytes(make_handoff("ftp://127.0.0.1:1/"))
        proc = subprocess.run(
            [str(BIN), "--mock-nand", str(self.nand), "--jobs", "--handoff", str(handoff),
             "--max-jobs", "1", "--poll-ms", "50", "--no-reboot"],
            capture_output=True, text=True, timeout=30, stdin=subprocess.DEVNULL,
        )
        self.assertNotEqual(proc.returncode, 0)
        self.assertIn("handoff url", proc.stderr)


if __name__ == "__main__":
    unittest.main()
