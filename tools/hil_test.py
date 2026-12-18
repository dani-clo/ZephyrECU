#!/usr/bin/env python3
"""Hardware-in-the-loop checks for the ZephyrECU demo application.

Talks to a flashed board through any SocketCAN interface and, optionally, its
serial console. Expectations (CAN IDs, DLCs, periods, timeouts, min-delays and
signal scaling) come from the DBC and CAN policy, so they follow the generated
configuration. Tests needing a capability that is not available (reset,
console, NVM) are reported as SKIP rather than FAIL.
"""
import argparse
from fractions import Fraction
import json
import math
import os
from pathlib import Path
import re
import shlex
import socket
import struct
import subprocess
import sys
import termios
import threading
import time

import cantools

sys.path.insert(0, str(Path(__file__).resolve().parent))
from dbc_codegen import model  # noqa: E402  (reuses the generator's policy resolution)

ROOT = Path(__file__).resolve().parents[1]
FRAME = struct.Struct("=IB3x8s")
CAN_EFF_FLAG, CAN_RTR_FLAG, CAN_ERR_FLAG = 0x80000000, 0x40000000, 0x20000000
SO_TIMESTAMPING = getattr(socket, "SO_TIMESTAMPING", 37)
# RX_HARDWARE | RX_SOFTWARE | SOFTWARE | RAW_HARDWARE
TIMESTAMPING_FLAGS = (1 << 2) | (1 << 3) | (1 << 4) | (1 << 6)

# Application constants that are not in the DBC (see app/src/app_diag.c,
# app/src/app_tasks.c and the diag_uds Kconfig defaults).
UDS_PHYS_REQ, UDS_FUNC_REQ, UDS_RESP = 0x7E0, 0x7DF, 0x7E8
IDENTITY = b"ZephyrECU-UDS-01"
LED_TASK_MS = 100

# Board presets. Placeholders: {elf}, {hex}, {bin}, {build_dir}.
_UNO_Q_OPENOCD = "/opt/openocd/bin/openocd -s /opt/openocd -f openocd_gpiod.cfg"
BOARDS = {
    "arduino_uno_q": {
        "flash": ("adb push {elf} /tmp/zephyrecu.elf && adb shell '" + _UNO_Q_OPENOCD +
                  " -c \"reset_config srst_only srst_push_pull; "
                  "program /tmp/zephyrecu.elf verify reset exit\"'"),
        "reset": "adb shell '" + _UNO_Q_OPENOCD + " -c \"init; reset run; exit\"'",
    },
}
# VENTUNO Q ships the same on-board OpenOCD layout (gpiod SWD, STM32H5 target).
BOARDS["arduino_ventuno_q"] = BOARDS["arduino_uno_q"]
DEFAULT_FLASH = "west flash -d {build_dir}"

TESTS = ("boot", "periodic", "uds", "led", "event", "nvm_write", "nvm_persistence")


class Fail(Exception):
    pass


class Skip(Exception):
    pass


def check(condition, message):
    if not condition:
        raise Fail(message)


def info(message):
    print(f"    {message}", flush=True)


class Frame:
    __slots__ = ("t", "hw", "ident", "ext", "data")

    def __init__(self, t, hw, ident, ext, data):
        self.t, self.hw, self.ident, self.ext, self.data = t, hw, ident, ext, data


