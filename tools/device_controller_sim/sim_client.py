"""Signed local probe for the simulated Device Controller only."""

import argparse
import hashlib
import hmac
import json
import time
import uuid
from urllib.request import Request, urlopen


def send(url, key, code, kind, **fields):
    payload = dict(protocol=2, kind=kind, deviceCode=code, nonce=str(uuid.uuid4()),
                   expiresEpoch=int(time.time()) + (5 if kind == "heartbeat" else 10)) | fields
    raw = json.dumps(payload, separators=(",", ":")).encode()
    signature = hmac.new(key.encode(), raw, hashlib.sha256).hexdigest()
    request = Request(url.rstrip("/") + "/api/command", raw,
                      {"Content-Type": "application/json", "X-Kiosk-Signature": signature})
    with urlopen(request, timeout=4) as response:
        result = response.read()
        expected = hmac.new(key.encode(), result, hashlib.sha256).hexdigest()
        if not hmac.compare_digest(expected, response.headers.get("X-Kiosk-Signature", "")):
            raise ValueError("Invalid device response signature")
        return json.loads(result)


def main():
    parser = argparse.ArgumentParser(description="Probe the local simulator, never use with a real controller")
    parser.add_argument("action", choices=["heartbeat", "on", "off", "alloff", "float", "meter"])
    parser.add_argument("value", nargs="?", help="channel for on/off; float index for float; meter code for meter")
    parser.add_argument("--url", default="http://127.0.0.1:18080")
    parser.add_argument("--device-code", default="CrabSense-SIM1")
    parser.add_argument("--local-key", default="a" * 64, help="same test key as simulator")
    parser.add_argument("--seq", type=int, default=1, help="increase for each command on a channel")
    args = parser.parse_args()
    with urlopen(args.url.rstrip("/") + "/api/info", timeout=4) as response:
        info = json.load(response)
    if info.get("board") != "ESP32-V1-SIM" or info.get("deviceCode") != args.device_code:
        raise SystemExit("Target is not the expected simulated Device Controller")
    if args.action == "heartbeat":
        result = send(args.url, args.local_key, args.device_code, "heartbeat")
    elif args.action in ("on", "off", "alloff"):
        channel = 0 if args.action == "alloff" else int(args.value)
        result = send(args.url, args.local_key, args.device_code, "command",
                      id=str(uuid.uuid4()), deliveryAttemptId=str(uuid.uuid4()),
                      commandSequence=args.seq, command=args.action, channel=channel,
                      inventoryRevision=2)
    else:
        if args.action == "float":
            index = int(args.value)
            fields = dict(sensorCode=f"float_{index}_sim011", portCode=f"IN-{index:02d}", unit="state")
        else:
            from simulator import METER_UNITS
            code = args.value
            fields = dict(sensorCode=f"{code}_sim011", portCode="UART2-01", unit=METER_UNITS[code],
                          busAddress="2", busRegister=code)
        result = send(args.url, args.local_key, args.device_code, "sensor-read",
                      inventoryRevision=2, **fields)
    print(json.dumps(result, ensure_ascii=False, indent=2))


if __name__ == "__main__":
    main()
