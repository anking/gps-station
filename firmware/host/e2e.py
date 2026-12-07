#!/usr/bin/env python3
"""
End-to-end checks of the base station core against a software ZED-F9P and a fake NTRIP caster, on a PC.

    make -C firmware/host e2e

These run the same C code as the firmware, apart from the serial port and the web UI.
"""
import json
import os
import socket
import subprocess
import sys
import math
import threading
import time

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from f9p_sim import (  # noqa: E402
    CLS_CFG, LEGACY_CFG, RTCM_RATE_KEYS, SECOND_BAND_KEYS, TMODE_MODE, UART1_BAUDRATE, UART1OUTPROT_NMEA,
    UART1OUTPROT_RTCM3X, UART1OUTPROT_UBX, F9pSim, crc24q,
)

# A survey waits for a fix to hold steady this long, here, rather than the firmware's 30 seconds
SETTLE_MS = "1500"

# The real base's antenna, and the height its fixed position had for weeks: 251 m too low
ANTENNA = (40.60288940, -80.07347971, 285.474)
WRONG_HEIGHT = "34.4"

HOST = None
RESULTS = {}


class Caster:
    """Answers NTRIP handshakes the way a scenario asks and records what it received."""

    def __init__(self, reply=b"ICY 200 OK\r\n"):
        self.reply = reply
        self.requests = []
        self.received = bytearray()
        self.connections = []
        self.closed = 0
        self.attempt_times = []
        self.server = socket.create_server(("127.0.0.1", 0))
        self.port = self.server.getsockname()[1]
        self.running = True
        threading.Thread(target=self._accept, daemon=True).start()

    def _accept(self):
        while self.running:
            try:
                conn, _ = self.server.accept()
            except OSError:
                return
            threading.Thread(target=self._serve, args=(conn,), daemon=True).start()

    def _serve(self, conn):
        self.attempt_times.append(time.monotonic())
        data = b""
        while b"\r\n\r\n" not in data:
            try:
                chunk = conn.recv(4096)
            except OSError:
                return
            if not chunk:
                return
            data += chunk
        head, _, rest = data.partition(b"\r\n\r\n")
        self.requests.append(head.decode("ascii", "replace") + "\r\n\r\n")
        conn.sendall(self.reply)
        if not self.reply.startswith(b"ICY"):
            conn.close()
            return
        self.connections.append(conn)
        self.received.extend(rest)
        try:
            while True:
                chunk = conn.recv(4096)
                if not chunk:
                    break
                self.received.extend(chunk)
        except OSError:
            pass
        self.closed += 1

    def drop_all(self):
        for conn in self.connections:
            try:
                conn.shutdown(socket.SHUT_RDWR)
                conn.close()
            except OSError:
                pass
        self.connections.clear()

    def close(self):
        self.running = False
        self.server.close()
        self.drop_all()


def free_port():
    with socket.create_server(("127.0.0.1", 0)) as server:
        return server.getsockname()[1]


class Rover:
    """Connects to the base directly, the way the mower does, and keeps what it receives."""

    def __init__(self, port, request=b"GET /base HTTP/1.0\r\nUser-Agent: NTRIP test\r\nAccept: */*\r\nConnection: close\r\n\r\n"):
        deadline = time.monotonic() + 10
        while True:
            try:
                self.sock = socket.create_connection(("127.0.0.1", port), timeout=5)
                break
            except OSError:
                if time.monotonic() > deadline:
                    raise
                time.sleep(0.1)
        self.received = bytearray()
        self.hung_up = False
        if request:
            self.sock.sendall(request)
        threading.Thread(target=self._read, daemon=True).start()

    def _read(self):
        self.sock.settimeout(None)
        try:
            while True:
                chunk = self.sock.recv(4096)
                if not chunk:
                    break
                self.received.extend(chunk)
        except OSError:
            pass
        self.hung_up = True

    @property
    def stream(self):
        return bytes(self.received)[len(STREAM_REPLY):]

    def close(self):
        try:
            self.sock.shutdown(socket.SHUT_RDWR)
        except OSError:
            pass
        self.sock.close()


STREAM_REPLY = b"ICY 200 OK\r\n\r\n"


def complete_frames(data):
    """The part of data that ends on a frame boundary, because a read can stop part way through a frame."""
    data = bytes(data)
    end = 0
    while end + 3 <= len(data):
        frame_end = end + (((data[end + 1] & 3) << 8) | data[end + 2]) + 6
        if frame_end > len(data):
            break
        end = frame_end
    return data[:end]