class Bus:
    """Raw SocketCAN socket with a background receiver and kernel timestamps.

    Frame.t is the kernel software RX time mapped onto time.monotonic().
    Frame.hw is the adapter hardware timestamp, if the driver provides one:
    use it for frame-to-frame intervals, since USB adapters deliver in batches.
    """

    def __init__(self, interface):
        self.sock = socket.socket(socket.PF_CAN, socket.SOCK_RAW, socket.CAN_RAW)
        self.sock.bind((interface,))
        self.sock.settimeout(0.1)
        try:
            self.sock.setsockopt(socket.SOL_SOCKET, SO_TIMESTAMPING, TIMESTAMPING_FLAGS)
        except OSError:
            pass
        self.frames, self.cv, self.stop = [], threading.Condition(), threading.Event()
        self.thread = threading.Thread(target=self._receive, daemon=True)
        self.thread.start()

    def _receive(self):
        while not self.stop.is_set():
            try:
                packet, ancillary, _, _ = self.sock.recvmsg(FRAME.size, socket.CMSG_SPACE(48))
            except (TimeoutError, socket.timeout):
                continue
            except OSError:
                if self.stop.is_set():
                    return
                raise
            now_mono, now_real = time.monotonic(), time.time()
            sw = hw = None
            for level, kind, value in ancillary:
                if level == socket.SOL_SOCKET and kind == SO_TIMESTAMPING and len(value) >= 48:
                    s0, n0, _, _, s2, n2 = struct.unpack("=qqqqqq", value[:48])
                    sw = s0 + n0 / 1e9 if s0 or n0 else None
                    hw = s2 + n2 / 1e9 if s2 or n2 else None
            ident, length, data = FRAME.unpack(packet)
            if ident & (CAN_RTR_FLAG | CAN_ERR_FLAG):
                continue
            ext = bool(ident & CAN_EFF_FLAG)
            frame = Frame(now_mono if sw is None else now_mono - (now_real - sw), hw,
                          ident & (0x1FFFFFFF if ext else 0x7FF), ext, data[:length])
            with self.cv:
                self.frames.append(frame)
                self.cv.notify_all()

    def mark(self):
        with self.cv:
            return len(self.frames)

    def since(self, mark, ident=None, ext=False):
        with self.cv:
            frames = self.frames[mark:]
        return [f for f in frames if ident is None or (f.ident == ident and f.ext == ext)]

    def wait(self, predicate, timeout, mark):
        """Return (index after match, frame) for the first match at/after mark."""
        deadline = time.monotonic() + timeout
        with self.cv:
            while True:
                while mark < len(self.frames):
                    mark += 1
                    if predicate(self.frames[mark - 1]):
                        return mark, self.frames[mark - 1]
                remaining = deadline - time.monotonic()
                if remaining <= 0:
                    return mark, None
                self.cv.wait(remaining)

    def send(self, ident, data, ext=False):
        self.sock.send(FRAME.pack(ident | (CAN_EFF_FLAG if ext else 0), len(data),
                                  bytes(data).ljust(8, b"\0")))

    def close(self):
        self.stop.set()
        self.sock.close()
        self.thread.join(timeout=1)


class Console:
    """Line collector for the board's serial console (no pyserial needed)."""

    def __init__(self, path, baud):
        self.fd = os.open(path, os.O_RDONLY | os.O_NOCTTY)
        attrs = termios.tcgetattr(self.fd)
        speed = getattr(termios, f"B{baud}")
        attrs[0] = attrs[1] = attrs[3] = 0
        attrs[2] = termios.CS8 | termios.CREAD | termios.CLOCAL
        attrs[4] = attrs[5] = speed
        attrs[6][termios.VMIN], attrs[6][termios.VTIME] = 0, 1
        termios.tcsetattr(self.fd, termios.TCSANOW, attrs)
        termios.tcflush(self.fd, termios.TCIFLUSH)
        self.lines, self.cv, self.stop = [], threading.Condition(), threading.Event()
        self.thread = threading.Thread(target=self._receive, daemon=True)
        self.thread.start()

    def _receive(self):
        pending = b""
        while not self.stop.is_set():
            try:
                chunk = os.read(self.fd, 256)
            except OSError:
                return
            pending += chunk
            *complete, pending = pending.split(b"\n")
            if complete:
                with self.cv:
                    for raw in complete:
                        line = re.sub(r"\x1b\[[0-9;]*m", "", raw.decode(errors="replace")).strip()
                        if line:
                            self.lines.append(line)
                    self.cv.notify_all()

    def mark(self):
        with self.cv:
            return len(self.lines)

    def since(self, mark):
        with self.cv:
            return self.lines[mark:]

    def wait_for(self, text, timeout, mark):
        deadline = time.monotonic() + timeout
        with self.cv:
            while not any(text in line for line in self.lines[mark:]):
                remaining = deadline - time.monotonic()
                if remaining <= 0:
                    return False
                self.cv.wait(remaining)
            return True

    def close(self):
        self.stop.set()
        self.thread.join(timeout=1)
        os.close(self.fd)


