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
  merge_viewer       datagrams to the viewer over UDP arrive in merged pairs, as from a Wi-Fi driver
                     that coalesces UDP (a lone one goes on its own after 20 ms)
  merge_direct       the same on the NAT's way to the viewer (the direct path)
  udp_viewer_down    UDP to and from the viewer is lost, BIND and its answer included
  notcp              TCP legs are refused (a relay from before build 29)

TCP legs (qr_relay.h): on the same port number, frames of length(2, big-endian) | datagram; the
first one a BIND, answered in a frame. A role answers over the leg it last sent data on.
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
    lst = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
    lst.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
    lst.bind(("127.0.0.1", port))
    lst.listen(16)
    lst.setblocking(False)
    sel.register(lst, selectors.EVENT_READ, "accept")
    streams = {}  # conn -> {"buf": b"", "sid": None, "role": None}
    held = {}  # (socket, dst) -> (datagram, since): waiting for a merge partner
    sessions = {}  # sid -> {"addr": {1: a, 2: b}, "st": {role: conn}, "via": {role: bool}, "last": t}
    by_addr = {}  # addr -> (sid, role)
    nats = {}  # forwarding socket -> {"inner": host's port, "outer": the last peer outside}
    stats = {"fwd": 0, "dropped": 0, "nat": 0, "nat_dropped": 0, "tcp_fwd": 0, "merged": 0}
    last_report = time.time()
    print(f"relay on 127.0.0.1:{port}", flush=True)

    def check(tok, now, grace):
        body, mac = tok[:26], tok[26:]
        if tok[0] != 1 or not hmac.compare_digest(hmac.new(SECRET, CTX + body, hashlib.sha256).digest(), mac) or tok[1] not in (1, 2):
            return None, 1
        if now >= struct.unpack(">Q", tok[18:26])[0] + grace:
            return None, 2
        return tok[1], 0

    def send_udp(sock, pkt, dst, merge):
        if not merge:
            sock.sendto(pkt, dst)
            return
        key = (sock, dst)
        if key in held:
            first, _ = held.pop(key)
            sock.sendto(first + pkt, dst)
            stats["merged"] += 1
        else:
            held[key] = (pkt, time.time())

    def flush_held(now, force=False):
        for key in list(held):
            pkt, since = held[key]
            if force or now - since >= 0.02:
                del held[key]
                key[0].sendto(pkt, key[1])

    def frame(conn, pkt):
        try:
            conn.sendall(struct.pack(">H", len(pkt)) + pkt)
        except OSError:
            pass

    def deliver(sess, role, pkt, flags):
        st = sess["st"].get(role)
        if st is not None and (sess["via"].get(role) or role not in sess["addr"]):
            frame(st, pkt)
            stats["tcp_fwd"] += 1
            return True
        dst = sess["addr"].get(role)
        if not dst or (role == 2 and "udp_viewer_down" in flags):
            return False
        send_udp(s, pkt, dst, role == 2 and "merge_viewer" in flags)
        return True

    def bind_session(tok, now):
        sid = tok[2:18]
        sess = sessions.get(sid)
        if sess and now - sess["last"] >= IDLE:
            drop_session(sid)
            sess = None
            print(f"session {sid.hex()} idle", flush=True)
        if not sess:
            sess = sessions[sid] = {"addr": {}, "st": {}, "via": {}, "last": now}
        return sid, sess

    def drop_session(sid):
        sess = sessions.pop(sid, None)
        for conn in (sess or {}).get("st", {}).values():
            close_stream(conn)

    def close_stream(conn):
        info = streams.pop(conn, None)
        try:
            sel.unregister(conn)
        except (KeyError, ValueError):
            pass
        conn.close()
        if info and info["sid"] in sessions:
            sess = sessions[info["sid"]]
            if sess["st"].get(info["role"]) is conn:
                del sess["st"][info["role"]]
                sess["via"].pop(info["role"], None)

    def stream_data(conn, now):
        info = streams[conn]
        try:
            data = conn.recv(65536)
        except (BlockingIOError, InterruptedError):
            return
        except OSError:
            data = b""
        if not data:
            close_stream(conn)
            return
        info["buf"] += data
        flags, _ = control(ctl)
        while len(info["buf"]) >= 2:
            n = struct.unpack(">H", info["buf"][:2])[0]
            if n == 0:
                close_stream(conn)
                return
            if len(info["buf"]) < 2 + n:
                break
            pkt, info["buf"] = info["buf"][2:2 + n], info["buf"][2 + n:]
            if info["sid"] is None:
                if len(pkt) != 4 + 8 + 58 or pkt[:4] != b"\x00QR\x01":
                    close_stream(conn)
                    return
                nonce, tok = pkt[4:12], pkt[12:]
                role, code = check(tok, now, 0)
                if not role:
                    frame(conn, b"\x00QR\x03" + nonce + bytes([code]))
                    close_stream(conn)
                    return
                sid, sess = bind_session(tok, now)
                old = sess["st"].get(role)
                if old is not None and old is not conn:
                    close_stream(old)
                sess["st"][role] = conn
                sess["via"][role] = False
                sess["last"] = now
                info["sid"], info["role"] = sid, role
                peer = 1 if (3 - role) in sess["addr"] or (3 - role) in sess["st"] else 0
                frame(conn, b"\x00QR\x02" + nonce + sid + bytes([role, peer]))
                print(f"tcp bind: session {sid.hex()[:8]} role {'host' if role == 1 else 'viewer'}", flush=True)
                continue
            if pkt[0] == 0 or info["sid"] not in sessions:
                continue
            sess = sessions[info["sid"]]
            if not sess["via"].get(info["role"]):
                print(f"session {info['sid'].hex()[:8]} {'host' if info['role'] == 1 else 'viewer'} moved to its TCP leg", flush=True)
            sess["via"][info["role"]] = True
            if "blackhole" in flags or not deliver(sess, 3 - info["role"], pkt, flags):
                stats["dropped"] += 1
                continue
            sess["last"] = now
            stats["fwd"] += 1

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
            if role == 2 and "udp_viewer_down" in flags:
                return
            if not role:
                s.sendto(b"\x00QR\x03" + nonce + bytes([code]), frm)
                print(f"bind from {frm}: {'bad token' if code == 1 else 'token expired'}", flush=True)
                return
            sid, sess = bind_session(tok, now)
            old = by_addr.pop(frm, None)
            if old and (old[0] != sid or old[1] != role) and old[0] in sessions:
                sessions[old[0]]["addr"].pop(old[1], None)
            prev = sess["addr"].get(role)
            if prev and prev != frm:
                by_addr.pop(prev, None)
            sess["addr"][role] = frm
            by_addr[frm] = (sid, role)
            sess["last"] = now
            peer = 1 if (3 - role) in sess["addr"] or (3 - role) in sess["st"] else 0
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
            drop_session(ref[0])
            print(f"session {ref[0].hex()} idle", flush=True)
            stats["dropped"] += 1
            return
        if ref[1] == 2 and "udp_viewer_down" in flags:
            stats["dropped"] += 1
            return
        sess["via"][ref[1]] = False
        if "blackhole" in flags or not deliver(sess, 3 - ref[1], pkt, flags):
            stats["dropped"] += 1
            return
        sess["last"] = now
        stats["fwd"] += 1

    def nat_packet(f, pkt, frm):
        flags, _ = control(ctl)
        n = nats[f]
        if "blackhole_direct" in flags:
            stats["nat_dropped"] += 1
            return
        if frm == n["inner"]:
            if n["outer"]:
                send_udp(f, pkt, n["outer"], "merge_direct" in flags)
                stats["nat"] += 1
        else:
            n["outer"] = frm
            f.sendto(pkt, n["inner"])
            stats["nat"] += 1

    while True:
        events = sel.select(timeout=0.01 if held else 0.5)
        now = time.time()
        flush_held(now)
        if now - last_report > 5:
            last_report = now
            print(f"{time.strftime('%H:%M:%S')} forwarded {stats['fwd']} ({stats['tcp_fwd']} over TCP), dropped {stats['dropped']}, "
                  f"merged {stats['merged']}, sessions {len(sessions)}, "
                  f"direct through the NAT {stats['nat']} (dropped {stats['nat_dropped']})", flush=True)
        for key, _ in events:
            sock = key.fileobj
            if key.data == "accept":
                try:
                    conn, _ = lst.accept()
                except OSError:
                    continue
                if "notcp" in control(ctl)[0]:
                    conn.close()
                    continue
                conn.settimeout(5)  # blocking writes: a frame is never cut in two
                conn.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
                conn.setsockopt(socket.SOL_SOCKET, socket.SO_SNDBUF, 4 << 20)
                streams[conn] = {"buf": b"", "sid": None, "role": None}
                sel.register(conn, selectors.EVENT_READ, "stream")
                continue
            if key.data == "stream":
                if sock in streams:
                    stream_data(sock, now)
                continue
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
