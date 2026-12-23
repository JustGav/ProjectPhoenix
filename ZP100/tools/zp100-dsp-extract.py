#!/usr/bin/env python3
"""Extract the ZP100 DSP code and volume tables from a stock audiodev.o.

The TMS320VC5402 program and the volume/loudness tables are Sonos code and
data. They are not kept in this repository: run this against the
/modules/audiodev.o from your own unit's firmware backup and copy the result
to the board as /jffs/firmware/zp100-dsp.bin.

    tools/zp100-dsp-extract.py audiodev.o zp100-dsp.bin [--redrocks]

Output: "ZPDSPFW1", u32 code_words, u16 vol_n, u16 loud_n, then the code
stream ({count, addr, data[count]}... 0), wVolumeTable, wLoudnessCoefKA and
wLoudnessCoefKB, all little-endian u16 (see zp100_dsp_core.h).
"""
import argparse
import struct
import sys


def elf_symbols(blob):
    if blob[:4] != b"\x7fELF" or blob[4] != 1 or blob[5] != 1:
        sys.exit("not a 32-bit little-endian ELF")
    shoff, = struct.unpack_from("<I", blob, 0x20)
    shentsize, shnum, shstrndx = struct.unpack_from("<HHH", blob, 0x2E)
    secs = [struct.unpack_from("<IIIIIIIIII", blob, shoff + i * shentsize) for i in range(shnum)]
    shstr = secs[shstrndx]

    def name_at(tab_off, off):
        end = blob.index(b"\0", tab_off + off)
        return blob[tab_off + off:end].decode()

    names = [name_at(shstr[4], s[0]) for s in secs]
    syms = {}
    for s in secs:
        if s[1] != 2:  # SHT_SYMTAB
            continue
        strtab = secs[s[6]]
        for i in range(s[5] // 16):
            st_name, st_value, st_size, _info, _other, st_shndx = struct.unpack_from(
                "<IIIBBH", blob, s[4] + i * 16)
            if st_name and 0 < st_shndx < len(secs):
                sec = secs[st_shndx]
                syms[name_at(strtab[4], st_name)] = (sec[4] + st_value, st_size, names[st_shndx])
    return syms


def code_stream(blob, off):
    """Walk {count, addr, data} sections from off; return the words incl. terminator."""
    words, p, sections = [], off, []
    while True:
        cnt, = struct.unpack_from("<H", blob, p)
        words.append(cnt)
        p += 2
        if cnt == 0:
            break
        addr, = struct.unpack_from("<H", blob, p)
        data = struct.unpack_from(f"<{cnt + 1}H", blob, p)
        words.extend(data)
        sections.append((addr, cnt))
        p += 2 * (cnt + 1)
        if len(sections) > 64:
            sys.exit("code stream does not terminate")
    return words, sections


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("audiodev")
    ap.add_argument("output")
    ap.add_argument("--redrocks", action="store_true",
                    help="use dspCode_redrocks (boards whose sys_mdp model is 16)")
    a = ap.parse_args()

    blob = open(a.audiodev, "rb").read()
    syms = elf_symbols(blob)
    need = ["dspCode_redrocks" if a.redrocks else "dspCode", "wVolumeTable", "wLoudnessCoefKA", "wLoudnessCoefKB"]
    for n in need:
        if n not in syms:
            sys.exit(f"symbol {n} not found: is this the ZP100 audiodev.o?")

    words, sections = code_stream(blob, syms[need[0]][0])
    if not sections or sections[-1][0] != 0x7F:
        sys.exit("unexpected code layout: the last section should start the DSP at 0x7f")
    vol = struct.unpack_from("<193H", blob, syms["wVolumeTable"][0])
    ka = struct.unpack_from("<61H", blob, syms["wLoudnessCoefKA"][0])
    kb = struct.unpack_from("<61H", blob, syms["wLoudnessCoefKB"][0])
    if syms["wVolumeTable"][1] != 386 or vol[12] != 0x4000:
        sys.exit("wVolumeTable does not look like the ZP100 table")

    out = b"ZPDSPFW1" + struct.pack("<IHH", len(words), len(vol), len(ka))
    out += struct.pack(f"<{len(words)}H", *words)
    out += struct.pack("<193H", *vol) + struct.pack("<61H", *ka) + struct.pack("<61H", *kb)
    open(a.output, "wb").write(out)
    total = sum(c for _, c in sections)
    print(f"{a.output}: {len(sections)} sections, {total} DSP words, {len(out)} bytes")


if __name__ == "__main__":
    main()