class Uds:
    """Minimal ISO-TP client: single-frame requests, SF/FF+CF responses."""

    def __init__(self, bus):
        self.bus = bus

    def request(self, payload, functional=False, timeout=1.0):
        assert len(payload) <= 7
        bus, mark = self.bus, self.bus.mark()
        bus.send(UDS_FUNC_REQ if functional else UDS_PHYS_REQ, bytes([len(payload)]) + payload)
        is_resp = lambda f: f.ident == UDS_RESP and not f.ext  # noqa: E731
        while True:
            mark, frame = bus.wait(is_resp, timeout, mark)
            check(frame is not None, f"no UDS response to {payload.hex(' ')}")
            pci = frame.data[0] >> 4
            if pci == 0:
                response = frame.data[1:1 + (frame.data[0] & 0x0F)]
                if len(response) == 3 and response[0] == 0x7F and response[2] == 0x78:
                    continue  # response pending
                return bytes(response)
            check(pci == 1, f"unexpected ISO-TP frame {frame.data.hex(' ')}")
            total = ((frame.data[0] & 0x0F) << 8) | frame.data[1]
            data, sequence = bytearray(frame.data[2:]), 1
            bus.send(UDS_PHYS_REQ, bytes([0x30, 0, 0]))
            while len(data) < total:
                mark, frame = bus.wait(is_resp, timeout, mark)
                check(frame is not None, "missing ISO-TP consecutive frame")
                check(frame.data[0] == 0x20 | (sequence & 0x0F),
                      f"bad consecutive frame {frame.data.hex(' ')}")
                data += frame.data[1:]
                sequence += 1
            return bytes(data[:total])


