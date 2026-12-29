"""Local ESP32 Device Controller simulator for the Kiosk Edge V2 protocol.

This process has no GPIO access. Use a dedicated test identity and isolated area.
"""

import argparse
import hashlib
import hmac
import http.client
import json
import os
import re
import secrets
import threading
import time
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from pathlib import Path
from urllib.parse import urlparse


OUTPUT_PINS = (4, 26, 25)
FLOAT_PINS = (13, 14, 16, 17)
METER_UNITS = {
    "meter_v": "V", "meter_a": "A", "meter_w": "W", "meter_va": "VA",
    "meter_kwh": "kWh", "meter_hz": "Hz", "meter_pf": "%",
    "meter_min": "min", "meter_c": "C",
}
SENSOR_SUFFIX = "_sim011"
CONFIG_VERSION = 2


class Device:
    def __init__(self, code, mac, local_key):
        if not re.fullmatch(r"[A-Za-z0-9_.:-]{1,100}", code):
            raise ValueError("Invalid device code")
        if not re.fullmatch(r"[0-9a-f]{64}", local_key):
            raise ValueError("Local key must be 64 lowercase hex characters")
        self.code, self.mac, self.key = code, mac, local_key.encode("ascii")
        self.lock = threading.RLock()
        self.outputs = [False] * 3
        self.floats = [False] * 4
        self.meters = {"meter_v": 220.0, "meter_a": 0.0, "meter_w": 0.0,
                       "meter_va": 0.0, "meter_kwh": 0.0, "meter_hz": 50.0,
                       "meter_pf": 0.0, "meter_min": 0.0, "meter_c": 28.0}
        self.sequences = [0] * 3
        self.heartbeat_at = 0.0
        self.heartbeat_epoch = 0
        self.started = time.monotonic()
        self.approved = False
        self.last_command = None

    def sign(self, raw):
        return hmac.new(self.key, raw, hashlib.sha256).hexdigest()

    def manifest(self):
        ports = [dict(portCode=f"OUT-{i:02d}", type="DIGITAL_OUTPUT", channel=i,
                      gpio=pin, activeLevel="HIGH", on=self.outputs[i - 1])
                 for i, pin in enumerate(OUTPUT_PINS, 1)]
        ports += [dict(portCode=f"IN-{i:02d}", type="DIGITAL_INPUT", channel=i,
                       gpio=pin, activeLevel="LOW", sensorCode=f"float_{i}{SENSOR_SUFFIX}")
                  for i, pin in enumerate(FLOAT_PINS, 1)]
        ports.append(dict(portCode="UART2-01", type="UART", gpio=33, secondaryGpio=32))
        return dict(deviceCode=self.code, hardwareModel="ESP32-V1-SIM",
                    firmwareVersion="2.0.0-sim", configVersion=CONFIG_VERSION, ports=ports)

    def states(self):
        return [dict(channel=i, on=self.outputs[i - 1]) for i in range(1, 4)]

    def watchdog(self):
        with self.lock:
            if self.heartbeat_at and time.monotonic() - self.heartbeat_at > 8:
                self.outputs = [False] * 3
                self.heartbeat_at = 0.0

    def info(self, host, kiosk_url):
        with self.lock:
            return dict(deviceCode=self.code, controllerType="ras_controller",
                        firmware="2.0.0-sim", edgeProtocol=2, board="ESP32-V1-SIM",
                        mac=self.mac, ipAddress=host, staIp=host,
                        kioskUrl=kiosk_url or "", connected=True, provisioning=False,
                        provisioned=True, outputCount=3, sensorCount=4,
                        relayOnEnabled=self.heartbeat_at > 0,
                        outputs=[dict(channel=i, gpio=pin, on=self.outputs[i - 1])
                                 for i, pin in enumerate(OUTPUT_PINS, 1)],
                        sensors=[dict(sensorCode=f"float_{i}{SENSOR_SUFFIX}", gpio=pin,
                                      interface="GPIO", channel=f"GPIO{pin}",
                                      sensorType="Float", unit="state")
                                 for i, pin in enumerate(FLOAT_PINS, 1)])

    def panel_state(self):
        self.watchdog()
        with self.lock:
            return dict(deviceCode=self.code, approved=self.approved,
                        heartbeatAgeSeconds=(round(time.monotonic() - self.heartbeat_at, 1)
                                             if self.heartbeat_at else None),
                        outputs=self.states(), floats=[int(x) for x in self.floats],
                        meters=self.meters.copy(), meterUnits=METER_UNITS,
                        lastCommand=self.last_command)

    def panel_change(self, data):
        kind = data.get("kind")
        with self.lock:
            if kind == "float":
                index, value = data.get("index"), data.get("value")
                if type(index) is not int or index not in range(1, 5) or type(value) is not int or value not in (0, 1):
                    raise ValueError("Phao hoặc giá trị không hợp lệ")
                self.floats[index - 1] = bool(value)
            elif kind == "meter":
                code, value = data.get("code"), data.get("value")
                if code not in METER_UNITS or type(value) not in (int, float) or not -1e9 <= value <= 1e9:
                    raise ValueError("Chỉ số AC301 không hợp lệ")
                self.meters[code] = float(value)
            else:
                raise ValueError("Thao tác không hợp lệ")
        return self.panel_state()

    def handle(self, request):
        now = int(time.time())
        reply = dict(protocol=2, deviceCode=self.code, nonce=request.get("nonce"),
                     success=False, message="invalid_command")
        if request.get("protocol") != 2 or request.get("deviceCode") != self.code:
            return 400, reply | {"message": "invalid_envelope"}
        if not isinstance(request.get("nonce"), str) or len(request["nonce"]) != 36:
            return 400, reply | {"message": "nonce_required"}
        expires = request.get("expiresEpoch")
        if not isinstance(expires, int) or not now < expires <= now + 60:
            return 409, reply | {"message": "expired_or_invalid_deadline"}
        kind = request.get("kind")
        with self.lock:
            if kind == "heartbeat":
                if expires - now > 5 or expires <= self.heartbeat_epoch:
                    reply["message"] = "stale_heartbeat"
                else:
                    self.heartbeat_epoch, self.heartbeat_at = expires, time.monotonic()
                    reply.update(success=True, message="heartbeat", capabilities=self.manifest(),
                                 commandStorageReady=True, sensorReadSupported=True,
                                 rssiDbm=-45, freeHeapBytes=200000,
                                 uptimeSeconds=int(time.monotonic() - self.started))
            elif kind == "sensor-read":
                code, port, unit = request.get("sensorCode"), request.get("portCode"), request.get("unit")
                reply.update(sensorCode=code, portCode=port)
                if request.get("inventoryRevision") != CONFIG_VERSION:
                    reply["message"] = "inventory_revision_mismatch"
                elif isinstance(code, str) and re.fullmatch(r"float_[1-4]" + SENSOR_SUFFIX, code):
                    i = int(code[6])
                    if port == f"IN-{i:02d}" and unit == "state":
                        reply.update(success=True, message="sensor_read", value=int(self.floats[i - 1]),
                                     unit=unit, measuredEpoch=now)
                elif isinstance(code, str) and code.endswith(SENSOR_SUFFIX) and code[:-len(SENSOR_SUFFIX)] in METER_UNITS and port == "UART2-01" and unit == METER_UNITS[code[:-len(SENSOR_SUFFIX)]] and request.get("busAddress") == "2" and request.get("busRegister") == code[:-len(SENSOR_SUFFIX)]:
                    reply.update(success=True, message="sensor_read", value=self.meters[code[:-len(SENSOR_SUFFIX)]],
                                 unit=unit, measuredEpoch=now)
                if not reply["success"] and reply["message"] == "invalid_command":
                    reply["message"] = "sensor_unavailable_or_unit_mismatch"
            elif kind == "command":
                reply.update(id=request.get("id"), deliveryAttemptId=request.get("deliveryAttemptId"),
                             commandSequence=request.get("commandSequence"))
                command, ch, seq = request.get("command"), request.get("channel"), request.get("commandSequence")
                if request.get("inventoryRevision") != CONFIG_VERSION:
                    reply["message"] = "inventory_revision_mismatch"
                elif not isinstance(seq, int) or seq <= 0 or command not in ("on", "off", "alloff") or not isinstance(ch, int) or (command != "alloff" and ch not in (1, 2, 3)):
                    return 400, reply | {"message": "invalid_command_fields"}
                elif command == "on" and not self.heartbeat_at:
                    reply["message"] = "heartbeat_required"
                elif command == "alloff":
                    if seq > max(self.sequences):
                        self.outputs = [False] * 3
                        self.sequences = [seq] * 3
                        reply.update(success=True, message="applied")
                    else:
                        reply["message"] = "stale_sequence"
                elif seq == self.sequences[ch - 1]:
                    reply.update(success=True, message="duplicate")
                elif seq < self.sequences[ch - 1]:
                    reply["message"] = "stale_sequence"
                else:
                    self.sequences[ch - 1] = seq
                    self.outputs[ch - 1] = command == "on"
                    reply.update(success=True, message="applied")
                if reply["success"]:
                    self.last_command = dict(command=command, channel=ch, sequence=seq,
                                             result=reply["message"], atEpoch=now)
            reply["outputs"] = self.states()
        return 200, reply