class Base:
    def __init__(self, sim, caster, *args):
        self.lines = []
        self.errors = []
        self.signals = {}
        self.process = subprocess.Popen(
            [HOST, "--serial", sim.path, "--host", "127.0.0.1", "--port", str(caster.port), "--mount", "TEST", "--password", "secret",
             "--settle-ms", SETTLE_MS, *args],
            stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True, bufsize=1)
        threading.Thread(target=self._read_status, daemon=True).start()
        threading.Thread(target=self._read_errors, daemon=True).start()

    def _read_status(self):
        for line in self.process.stdout:
            if line.startswith("SIGNALS "):
                self.signals = json.loads(line[len("SIGNALS "):])
            else:
                self.lines.append(json.loads(line))

    def _read_errors(self):
        for line in self.process.stderr:
            self.errors.append(line)

    @property
    def status(self):
        return self.lines[-1] if self.lines else {}

    def send(self, command):
        self.process.stdin.write(command + "\n")
        self.process.stdin.flush()

    def stop(self):
        if sys.exc_info()[0] is not None:
            print(f"--- last status: {self.status}\n--- stderr: {''.join(self.errors)[-1500:]}", flush=True)
        self.process.kill()
        self.process.wait()


def wait_for(condition, timeout, what):
    deadline = time.monotonic() + timeout
    while time.monotonic() < deadline:
        if condition():
            return
        time.sleep(0.05)
    raise AssertionError(f"timed out after {timeout}s waiting for {what}")


def check(condition, what):
    if not condition:
        raise AssertionError(what)


def whole_frames(data):
    """True when data is an unbroken run of complete RTCM3 frames with correct CRCs."""
    data = bytes(data)
    i = 0
    while i < len(data):
        if data[i] != 0xD3 or i + 3 > len(data):
            return False
        end = i + (((data[i + 1] & 3) << 8) | data[i + 2]) + 6
        if end > len(data) or crc24q(data[i:end - 3]) != int.from_bytes(data[end - 3:end], "big"):
            return False
        i = end
    return True


# Scenarios ----------------------------------------------------------------------------------------

def survey_then_upload():
    caster, sim = Caster(), F9pSim(survey_seconds=2)
    base = Base(sim, caster, "--survey", "3000:2")
    try:
        wait_for(lambda: base.status.get("phase") == "surveying", 10, "survey to start")
        check(sim.survey_settings == (2, 30000), f"survey settings on the module: {sim.survey_settings}")
        wait_for(lambda: base.status.get("survey_elapsed_s", 0) >= 1, 5, "survey progress")
        check(base.status["survey_accuracy_m"] == 2.5, f"survey accuracy {base.status}")
        check(len(caster.attempt_times) == 0, "must not connect before corrections flow")
        wait_for(lambda: len(caster.requests) == 1, 15, "caster connection after the survey")
        check(caster.requests[0].startswith("SOURCE secret /TEST\r\n"), f"bad login: {caster.requests[0]!r}")
        wait_for(lambda: len(caster.received) >= 400, 10, "corrections at the caster")
        check(whole_frames(caster.received), "the caster must receive whole, valid frames")
        check(sim.rate_ms == 1000, f"base should run at 1 Hz, got {sim.rate_ms} ms")
        check(sim.config[UART1_BAUDRATE] == 230400, f"UART1 speed {sim.config[UART1_BAUDRATE]}")
        check((sim.config[UART1OUTPROT_UBX], sim.config[UART1OUTPROT_NMEA], sim.config[UART1OUTPROT_RTCM3X]) == (1, 0, 1),
              "UART1 output must be UBX and RTCM only")
        check({t: sim.config[k] for t, k in RTCM_RATE_KEYS.items()} == {1005: 1, 1074: 1, 1084: 1, 1094: 1, 1124: 1, 1230: 10},
              f"correction rates {[(t, sim.config[k]) for t, k in RTCM_RATE_KEYS.items()]}")
        check(not any(c[0] == CLS_CFG and c[1] in LEGACY_CFG for c in sim.commands), "only CFG-VALSET and CFG-VALGET, no old messages")
        check(any(c[0] == 0x01 and c[1] == 0x35 for c in sim.commands), "the satellite list must be asked for")
        wait_for(lambda: base.status.get("have_position"), 5, "position")
        check(abs(base.status["lat"] - 40.1234567) < 1e-6, f"latitude {base.status}")
        check(base.status["height_m"] == 300.0, f"height in meters {base.status}")
        check(base.status["height_msl_m"] == 266.0, f"height above sea level {base.status}")
        check(base.status["accuracy_m"] == 1.4, f"accuracy in meters {base.status}")
        check(base.status["satellites"] == 24, f"satellites {base.status}")
        check(base.status["caster_connected"] is True, f"connected {base.status}")
        check(base.status["errors"] == [], f"errors {base.status}")
        check(0 <= base.status["sent_age_ms"] < 3000, f"sent age {base.status}")
    finally:
        base.stop(), sim.close(), caster.close()


