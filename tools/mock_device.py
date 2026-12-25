# Mock device HTTP server for testing the WiFi-mode host page offline.
# Serves host/ble as static files and mimics the firmware /api endpoints,
# including the slideshow slot upload (/api/image?slot=N&show=1).
#
# Usage: python tools/mock_device.py [port]
import json
import sys
from http.server import SimpleHTTPRequestHandler, ThreadingHTTPServer
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent / "host" / "ble"

STATE = {
    "config": {
        "panel_id": 1,
        "color_invert": 255,
        "auto_sleep": True,
        "ap_ssid": "iDevice_0001",
        "ap_password": "12345678",
        "sta_list": [{"ssid": "Home", "password_set": True}],
        "calendar_boot": True,
        "week_start": 1,
        "cal_rotate": 0,
        "tz_hours": 8,
        "ble_day_start": 8,
        "ble_day_end": 23,
        "slideshow_enable": False,
        "slideshow_interval_min": 30,
        "weather_key": "",
        "weather_city": "",
        "weather_host": "demo-api.qweatherapi.com",
        "si_type": 0,
        "weather_type": 0,
        "countdown_label": "",
        "countdown_date": "",
        "study_schedule": "",
    },
    "slots": [False] * 8,
    "current": 1,
    "uploads": [],  # log of {slot, show, bytes}
}


class Handler(SimpleHTTPRequestHandler):
    def __init__(self, *args, **kwargs):
        super().__init__(*args, directory=str(ROOT), **kwargs)

    def log_message(self, fmt, *args):
        sys.stderr.write("[mock] " + fmt % args + "\n")

    def _json(self, obj, status=200):
        body = json.dumps(obj).encode("utf-8")
        self.send_response(status)
        self.send_header("Content-Type", "application/json")
        self.send_header("Cache-Control", "no-store")
        self.send_header("Content-Length", str(len(body)))
        self.end_headers()
        self.wfile.write(body)

    def _info(self):
        return {
            "device_id": "0001",
            "device_name": "iDevice_0001",
            "version": "2.4.0",
            "transport": "wifi",
            "free_heap": 123456,
            "panel": {
                "id": 1, "name": "4.2 SSD1683", "width": 400, "height": 300,
                "colors": 3, "plane_bytes": 15000, "color_invert": False,
                "busy": False, "last_ok": True, "last_error": "",
            },
            "config": STATE["config"],
            "wifi": {"sta_connected": True, "sta_ssid": "Home",
                     "sta_ip": "192.168.4.1", "sta_reason": 0},
            "slideshow": {
                "enable": STATE["config"]["slideshow_enable"],
                "interval": STATE["config"]["slideshow_interval_min"],
                "ready": True,
                "slots": STATE["slots"],
                "current": STATE["current"],
            },
        }

    def do_GET(self):
        path = self.path.split("?")[0]
        if path == "/mode.js":
            body = b"window.EPD_MODE = 'http';\n"
            self.send_response(200)
            self.send_header("Content-Type", "application/javascript")
            self.send_header("Cache-Control", "no-store")
            self.send_header("Content-Length", str(len(body)))
            self.end_headers()
            self.wfile.write(body)
        elif path == "/api/info":
            self._json(self._info())
        elif path == "/api/status":
            self._json({
                "busy": False,
                "panel": {"last_ok": True, "last_error": ""},
            })
        elif path == "/api/config":
            self._json(STATE["config"])
        elif path == "/api/uploads":
            self._json(STATE["uploads"])
        else:
            super().do_GET()

    def do_POST(self):
        path, _, query = self.path.partition("?")
        length = int(self.headers.get("Content-Length") or 0)
        body = self.rfile.read(length) if length else b""
        if path == "/api/config":
            STATE["config"].update(json.loads(body.decode("utf-8")))
            self._json({"ok": True, "reboot_required": False,
                        "config": STATE["config"]})
        elif path == "/api/image":
            params = {}
            for part in query.split("&"):
                if "=" in part:
                    k, v = part.split("=", 1)
                    params[k] = v
            slot = int(params.get("slot", 0))
            show = params.get("show") == "1"
            if slot > 0:
                STATE["slots"][slot - 1] = True
                STATE["current"] = slot
            STATE["uploads"].append(
                {"slot": slot, "show": show, "bytes": len(body)})
            if slot > 0 and not show:
                self._json({"ok": True, "slot": slot, "stored": True}, 202)
            else:
                self._json({"ok": True, "queued": True}, 202)
        elif path in ("/api/clear", "/api/test", "/api/calendar", "/api/sleep"):
            self._json({"ok": True}, 202)
        elif path == "/api/reboot":
            self._json({"ok": True})
        else:
            self.send_error(404)


if __name__ == "__main__":
    port = int(sys.argv[1]) if len(sys.argv) > 1 else 8899
    server = ThreadingHTTPServer(("127.0.0.1", port), Handler)
    print(f"mock device on http://127.0.0.1:{port}/ (serving {ROOT})")
    server.serve_forever()
