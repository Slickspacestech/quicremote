"""A loopback stand-in for the platform's relay, for the QuicRemote rejoin test (rejoin_e2e.py).

Same wire format (00 'Q' 'R' type | nonce | ...), the same HMAC token check, last-writer-wins
registration, forwarding between the two roles, and a 60 s idle timeout that forwarding resets.
A control file lets the driver black-hole forwarding to simulate a network outage.
"""
import hashlib
import hmac
import os
import socket
import struct
import sys
import time

SECRET = b"loopback-test-secret"
CTX = b"quicremote-relay-v1"
IDLE = 60.0


def mint(role, session, expires):
    body = bytes([1, role]) + session + struct.pack(">Q", int(expires))
    return body + hmac.new(SECRET, CTX + body, hashlib.sha256).digest()


def main():
    port = int(sys.argv[1])
    ctl = sys.argv[2]  # file: "blackhole" in it = drop every forwarded packet
    s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    s.bind(("127.0.0.1", port))
    s.settimeout(0.5)
    sessions = {}  # sid -> {"addr": {1: a, 2: b}, "last": t}
    by_addr = {}  # addr -> (sid, role)
    fwd = dropped = 0
    last_report = time.time()
    print(f"relay on 127.0.0.1:{port}", flush=True)
    while True:
        try:
            pkt, frm = s.recvfrom(65535)
        except socket.timeout:
            pkt = None
        now = time.time()
        if now - last_report > 5:
            last_report = now
            print(f"{time.strftime('%H:%M:%S')} forwarded {fwd}, dropped {dropped}, sessions {len(sessions)}", flush=True)
        if pkt is None:
            continue
        if pkt[0] == 0:
            if len(pkt) != 4 + 8 + 58 or pkt[1:4] != b"QR\x01":
                continue
            nonce, tok = pkt[4:12], pkt[12:]
            body, mac = tok[:26], tok[26:]
            if tok[0] != 1 or not hmac.compare_digest(hmac.new(SECRET, CTX + body, hashlib.sha256).digest(), mac) or tok[1] not in (1, 2):
                s.sendto(b"\x00QR\x03" + nonce + b"\x01", frm)
                print(f"bind from {frm}: bad token", flush=True)
                continue
            role, sid = tok[1], tok[2:18]
            expires = struct.unpack(">Q", tok[18:26])[0]
            if now >= expires:
                s.sendto(b"\x00QR\x03" + nonce + b"\x02", frm)
                print(f"bind from {frm}: role {role} token expired", flush=True)
                continue
            sess = sessions.get(sid)
            if sess and now - sess["last"] >= IDLE:
                sessions.pop(sid)
                sess = None
                print(f"session {sid.hex()} idle", flush=True)
            if not sess:
                sess = sessions[sid] = {"addr": {}, "last": now}
            old = by_addr.pop(frm, None)
            if old and (old[0] != sid or old[1] != role) and old[0] in sessions:
                sessions[old[0]]["addr"].pop(old[1], None)
            prev = sess["addr"].get(role)
            if prev and prev != frm:
                by_addr.pop(prev, None)
            sess["addr"][role] = frm
            by_addr[frm] = (sid, role)
            sess["last"] = now
            peer = 1 if (3 - role) in sess["addr"] else 0
            s.sendto(b"\x00QR\x02" + nonce + sid + bytes([role, peer]), frm)
            print(f"bind from {frm}: session {sid.hex()[:8]} role {'host' if role == 1 else 'viewer'}"
                  f"{' (moved from ' + str(prev) + ')' if prev and prev != frm else ''}", flush=True)
            continue
        ref = by_addr.get(frm)
        if not ref or ref[0] not in sessions:
            dropped += 1
            continue
        sess = sessions[ref[0]]
        if now - sess["last"] >= IDLE:
            sessions.pop(ref[0])
            print(f"session {ref[0].hex()} idle", flush=True)
            dropped += 1
            continue
        dst = sess["addr"].get(3 - ref[1])
        if not dst:
            dropped += 1
            continue
        try:
            black = os.path.exists(ctl) and open(ctl).read().strip() == "blackhole"
        except OSError:
            black = False
        if black:
            dropped += 1
            continue
        sess["last"] = now
        s.sendto(pkt, dst)
        fwd += 1


if __name__ == "__main__":
    if sys.argv[1] == "mint":
        role = 1 if sys.argv[2] == "host" else 2
        print(mint(role, bytes.fromhex(sys.argv[3]), time.time() + float(sys.argv[4])).hex())
    else:
        main()