def fixed_from_start_skips_the_survey():
    caster, sim = Caster(), F9pSim(survey_seconds=999)
    base = Base(sim, caster, "--fixed", "-33.8688000:151.2093000:58.5")
    try:
        wait_for(lambda: sim.mode == 2, 5, "fixed mode")
        lat, lon, height, _, _, _, lla = sim.fixed_position
        check((lat, lon, height, lla) == (-338688000, 1512093000, 5850, True), f"position {sim.fixed_position}")
        wait_for(lambda: len(caster.received) > 200, 10, "corrections without a survey")
        check(whole_frames(caster.received), "whole frames")
        check(all(c[1] != 0x3B for c in sim.commands), "fixed mode must not poll the survey")
        check(base.status["mode"] == "fixed", f"mode {base.status}")
    finally:
        base.stop(), sim.close(), caster.close()


def switch_to_fixed_while_running():
    caster, sim = Caster(), F9pSim(survey_seconds=1)
    base = Base(sim, caster, "--survey", "3000:1")
    try:
        wait_for(lambda: len(caster.received) > 0, 15, "corrections before the change")
        # A trailing zero and a negative longitude: the old parser turned these into the wrong place
        base.send("FIXED 40.1234560 -80.1234567 300.25")
        wait_for(lambda: sim.mode == 2, 5, "fixed mode on the module")
        check(sim.fixed_position[:3] == (401234560, -801234567, 30025), f"position {sim.fixed_position}")
        # The old connection must close first or the caster reports the mountpoint as taken
        wait_for(lambda: caster.closed == 1, 5, "old connection closed")
        wait_for(lambda: len(caster.requests) == 2, 10, "reconnect at once")
        before = len(caster.received)
        wait_for(lambda: len(caster.received) > before + 200, 10, "corrections in fixed mode")

        base.send("SURVEY 2000 1")
        wait_for(lambda: sim.mode == 1, 15, "back to survey, from a settled fix")
        check(sim.survey_settings == (1, 20000), f"new survey settings {sim.survey_settings}")
        wait_for(lambda: len(caster.requests) == 3, 15, "reconnect after the survey")
    finally:
        base.stop(), sim.close(), caster.close()


def bad_position_changes_nothing():
    caster, sim = Caster(), F9pSim(survey_seconds=1)
    base = Base(sim, caster, "--survey", "3000:1")
    try:
        wait_for(lambda: len(caster.received) > 0, 15, "corrections")
        base.send("FIXED 95.0 10.0 300")
        wait_for(lambda: "INVALID_FIXED_POSITION" in base.status.get("errors", []), 3, "error shown")
        check(sim.mode == 1, "the module must not be touched")
        check(len(caster.requests) == 1, "the connection must not be touched")
        before = len(caster.received)
        wait_for(lambda: len(caster.received) > before + 200, 10, "corrections carrying on")
    finally:
        base.stop(), sim.close(), caster.close()


def reconnects_after_a_drop_without_resurveying():
    caster, sim = Caster(), F9pSim(survey_seconds=1)
    base = Base(sim, caster, "--survey", "3000:1")
    try:
        wait_for(lambda: len(caster.received) > 0, 15, "first connection")
        svin_polls = sum(1 for c in sim.commands if c[1] == 0x3B)
        caster.drop_all()
        wait_for(lambda: "NTRIP_CONNECTION_ERROR" in base.status.get("errors", []), 5, "error after the drop")
        time.sleep(5)
        check(len(caster.attempt_times) == 1, "must wait before reconnecting")
        wait_for(lambda: len(caster.requests) == 2, 15, "reconnect")
        before = len(caster.received)
        wait_for(lambda: len(caster.received) > before + 200, 10, "corrections after the reconnect")
        check(sum(1 for c in sim.commands if c[1] == 0x3B) == svin_polls, "a caster drop must not restart the survey")
        wait_for(lambda: base.status.get("errors") == [], 3, "error cleared")
    finally:
        base.stop(), sim.close(), caster.close()


def backs_off_when_refused():
    caster, sim = Caster(reply=b"ERROR - Bad Password\r\n"), F9pSim(survey_seconds=1)
    base = Base(sim, caster, "--survey", "3000:1")
    try:
        wait_for(lambda: len(caster.attempt_times) == 2, 30, "second attempt")
        gap = caster.attempt_times[1] - caster.attempt_times[0]
        check(gap >= 14, f"retry too fast: {gap:.1f}s")
        check(base.status["caster_message"] == "ERROR - Bad Password", f"reason shown {base.status}")
        check("NTRIP_CONNECTION_ERROR" in base.status["errors"], f"errors {base.status}")
        time.sleep(5)
        check(len(caster.attempt_times) == 2, "the wait must grow")
    finally:
        base.stop(), sim.close(), caster.close()


