#!/usr/bin/env python3
"""A fake WHIP server for the tests of "Send program by WHIP". Standard library only, except with --webrtc.

  POST   /whip/<key>            Authorization: Bearer <token>, application/sdp; answers as the mode says
  DELETE /whip/<key>/<session>  200
Test side:
  POST /__set    JSON: "mode", and "token"
  POST /__stats  what the server has seen

A wrong token is always answered with 401. Modes: 201, any other number (that answer), slow (201 after 4 seconds),
never (keeps the connection and says nothing), drop (201, and the server lets go of the session after 3 seconds; only
with --webrtc).

Without --webrtc the 201 has a made-up SDP that only the stand-in of tests/whip_output_test.cpp takes. With --webrtc it is a
real receiver (python3-aiortc) that decodes the pictures and counts them.
"""
import argparse
import asyncio
import json
import threading
import time
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer

LOCK = threading.Lock()
STATE = {"mode": "201", "token": "test-token"}
STATS = {"posts": [], "deletes": 0, "bad_delete": 0, "frames": 0, "keyframes": 0, "width": 0, "height": 0, "audio": 0,
         "format": ""}
SESSIONS = {}
RTC = None


class Receiver:
    """Real WebRTC, in a thread with its own event loop."""

    def __init__(self):
        self.loop = asyncio.new_event_loop()
        threading.Thread(target=self.loop.run_forever, daemon=True).start()

    def run(self, coro):
        return asyncio.run_coroutine_threadsafe(coro, self.loop).result(15)

    async def answer(self, offer):
        from aiortc import RTCPeerConnection, RTCSessionDescription

        pc = RTCPeerConnection()

        @pc.on("track")
        def on_track(track):
            if track.kind == "audio":
                STATS["audio"] += 1
            else:
                asyncio.ensure_future(self.watch(track))

        await pc.setRemoteDescription(RTCSessionDescription(offer, "offer"))
        await pc.setLocalDescription(await pc.createAnswer())
        return pc, pc.localDescription.sdp

    async def watch(self, track):
        try:
            while True:
                frame = await track.recv()
                with LOCK:
                    STATS["frames"] += 1
                    STATS["keyframes"] += 1 if frame.key_frame else 0
                    STATS["width"], STATS["height"] = frame.width, frame.height
                    STATS["format"] = frame.format.name
        except Exception:  # the track has ended
            pass


class Handler(BaseHTTPRequestHandler):
    protocol_version = "HTTP/1.1"

    def log_message(self, *args):
        pass

    def answer(self, status, body=b"", headers=()):
        self.send_response(status)
        for name, value in headers:
            self.send_header(name, value)
        self.send_header("Content-Length", str(len(body)))
        self.end_headers()
        self.wfile.write(body)

    def do_POST(self):
        body = self.rfile.read(int(self.headers.get("Content-Length") or 0))
        if self.path == "/__set":
            with LOCK:
                STATE.update(json.loads(body))
            return self.answer(200, b"{}")
        if self.path == "/__stats":
            with LOCK:
                text = json.dumps(dict(STATS, sessions=len(SESSIONS), count=len(STATS["posts"])))
            return self.answer(200, text.encode())
        with LOCK:
            mode, token = STATE["mode"], STATE["token"]
        offer = body.decode("utf-8", "replace")
        status = 201
        if self.headers.get("Authorization") != "Bearer " + token:
            status = 401
        elif self.headers.get("Content-Type") != "application/sdp":
            status = 415
        elif mode.isdigit():
            status = int(mode)
        real = "m=video" in offer
        if status == 201 and not real:
            status = 400
        with LOCK:
            STATS["posts"].append({"status": status, "mode": mode, "offer": real, "at": time.monotonic()})
        if mode == "never" and status == 201:
            time.sleep(20)
            self.close_connection = True
            return None
        if mode == "slow" and status == 201:
            time.sleep(4)
        if status != 201:
            return self.answer(status)
        pc, sdp = RTC.run(RTC.answer(offer)) if RTC else (None, "v=0\r\n")
        with LOCK:
            name = "%s/%d" % (self.path, len(STATS["posts"]))
            SESSIONS[name] = pc
        if mode == "drop" and pc:
            threading.Timer(3, lambda: RTC.run(pc.close())).start()
        return self.answer(201, sdp.encode(), (("Content-Type", "application/sdp"), ("Location", name)))

    def do_DELETE(self):
        with LOCK:
            pc = SESSIONS.pop(self.path, False)
            STATS["bad_delete" if pc is False else "deletes"] += 1
        if pc:
            RTC.run(pc.close())
        self.answer(200)


def main():
    global RTC
    ap = argparse.ArgumentParser()
    ap.add_argument("--port", type=int, required=True)
    ap.add_argument("--webrtc", action="store_true")
    args = ap.parse_args()
    if args.webrtc:
        RTC = Receiver()
    ThreadingHTTPServer(("127.0.0.1", args.port), Handler).serve_forever()


if __name__ == "__main__":
    main()
