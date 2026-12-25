"""SRT in the real OBS (phones.py): OBS's Media Source has to wait for the phone on the right port. No phone sends here; the pictures
are checked in srt_test.cpp."""
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import phones as p  # noqa: E402

KNOWN = "a Media Source that waits for an SRT sender and gets none breaks the end of OBS, also without this plugin"


def check(phones, browser, media):
    if not media:
        p.wait("SRT: the source says that this OBS has no Media Source", p.says("Typed", "Phone A: Media Source is not available"), 20)
        return
    p.wait("SRT: the source follows the phone", p.says("Typed", "Phone A: SRT, 1280 x 720"), 20)
    p.wait("SRT: the Media Source listens on the port", p.srt_port_taken, 20)
    p.set_phone(phones[0], live=False)
    p.wait("SRT: the port is free again when the phone stops", lambda: not p.srt_port_taken(), 20)
    if sys.platform == "linux":  # seen there, with a scene that has only such a Media Source
        (p.OUT / "known-bad-end.txt").write_text(KNOWN, encoding="utf-8")


sys.exit(p.main(check, "srt"))
