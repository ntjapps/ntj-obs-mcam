"""WebRTC, the search for a phone, and NDI without the NDI Runtime, in the real OBS (phones.py)."""
import json
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import phones as p  # noqa: E402


def check(phones, browser, media):
    first, second = phones
    p.wait("the phone is asked, with the port and the light for ON AIR", lambda: any(
        r["srtPort"] == p.SRT_PORT and r["tally"] == "program" for r in list(first.log["receiver"])), 20)
    if browser:
        p.wait("WebRTC: the source follows the phone", p.says("Typed", "Phone A: WebRTC, 1280 x 720"), 20)
        p.wait("WebRTC: the page runs in the Browser Source and decodes pictures", lambda: p.page.get("frames", 0) > 60, 60)
        print("     " + json.dumps(p.page))
        p.set_phone(first, codec="h265")
        p.wait("the source names the codec of the phone", p.says("Typed", "Phone A: WebRTC, 1280 x 720, H.265"), 20)
    else:
        p.wait("WebRTC: the source says that this OBS has no Browser Source", p.says("Typed", "Phone A: Browser Source is not available"), 20)

    if not p.wait("the second phone is found with mDNS", lambda: any(
            r["phone"] == second.status["id"] for r in list(second.log["receiver"])), 40):
        p.why_not_found()
    p.wait("the second phone: the source shows its name", lambda: "'Found': Phone B: " in p.obs_log(), 20)

    p.set_phone(first, protocol="ndi", ndi={"source": "PHONE (NTJ MCam)"})
    p.wait("NDI: the source says that the NDI Runtime is needed", p.says("Typed", "Phone A: NDI needs the free NDI 6 Runtime."), 20)


sys.exit(p.main(check, "webrtc"))
