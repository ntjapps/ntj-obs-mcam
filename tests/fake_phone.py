#!/usr/bin/env python3
"""A fake phone for the plugin tests. Follows the control API of the ntj-mcam phone app (a separate app, not public).

Phone side:
  POST /api/receiver   needs Content-Type: application/json and {"srtPort": 1..65535, "tally": "off"|"preview"|"program"};
                       with "phone" and another id than its own it only answers, like GET /api/status
  GET  /api/status     the same answer without registering a receiver
Test side (not part of the contract):
  POST /__set          JSON; merges into the state, "mode" picks a behaviour, "mdns" is true, false or "goodbye";
                       "decoys": IPv4 addresses that are announced for this phone too, after all the others
  GET  /__log          what the phone has seen

One process plays several phones, on --port and the ports after it, each with a state of its own. On the UDP port with
the number of --port it answers mDNS questions for all phones with "mdns": true (none at first), one packet each.

The phone answers 403 on /api/* unless the Host header is an IP address or localhost.

Modes: normal, forbidden (always 403), silent (accepts, never answers), close (closes at once),
wrong_app, wrong_api, huge (200 KB), html, bad_json, slow (answers after 1.5 s).
"""
import argparse
import copy
import ipaddress
import json
import socket
import struct
import threading
import time
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer

SERVICE = (b"_ntj-mcam", b"_tcp", b"local")


class Phone:
    def __init__(self, number, port):
        self.port = port
        self.mode = "normal"
        self.mdns = False
        self.decoys = []
        self.status = {
            "app": "ntj-mcam",
            "api": 1,
            "id": "%032x" % (0xfa4e0000 + number),
            "name": "Fake Phone" if number == 0 else "Fake Phone %d" % (number + 1),
            "live": True,
            "protocol": "webrtc",
            "width": 1280,
            "height": 720,
            "fps": 30,
            "srt": {"latencyMs": 120, "toYou": True},
            "ndi": {"source": None},
        }
        # "other": requests that were meant for another phone
        self.log = {"receiver": [], "other": [], "status": [], "refused": []}


PHONES = []
QUESTIONS = []  # for all phones together; objects, because libobs reads no lists of numbers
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


def dns_name(labels):
    return b"".join(bytes([len(x)]) + x for x in labels) + b"\0"


def record(labels, kind, ttl, data):
    return dns_name(labels) + struct.pack(">HHIH", kind, 1, ttl, len(data)) + data


def announcement(phone, ttl=120, ip=None):
    """PTR as the answer, the rest as additional records. Without an A record: the address is that of the sender."""
    instance = (phone.status["name"].encode()[:63],) + SERVICE
    txt = b"".join(bytes([len(x)]) + x for x in (b"api=1", b"id=" + str(phone.status["id"]).encode()))
    return (struct.pack(">HHHHHH", 0, 0x8400, 0, 1, 0, 3 if ip else 2)
            + record(SERVICE, 12, ttl, dns_name(instance))
            + record(instance, 33, ttl, struct.pack(">HHH", 0, 0, phone.port) + dns_name((b"fake", b"local")))
            + record(instance, 16, ttl, txt)
            + (record((b"fake", b"local"), 1, ttl, socket.inet_aton(ip)) if ip else b""))


class Responder(threading.Thread):
    def __init__(self, bind, port):
        super().__init__(daemon=True)
        self.sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        self.sock.bind((bind, port))
        self.asker = None

    def run(self):
        question = dns_name(SERVICE) + struct.pack(">HH", 12, 0x8001)
        while True:
            data, self.asker = self.sock.recvfrom(9000)
            if data != struct.pack(">HHHHHH", 0, 0, 1, 0, 0, 0) + question:
                print("unexpected mDNS packet", data, flush=True)
                continue
            with LOCK:
                QUESTIONS.append({"t": time.monotonic() - T0})
                packets = [announcement(p) for p in PHONES if p.mdns is True]
                decoys = [announcement(p, ip=ip) for p in PHONES for ip in p.decoys]
            for p in packets:
                self.sock.sendto(p, self.asker)
            if decoys:
                time.sleep(0.3)  # so that they are the latest
            for p in decoys:
                self.sock.sendto(p, self.asker)

    def goodbye(self, phone):
        if self.asker:
            self.sock.sendto(announcement(phone, 0), self.asker)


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

    @property
    def phone(self):
        return self.server.phone

    def answer_status(self, registered=True):
        with LOCK:
            mode = self.phone.mode
            status = copy.deepcopy(self.phone.status)
        if not registered:
            status["srt"]["toYou"] = False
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
            self.phone.log["refused"].append({"why": "host", "value": self.headers.get("Host")})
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
                    self.phone.mode = patch.pop("mode")
                mdns = patch.pop("mdns", self.phone.mdns)
                if mdns == "goodbye":
                    RESPONDER.goodbye(self.phone)
                self.phone.mdns = mdns is True
                self.phone.decoys = patch.pop("decoys", self.phone.decoys)
                merge(self.phone.status, patch)
            return self.send_body(200, "{}")
        if self.path == "/__log":
            with LOCK:
                return self.send_body(200, json.dumps(dict(self.phone.log, mdns=QUESTIONS)))
        if self.path == "/api/receiver":
            if not self.host_ok():
                return
            ctype = self.headers.get("Content-Type", "")
            if ctype.split(";")[0].strip().lower() != "application/json":
                with LOCK:
                    self.phone.log["refused"].append({"why": "content-type", "value": ctype})
                return self.send_body(415, '{"error":"unsupported media type"}')
            try:
                port = json.loads(body)["srtPort"]
                if type(port) is not int or not 1 <= port <= 65535:
                    raise ValueError
            except Exception:
                with LOCK:
                    self.phone.log["refused"].append({"why": "body", "value": body.decode(errors="replace")})
                return self.send_body(400, '{"error":"bad request"}')
            wanted = json.loads(body).get("phone")
            meant = wanted is None or wanted == self.phone.status["id"]
            with LOCK:
                self.phone.log["receiver" if meant else "other"].append({
                    "t": time.monotonic() - T0,
                    "srtPort": port,
                    "tally": json.loads(body).get("tally"),
                    "phone": wanted,
                    "host": self.headers.get("Host"),
                    "contentType": ctype,
                })
            return self.answer_status(meant)
        self.send_body(404, "{}")

    def do_GET(self):
        if self.path == "/__log":
            with LOCK:
                return self.send_body(200, json.dumps(dict(self.phone.log, mdns=QUESTIONS)))
        if self.path == "/api/status":
            if not self.host_ok():
                return
            with LOCK:
                self.phone.log["status"].append(time.monotonic() - T0)
            return self.answer_status(False)
        self.send_body(404, "{}")


RESPONDER = None


def main():
    global RESPONDER
    ap = argparse.ArgumentParser()
    ap.add_argument("--port", type=int, default=8080)
    ap.add_argument("--phones", type=int, default=3)
    ap.add_argument("--bind", default="127.0.0.1")
    args = ap.parse_args()
    RESPONDER = Responder(args.bind, args.port)
    for i in range(args.phones):
        phone = Phone(i, args.port + i)
        PHONES.append(phone)
        server = ThreadingHTTPServer((args.bind, phone.port), Handler)
        server.daemon_threads = True
        server.phone = phone
        threading.Thread(target=server.serve_forever, daemon=True).start()
    RESPONDER.start()
    print("%d fake phones on %s:%d and up" % (args.phones, args.bind, args.port), flush=True)
    threading.Event().wait()


if __name__ == "__main__":
    main()
