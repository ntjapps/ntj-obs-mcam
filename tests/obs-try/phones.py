"""For run1.py and run2.py: plays the phones while packaging/try_in_obs.py has the real OBS running with this plugin, and looks at
what the plugin does.

There are two sources "NTJ MCam Phone" in the scene:
  "Typed"  has the address of the first phone, which can change its protocol. Its web page is a real WebRTC
           connection, but inside the page: it shows that the Browser Source of this OBS can do WebRTC, not that a phone gets through.
  "Found"  has only the id of the second phone, as after a start on another network. The plugin has to find it with mDNS, on the
           real port 5353. On macOS the system's own mDNS service announces it, elsewhere this program does. macOS 15 also asks
           whether OBS may use the local network: this program chooses "Allow" there, as the README tells the user to do.
What OBS has no source for must be said, not tried. There is no NDI on the machines that run this, so the plugin has to say that.

Written for a build machine: it writes a scene into the settings of OBS.
"""
import importlib.util
import json
import os
import re
import socket
import struct
import subprocess
import sys
import threading
import time
from http.server import ThreadingHTTPServer
from pathlib import Path

HERE = Path(__file__).resolve().parent
spec = importlib.util.spec_from_file_location("fake_phone", HERE.parent / "fake_phone.py")
fake_phone = importlib.util.module_from_spec(spec)
spec.loader.exec_module(fake_phone)

CONFIG, LOGS, OUT = (Path(os.environ["NTJ_TRY_" + x]) for x in ("CONFIG", "LOGS", "OUT"))
PORT = 18080
SRT_PORT = 19999
GROUP = "224.0.0.251"
OLD_LOGS = set(LOGS.glob("*.txt")) if LOGS.is_dir() else set()

PAGE = b"""<!doctype html><meta charset="utf-8"><title>phone</title><body style="margin:0;background:#204060">
<video id="v" muted autoplay playsinline style="width:100vw;height:100vh"></video><script>
const tell = o => fetch('/__page', {method: 'POST', body: JSON.stringify(o)}).catch(() => {});
(async () => {
  try {
    const c = document.createElement('canvas'); c.width = 640; c.height = 360;
    const g = c.getContext('2d'); let n = 0;
    setInterval(() => { g.fillStyle = `hsl(${n++ * 5 % 360},80%,50%)`; g.fillRect(0, 0, 640, 360); }, 33);
    const a = new RTCPeerConnection(), b = new RTCPeerConnection();
    a.onicecandidate = e => b.addIceCandidate(e.candidate); b.onicecandidate = e => a.addIceCandidate(e.candidate);
    b.ontrack = e => { v.srcObject = new MediaStream([e.track]); };
    for (const t of c.captureStream(30).getTracks()) a.addTrack(t);
    await a.setLocalDescription(); await b.setRemoteDescription(a.localDescription);
    await b.setLocalDescription(); await a.setRemoteDescription(b.localDescription);
    const codecs = [...new Set(RTCRtpReceiver.getCapabilities('video').codecs.map(x => x.mimeType))];
    setInterval(async () => {
      const o = {state: b.connectionState, codecs, frames: 0, agent: navigator.userAgent};
      (await b.getStats()).forEach(s => { if (s.type === 'inbound-rtp') o.frames = s.framesDecoded || 0; });
      tell(o);
    }, 500);
  } catch (e) { tell({error: String(e)}); }
})();
</script>"""

page = {}
lock = threading.Lock()
failed = False


class Handler(fake_phone.Handler):
    def do_GET(self):
        if self.path == "/":
            return self.send_body(200, PAGE, "text/html")
        super().do_GET()

    def do_POST(self):
        if self.path == "/__page":
            with lock:
                page.update(json.loads(self.read_body()))
            return self.send_body(200, "{}")
        super().do_POST()


def own_address():
    """The address of the network that packets to other computers would take. Nothing is sent."""
    with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as s:
        s.connect(("192.0.2.1", 9))
        return s.getsockname()[0]


def announce(phone, ip):
    if sys.platform == "darwin":
        # As root, because macOS lets no other program of a build machine use the local network without a question of its own.
        with open(OUT / "dns-sd.txt", "wb") as sink:
            return subprocess.Popen(["/usr/bin/sudo", "-n", "/usr/bin/dns-sd", "-R", phone.status["name"], "_ntj-mcam._tcp", "local",
                                     str(phone.port), "api=1", "id=" + phone.status["id"]],
                                    stdin=subprocess.DEVNULL, stdout=sink, stderr=subprocess.STDOUT)
    s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    s.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
    if hasattr(socket, "SO_REUSEPORT"):
        s.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEPORT, 1)
    s.bind(("" if sys.platform == "win32" else GROUP, 5353))
    s.setsockopt(socket.IPPROTO_IP, socket.IP_ADD_MEMBERSHIP, socket.inet_aton(GROUP) + socket.inet_aton(ip))
    question = fake_phone.dns_name(fake_phone.SERVICE) + struct.pack(">HH", 12, 0x8001)

    def answer():
        while True:
            try:
                data, asker = s.recvfrom(9000)
                if data[12:] == question:
                    s.sendto(fake_phone.announcement(phone, ip=ip), asker)
            except OSError:  # Windows reports here that an asker has gone
                time.sleep(0.01)

    threading.Thread(target=answer, daemon=True).start()
    return None