class Handler(BaseHTTPRequestHandler):
    def do_GET(self):
        if self.path == "/":
            raw = (Path(__file__).parent / "panel.html").read_bytes()
            self.send_response(200)
            self.send_header("Content-Type", "text/html; charset=utf-8")
            self.send_header("Content-Length", str(len(raw)))
            self.end_headers()
            self.wfile.write(raw)
            return
        if self.path == "/sim/state":
            self.respond(200, self.server.device.panel_state())
            return
        if self.path != "/api/info":
            self.send_error(404)
            return
        self.respond(200, self.server.device.info(self.server.host_ip, self.server.kiosk_url))

    def do_POST(self):
        if self.path == "/sim/control":
            if not hmac.compare_digest(self.headers.get("X-Sim-Token", ""), self.server.panel_token):
                self.respond(403, {"error": "Mã thử không đúng"})
                return
            try:
                size = int(self.headers.get("Content-Length", "-1"))
                if not 0 < size <= 512:
                    raise ValueError("Dữ liệu quá dài")
                self.respond(200, self.server.device.panel_change(json.loads(self.rfile.read(size))))
            except (ValueError, json.JSONDecodeError) as error:
                self.respond(400, {"error": str(error)})
            return
        if self.path != "/api/command":
            self.send_error(404)
            return
        try:
            size = int(self.headers.get("Content-Length", "-1"))
            if not 0 < size <= 2048:
                raise ValueError("Invalid body size")
            raw = self.rfile.read(size)
            if not hmac.compare_digest(self.server.device.sign(raw), self.headers.get("X-Kiosk-Signature", "")):
                self.respond(401, {"success": False, "message": "invalid_signature"})
                return
            status, result = self.server.device.handle(json.loads(raw))
            self.respond(status, result, signed=True)
        except (ValueError, json.JSONDecodeError):
            self.respond(400, {"success": False, "message": "invalid_request"})

    def respond(self, status, data, signed=False):
        raw = json.dumps(data, separators=(",", ":"), ensure_ascii=False).encode("utf-8")
        self.send_response(status)
        self.send_header("Content-Type", "application/json")
        self.send_header("Content-Length", str(len(raw)))
        if signed:
            self.send_header("X-Kiosk-Signature", self.server.device.sign(raw))
        self.end_headers()
        self.wfile.write(raw)

    def log_message(self, fmt, *args):
        message = fmt % args
        if '"POST /api/command HTTP/1.1" 200' not in message:
            print("[HTTP]", message, flush=True)


