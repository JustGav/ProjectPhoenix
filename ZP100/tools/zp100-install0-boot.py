#!/usr/bin/env python3
"""Load install0 over H-UDI and wait until it finishes or refuses.

Probe console stays at 115200. J1000 stays at 38400 8N1. This script does not
change either baud and does not send Rincon ``p``. It does not queue a job.

The Windows HTTP server must already be serving the stage 3 payload on
192.168.200.150:8080. The image is /tmp/install0-static.bin.

After the run, the CPU is left in the ASE monitor.
"""
from __future__ import annotations

import argparse
import fcntl
import re
import sys
import termios
import threading
import time
from pathlib import Path

import serial

IMAGE = Path("/tmp/install0-static.bin")
LOAD_ADDR = 0x8C800000
ROM_WORD = 0xD017D116
DONE_MARKS = (
    b"install0 ok",
    b"install0 halted",
    b"install0 failed",
    b"install0 refused",
    b"install0 badblocks got",
)


def log(msg: str) -> None:
    text = msg if msg.endswith("\n") else msg + "\n"
    sys.stdout.write(text)
    sys.stdout.flush()


def open_port(port: str, baud: int) -> serial.Serial:
    ser = serial.Serial()
    ser.port = port
    ser.baudrate = baud
    ser.timeout = 0.2
    ser.dsrdtr = False
    ser.rtscts = False
    # Set the lines before open: a DTR/RTS pulse on open resets the ESP32 probe
    # through its auto-reset circuit.
    ser.dtr = False
    ser.rts = False
    try:
        ser.open()
    except serial.SerialException as exc:
        raise SystemExit(
            f"could not open {port} at {baud}: {exc}\n"
            "Close the other program using that port, then run this again."
        ) from exc
    ser.dtr = False
    ser.rts = False
    fcntl.ioctl(ser.fileno(), termios.TIOCEXCL)
    return ser


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument(
        "--jtag",
        default="/dev/serial/by-id/usb-Silicon_Labs_CP2102_USB_to_UART_Bridge_Controller_0001-if00-port0",
        help="ESP probe, 115200",
    )
    parser.add_argument(
        "--uart",
        default="/dev/serial/by-id/usb-FTDI_FT232R_USB_UART_B002YJYO-if00-port0",
        help="J1000, 38400",
    )
    parser.add_argument("--image", type=Path, default=IMAGE)
    parser.add_argument(
        "--aseentry",
        type=int,
        metavar="WAIT_MS",
        help="arm `exp aseentry`, wait this long for a power-cycle, and start from ASE at reset",
    )
    args = parser.parse_args()

    image = args.image.read_bytes()
    if len(image) < 64 or len(image) > 65536:
        raise SystemExit(f"install0 image size is wrong: {args.image} {len(image)}")

    log(f"install0 {args.image} bytes {len(image)}")
    log("probe 115200, J1000 38400")

    jtag = open_port(args.jtag, 115200)
    uart = open_port(args.uart, 38400)
    uart_data = bytearray()
    stop_uart = False

    def uart_reader() -> None:
        while not stop_uart:
            n = uart.in_waiting
            if n:
                uart_data.extend(uart.read(n))
            else:
                time.sleep(0.01)

    def run(cmd: str, timeout: float = 30.0) -> str:
        jtag.reset_input_buffer()
        jtag.write((cmd + "\n").encode())
        jtag.flush()
        buf = ""
        end = time.time() + timeout
        while time.time() < end:
            n = jtag.in_waiting
            if n:
                buf += jtag.read(n).decode("utf-8", errors="replace")
                if buf.rstrip().endswith(">"):
                    break
            else:
                time.sleep(0.005)
        log(f"=== {cmd} ===")
        log(buf or "(no reply)")
        return buf

    def peek_word(addr: int) -> int | None:
        buf = run(f"hudi peek 0x{addr:08x}")
        for line in buf.splitlines():
            if line.startswith("peek "):
                try:
                    return int(line.split("=")[-1].strip(), 16)
                except ValueError:
                    return None  # "peek monitor not ready": let the caller retry
        return None

    def read_until(pred, timeout: float) -> str:
        buf = ""
        end = time.time() + timeout
        while time.time() < end:
            n = jtag.in_waiting
            if n:
                buf += jtag.read(n).decode("utf-8", errors="replace")
                if pred(buf):
                    return buf
            else:
                time.sleep(0.005)
        return buf

    printed = 0

    def flush_uart(note: str = "") -> None:
        nonlocal printed
        if len(uart_data) > printed:
            chunk = bytes(uart_data[printed:]).decode("latin-1", errors="replace")
            printed = len(uart_data)
            log(chunk if chunk.endswith("\n") else chunk + "\n")
        if note:
            log(note)

    code = 1
    try:
        time.sleep(3.5)
        jtag.reset_input_buffer()
        uart.reset_input_buffer()
        threading.Thread(target=uart_reader, daemon=True).start()

        def tap() -> bool:
            # A marginal J1008 link can read the IR capture as all ones; retry.
            for _ in range(5):
                if "tap ok" in run("tap"):
                    return True
                time.sleep(0.5)
            return False

        tap()
        at_reset = False
        if args.aseentry:
            log(f"ARMED: power-cycle the ZP100 within {args.aseentry // 1000} s")
            ent = run(f"exp aseentry {args.aseentry} 3", args.aseentry / 1000 + 70)
            if "aseentry ok" not in ent:
                log("aseentry did not catch the reset")
                return 2
            run("tap")
            at_reset = True
        ready = False
        for attempt in range(4):
            log(f"attempt {attempt}")
            if not at_reset and not tap():
                continue
            if not at_reset:
                run("hudi cont")
                run("exp ir 0x70")
                time.sleep(0.05)
                run("exp ir 0x60")
                time.sleep(2.0)
                run("hudi halt")
            at_reset = False
            mon = run("hudi mon", 30)
            rom = peek_word(0xA0000000)
            log(f"rom {rom:#x}" if rom is not None else "rom missing")
            if rom == ROM_WORD and "boot_dr 0x42524b0c" in mon:
                ready = True
                break
        if not ready:
            log("probe not ready")
            return 2

        for _ in range(3):
            if "hudi sdinit done" in run("hudi sdinit", 25):
                break
        else:
            log("sdinit failed")
            return 1

        jtag.reset_input_buffer()
        jtag.write(f"hudi load 0x{LOAD_ADDR:x} {len(image)}\n".encode())
        jtag.flush()
        buf = read_until(lambda b: "load next " in b or "failed" in b, 20)
        log(buf)
        if "hudi load ready" not in buf:
            log("load not ready")
            return 1
        off = 0
        while off < len(image):
            if "load next" not in buf:
                buf = read_until(
                    lambda b: "load next" in b or "load first16" in b or "failed" in b,
                    60,
                )
            nums = [int(n) for n in re.findall(r"load next (\d+)", buf)]
            if not nums:
                log(buf)
                log("missing load next")
                return 1
            n = nums[-1]
            if off + n > len(image):
                log(f"chunk {n} exceeds image at {off}")
                return 1
            jtag.write(image[off : off + n])
            jtag.flush()
            off += n
            log(f"sent {off}/{len(image)}")
            buf = ""
        tail = read_until(lambda b: b.rstrip().endswith(">"), 30)
        log(tail)
        if "hudi load done" not in tail:
            log("load not done")
            return 1

        run("hudi go 0x8c800000", 30)
        log("waiting for install0; hash and NAND scan are quiet stretches")

        end = time.time() + 2700
        last_note = time.time()
        while time.time() < end:
            flush_uart()
            if any(mark in uart_data for mark in DONE_MARKS):
                time.sleep(1.5)
                flush_uart()
                break
            if time.time() - last_note >= 20:
                log(f"uart {len(uart_data)} bytes, waiting for install0")
                last_note = time.time()
            time.sleep(0.2)
        else:
            flush_uart("install0 did not finish")
            return 1

        text = bytes(uart_data).decode("latin-1", errors="replace")
        code = 0 if "install0 ok" in text else 1
        log(f"install0_ok={code == 0}")
        return code
    except KeyboardInterrupt:
        log("interrupted")
        return 1
    finally:
        stop_uart = True
        try:
            run("hudi mon", 40)
        except Exception as exc:
            log(f"hudi mon failed: {exc}")
        time.sleep(0.05)
        jtag.close()
        uart.close()


if __name__ == "__main__":
    raise SystemExit(main())
