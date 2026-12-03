import json
import os
import secrets
import urllib.request
from pathlib import Path
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer

HOST = os.environ.get("DEVICE_API_HOST", "192.168.137.1").strip()
PORT = 8766
BACKEND = "http://127.0.0.1:8765"
TOKEN_FILE = Path(__file__).resolve().parent / "device-token.txt"


def load_token():
    if not TOKEN_FILE.is_file():
        raise RuntimeError("Missing device-token.txt; see docs/SETUP.md")
    token = TOKEN_FILE.read_text(encoding="ascii").strip()
    if not token:
        raise RuntimeError("device-token.txt is empty")
    return token


TOKEN = load_token()


class Handler(BaseHTTPRequestHandler):
    def send_json(self, code, data):
        body = json.dumps(data, ensure_ascii=False).encode("utf-8")
        self.send_response(code)
        self.send_header("Content-Type", "application/json; charset=utf-8")
        self.send_header("Content-Length", str(len(body)))
        self.send_header("Cache-Control", "no-store")
        self.send_header("X-Content-Type-Options", "nosniff")
        self.end_headers()
        self.wfile.write(body)

    def authorized(self):
        supplied = self.headers.get("X-Codex-Mini-Token", "")
        if not secrets.compare_digest(supplied, TOKEN):
            self.send_json(401, {"error": "unauthorized"})
            return False
        return True

    def backend_request(self, path, method="GET"):
        req = urllib.request.Request(
            BACKEND + path,
            method=method
        )
        with urllib.request.urlopen(req, timeout=8) as response:
            return json.load(response)

    def do_GET(self):
        if not self.authorized():
            return

        if self.path != "/api/state":
            return self.send_json(404, {"error": "not found"})

        try:
            state = self.backend_request("/api/state")
            quota = state.get("quota") or {}
            five = quota.get("five") or {}
            week = quota.get("week") or {}

            result = {
                "source": quota.get("source"),
                "five": {
                    "remaining": five.get("remaining"),
                    "reset_at": five.get("reset_at")
                },
                "week": {
                    "remaining": week.get("remaining"),
                    "reset_at": week.get("reset_at")
                },
                "fetched_at": quota.get("fetched_at"),
                "refreshing": state.get("refreshing", False),
                "linux_status": (state.get("linux") or {}).get("status")
            }
            self.send_json(200, result)
        except Exception:
            self.send_json(502, {"error": "backend unavailable"})

    def do_POST(self):
        if not self.authorized():
            return

        if self.path != "/api/refresh":
            return self.send_json(404, {"error": "not found"})

        try:
            result = self.backend_request("/api/refresh", "POST")
            self.send_json(202, result)
        except Exception:
            self.send_json(502, {"error": "backend unavailable"})


if __name__ == "__main__":
    print(f"Codex Mini device API: http://{HOST}:{PORT}")
    ThreadingHTTPServer((HOST, PORT), Handler).serve_forever()
