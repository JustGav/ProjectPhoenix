#!/usr/bin/env python3
"""Patch or show the network config block in a ZP100 stage-zero image.

The block sits at offset 0x04 (layout in
firmware/zp100-stage0/include/stage0_abi.h). Patching writes a new file and
leaves the built binary unchanged. Nothing here touches the ZP100.

  stage0-config.py patch IN OUT --host-ip A.B.C.D --port N
      [--static-ip IP --netmask M --gateway G] [--stage2-name NAME]
  stage0-config.py show IN
"""
from __future__ import annotations

import argparse
import ipaddress
import re
import struct
import sys
import zlib
from pathlib import Path

CFG_OFFSET = 0x04
CFG_MAGIC = 0x5A503030
CFG_VERSION = 1
CFG_LENGTH = 64
CRC_OFFSET = 0x40
FLAG_STATIC = 0x0001
NAME_LEN = 32
NAME_RE = re.compile(r"^[A-Za-z0-9][A-Za-z0-9._-]*$")


def _ip_bytes(text: str) -> bytes:
    return ipaddress.IPv4Address(text).packed


def _ip_text(raw: bytes) -> str:
    return str(ipaddress.IPv4Address(raw))


def read_config(blob: bytes) -> dict[str, object]:
    if len(blob) < CRC_OFFSET + 4:
        raise ValueError("image too short for a stage-zero config block")
    magic, version, length = struct.unpack_from("<IHH", blob, CFG_OFFSET)
    if magic != CFG_MAGIC:
        raise ValueError(f"bad config magic 0x{magic:08x}")
    if version != CFG_VERSION or length != CFG_LENGTH:
        raise ValueError(f"unsupported config version {version} length {length}")
    crc = struct.unpack_from("<I", blob, CRC_OFFSET)[0]
    if crc != zlib.crc32(blob[CFG_OFFSET:CRC_OFFSET]):
        raise ValueError("config CRC mismatch")
    (flags,) = struct.unpack_from("<H", blob, 0x12)
    name = blob[0x20:0x40].split(b"\0", 1)[0].decode("ascii")
    return {
        "host_ip": _ip_text(blob[0x0C:0x10]),
        "port": struct.unpack_from(">H", blob, 0x10)[0],
        "static": bool(flags & FLAG_STATIC),
        "static_ip": _ip_text(blob[0x14:0x18]),
        "netmask": _ip_text(blob[0x18:0x1C]),
        "gateway": _ip_text(blob[0x1C:0x20]),
        "stage2_name": name,
    }


def patch_config(
    blob: bytes,
    *,
    host_ip: str,
    port: int,
    static_ip: str | None = None,
    netmask: str | None = None,
    gateway: str | None = None,
    stage2_name: str | None = None,
) -> bytes:
    current = read_config(blob)
    if not 0 < port < 65536:
        raise ValueError(f"bad port {port}")
    name = stage2_name if stage2_name is not None else str(current["stage2_name"])
    if not NAME_RE.match(name) or len(name) >= NAME_LEN:
        raise ValueError(f"bad stage-two name {name!r}")
    flags = 0
    static = bytes(12)
    if static_ip is not None:
        if netmask is None:
            raise ValueError("--static-ip needs --netmask")
        flags |= FLAG_STATIC
        static = _ip_bytes(static_ip) + _ip_bytes(netmask) + _ip_bytes(gateway or "0.0.0.0")
    out = bytearray(blob)
    out[0x0C:0x10] = _ip_bytes(host_ip)
    struct.pack_into(">H", out, 0x10, port)
    struct.pack_into("<H", out, 0x12, flags)
    out[0x14:0x20] = static
    out[0x20:0x40] = name.encode("ascii").ljust(NAME_LEN, b"\0")
    struct.pack_into("<I", out, CRC_OFFSET, zlib.crc32(bytes(out[CFG_OFFSET:CRC_OFFSET])))
    return bytes(out)


def describe(cfg: dict[str, object]) -> str:
    lines = [f"host={cfg['host_ip']}:{cfg['port']}", f"stage2={cfg['stage2_name']}"]
    if cfg["static"]:
        lines.append(f"network=static ip={cfg['static_ip']} netmask={cfg['netmask']} gateway={cfg['gateway']}")
    else:
        lines.append("network=dhcp")
    return "\n".join(lines)


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    sub = ap.add_subparsers(dest="cmd", required=True)
    p = sub.add_parser("patch")
    p.add_argument("input")
    p.add_argument("output")
    p.add_argument("--host-ip", required=True)
    p.add_argument("--port", type=int, required=True)
    p.add_argument("--static-ip")
    p.add_argument("--netmask")
    p.add_argument("--gateway")
    p.add_argument("--stage2-name")
    s = sub.add_parser("show")
    s.add_argument("input")
    args = ap.parse_args()

    try:
        blob = Path(args.input).read_bytes()
        if args.cmd == "show":
            print(describe(read_config(blob)))
            return 0
        out = patch_config(
            blob,
            host_ip=args.host_ip,
            port=args.port,
            static_ip=args.static_ip,
            netmask=args.netmask,
            gateway=args.gateway,
            stage2_name=args.stage2_name,
        )
    except (OSError, ValueError) as exc:
        print(f"stage0-config: {exc}", file=sys.stderr)
        return 1
    Path(args.output).write_bytes(out)
    print(describe(read_config(out)))
    return 0


if __name__ == "__main__":
    sys.exit(main())
