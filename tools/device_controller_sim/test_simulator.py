import json
import threading
import time
import unittest
import uuid
from http.client import HTTPConnection
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer

from simulator import Device, Handler, register_once


KEY = "a" * 64


class SimulatorTests(unittest.TestCase):
    def setUp(self):
        self.device = Device("CrabSense-SIM1", "02:00:00:00:51:01", KEY)

    def env(self, kind, **extra):
        return dict(protocol=2, kind=kind, deviceCode=self.device.code,
                    nonce=str(uuid.uuid4()), expiresEpoch=int(time.time()) + 5) | extra

    def heartbeat(self):
        status, result = self.device.handle(self.env("heartbeat"))
        self.assertEqual(status, 200)
        self.assertTrue(result["success"])
        self.assertEqual([p["gpio"] for p in result["capabilities"]["ports"][:3]], [4, 26, 25])

    def test_three_outputs_sequence_and_watchdog(self):
        self.heartbeat()
        request = self.env("command", id=str(uuid.uuid4()), deliveryAttemptId=str(uuid.uuid4()),
                           commandSequence=1, command="on", channel=3, inventoryRevision=2)
        _, result = self.device.handle(request)
        self.assertTrue(result["success"])
        self.assertEqual([x["on"] for x in result["outputs"]], [False, False, True])
        _, duplicate = self.device.handle(request)
        self.assertEqual(duplicate["message"], "duplicate")
        _, stale = self.device.handle(request | {"commandSequence": 0})
        self.assertFalse(stale["success"])
        self.device.heartbeat_at -= 9
        self.device.watchdog()
        self.assertEqual(self.device.outputs, [False] * 3)

    def test_float_and_meter(self):
        self.device.floats[0] = True
        status, sample = self.device.handle(self.env("sensor-read", sensorCode="float_1_sim011",
                                                     portCode="IN-01", unit="state", inventoryRevision=2))
        self.assertEqual(status, 200)
        self.assertEqual((sample["value"], sample["unit"]), (1, "state"))
        _, meter = self.device.handle(self.env("sensor-read", sensorCode="meter_v_sim011", portCode="UART2-01",
                                                unit="V", busAddress="2", busRegister="meter_v", inventoryRevision=2))
        self.assertEqual(meter["value"], 220.0)
        _, wrong = self.device.handle(self.env("sensor-read", sensorCode="meter_v_sim011", portCode="UART2-01",
                                                unit="A", busAddress="2", busRegister="meter_v", inventoryRevision=2))
        self.assertFalse(wrong["success"])

    def test_signed_http_and_bad_signature(self):
        server = ThreadingHTTPServer(("127.0.0.1", 0), Handler)
        server.device, server.host_ip, server.kiosk_url = self.device, "127.0.0.1", None
        thread = threading.Thread(target=server.serve_forever, daemon=True)
        thread.start()
        try:
            raw = json.dumps(self.env("heartbeat")).encode()
            connection = HTTPConnection("127.0.0.1", server.server_port)
            connection.request("POST", "/api/command", raw, {"X-Kiosk-Signature": "bad"})
            self.assertEqual(connection.getresponse().status, 401)
            connection.close()
            connection = HTTPConnection("127.0.0.1", server.server_port)
            connection.request("POST", "/api/command", raw, {"X-Kiosk-Signature": self.device.sign(raw)})
            response = connection.getresponse()
            body = response.read()
            self.assertEqual(response.status, 200)
            self.assertEqual(response.getheader("X-Kiosk-Signature"), self.device.sign(body))
            self.assertTrue(json.loads(body)["success"])
            connection.close()
        finally:
            server.shutdown()
            server.server_close()

    def test_registration_payload_and_approval(self):
        class Kiosk(BaseHTTPRequestHandler):
            received = None

            def do_POST(self):
                self.assert_path = self.path
                size = int(self.headers["Content-Length"])
                Kiosk.received = json.loads(self.rfile.read(size))
                body = json.dumps({"deviceCode": "CrabSense-SIM1", "status": "Approved"}).encode()
                self.send_response(201)
                self.send_header("Content-Length", str(len(body)))
                self.end_headers()
                self.wfile.write(body)

            def log_message(self, *_):
                pass

        server = ThreadingHTTPServer(("127.0.0.1", 0), Kiosk)
        threading.Thread(target=server.serve_forever, daemon=True).start()
        try:
            status, body = register_once(self.device, f"http://127.0.0.1:{server.server_port}", "127.0.0.1")
            self.assertEqual((status, body["status"]), (201, "Approved"))
            self.assertTrue(self.device.approved)
            self.assertEqual(Kiosk.received["mac"], self.device.mac)
            self.assertEqual(Kiosk.received["edgeProtocol"], 2)
        finally:
            server.shutdown()
            server.server_close()

    def test_panel_float_ac301_and_ssr_feedback(self):
        server = ThreadingHTTPServer(("127.0.0.1", 0), Handler)
        server.device, server.host_ip, server.kiosk_url = self.device, "127.0.0.1", None
        server.panel_token = "test-panel-code"
        threading.Thread(target=server.serve_forever, daemon=True).start()
        try:
            def call(method, path, data=None, headers=None):
                connection = HTTPConnection("127.0.0.1", server.server_port)
                connection.request(method, path, data, headers or {})
                response = connection.getresponse()
                result = response.status, response.read(), response.getheader("X-Kiosk-Signature")
                connection.close()
                return result

            status, html, _ = call("GET", "/")
            self.assertEqual(status, 200)
            self.assertIn(b"KWS-AC301", html)
            payload = json.dumps({"kind": "float", "index": 2, "value": 1})
            self.assertEqual(call("POST", "/sim/control", payload)[0], 403)
            status, body, _ = call("POST", "/sim/control", payload,
                                   {"X-Sim-Token": "test-panel-code"})
            self.assertEqual((status, json.loads(body)["floats"][1]), (200, 1))
            payload = json.dumps({"kind": "meter", "code": "meter_v", "value": 231.7})
            status, body, _ = call("POST", "/sim/control", payload,
                                   {"X-Sim-Token": "test-panel-code"})
            self.assertEqual((status, json.loads(body)["meters"]["meter_v"]), (200, 231.7))

            for fields in (dict(sensorCode="float_2_sim011", portCode="IN-02", unit="state"),
                           dict(sensorCode="meter_v_sim011", portCode="UART2-01", unit="V",
                                busAddress="2", busRegister="meter_v")):
                raw = json.dumps(self.env("sensor-read", inventoryRevision=2, **fields)).encode()
                status, body, signature = call("POST", "/api/command", raw,
                                               {"X-Kiosk-Signature": self.device.sign(raw)})
                self.assertEqual((status, signature), (200, self.device.sign(body)))
                self.assertEqual(json.loads(body)["value"], 1 if fields["sensorCode"] == "float_2_sim011" else 231.7)

            self.heartbeat()
            raw = json.dumps(self.env("command", id=str(uuid.uuid4()), deliveryAttemptId=str(uuid.uuid4()),
                                      commandSequence=1, command="on", channel=3,
                                      inventoryRevision=2)).encode()
            self.assertEqual(call("POST", "/api/command", raw,
                                  {"X-Kiosk-Signature": self.device.sign(raw)})[0], 200)
            status, body, _ = call("GET", "/sim/state")
            self.assertEqual(status, 200)
            self.assertEqual([out["on"] for out in json.loads(body)["outputs"]], [False, False, True])
        finally:
            server.shutdown()
            server.server_close()


if __name__ == "__main__":
    unittest.main()
