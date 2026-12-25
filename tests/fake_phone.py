#!/usr/bin/env python3
"""A fake phone for the plugin tests. Follows the control API of the ntj-mcam phone app (a separate app, not public).

Phone side:
  POST /api/receiver   needs Content-Type: application/json and {"srtPort": 1..65535, "tally": "off"|"preview"|"program"}
  GET  /api/status     the same answer without registering a receiver
Test side (not part of the contract):
  POST /__set          JSON; merges into the state, "mode" picks a behaviour
  GET  /__log          what the phone has seen

The phone answers 403 on /api/* unless the Host header is an IP address or localhost.

Modes: normal, forbidden (always 403), silent (accepts, never answers), close (closes at once),
wrong_app, wrong_api, huge (200 KB), html, bad_json, slow (answers after 1.5 s).
"""
import argparse
import copy
import ipaddress
import json
import threading
import time
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer

STATE = {
    "mode": "normal",
    "status": {
        "app": "ntj-mcam",
        "api": 1,
        "name": "Fake Phone",
        "live": True,
        "protocol": "webrtc",
        "width": 1280,
        "height": 720,
        "fps": 30,
        "srt": {"latencyMs": 120, "toYou": True},
        "ndi": {"source": None},
    },
}
LOG = {"receiver": [], "status": [], "refused": []}
LOCK = threading.Lock()
T0 = time.monotonic()


def host_allowed(header):
    """Host header must be an IP address (with optional port) or localhost."""
    if not header:
        return False
    host = header
    if host.startswith("["):
        host = host[1:host.find("]")] if "]" in host else ""
    elif host.count(":") == 1:
        host = host.split(":")[0]
    if host.lower() == "localhost":
        return True
    try:
        ipaddress.ip_address(host)
        return True
    except ValueError:
        return False


def merge(dst, src):
    for k, v in src.items():
        if isinstance(v, dict) and isinstance(dst.get(k), dict):
            merge(dst[k], v)
        else:
            dst[k] = v


class Handler(BaseHTTPRequestHandler):
    protocol_version = "HTTP/1.1"

    def log_message(self, *args):
        pass

    def send_body(self, code, body, ctype="application/json"):
        data = body if isinstance(body, bytes) else body.encode()
        self.send_response(code)
        self.send_header("Content-Type", ctype)
        self.send_header("Content-Length", str(len(data)))
        self.send_header("Connection", "close")
        self.end_headers()
        self.wfile.write(data)
        self.close_connection = True

    def answer_status(self):
        with LOCK:
            mode = STATE["mode"]
            status = copy.deepcopy(STATE["status"])
        if mode == "forbidden":
            return self.send_body(403, '{"error":"forbidden"}')
        if mode == "silent":
            time.sleep(4)
            self.close_connection = True
            return
        if mode == "close":
            self.close_connection = True
            return
        if mode == "wrong_app":
            status["app"] = "something-else"
        if mode == "wrong_api":
            status["api"] = 2
        if mode == "html":
            return self.send_body(200, "<html>hello</html>", "text/html")
        if mode == "bad_json":
            return self.send_body(200, '{"app": "ntj-mcam", ')
        if mode == "huge":
            status["name"] = "x" * 200000
        if mode == "slow":
            time.sleep(1.5)
        self.send_body(200, json.dumps(status))

    def host_ok(self):
        if host_allowed(self.headers.get("Host")):
            return True
        with LOCK:
            LOG["refused"].append({"why": "host", "value": self.headers.get("Host")})
        self.send_body(403, '{"error":"forbidden"}')
        return False

    def read_body(self):
        n = int(self.headers.get("Content-Length", "0") or 0)
        return self.rfile.read(n) if n > 0 else b""

    def do_POST(self):
        body = self.read_body()
        if self.path == "/__set":
            with LOCK:
                patch = json.loads(body)
                if "mode" in patch:
                    STATE["mode"] = patch.pop("mode")
                merge(STATE["status"], patch)
            return self.send_body(200, "{}")
        if self.path == "/__log":
            with LOCK:
                return self.send_body(200, json.dumps(LOG))
        if self.path == "/api/receiver":
            if not self.host_ok():
                return
            ctype = self.headers.get("Content-Type", "")
            if ctype.split(";")[0].strip().lower() != "application/json":
                with LOCK:
                    LOG["refused"].append({"why": "content-type", "value": ctype})
                return self.send_body(415, '{"error":"unsupported media type"}')
            try:
                port = json.loads(body)["srtPort"]
                if type(port) is not int or not 1 <= port <= 65535:
                    raise ValueError
            except Exception:
                with LOCK:
                    LOG["refused"].append({"why": "body", "value": body.decode(errors="replace")})
                return self.send_body(400, '{"error":"bad request"}')
            with LOCK:
                LOG["receiver"].append({
                    "t": time.monotonic() - T0,
                    "srtPort": port,
                    "tally": json.loads(body).get("tally"),
                    "host": self.headers.get("Host"),
                    "contentType": ctype,
                })
            return self.answer_status()
        self.send_body(404, "{}")

    def do_GET(self):
        if self.path == "/__log":
            with LOCK:
                return self.send_body(200, json.dumps(LOG))
        if self.path == "/api/status":
            if not self.host_ok():
                return
            with LOCK:
                LOG["status"].append(time.monotonic() - T0)
            return self.answer_status()
        self.send_body(404, "{}")


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--port", type=int, default=8080)
    ap.add_argument("--bind", default="127.0.0.1")
    args = ap.parse_args()
    server = ThreadingHTTPServer((args.bind, args.port), Handler)
    server.daemon_threads = True
    print("fake phone on %s:%d" % (args.bind, args.port), flush=True)
    server.serve_forever()


if __name__ == "__main__":
    main()