class Context:
    def __init__(self, args):
        self.args = args
        policy = args.policy
        if policy is None and (ROOT / "dbc/can_policy.yaml").is_file() and args.dbc is None:
            policy = ROOT / "dbc/can_policy.yaml"
        dbc = args.dbc or ROOT / "dbc/automotive.dbc"
        self.db = cantools.database.load_file(dbc)
        self.pdus = {p["message"].name: p for p in model(dbc, policy, args.node)[0]}
        self.led_cmd = self.db.get_message_by_name("LedCommand")
        self.status = self.db.get_message_by_name("StatusPeriodic")
        self.event = self.db.get_message_by_name("StatusEvent")
        self.config = read_config(args.build_dir)
        self.board = args.board or self.config.get("CONFIG_BOARD")
        preset = BOARDS.get(self.board, {})
        self.reset_cmd = args.reset_cmd or preset.get("reset")
        self.flash_cmd = args.flash_cmd or preset.get("flash") or DEFAULT_FLASH
        self.bus = Bus(args.can)
        self.uds = Uds(self.bus)
        self.console = Console(args.console, args.baud) if args.console else None

    # --- helpers ------------------------------------------------------------
    def period_s(self, name):
        return self.pdus[name]["period"] / 1000

    def send_led(self, request=0, demand=0.0):
        data = self.led_cmd.encode({"LedRequest": request, "Demand": demand})
        self.bus.send(self.led_cmd.frame_id, data, self.led_cmd.is_extended_frame)
        return data

    def decode(self, message, frame, scaling=True):
        return message.decode(frame.data, decode_choices=False, scaling=scaling)

    def can_reset(self):
        return bool(self.reset_cmd or self.args.manual_reset)

    def reset(self):
        """Reset the MCU and prove it rebooted: periodic TX stops, then resumes."""
        if not self.can_reset():
            raise Skip("no reset method (use --board, --reset-cmd or --manual-reset)")
        hb, period = self.status, self.period_s("StatusPeriodic")
        self.reset_baseline = self.bus.mark()
        time.sleep(6 * period)  # steady-state frames before the reset
        start = time.monotonic()
        console_mark = self.console.mark() if self.console else 0
        if self.reset_cmd:
            run = subprocess.run(self.reset_cmd, shell=True, capture_output=True, text=True,
                                 timeout=60)
            check(run.returncode == 0, f"reset command failed ({run.returncode}): "
                  f"{(run.stdout + run.stderr).strip()[-400:]}")
        else:
            input("    >>> Press the board's RESET button, then Enter: ")
        # A reboot shows as a TX pause longer than 1.5 periods, or as a Counter
        # restart (a step differing from the steady-state step seen before).
        min_gap, deadline = 1.5 * period, time.monotonic() + 5
        while time.monotonic() < deadline:
            frames = self.bus.since(self.reset_baseline, hb.frame_id, hb.is_extended_frame)
            stamps = [f.hw if f.hw is not None and all(g.hw for g in frames) else f.t
                      for f in frames]
            counters = [self.decode(hb, f)["Counter"] for f in frames]
            pairs = list(zip(range(len(frames)), range(1, len(frames))))
            before = [(counters[j] - counters[i]) % 256 for i, j in pairs if frames[j].t < start]
            normal = max(set(before), key=before.count) if before else None
            for i, j in pairs:
                if frames[j].t < start:
                    continue
                if (stamps[j] - stamps[i] > min_gap or
                        (normal is not None and (counters[j] - counters[i]) % 256 != normal)):
                    time.sleep(0.3)  # let the application finish its startup
                    return console_mark
            time.sleep(0.05)
        raise Fail(f"no evidence of reboot within 5 s: 0x{hb.frame_id:X} neither paused "
                   f"> {min_gap * 1000:.0f} ms nor restarted its Counter")

    def nvm_status(self):
        """(enabled, pending, error) from routine 0xF002, or None if absent."""
        response = self.uds.request(b"\x31\x03\xf0\x02")
        if response == b"\x7f\x31\x31":
            return None
        check(response[:4] == b"\x71\x03\xf0\x02" and len(response) == 7,
              f"bad F002 status response {response.hex(' ')}")
        return tuple(response[4:7])

    def nvm_set(self, enabled, timeout=3.0):
        response = self.uds.request(bytes([0x31, 0x01, 0xF0, 0x02, enabled]))
        check(response[:5] == bytes([0x71, 0x01, 0xF0, 0x02, enabled]),
              f"F002 set {enabled} rejected: {response.hex(' ')}")
        deadline = time.monotonic() + timeout
        while True:
            state = self.nvm_status()
            check(state[2] == 0, "SWC reported an NVM write error")
            if state[0] == enabled and state[1] == 0:
                return
            check(time.monotonic() < deadline, f"NVM write still pending after {timeout} s")
            time.sleep(0.02)

    def led_status_while_requested(self, duration=0.6):
        """Send LedRequest=1 cyclically; return (latency to LedStatus=1 or None, last values)."""
        mark, start = self.bus.mark(), time.monotonic()
        while time.monotonic() - start < duration:
            self.send_led(request=1)
            time.sleep(0.02)
        frames = self.bus.since(mark, self.status.frame_id, self.status.is_extended_frame)
        values = [(f.t, self.decode(self.status, f)["LedStatus"]) for f in frames]
        first_on = next((t - start for t, v in values if v == 1), None)
        return first_on, [v for _, v in values[-3:]]

    def close(self):
        self.bus.close()
        if self.console:
            self.console.close()


def read_config(build_dir):
    config = {}
    if build_dir and (Path(build_dir) / "zephyr/.config").is_file():
        for line in (Path(build_dir) / "zephyr/.config").read_text().splitlines():
            if "=" in line and not line.startswith("#"):
                key, value = line.split("=", 1)
                config[key] = value.strip('"')
    return config


def round_half_away(x):
    return int(math.copysign(math.floor(abs(x) + Fraction(1, 2)), x))


# --- tests --------------------------------------------------------------------

def test_boot(ctx):
    console_mark = ctx.reset()
    info("reboot observed on CAN (periodic TX paused and resumed)")
    if not ctx.console:
        raise Skip("rebooted, but no --console given: boot log not checked")
    console = ctx.console
    check(console.wait_for("UDS ready", 3, console_mark), "console: 'UDS ready' not seen")
    lines = console.since(console_mark)
    banner = next((line for line in lines if "Booting Zephyr" in line), None)
    check(banner is not None, "console: Zephyr boot banner not seen")
    info(banner)
    for required in ("ZephyrECU CAN and diagnostics ready", "can_if: Started"):
        check(any(required in line for line in lines), f"console: '{required}' not seen")
    if ctx.config.get("CONFIG_ECU_NVM") == "y":
        check(any("fs_nvs" in line for line in lines), "console: NVS was not mounted")
    errors = [line for line in lines if "<err>" in line]
    check(not errors, f"console errors: {errors}")
    for line in lines:
        if "<wrn>" in line:
            info(f"warning: {line}")