def stops_retrying_when_banned():
    caster, sim = Caster(reply=b"HTTP/1.1 403 Forbidden\r\n\r\nYour IP has been banned\r\n"), F9pSim(survey_seconds=1)
    base = Base(sim, caster, "--survey", "3000:1")
    try:
        wait_for(lambda: "NTRIP_BANNED" in base.status.get("errors", []), 15, "banned flag")
        time.sleep(20)
        check(len(caster.attempt_times) == 1, f"must not retry while banned, saw {len(caster.attempt_times)}")
    finally:
        base.stop(), sim.close(), caster.close()


def damaged_frames_never_reach_the_caster():
    caster, sim = Caster(), F9pSim(survey_seconds=1)
    base = Base(sim, caster, "--survey", "3000:1")
    try:
        wait_for(lambda: len(caster.received) > 0, 15, "corrections")
        sim.damage_next_frame = True
        wait_for(lambda: base.status.get("rtcm_errors") == 1, 5, "damaged frame counted")
        before = len(caster.received)
        wait_for(lambda: len(caster.received) > before + 300, 10, "corrections carrying on")
        check(whole_frames(caster.received), "only valid frames at the caster")
    finally:
        base.stop(), sim.close(), caster.close()


def recovers_from_a_module_power_cycle():
    caster, sim = Caster(), F9pSim(survey_seconds=1)
    base = Base(sim, caster, "--survey", "3000:1")
    try:
        wait_for(lambda: len(caster.received) > 0, 15, "corrections")
        sim.silent = True
        sim.power_cycle()
        wait_for(lambda: base.status.get("phase") == "finding_module", 10, "noticing the silence")
        check(base.status["caster_connected"] is False, "stop streaming")
        time.sleep(1)
        sim.silent = False
        wait_for(lambda: sim.mode == 1, 15, "reconfigured")
        before = len(caster.received)
        wait_for(lambda: len(caster.received) > before + 200, 45, "corrections again")
    finally:
        base.stop(), sim.close(), caster.close()


def stays_off_the_caster_while_the_module_is_silent():
    caster, sim = Caster(), F9pSim()
    sim.silent = True
    base = Base(sim, caster)
    try:
        wait_for(lambda: "GPS_NOT_CONNECTED" in base.status.get("errors", []), 10, "module not found")
        check(len(caster.attempt_times) == 0, "must not connect")
    finally:
        base.stop(), sim.close(), caster.close()


def waits_for_the_network():
    open("/tmp/base-network-down", "w").close()
    caster, sim = Caster(), F9pSim(survey_seconds=1)
    base = Base(sim, caster, "--survey", "3000:1")
    try:
        wait_for(lambda: "NETWORK_DOWN" in base.status.get("errors", []), 15, "network error")
        time.sleep(1)
        check(len(caster.attempt_times) == 0, "must not connect")
        os.remove("/tmp/base-network-down")
        wait_for(lambda: len(caster.received) > 0, 10, "corrections once the network is back")
    finally:
        base.stop(), sim.close(), caster.close()
        if os.path.exists("/tmp/base-network-down"):
            os.remove("/tmp/base-network-down")


def unconfigured_never_connects():
    caster, sim = Caster(), F9pSim(survey_seconds=1)
    process = subprocess.Popen([HOST, "--serial", sim.path, "--host", "127.0.0.1", "--port", str(caster.port), "--mount", "", "--password", ""],
                               stdout=subprocess.PIPE, text=True)
    try:
        line = process.stdout.readline()
        check("NTRIP_NOT_CONFIGURED" in line, f"status {line}")
        time.sleep(2)
        check(len(caster.attempt_times) == 0, "must not connect")
    finally:
        process.kill(), process.wait(), sim.close(), caster.close()


def rover_gets_whole_frames_alongside_the_caster():
    caster, sim, port = Caster(), F9pSim(survey_seconds=1), free_port()
    base = Base(sim, caster, "--survey", "3000:1", "--direct-port", str(port))
    rover = Rover(port)
    try:
        wait_for(lambda: bytes(rover.received).startswith(STREAM_REPLY), 5, "the reply to the rover")
        wait_for(lambda: base.status.get("direct_rovers") == 1, 3, "the rover in the status")
        check(base.status["direct_port"] == port, f"port in the status {base.status}")
        wait_for(lambda: len(rover.stream) > 400, 15, "corrections at the rover")
        wait_for(lambda: len(caster.received) > 400, 10, "corrections at the caster as well")
        frames = complete_frames(rover.stream)
        check(len(frames) > 0 and whole_frames(frames), "the rover must receive whole, valid frames")
        check(base.status["errors"] == [], f"errors {base.status}")

        rover.close()
        wait_for(lambda: base.status.get("direct_rovers") == 0, 3, "the rover leaving")
        before = len(caster.received)
        wait_for(lambda: len(caster.received) > before + 200, 10, "the caster unaffected")

        again = Rover(port)
        wait_for(lambda: len(again.stream) > 200, 10, "a rover coming back")
        again.close()
    finally:
        rover.close(), base.stop(), sim.close(), caster.close()