def register_once(device, kiosk_url, host):
    parsed = urlparse(kiosk_url)
    if parsed.scheme != "http" or not parsed.hostname:
        raise ValueError("Kiosk URL must be http://host:port")
    payload = json.dumps(dict(deviceCode=device.code, controller_id=device.code,
                              mac=device.mac, firmware="2.0.0-sim", edgeProtocol=2,
                              relayOnEnabled=False, hardware="ESP32-V1-SIM", ipAddress=host)).encode()
    connection = http.client.HTTPConnection(parsed.hostname, parsed.port or 80, timeout=8,
                                            source_address=(host, 0))
    try:
        connection.request("POST", "/api/controllers/register", payload,
                           {"Content-Type": "application/json"})
        response = connection.getresponse()
        body = json.loads(response.read())
        if body.get("deviceCode", device.code) != device.code:
            raise ValueError("Kiosk returned a different device code")
        device.approved = response.status in (200, 201) and body.get("status") in ("Approved", "Online")
        return response.status, body
    finally:
        connection.close()


def register_loop(device, kiosk_url, host, device_key_file=None):
    while True:
        try:
            status, body = register_once(device, kiosk_url, host)
            print("[PAIR]", body.get("status", status), flush=True)
            secret = body.get("secret")
            if device_key_file and isinstance(secret, str) and re.fullmatch(r"[0-9A-Fa-f]{64}", secret):
                path = Path(device_key_file)
                path.write_text(secret, encoding="ascii")
                os.chmod(path, 0o600)
                print("[PAIR] One-time device key saved to the specified local test file", flush=True)
        except (OSError, ValueError, KeyError) as error:
            device.approved = False
            print("[PAIR] Kiosk unavailable:", type(error).__name__, flush=True)
        time.sleep(5)