def test_periodic(ctx):
    cyclic = [p for p in ctx.pdus.values() if p["tx"] and p["mode"] in ("PERIODIC", "MIXED")]
    mark = ctx.bus.mark()
    time.sleep(2.0)
    for pdu in cyclic:
        message, period = pdu["message"], pdu["period"]
        frames = ctx.bus.since(mark, message.frame_id, message.is_extended_frame)
        check(len(frames) >= 3, f"{message.name}: only {len(frames)} frames in 2 s")
        check(all(len(f.data) == message.length for f in frames),
              f"{message.name}: DLC differs from DBC ({message.length})")
        hw = all(f.hw is not None for f in frames)
        stamps = [f.hw if hw else f.t for f in frames]
        gaps = [(b - a) * 1000 for a, b in zip(stamps, stamps[1:])]
        mean = sum(gaps) / len(gaps)
        info(f"{message.name} 0x{message.frame_id:X}: {len(frames)} frames, mean "
             f"{mean:.2f} ms (DBC/policy {period} ms), min {min(gaps):.2f}, max {max(gaps):.2f}"
             f" [{'hw' if hw else 'sw'} timestamps]")
        check(abs(mean - period) <= period * 0.05, f"{message.name}: mean period off by > 5 %")
    frames = ctx.bus.since(mark, ctx.status.frame_id, ctx.status.is_extended_frame)
    counters = [ctx.decode(ctx.status, f)["Counter"] for f in frames]
    steps = {(b - a) % 256 for a, b in zip(counters, counters[1:])}
    info(f"StatusPeriodic.Counter steps per frame: {sorted(steps)}")
    check(steps and all(0 < s < 128 for s in steps), "StatusPeriodic.Counter does not advance")


def test_uds(ctx):
    uds = ctx.uds
    cases = [
        ("TesterPresent", b"\x3e\x00", b"\x7e\x00", False),
        ("TesterPresent (functional 0x7DF)", b"\x3e\x00", b"\x7e\x00", True),
        ("ReadDID F186 default session", b"\x22\xf1\x86", b"\x62\xf1\x86\x01", False),
        ("ReadDID F190 identity (multi-frame)", b"\x22\xf1\x90", b"\x62\xf1\x90" + IDENTITY, False),
        ("Unknown DID -> NRC 0x31", b"\x22\xff\xff", b"\x7f\x22\x31", False),
        ("Unsupported service -> NRC 0x11", b"\x11", b"\x7f\x11\x11", False),
        ("Unknown routine -> NRC 0x31", b"\x31\x03\xff\xfe", b"\x7f\x31\x31", False),
    ]
    for name, request, expected, functional in cases:
        response = uds.request(request, functional=functional)
        check(response == expected, f"{name}: got {response.hex(' ')}, expected {expected.hex(' ')}")
        info(f"{name}: OK")
    response = uds.request(b"\x10\x03")
    check(response[:2] == b"\x50\x03", f"extended session: {response.hex(' ')}")
    check(uds.request(b"\x22\xf1\x86") == b"\x62\xf1\x86\x03", "F186 not 03 in extended session")
    response = uds.request(b"\x10\x01")
    check(response[:2] == b"\x50\x01", f"default session: {response.hex(' ')}")
    check(uds.request(b"\x22\xf1\x86") == b"\x62\xf1\x86\x01", "F186 not back to 01")
    info("session control 01 -> 03 -> 01: OK")
    state = uds.request(b"\x31\x03\xf0\x01")
    check(state[:4] == b"\x71\x03\xf0\x01" and len(state) == 5, f"F001 status: {state.hex(' ')}")
    for expected in (1 - state[4], state[4]):
        response = uds.request(b"\x31\x01\xf0\x01")
        check(response == bytes([0x71, 1, 0xF0, 1, expected]), f"F001 toggle: {response.hex(' ')}")
        check(uds.request(b"\x31\x03\xf0\x01")[4] == expected, "F001 status after toggle")
    info("routine F001 diagnostic LED toggle and restore: OK")


