"""Answers the search for phones on the real mDNS port 5353 for one stand-in phone, next to the system's own mDNS service.

  announce.py <address> <number of the phone> <its port> <its name>

phones.py uses answer() and, on macOS, starts this file as root: macOS lets no other program of a build machine use the local network
without a question of its own. dns-sd is not used there, because the mDNS service of GitHub's machines announces nothing on the network.
"""
import importlib.util
import socket
import struct
import sys
import time
from pathlib import Path

spec = importlib.util.spec_from_file_location("fake_phone", Path(__file__).resolve().parent.parent / "fake_phone.py")
fake_phone = importlib.util.module_from_spec(spec)
spec.loader.exec_module(fake_phone)

GROUP = "224.0.0.251"


def answer(phone, ip, ready=lambda: None):
    s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    s.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
    if hasattr(socket, "SO_REUSEPORT"):
        s.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEPORT, 1)
    s.bind(("" if sys.platform == "win32" else GROUP, 5353))
    s.setsockopt(socket.IPPROTO_IP, socket.IP_ADD_MEMBERSHIP, socket.inet_aton(GROUP) + socket.inet_aton(ip))
    reply = s
    if sys.platform == "darwin":  # a socket that is bound to the group would send with the group as its address
        reply = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        reply.bind((ip, 0))
    question = fake_phone.dns_name(fake_phone.SERVICE) + struct.pack(">HH", 12, 0x8001)
    ready()
    while True:
        try:
            data, asker = s.recvfrom(9000)
            if data[12:] == question:
                reply.sendto(fake_phone.announcement(phone, ip=ip), asker)
        except OSError:  # Windows reports here that an asker has gone
            time.sleep(0.01)


if __name__ == "__main__":
    stand_in = fake_phone.Phone(int(sys.argv[2]), int(sys.argv[3]))
    stand_in.status["name"] = sys.argv[4]
    answer(stand_in, sys.argv[1], lambda: print("answering", flush=True))