ALLOW = """
tell application "System Events"
  repeat with p in (every process whose name is "UserNotificationCenter")
    repeat with w in (every window of p)
      set said to ""
      repeat with t in (every static text of w)
        set said to said & (value of t as text) & " "
      end repeat
      if said contains "OBS" and said contains "local network" then
        click button "Allow" of w
        return "allowed: " & said
      end if
    end repeat
  end repeat
end tell
return ""
"""


def run_quiet(*command):
    try:
        done = subprocess.run(command, stdin=subprocess.DEVNULL, capture_output=True, timeout=20, check=False)
        return (done.stdout + done.stderr).decode(errors="replace").strip()
    except subprocess.TimeoutExpired:
        return "%s did not end" % command[0]


def answer_macos():
    """Only the question about OBS and the local network is answered. Machines for builds are thrown away afterwards."""
    said = ""
    while not said.startswith("allowed"):
        now = run_quiet("/usr/bin/osascript", "-e", ALLOW)
        if now and now != said:
            print("     macOS: " + now)
        said = now
        time.sleep(1)


ASK = """
import socket, sys
s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
s.bind((sys.argv[1], 0))
s.settimeout(3)
s.sendto(bytes.fromhex(sys.argv[2]), (sys.argv[3], 5353))
data, sender = s.recvfrom(9000)
print(len(data), "bytes from", sender, data)
"""


def why_not_found():
    """For the log of a run that failed: who does find the phone, and what does the system say?"""
    question = struct.pack(">6H", 0, 0, 1, 0, 0, 0) + fake_phone.dns_name(fake_phone.SERVICE) + struct.pack(">HH", 12, 0x8001)
    ask = [sys.executable, "-I", "-c", ASK, own_address(), question.hex(), GROUP]
    if sys.platform != "darwin":
        print("     asked in the same way: " + run_quiet(*ask))
        return
    print("     asked in the same way, as root: " + run_quiet("/usr/bin/sudo", "-n", *ask))
    print("     dns-sd says: " + (OUT / "dns-sd.txt").read_text(encoding="utf-8", errors="replace"))
    print("     dns-sd finds: " + run_quiet("/usr/bin/sudo", "-n", "/usr/bin/perl", "-e", "alarm 4; exec @ARGV", "/usr/bin/dns-sd", "-B", "_ntj-mcam._tcp"))
    print(run_quiet("/sbin/ifconfig"))


def obs_log():
    new = sorted(set(LOGS.glob("*.txt")) - OLD_LOGS) if LOGS.is_dir() else []
    return new[-1].read_text(encoding="utf-8", errors="replace") if new else ""


def wait(what, check, seconds):
    global failed
    start = time.monotonic()
    while time.monotonic() - start < seconds:
        found = check()
        if found:
            print("ok   %s (%.1f s)" % (what, time.monotonic() - start))
            return found
        time.sleep(0.25)
    print("FAIL " + what)
    failed = True
    return None


def says(source, text):
    return lambda: "'%s': %s" % (source, text) in obs_log()


def srt_port_taken():
    with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as s:
        try:
            s.bind(("0.0.0.0", SRT_PORT))
            return False
        except OSError:
            return True


def set_phone(phone, **status):
    with fake_phone.LOCK:
        fake_phone.merge(phone.status, status)


def write_scene(second):
    def item(number, name):
        return {"name": name, "id": number, "visible": True, "pos": {"x": 0.0, "y": 300.0 * (number - 1)},
                "scale": {"x": 0.4, "y": 0.4}, "align": 5}

    sources = [{"name": name, "id": "ntj_mcam_source", "versioned_id": "ntj_mcam_source", "settings": settings} for name, settings in (
        ("Typed", {"host": "127.0.0.1:%d" % PORT, "srt_port": SRT_PORT}),
        ("Found", {"phone_id": second.status["id"], "srt_port": SRT_PORT + 1}))]
    sources.append({"name": "Scene", "id": "scene", "versioned_id": "scene",
                    "settings": {"id_counter": 2, "items": [item(1, "Typed"), item(2, "Found")]}})
    folder = CONFIG / "basic" / "scenes"
    folder.mkdir(parents=True, exist_ok=True)
    (folder / "Untitled.json").write_text(json.dumps({
        "name": "Untitled", "current_scene": "Scene", "current_program_scene": "Scene", "scene_order": [{"name": "Scene"}],
        "sources": sources}), encoding="utf-8")


def main(check, first_protocol):
    phones = [fake_phone.Phone(i, PORT + i) for i in range(2)]
    phones[0].status["name"] = "Phone A"
    phones[1].status["name"] = "Phone B"
    phones[1].status["live"] = False
    phones[0].status["protocol"] = first_protocol
    for phone, bind in zip(phones, ("127.0.0.1", "0.0.0.0")):
        server = ThreadingHTTPServer((bind, phone.port), Handler)
        server.daemon_threads = True
        server.phone = phone
        threading.Thread(target=server.serve_forever, daemon=True).start()
    service = announce(phones[1], own_address())
    write_scene(phones[1])
    print("ready", flush=True)
    if sys.platform == "darwin":
        threading.Thread(target=answer_macos, daemon=True).start()
    try:
        line = wait("the plugin says what this OBS has",
                    lambda: re.search(r"Browser Source \(for WebRTC\): (yes|no), Media Source \(for SRT\): (yes|no)", obs_log()), 90)
        if line:
            print("     Browser Source: %s, Media Source: %s" % line.groups())
            check(phones, *(x == "yes" for x in line.groups()))
    finally:
        if service:  # sudo hands the signal on to its program
            run_quiet("/usr/bin/sudo", "-n", "/bin/kill", str(service.pid))
    return 1 if failed else 0