def test_led(ctx):
    nvm = ctx.nvm_status()
    if nvm is not None and nvm[0] == 0:
        raise Fail("LED is disabled by its NVM setting (F002); enable it to run this test")
    latency, last = ctx.led_status_while_requested()
    check(latency is not None, "LedStatus never followed LedRequest=1")
    check(last == [1, 1, 1], f"LedStatus not stable at 1: {last}")
    info(f"LedRequest=1 -> LedStatus=1 after {latency * 1000:.1f} ms")
    stop, mark = time.monotonic(), ctx.bus.mark()
    timeout = ctx.pdus["LedCommand"]["timeout"]
    bound = (timeout + LED_TASK_MS + ctx.pdus["StatusPeriodic"]["period"] + 60) / 1000
    _, frame = ctx.bus.wait(lambda f: f.ident == ctx.status.frame_id and
                            ctx.decode(ctx.status, f)["LedStatus"] == 0, bound + 0.5, mark)
    check(frame is not None, "LED did not turn off after LedCommand stopped")
    elapsed = frame.t - stop
    info(f"LedCommand RX timeout ({timeout} ms) -> LedStatus=0 after {elapsed * 1000:.1f} ms "
         f"(bound {bound * 1000:.0f} ms)")
    check(elapsed <= bound, "LED switched off too late after RX timeout")


def test_event(ctx):
    led, event = ctx.led_cmd, ctx.event
    demand_sig = led.get_signal_by_name("Demand")
    value_sig = event.get_signal_by_name("EventValue")
    delay = ctx.pdus["StatusEvent"]["delay"]
    quiet = max(0.1, 3 * delay / 1000 + 0.05)

    def expected_raw(demand):
        raw = led.decode(led.encode({"LedRequest": 0, "Demand": demand}), scaling=False)["Demand"]
        phys = raw * Fraction(str(demand_sig.scale)) + Fraction(str(demand_sig.offset))
        return round_half_away((phys - Fraction(str(value_sig.offset))) /
                               Fraction(str(value_sig.scale)))

    def send(demand):
        mark = ctx.bus.mark()
        ctx.send_led(demand=demand)
        time.sleep(quiet)
        return [(f, ctx.decode(event, f, scaling=False))
                for f in ctx.bus.since(mark, event.frame_id, event.is_extended_frame)]

    # Establish a known state: two distinct values guarantee at least one frame.
    send(-77.7)
    frames = send(-66.6)
    check(len(frames) == 1, f"StatusEvent: expected 1 frame for a new Demand, got {len(frames)}")
    current, count = expected_raw(-66.6), frames[0][1]["EventCount"]
    check(frames[0][1]["EventValue"] == current, "StatusEvent: wrong EventValue for Demand -66.6")
    for demand in (0.0, 12.3, -45.6, 100.0, -100.0, 0.1, 0.2, 0.3, 37.5, 37.5):
        target = expected_raw(demand)
        frames = send(demand)
        if target == current:
            check(not frames, f"Demand {demand}: EventValue unchanged but {len(frames)} frame(s) sent")
            info(f"Demand {demand:7.1f} -> no frame (EventValue unchanged)")
            continue
        count = (count + 1) % 256
        check(len(frames) == 1, f"Demand {demand}: expected 1 frame, got {len(frames)}")
        got = frames[0][1]
        check(got["EventValue"] == target, f"Demand {demand}: EventValue raw {got['EventValue']}, "
              f"expected {target}")
        check(got["EventCount"] == count, f"Demand {demand}: EventCount {got['EventCount']}, "
              f"expected {count}")
        current = target
        phys = target * value_sig.scale + value_sig.offset
        info(f"Demand {demand:7.1f} -> EventValue {phys:8.2f}, EventCount {count}")
    # Burst: ten changes 2 ms apart must coalesce under the min-delay, latest value wins.
    mark, changes = ctx.bus.mark(), 0
    for k in range(10):
        target = expected_raw(30.0 + k)
        changes += target != current
        current = target
        ctx.send_led(demand=30.0 + k)
        time.sleep(0.002)
    time.sleep(quiet + delay / 1000)
    frames = ctx.bus.since(mark, event.frame_id, event.is_extended_frame)
    count = (count + changes) % 256
    check(frames, "burst: no StatusEvent frame")
    last = ctx.decode(event, frames[-1], scaling=False)
    check(last["EventValue"] == current and last["EventCount"] == count,
          f"burst: last frame {last}, expected EventValue {current} EventCount {count}")
    check(len(frames) < changes, f"burst: {len(frames)} frames for {changes} changes, no coalescing")
    if all(f.hw is not None for f in frames):
        gaps = [(b.hw - a.hw) * 1000 for a, b in zip(frames, frames[1:])]
        info(f"burst: {changes} changes -> {len(frames)} frames, gaps {[round(g, 2) for g in gaps]}"
             f" ms (min-delay {delay} ms, hw timestamps)")
        check(all(g >= delay - 1 for g in gaps), "burst: frames closer than min-delay")
    else:
        info(f"burst: {changes} changes -> {len(frames)} frames (no hw timestamps: "
             "min-delay spacing not measured)")