def console(device):
    print("Commands: status | float N 0/1 | meter CODE VALUE | help | quit", flush=True)
    while True:
        try:
            parts = input("sim> ").strip().split()
        except EOFError:
            return
        if not parts:
            continue
        with device.lock:
            if parts[0] == "quit":
                return
            if parts[0] == "status":
                print(json.dumps(dict(outputs=device.states(), floats=device.floats,
                                      meters=device.meters, approved=device.approved), indent=2))
            elif len(parts) == 3 and parts[0] == "float" and parts[1] in "1234" and parts[2] in ("0", "1"):
                device.floats[int(parts[1]) - 1] = parts[2] == "1"
                print(f"float_{parts[1]} = {parts[2]}")
            elif len(parts) == 3 and parts[0] == "meter" and parts[1] in METER_UNITS:
                try:
                    device.meters[parts[1]] = float(parts[2])
                    print(f"{parts[1]} = {parts[2]} {METER_UNITS[parts[1]]}")
                except ValueError:
                    print("Invalid number")
            else:
                print("Commands: status | float N 0/1 | meter CODE VALUE | help | quit")


def main():
    parser = argparse.ArgumentParser(description="Simulated ESP32 Device Controller, no GPIO")
    parser.add_argument("--device-code", default="CrabSense-SIM1")
    parser.add_argument("--mac", default="02:00:00:00:51:01")
    parser.add_argument("--local-key", required=True, help="64 lowercase hex characters; same key as Kiosk EdgeV2Devices")
    parser.add_argument("--host", default="127.0.0.1", help="Dedicated LAN IPv4 for real Kiosk; 127.0.0.1 for self-test")
    parser.add_argument("--port", type=int, default=80)
    parser.add_argument("--kiosk-url", help="Optional Kiosk URL for registration")
    parser.add_argument("--device-key-file", help="Optional temporary file for the one-time BE device key; keep it outside the repo")
    parser.add_argument("--panel-token", help="Code required to press floats/change AC301 values in the simulator panel")
    parser.add_argument("--no-console", action="store_true", help="Keep serving when launched without an interactive terminal")
    args = parser.parse_args()
    device = Device(args.device_code, args.mac, args.local_key)
    server = ThreadingHTTPServer((args.host, args.port), Handler)
    server.device, server.host_ip, server.kiosk_url = device, args.host, args.kiosk_url
    server.panel_token = args.panel_token or secrets.token_urlsafe(16)
    threading.Thread(target=server.serve_forever, daemon=True).start()
    if args.kiosk_url:
        threading.Thread(target=register_loop, args=(device, args.kiosk_url, args.host, args.device_key_file), daemon=True).start()
    threading.Thread(target=lambda: _watchdog_loop(device), daemon=True).start()
    print(f"[SIM] {device.code} at http://{args.host}:{server.server_port}/api/info", flush=True)
    print(f"[SIM] Panel http://{args.host}:{server.server_port}/  Code: {server.panel_token}", flush=True)
    try:
        if args.no_console:
            while True:
                time.sleep(1)
        else:
            console(device)
    finally:
        server.shutdown()


def _watchdog_loop(device):
    while True:
        device.watchdog()
        time.sleep(0.5)


if __name__ == "__main__":
    main()
