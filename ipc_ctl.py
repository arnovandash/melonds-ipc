#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright 2026 melonds-ipc contributors
"""Command-line client for the melonDS AgentIPC control socket.

Talks newline-delimited JSON over a Unix domain socket. The socket path is
/tmp/sim_ipc.sock unless SIM_IPC_SOCKET or --socket says otherwise.
Standard library only.

Examples:
  ipc_ctl.py ping
  ipc_ctl.py pause
  ipc_ctl.py input --buttons a,start --touch 128,96
  ipc_ctl.py step 60
  ipc_ctl.py screenshot /tmp/out.png
  ipc_ctl.py read-mem 0x02000000 64 --cpu arm9
  ipc_ctl.py write-mem 0x02000000 deadbeef
  ipc_ctl.py regs --cpu arm7
  ipc_ctl.py save-state /tmp/test.mln
  ipc_ctl.py input --clear
  ipc_ctl.py resume
"""

import argparse
import json
import os
import socket
import sys

DEFAULT_SOCKET = "/tmp/sim_ipc.sock"
BUTTONS = ("a", "b", "select", "start", "right", "left", "up", "down", "r", "l", "x", "y")


def call(sock_path, request, timeout):
    """Send one request, return the decoded response object."""
    with socket.socket(socket.AF_UNIX, socket.SOCK_STREAM) as s:
        s.settimeout(timeout)
        s.connect(sock_path)
        s.sendall(json.dumps(request, separators=(",", ":")).encode() + b"\n")
        buf = b""
        while b"\n" not in buf:
            chunk = s.recv(65536)
            if not chunk:
                raise ConnectionError("connection closed before a response arrived")
            buf += chunk
    return json.loads(buf.split(b"\n", 1)[0])


def parse_int(text):
    """Accept 0x.., 0o.., 0b.. or decimal."""
    try:
        return int(text, 0)
    except ValueError:
        raise argparse.ArgumentTypeError(f"not an integer: {text!r}")


def parse_buttons(text):
    names = [b.strip().lower() for b in text.split(",") if b.strip()]
    bad = [b for b in names if b not in BUTTONS]
    if bad:
        raise argparse.ArgumentTypeError(
            f"unknown button(s) {', '.join(bad)}; valid: {', '.join(BUTTONS)}")
    return names


def parse_touch(text):
    try:
        x, y = (int(v) for v in text.split(","))
    except ValueError:
        raise argparse.ArgumentTypeError("touch must be X,Y (x 0..255, y 0..191)")
    if not (0 <= x <= 255 and 0 <= y <= 191):
        raise argparse.ArgumentTypeError("touch out of range (x 0..255, y 0..191)")
    return [x, y]


def parse_hex(text):
    text = text.replace(" ", "")
    if text.lower().startswith("0x"):
        text = text[2:]
    try:
        bytes.fromhex(text)
    except ValueError:
        raise argparse.ArgumentTypeError("hex must be an even number of hex digits")
    if not text:
        raise argparse.ArgumentTypeError("hex must not be empty")
    return text.lower()


def hexdump(addr, data):
    for off in range(0, len(data), 16):
        row = data[off:off + 16]
        hexpart = " ".join(f"{b:02x}" for b in row)
        text = "".join(chr(b) if 32 <= b < 127 else "." for b in row)
        print(f"{addr + off:08x}  {hexpart:<47}  {text}")