def rover_is_served_with_no_caster_set_up():
    caster, sim, port = Caster(), F9pSim(survey_seconds=1), free_port()
    process = subprocess.Popen([HOST, "--serial", sim.path, "--host", "127.0.0.1", "--port", str(caster.port), "--mount", "", "--password", "",
                                "--survey", "3000:1", "--direct-port", str(port), "--settle-ms", SETTLE_MS],
                               stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    rover = Rover(port)
    try:
        wait_for(lambda: len(rover.stream) > 400, 15, "corrections at the rover")
        frames = complete_frames(rover.stream)
        check(len(frames) > 0 and whole_frames(frames), "whole frames")
        check(len(caster.attempt_times) == 0, "must not connect to the caster")
    finally:
        rover.close(), process.kill(), process.wait(), sim.close(), caster.close()


def rover_carries_on_when_the_caster_refuses():
    caster, sim, port = Caster(reply=b"ERROR - Bad Password\r\n"), F9pSim(survey_seconds=1), free_port()
    base = Base(sim, caster, "--survey", "3000:1", "--direct-port", str(port))
    rover = Rover(port)
    try:
        wait_for(lambda: "NTRIP_CONNECTION_ERROR" in base.status.get("errors", []), 15, "the caster refusing")
        before = len(rover.stream)
        wait_for(lambda: len(rover.stream) > before + 300, 10, "corrections at the rover regardless")
        check(base.status["direct_rovers"] == 1, f"still connected {base.status}")
    finally:
        rover.close(), base.stop(), sim.close(), caster.close()


def rover_stays_connected_through_a_module_power_cycle():
    caster, sim, port = Caster(), F9pSim(survey_seconds=1), free_port()
    base = Base(sim, caster, "--survey", "3000:1", "--direct-port", str(port))
    rover = Rover(port)
    try:
        wait_for(lambda: len(rover.stream) > 0, 15, "corrections")
        sim.silent = True
        sim.power_cycle()
        wait_for(lambda: base.status.get("phase") == "finding_module", 10, "noticing the silence")
        check(not rover.hung_up, "the rover's connection has done nothing wrong")
        sim.silent = False
        before = len(rover.stream)
        wait_for(lambda: len(rover.stream) > before + 200, 45, "corrections again, with no reconnect")
    finally:
        rover.close(), base.stop(), sim.close(), caster.close()


def a_new_rover_takes_the_place_of_the_oldest():
    caster, sim, port = Caster(), F9pSim(survey_seconds=1), free_port()
    base = Base(sim, caster, "--survey", "3000:1", "--direct-port", str(port))
    first = Rover(port)
    second, third = None, None
    try:
        wait_for(lambda: base.status.get("direct_rovers") == 1, 5, "the first rover")
        time.sleep(0.1)
        second = Rover(port)
        wait_for(lambda: base.status.get("direct_rovers") == 2, 5, "the second rover")
        time.sleep(0.1)
        third = Rover(port)
        wait_for(lambda: first.hung_up, 5, "the oldest rover dropped")
        wait_for(lambda: bytes(third.received).startswith(STREAM_REPLY), 5, "the newest rover answered")
        check(not second.hung_up, "only the oldest goes")
    finally:
        for rover in (first, second, third):
            if rover:
                rover.close()
        base.stop(), sim.close(), caster.close()


def anything_else_is_turned_away():
    caster, sim, port = Caster(), F9pSim(survey_seconds=1), free_port()
    base = Base(sim, caster, "--survey", "3000:1", "--direct-port", str(port))
    rovers = []
    try:
        # One at a time, because a new connection can take the place of the oldest
        for request, reply in ((b"GET / HTTP/1.0\r\n\r\n", b"HTTP/1.0 400"), (b"SOURCE secret /base\r\n\r\n", b"HTTP/1.0 400"), (b"X" * 400, b"")):
            rover = Rover(port, request=request)
            rovers.append(rover)
            wait_for(lambda: rover.hung_up, 5, f"{request[:20]!r} closed")
            check(bytes(rover.received).startswith(reply), f"reply to {request[:20]!r}: {bytes(rover.received)!r}")
            check(STREAM_REPLY not in bytes(rover.received), "no corrections for it")
        silent = Rover(port, request=b"")
        rovers.append(silent)
        wait_for(lambda: silent.hung_up, 10, "a connection that says nothing closed")
        check(not silent.received, "nothing sent before it asks")
        check(base.status.get("direct_rovers") == 0, f"status {base.status}")
    finally:
        for rover in rovers:
            rover.close()
        base.stop(), sim.close(), caster.close()


def band_layers(sim):
    """The layers of each CFG-VALSET that changed the bands, as the rest of the set-up uses it too."""
    return [layers for layers, changes in sim.valsets if SECOND_BAND_KEYS[0] in changes]


def turns_the_second_band_on():
    # As found on the real base: a module set to L1 only, so the corrections carried nothing else
    caster, sim = Caster(), F9pSim(survey_seconds=1, second_band=False)
    base = Base(sim, caster, "--survey", "3000:1")
    try:
        wait_for(lambda: base.signals.get("second_band") == "off", 15, "the band settings read")
        check(base.signals["settings"][0] == [0, 1, 1, 0], f"GPS settings {base.signals['settings']}")
        wait_for(lambda: "SINGLE_BAND" in base.status.get("errors", []), 30, "the single band warning")
        check(base.status["bands"]["second"] == "off", f"bands {base.status['bands']}")
        check(base.status["bands"]["l1"] == [24, 24, 42] and base.status["bands"]["l2"] == [0, 0, 0], f"bands {base.status['bands']}")
        check(base.signals["request"] == "none", f"request {base.signals}")

        before = len(caster.received)
        base.send("SECOND_BAND")
        wait_for(lambda: base.signals.get("request") == "saved", 8, "the module saving it")
        check(band_layers(sim) == [0x07], f"layers {band_layers(sim)}")
        check(all(sim.saved[key] == 1 for key in SECOND_BAND_KEYS), "kept through a power cut")
        wait_for(lambda: base.signals.get("second_band") == "on", 8, "the settings read again")
        wait_for(lambda: "SINGLE_BAND" not in base.status.get("errors", []), 10, "the warning gone")
        check(base.status["bands"]["l2"][0] == 24, f"second band heard {base.status['bands']}")
        # The list is printed less often than the status
        wait_for(lambda: any(s[2] == 2 for s in base.signals["signals"]), 5, "second band signals in the list")
        wait_for(lambda: len(caster.received) > before + 300, 10, "corrections carrying on")
    finally:
        base.stop(), sim.close(), caster.close()


def second_band_on_until_power_off_when_the_module_will_not_save_it():
    caster, sim = Caster(), F9pSim(survey_seconds=1, second_band=False)
    sim.refuse_flash = True
    base = Base(sim, caster, "--survey", "3000:1")
    try:
        wait_for(lambda: base.signals.get("second_band") == "off", 15, "the band settings read")
        base.send("SECOND_BAND")
        wait_for(lambda: base.signals.get("request") == "on_until_power_off", 8, "the module taking it for now")
        check(band_layers(sim) == [0x07, 0x01], f"layers {band_layers(sim)}")
        check(all(sim.config[key] == 1 for key in SECOND_BAND_KEYS), "on in use")
        check(all(sim.saved[key] == 0 for key in SECOND_BAND_KEYS), "not saved")
        wait_for(lambda: base.signals.get("second_band") == "on", 8, "the settings read again")
    finally:
        base.stop(), sim.close(), caster.close()


def an_antenna_for_l1_only_still_warns():
    # The setting is right, but nothing comes through on the second band
    caster, sim = Caster(), F9pSim(survey_seconds=1, antenna_second_band=False)
    base = Base(sim, caster, "--survey", "3000:1")
    try:
        wait_for(lambda: base.signals.get("second_band") == "on", 15, "the band settings read")
        wait_for(lambda: "SINGLE_BAND" in base.status.get("errors", []), 30, "the single band warning")
        check(not band_layers(sim), "the bands are not changed on the module by itself")
    finally:
        base.stop(), sim.close(), caster.close()


def check_of(base):
    return base.status.get("position_check", {})


def warns_when_the_fixed_position_is_far():
    caster, sim = Caster(), F9pSim(latitude=ANTENNA[0], longitude=ANTENNA[1], height_m=ANTENNA[2])
    base = Base(sim, caster, "--fixed", f"{ANTENNA[0]:.8f}:{ANTENNA[1]:.8f}:{WRONG_HEIGHT}")
    try:
        wait_for(lambda: check_of(base).get("state") == "ok", 15, "an estimate from the standalone fix")
        first_estimate = time.monotonic()
        c = check_of(base)
        check(c["source"] == "standalone" and c["satellites"] == 21, f"source {c}")
        check(abs(c["up_m"] - 251.07) < 0.2 and abs(c["east_m"]) < 0.2 and abs(c["north_m"]) < 0.2, f"estimate {c}")
        check(c["words"] == "the fixed position looks about 250 m too low", f"words {c}")
        # The residuals say the same, alongside
        wait_for(lambda: "fit" in check_of(base), 10, "the residuals' answer alongside")
        east, north, up = check_of(base)["fit"]
        check(abs(up - 251.07) < 2 and abs(east) < 1.5 and abs(north) < 1.5, f"fit {check_of(base)}")
        check("BASE_POSITION_FAR" not in base.status["errors"], "not before it has lasted a minute")
        wait_for(lambda: len(caster.received) > 0, 10, "corrections carrying on meanwhile")

        wait_for(lambda: "BASE_POSITION_FAR" in base.status.get("errors", []), 80, "the warning")
        check(time.monotonic() - first_estimate > 50, "raised only once it has lasted")
        check(check_of(base)["state"] == "far", f"check {check_of(base)}")

        # The right height: the warning goes with the old position, and the new one is checked afresh
        base.send(f"FIXED {ANTENNA[0]:.8f} {ANTENNA[1]:.8f} {ANTENNA[2]}")
        wait_for(lambda: "BASE_POSITION_FAR" not in base.status.get("errors", []), 5, "the warning gone")
        wait_for(lambda: check_of(base).get("state") == "ok" and abs(check_of(base)["up_m"]) < 2, 20, "the new position checked")
        check(check_of(base)["words"] == "the fixed position looks right, to within a few meters", f"words {check_of(base)}")
    finally:
        base.stop(), sim.close(), caster.close()


def estimates_a_small_offset_without_warning():
    # As the survey of 2026-12-06 that ended 13 m south-west of the antenna, on a module without the standalone output,
    # so the residuals are all there is
    latitude, longitude, height = ANTENNA
    given_latitude = latitude - 9.19 / 111320.0
    given_longitude = longitude - 9.19 / (111320.0 * math.cos(math.radians(given_latitude)))
    caster, sim = Caster(), F9pSim(latitude=latitude, longitude=longitude, height_m=height, standalone=False)
    base = Base(sim, caster, "--fixed", f"{given_latitude:.9f}:{given_longitude:.9f}:{height}")
    try:
        wait_for(lambda: check_of(base).get("state") == "ok" and check_of(base).get("satellites", 0) > 0, 15, "an estimate")
        time.sleep(6)  # A second satellite list, averaged in
        c = check_of(base)
        check(c["source"] == "residuals" and "fit" not in c, f"source {c}")
        check(abs(c["east_m"] - 9.19) < 1.5 and abs(c["north_m"] - 9.19) < 1.5 and abs(c["up_m"]) < 2, f"estimate {c}")
        check(c["words"] == "the fixed position looks about 13 m south-west of the antenna", f"words {c}")
        check(c["satellites"] == 21, f"the satellites the module uses {c}")
        check("BASE_POSITION_FAR" not in base.status["errors"], f"errors {base.status['errors']}")
        # The refused setting changed nothing else, and the standalone fix is not asked for
        check(base.status["phase"] == "running" and len(caster.received) > 0, f"running {base.status}")
        check(not any(c[0] == 0x29 for c in sim.commands), "no NAV2 polls to a module without it")
    finally:
        base.stop(), sim.close(), caster.close()


def a_survey_that_ended_off_is_found_out():
    # As on 2026-12-06: a survey that ends 13 m south-west of the antenna and 167 m below it, sure of itself all the same
    caster, sim = Caster(), F9pSim(survey_seconds=1, latitude=ANTENNA[0], longitude=ANTENNA[1], height_m=ANTENNA[2],
                                   survey_error=(-9.19, -9.19, -167.0))
    base = Base(sim, caster, "--survey", "2000:1")
    try:
        wait_for(lambda: check_of(base).get("state") == "ok", 25, "the survey's result checked")
        c = check_of(base)
        check(c["source"] == "standalone", f"source {c}")
        check(abs(c["east_m"] - 9.19) < 0.2 and abs(c["north_m"] - 9.19) < 0.2 and abs(c["up_m"] - 167) < 0.2, f"estimate {c}")
        check(c["words"] == "the surveyed position looks about 170 m too low", f"words {c}")
        wait_for(lambda: "BASE_POSITION_FAR" in base.status.get("errors", []), 80, "the warning")
        check(check_of(base)["state"] == "far", f"check {check_of(base)}")
    finally:
        base.stop(), sim.close(), caster.close()


def passes_on_the_modules_own_warning():
    # A module with neither the standalone output nor residuals: its own warning is all there is, and is enough
    caster, sim = Caster(), F9pSim(latitude=ANTENNA[0], longitude=ANTENNA[1], height_m=ANTENNA[2], standalone=False,
                                   residuals=False, own_check=True)
    base = Base(sim, caster, "--fixed", f"{ANTENNA[0]:.8f}:{ANTENNA[1]:.8f}:{WRONG_HEIGHT}")
    try:
        wait_for(lambda: "BASE_POSITION_FAR" in base.status.get("errors", []), 20, "the module's warning passed on")
        check(base.status.get("module_message") == "Base station position seems incorrect", f"message {base.status}")
        wait_for(lambda: check_of(base).get("state") == "no_residuals", 10, "the residuals found missing")
        wait_for(lambda: len(caster.received) > 0, 10, "corrections carrying on")
    finally:
        base.stop(), sim.close(), caster.close()


def a_survey_starts_from_a_restart_and_a_steady_fix():
    caster, sim = Caster(), F9pSim(survey_seconds=1, latitude=ANTENNA[0], longitude=ANTENNA[1], height_m=ANTENNA[2])
    base = Base(sim, caster, "--fixed", f"{ANTENNA[0]:.8f}:{ANTENNA[1]:.8f}:{WRONG_HEIGHT}")
    try:
        wait_for(lambda: len(caster.received) > 0, 10, "corrections at the fixed position")
        check(not any(e[0] == "restart" for e in sim.events), "a fixed position needs no restart")

        base.send("SURVEY 2000 1")
        wait_for(lambda: base.status.get("phase") == "settling", 5, "settling before the survey")
        wait_for(lambda: sim.mode == 1, 15, "the survey started")
        # The mode off, then the GNSS restarted without its last position, then the survey: never straight from fixed
        modes = [(i, e[1][TMODE_MODE]) for i, e in enumerate(sim.events) if e[0] == "valset" and TMODE_MODE in e[1]]
        restarts = [(i, e[1], e[2]) for i, e in enumerate(sim.events) if e[0] == "restart"]
        check(len(restarts) == 1 and restarts[0][1:] == (0x0010, 0x02), f"restarts {restarts}")
        survey_at = [i for i, mode in modes if mode == 1][-1]
        off_at = [i for i, mode in modes if mode == 0][-1]
        check(off_at < restarts[0][0] < survey_at, f"order: modes {modes}, restarts {restarts}")
        check(sim.config[TMODE_MODE] == 1 and sim.survey_settings == (1, 20000), f"survey {sim.survey_settings}")

        # Then corrections again, from the surveyed position, which is checked the same way and found right
        wait_for(lambda: len(caster.requests) == 2, 15, "reconnect after the survey")
        wait_for(lambda: check_of(base).get("state") == "ok", 15, "the survey's result checked")
        check(check_of(base)["words"] == "the surveyed position looks right, to within a few meters", f"words {check_of(base)}")
        check(len(restarts) == len([e for e in sim.events if e[0] == "restart"]), "one restart for one survey")
    finally:
        base.stop(), sim.close(), caster.close()


SCENARIOS = [
    warns_when_the_fixed_position_is_far,
    estimates_a_small_offset_without_warning,
    a_survey_that_ended_off_is_found_out,
    passes_on_the_modules_own_warning,
    a_survey_starts_from_a_restart_and_a_steady_fix,
    turns_the_second_band_on,
    second_band_on_until_power_off_when_the_module_will_not_save_it,
    an_antenna_for_l1_only_still_warns,
    rover_gets_whole_frames_alongside_the_caster,
    rover_is_served_with_no_caster_set_up,
    rover_carries_on_when_the_caster_refuses,
    rover_stays_connected_through_a_module_power_cycle,
    a_new_rover_takes_the_place_of_the_oldest,
    anything_else_is_turned_away,
    survey_then_upload,
    fixed_from_start_skips_the_survey,
    switch_to_fixed_while_running,
    bad_position_changes_nothing,
    reconnects_after_a_drop_without_resurveying,
    backs_off_when_refused,
    stops_retrying_when_banned,
    damaged_frames_never_reach_the_caster,
    recovers_from_a_module_power_cycle,
    stays_off_the_caster_while_the_module_is_silent,
    unconfigured_never_connects,
    waits_for_the_network,
]


def main():
    global HOST
    HOST = os.path.abspath(sys.argv[1])
    only = sys.argv[2:] or None

    def run(scenario):
        start = time.monotonic()
        try:
            scenario()
            RESULTS[scenario.__name__] = f"PASS {time.monotonic() - start:5.1f}s"
        except Exception as e:  # noqa: BLE001
            RESULTS[scenario.__name__] = f"FAIL {time.monotonic() - start:5.1f}s  {e}"

    # The network scenario uses a shared flag file, so it runs after the others
    last = [s for s in SCENARIOS if s is waits_for_the_network and (not only or s.__name__ in only)]
    rest = [threading.Thread(target=run, args=(s,)) for s in SCENARIOS if s is not waits_for_the_network and (not only or s.__name__ in only)]
    for t in rest:
        t.start()
    for t in rest:
        t.join()
    for s in last:
        run(s)

    failed = 0
    for name, result in RESULTS.items():
        print(f"{result:70.220s}  {name}")
        failed += result.startswith("FAIL")
    print(f"\n{len(RESULTS) - failed} passed, {failed} failed")
    sys.exit(1 if failed else 0)


if __name__ == "__main__":
    main()