def _require_nvm(ctx):
    state = ctx.nvm_status()
    configured = ctx.config.get("CONFIG_ECU_NVM")
    if state is None:
        check(configured != "y", "build has CONFIG_ECU_NVM=y but routine F002 is missing")
        raise Skip("NVM not available on this build (routine F002 absent)")
    check(configured != "n", "routine F002 present although the build disables NVM")
    return state


def _check_led_disabled(ctx):
    _, last = ctx.led_status_while_requested(duration=0.5)
    check(last and all(v == 0 for v in last), f"LED disabled but LedStatus is {last}")
    time.sleep(0.3)  # let LedCommand expire


def test_nvm_write(ctx):
    original = _require_nvm(ctx)[0]
    try:
        ctx.nvm_set(0)
        info("F002 enable=0 accepted and persisted (pending=0, error=0)")
        _check_led_disabled(ctx)
        info("LedRequest=1 ignored while disabled")
        response = ctx.uds.request(b"\x31\x01\xf0\x02\x02")
        check(response == b"\x7f\x31\x31", f"out-of-range value: {response.hex(' ')}")
        info("F002 value 2 -> NRC 0x31")
    finally:
        ctx.nvm_set(original)


def test_nvm_persistence(ctx):
    original = _require_nvm(ctx)[0]
    if not ctx.can_reset():
        raise Skip("no reset method: persistence across reset not tested")
    try:
        for value in (0, 1):
            ctx.nvm_set(value)
            ctx.reset()
            state = ctx.nvm_status()
            check(state == (value, 0, 0), f"after reset F002 is {state}, expected ({value}, 0, 0)")
            if value == 0:
                _check_led_disabled(ctx)
            else:
                latency, last = ctx.led_status_while_requested()
                check(latency is not None and last == [1, 1, 1], "LED does not work after reset")
                time.sleep(0.3)
            info(f"enable={value} survived reset and is applied to the LED")
    finally:
        ctx.nvm_set(original)


# --- driver -------------------------------------------------------------------

def preflight(args):
    try:
        out = subprocess.run(["ip", "-details", "-json", "link", "show", args.can],
                             capture_output=True, text=True, check=True).stdout
    except (OSError, subprocess.CalledProcessError):
        sys.exit(f"CAN interface {args.can} not found")
    link = json.loads(out)[0]
    data = link.get("linkinfo", {}).get("info_data", {})
    if "UP" not in link.get("flags", []):
        sys.exit(f"{args.can} is down: sudo ip link set {args.can} up type can bitrate 500000")
    state = data.get("state", "?")
    bitrate = data.get("bittiming", {}).get("bitrate")
    print(f"CAN {args.can}: state {state}, bitrate {bitrate}")
    if state not in ("ERROR-ACTIVE", "?"):
        print(f"  note: host controller is {state}; if stale, clear it with "
              f"`sudo ip link set {args.can} down && sudo ip link set {args.can} up`")