def build_parser():
    p = argparse.ArgumentParser(
        prog="ipc_ctl.py",
        description="Control and inspect a running melonDS through its AgentIPC socket.",
        epilog=f"Socket: --socket, else $SIM_IPC_SOCKET, else {DEFAULT_SOCKET}.",
    )
    p.add_argument("--socket", default=os.environ.get("SIM_IPC_SOCKET", DEFAULT_SOCKET),
                   help="path of the Unix socket")
    p.add_argument("--timeout", type=float, default=60.0,
                   help="seconds to wait for a response (default 60)")
    p.add_argument("--json", action="store_true",
                   help="print the raw JSON response instead of formatted output")
    sub = p.add_subparsers(dest="command", required=True, metavar="COMMAND")

    sub.add_parser("ping", help="show running/paused state and frame counter")

    sp = sub.add_parser("screenshot", help="save both screens stacked as a 256x384 PNG")
    sp.add_argument("path", help="output PNG path (written by the emulator process)")

    sub.add_parser("pause", help="pause emulation")
    sub.add_parser("resume", help="resume emulation")

    sp = sub.add_parser("step", help="pause, then advance N frames and stay paused")
    sp.add_argument("frames", nargs="?", type=int, default=1, help="frames to run (default 1)")

    sp = sub.add_parser("input", help="override buttons and touch until cleared")
    sp.add_argument("--buttons", type=parse_buttons, default=[],
                    help=f"comma-separated, from: {','.join(BUTTONS)}")
    sp.add_argument("--touch", type=parse_touch, default=None, metavar="X,Y",
                    help="hold the touchscreen at X,Y (omit for no touch)")
    sp.add_argument("--clear", action="store_true", help="remove the override")

    for name, verb in (("read-mem", "read"), ("write-mem", "write")):
        sp = sub.add_parser(name, help=f"{verb} memory on the CPU bus")
        sp.add_argument("addr", type=parse_int, help="address, e.g. 0x02000000")
        if verb == "read":
            sp.add_argument("size", type=parse_int, help="bytes to read (1..65536)")
            sp.add_argument("--raw", action="store_true", help="print plain hex, no dump")
        else:
            sp.add_argument("hex", type=parse_hex, help="bytes as hex, e.g. deadbeef")
        sp.add_argument("--cpu", choices=("arm9", "arm7"), default="arm9")

    sp = sub.add_parser("regs", help="show r0-r15 and cpsr")
    sp.add_argument("--cpu", choices=("arm9", "arm7"), default="arm9")

    for name, verb in (("save-state", "save"), ("load-state", "load")):
        sp = sub.add_parser(name, help=f"{verb} a savestate file")
        sp.add_argument("path", help="savestate path (opened by the emulator process)")

    sub.add_parser("reset", help="reset the console, keeping paused/running state")
    return p


def to_request(args):
    c = args.command
    if c in ("ping", "pause", "resume", "reset"):
        return {"cmd": c}
    if c == "screenshot":
        return {"cmd": "screenshot", "path": os.path.abspath(args.path)}
    if c == "step":
        return {"cmd": "step", "frames": args.frames}
    if c == "input":
        if args.clear:
            return {"cmd": "input", "clear": True}
        return {"cmd": "input", "buttons": args.buttons, "touch": args.touch, "clear": False}
    if c == "read-mem":
        return {"cmd": "read_mem", "addr": args.addr, "size": args.size, "cpu": args.cpu}
    if c == "write-mem":
        return {"cmd": "write_mem", "addr": args.addr, "hex": args.hex, "cpu": args.cpu}
    if c == "regs":
        return {"cmd": "regs", "cpu": args.cpu}
    if c in ("save-state", "load-state"):
        return {"cmd": "savestate", "action": c.split("-")[0], "path": os.path.abspath(args.path)}
    raise AssertionError(c)


def show(args, resp):
    c = args.command
    if c == "read-mem":
        data = bytes.fromhex(resp["hex"])
        if args.raw:
            print(resp["hex"])
        else:
            hexdump(args.addr, data)
    elif c == "regs":
        for i in range(0, 16, 4):
            print("  ".join(f"r{j:<2}={resp[f'r{j}']:08x}" for j in range(i, i + 4)))
        cpsr = resp["cpsr"]
        flags = "".join(f if cpsr & (1 << b) else "-" for f, b in (("N", 31), ("Z", 30), ("C", 29), ("V", 28)))
        thumb = "T" if cpsr & 0x20 else "-"
        print(f"cpsr={cpsr:08x}  {flags} {thumb} mode={cpsr & 0x1f:02x}")
    elif c == "ping":
        state = "paused" if resp["paused"] else ("running" if resp["running"] else "idle")
        print(f"{state}  frame={resp['cycle']}")
    else:
        print(json.dumps({k: v for k, v in resp.items() if k != "ok"}) if len(resp) > 1 else "ok")


def main(argv=None):
    args = build_parser().parse_args(argv)
    try:
        resp = call(args.socket, to_request(args), args.timeout)
    except (FileNotFoundError, ConnectionRefusedError):
        print(f"error: no IPC server at {args.socket} (is melonDS running?)", file=sys.stderr)
        return 2
    except (OSError, ValueError) as e:
        print(f"error: {e}", file=sys.stderr)
        return 2

    if args.json:
        print(json.dumps(resp))
    elif resp.get("ok"):
        show(args, resp)
    else:
        print(f"error: {resp.get('error', 'unknown error')}", file=sys.stderr)
    return 0 if resp.get("ok") else 1


if __name__ == "__main__":
    sys.exit(main())
