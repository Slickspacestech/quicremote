"""A loopback stand-in for the platform's relay, for the QuicRemote end-to-end tests (rejoin_e2e.py,
direct_e2e.py).

Same wire format (00 'Q' 'R' type | nonce | ...), the same HMAC token check, last-writer-wins
registration, forwarding between the two roles, and a 60 s idle timeout that forwarding resets.
PROBE gets SEEN (either role's token, expired up to a day ago); nothing is registered.

A control file (one word or key=value a line) changes what it does, read on every packet:
  blackhole          drop every forwarded packet (a network outage on the relayed path)
  noprobe            ignore PROBE, as a relay from before direct paths does
  seen_host=IP       answer the host's PROBE with this address instead of the one seen
  seen_viewer=IP     the same for the viewer's (another IP on 127/8 makes the two ends look like
                     two sites, so no LAN addresses are swapped)
  nat                a host's PROBE gets its own forwarding port here (127.0.0.1:N, which SEEN
                     names), forwarding to the port the PROBE came from: the host's direct path
                     goes through this "NAT", so the test can cut it
  blackhole_direct   drop everything those forwarding ports carry
"""
import hashlib
import hmac
import os
import selectors
import socket
import struct
import sys
import time

SECRET = b"loopback-test-secret"
CTX = b"quicremote-relay-v1"
IDLE = 60.0
PROBE_GRACE = 86400.0


def mint(role, session, expires):
    body = bytes([1, role]) + session + struct.pack(">Q", int(expires))
    return body + hmac.new(SECRET, CTX + body, hashlib.sha256).digest()


def control(path):
    flags, kv = set(), {}
    try:
        for word in open(path).read().split():
            if "=" in word:
                k, v = word.split("=", 1)
                kv[k] = v
            else:
                flags.add(word)
    except OSError:
        pass
    return flags, kv


def main():
    port = int(sys.argv[1])
    ctl = sys.argv[2]
    s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    s.bind(("127.0.0.1", port))
    s.setblocking(False)
    sel = selectors.DefaultSelector()
    sel.register(s, selectors.EVENT_READ, None)
    sessions = {}  # sid -> {"addr": {1: a, 2: b}, "last": t}
    by_addr = {}  # addr -> (sid, role)
    nats = {}  # forwarding socket -> {"inner": host's port, "outer": the last peer outside}
    stats = {"fwd": 0, "dropped": 0, "nat": 0, "nat_dropped": 0}
    last_report = time.time()
    print(f"relay on 127.0.0.1:{port}", flush=True)

    def check(tok, now, grace):
        body, mac = tok[:26], tok[26:]
        if tok[0] != 1 or not hmac.compare_digest(hmac.new(SECRET, CTX + body, hashlib.sha256).digest(), mac) or tok[1] not in (1, 2):
            return None, 1
        if now >= struct.unpack(">Q", tok[18:26])[0] + grace:
            return None, 2
        return tok[1], 0

    def relay_packet(pkt, frm, now):
        flags, kv = control(ctl)
        if pkt[0] == 0:
            if len(pkt) != 4 + 8 + 58 or pkt[1:3] != b"QR" or pkt[3] not in (1, 4):
                return
            nonce, tok = pkt[4:12], pkt[12:]
            if pkt[3] == 4:  # PROBE
                if "noprobe" in flags:
                    return
                role, code = check(tok, now, PROBE_GRACE)
                if not role:
                    s.sendto(b"\x00QR\x03" + nonce + bytes([code]), frm)
                    return
                ip, p = frm
                name = "host" if role == 1 else "viewer"
                if role == 1 and "nat" in flags:
                    f = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
                    f.bind(("127.0.0.1", 0))
                    f.setblocking(False)
                    nats[f] = {"inner": frm, "outer": None}
                    sel.register(f, selectors.EVENT_READ, "nat")
                    p = f.getsockname()[1]
                    print(f"probe from {frm}: host, through the NAT port {p}", flush=True)
                ip = kv.get(f"seen_{name}", ip)
                s.sendto(b"\x00QR\x05" + nonce + b"\x04" + socket.inet_aton(ip) + bytes(12) + struct.pack(">H", p), frm)
                print(f"probe from {frm}: {name}, seen as {ip}:{p}", flush=True)
                return
            role, code = check(tok, now, 0)
            if not role:
                s.sendto(b"\x00QR\x03" + nonce + bytes([code]), frm)
                print(f"bind from {frm}: {'bad token' if code == 1 else 'token expired'}", flush=True)
                return
            sid = tok[2:18]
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
            return
        ref = by_addr.get(frm)
        if not ref or ref[0] not in sessions:
            stats["dropped"] += 1
            return
        sess = sessions[ref[0]]
        if now - sess["last"] >= IDLE:
            sessions.pop(ref[0])
            print(f"session {ref[0].hex()} idle", flush=True)
            stats["dropped"] += 1
            return
        dst = sess["addr"].get(3 - ref[1])
        if not dst or "blackhole" in flags:
            stats["dropped"] += 1
            return
        sess["last"] = now
        s.sendto(pkt, dst)
        stats["fwd"] += 1

    def nat_packet(f, pkt, frm):
        flags, _ = control(ctl)
        n = nats[f]
        if "blackhole_direct" in flags:
            stats["nat_dropped"] += 1
            return
        if frm == n["inner"]:
            if n["outer"]:
                f.sendto(pkt, n["outer"])
                stats["nat"] += 1
        else:
            n["outer"] = frm
            f.sendto(pkt, n["inner"])
            stats["nat"] += 1

    while True:
        events = sel.select(timeout=0.5)
        now = time.time()
        if now - last_report > 5:
            last_report = now
            print(f"{time.strftime('%H:%M:%S')} forwarded {stats['fwd']}, dropped {stats['dropped']}, sessions {len(sessions)}, "
                  f"direct through the NAT {stats['nat']} (dropped {stats['nat_dropped']})", flush=True)
        for key, _ in events:
            sock = key.fileobj
            while True:
                try:
                    pkt, frm = sock.recvfrom(65535)
                except (BlockingIOError, ConnectionResetError):
                    break
                if not pkt:
                    continue
                if key.data == "nat":
                    nat_packet(sock, pkt, frm)
                else:
                    relay_packet(pkt, frm, now)


if __name__ == "__main__":
    if sys.argv[1] == "mint":
        role = 1 if sys.argv[2] == "host" else 2
        print(mint(role, bytes.fromhex(sys.argv[3]), time.time() + float(sys.argv[4])).hex())
    else:
        main()