def flash(ctx):
    build = Path(ctx.args.build_dir).resolve()
    files = {k: build / "zephyr" / f"zephyr.{k}" for k in ("elf", "hex", "bin")}
    command = ctx.flash_cmd.format(build_dir=shlex.quote(str(build)),
                                   **{k: shlex.quote(str(v)) for k, v in files.items()})
    print(f"Flashing ({ctx.board or 'west'}) ...", flush=True)
    run = subprocess.run(command, shell=True, capture_output=True, text=True, timeout=300)
    if run.returncode != 0 or "verify failed" in (run.stdout + run.stderr).lower():
        sys.exit(f"flash failed ({run.returncode}):\n{(run.stdout + run.stderr)[-2000:]}")
    hb = ctx.status
    _, frame = ctx.bus.wait(lambda f: f.ident == hb.frame_id, 5, ctx.bus.mark())
    if frame is None:
        sys.exit(f"flashed, but no 0x{hb.frame_id:X} traffic within 5 s")
    time.sleep(0.3)


def main():
    parser = argparse.ArgumentParser(description=__doc__,
                                     formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--can", default="can0", help="SocketCAN interface (default can0)")
    parser.add_argument("--console", help="serial console device, e.g. /dev/ttyUSB0")
    parser.add_argument("--baud", type=int, default=115200)
    parser.add_argument("--build-dir", default="build",
                        help="Zephyr build directory, as given to `west build -d` "
                        "(default: build, west's default); provides board, NVM config, flash image")
    parser.add_argument("--board", help="board preset (default: CONFIG_BOARD from --build-dir); "
                        f"presets: {', '.join(BOARDS)}")
    parser.add_argument("--flash", action="store_true", help="flash --build-dir before testing")
    parser.add_argument("--flash-cmd", help="override flash command ({elf} {hex} {bin} {build_dir})")
    parser.add_argument("--reset-cmd", help="override MCU reset command")
    parser.add_argument("--manual-reset", action="store_true",
                        help="prompt to press the reset button when no reset command exists")
    parser.add_argument("--tests", default=",".join(TESTS),
                        help=f"comma-separated subset of: {', '.join(TESTS)}")
    parser.add_argument("--dbc", type=Path, help="DBC (default: dbc/automotive.dbc)")
    parser.add_argument("--policy", type=Path, help="CAN policy YAML (default: dbc/can_policy.yaml)")
    parser.add_argument("--node", help="ECU node name in the DBC")
    args = parser.parse_args()
    selected = [t.strip() for t in args.tests.split(",") if t.strip()]
    unknown = set(selected) - set(TESTS)
    if unknown:
        parser.error(f"unknown tests: {', '.join(sorted(unknown))}")
    if not (Path(args.build_dir) / "zephyr/.config").is_file():
        if args.flash:
            parser.error(f"--flash: no Zephyr build in {args.build_dir}; set --build-dir")
        print(f"note: no Zephyr build in {args.build_dir}: board and NVM config unknown")

    preflight(args)
    ctx = Context(args)
    print(f"Board: {ctx.board or 'unknown'}; reset: "
          f"{'command' if ctx.reset_cmd else 'manual' if args.manual_reset else 'unavailable'}; "
          f"console: {args.console or 'none'}")
    results = []
    try:
        if args.flash:
            flash(ctx)
        for name in TESTS:
            if name not in selected:
                continue
            print(f"[{name}]", flush=True)
            try:
                globals()[f"test_{name}"](ctx)
                results.append((name, "PASS", ""))
            except Skip as reason:
                results.append((name, "SKIP", str(reason)))
            except Fail as reason:
                results.append((name, "FAIL", str(reason)))
            print(f"  -> {results[-1][1]} {results[-1][2]}".rstrip(), flush=True)
    finally:
        ctx.close()
    print("\nSummary")
    for name, status, reason in results:
        print(f"  {status:4}  {name}{'  (' + reason + ')' if reason else ''}")
    failed = any(status == "FAIL" for _, status, _ in results)
    print("RESULT:", "FAIL" if failed else "PASS")
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
