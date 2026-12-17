"""Loopback test of QuicRemote's TCP legs (build 29): the viewer's relay proxy moves a session to
the relay's TCP leg when this PC's network merges UDP datagrams, falls back to TCP when UDP to the
relay is blocked, uses TCP from the start with --relay-tcp, stays on UDP (and says why) when the
relay has no TCP leg, and moves a direct session back to the relay when merging breaks the direct
path. Synthetic host, headless viewer: no windows, no capture, no firewall changes.

The fake relay plays the network: `merge_viewer` merges datagrams to the viewer in pairs,
`merge_direct` does the same on the direct path, `udp_viewer_down` loses the viewer's UDP,
`notcp` refuses TCP legs. Usage: python -I qr/tests/e2e/tcp_e2e.py BUILD_DIR WORK_DIR"""
import os
import re
import subprocess
import sys
import time

BUILD, WORK = sys.argv[1], sys.argv[2]
HERE = os.path.dirname(os.path.abspath(__file__))
REPO = os.path.normpath(os.path.join(HERE, "..", "..", ".."))
os.makedirs(WORK, exist_ok=True)
PORT = 47463
RELAY = f"127.0.0.1:{PORT}"
CTL = os.path.join(WORK, "relay.ctl")
DEVICE = "999"
TWO_SITES = "nat seen_viewer=127.0.0.2"
procs = []


def exe(name):
    return os.path.join(BUILD, name)


def start(name, args, log):
    f = open(os.path.join(WORK, log), "w")
    p = subprocess.Popen([exe(name)] + args, stdout=f, stderr=subprocess.STDOUT, cwd=WORK)
    procs.append(p)
    return p


def read(log):
    try:
        return open(os.path.join(WORK, log), encoding="utf-8", errors="replace").read()
    except OSError:
        return ""


def wait_for(log, pattern, timeout, after=0):
    end = time.time() + timeout
    while time.time() < end:
        m = re.search(pattern, read(log)[after:])
        if m:
            return m
        time.sleep(0.25)
    raise SystemExit(f"FAIL: '{pattern}' not in {log} within {timeout} s\n----\n{read(log)[-3000:]}")


def absent(log, pattern, after=0):
    m = re.search(pattern, read(log)[after:])
    if m:
        raise SystemExit(f"FAIL: '{pattern}' in {log}\n----\n{read(log)[-3000:]}")


def ctl(pipe, **kv):
    out = subprocess.run([exe("qr_ctl.exe"), "--pipe", pipe] + [f"{k}={v}" for k, v in kv.items()],
                         capture_output=True, text=True, timeout=30)
    reply = dict(l.split("=", 1) for l in out.stdout.splitlines() if "=" in l)
    print(f"  ctl {kv.get('op')}: {reply}")
    return reply


def elixir_mint(*args):
    out = subprocess.run(["elixir", os.path.join(REPO, "qr", "tests", "mint_token.exs")] + list(args),
                         capture_output=True, text=True, timeout=120, shell=True)
    if out.returncode:
        raise SystemExit(f"mint failed: {out.stderr}")
    return out.stdout.strip()


def relay_mint(role, session, ttl):
    return subprocess.run([sys.executable, "-I", os.path.join(HERE, "fake_relay.py"), "mint", role, session, str(ttl)],
                          capture_output=True, text=True).stdout.strip()


def network(words):
    open(CTL, "w").write(words)
    print(f"  network: {words or 'plain'}")


def session_pair(name, seconds, viewer_args=()):
    """A host listening for one platform session and a viewer in it, both through the relay."""
    pipe = rf"\\.\pipe\qrtcp-{name}"
    session = os.urandom(16).hex()
    grant = os.path.join(WORK, f"grant-{name}.hex")
    elixir_mint("--device", DEVICE, "--kind", "1", "--session", session, "--ttl", "600", "--perms", "0xFF", "--out", grant)
    h = start("qr_host.exe", ["--source", "synthetic", "--no-listen", "--no-notice", "--no-firewall", "--control-pipe", pipe,
                              "--device-id", DEVICE, "--grant-key", PUB, "--fps", "30"], f"host-{name}.log")
    fp = wait_for(f"host-{name}.log", r"fingerprint ([0-9a-f]{64})", 30).group(1)
    time.sleep(1.5)
    r = ctl(pipe, op="listen", session=session, relay=RELAY, relay_token=relay_mint("host", session, 3600),
            permissions=str(0xFF), approval="0")
    assert r.get("ok") == "1", r
    v = start("QuicRemoteViewer.exe", ["--headless", "--status-log", "--seconds", str(seconds), "--relay", RELAY,
                                       "--token", relay_mint("viewer", session, 3600), "--pin", fp, "--grant-file", grant]
              + list(viewer_args), f"viewer-{name}.log")
    v.deadline = time.time() + seconds + 30
    wait_for(f"host-{name}.log", r"viewer connected through the relay", 20)
    return h, v, pipe, session


def finish(h, v):
    v.wait(max(5, v.deadline - time.time()))
    h.terminate()
    h.wait(30)


def fps_after(log, mark):
    """The frame rates in the status lines after mark."""
    return [float(x) for x in re.findall(r"(\d+) fps", read(log)[mark:])]


def check_flowing(log, mark, what):
    rates = fps_after(log, mark)
    if len(rates) < 3 or max(rates) < 10:
        raise SystemExit(f"FAIL: {what}: frame rates {rates}\n----\n{read(log)[-3000:]}")
    print(f"  {what}: {len(rates)} status lines, up to {max(rates):.0f} fps")


try:
    network("")
    procs.append(subprocess.Popen([sys.executable, "-I", os.path.join(HERE, "fake_relay.py"), str(PORT), CTL],
                                  stdout=open(os.path.join(WORK, "relay.log"), "w"), stderr=subprocess.STDOUT))
    time.sleep(1)
    PUB = elixir_mint("--pub")

    print("A: the network starts merging datagrams: the viewer moves to the TCP leg and the picture goes on")
    network("")
    h, v, pipe, session = session_pair("a", 30, ["--no-direct"])
    wait_for("viewer-a.log", r"relay proxy: TCP leg bound \(standby\)", 10)
    wait_for("viewer-a.log", r"\d+ fps", 15)
    mark = len(read("viewer-a.log"))
    network("merge_viewer")
    wait_for("viewer-a.log", r"relay proxy: a \d+-byte datagram from the relay: this PC's network merges UDP packets", 15, mark)
    wait_for("viewer-a.log", r"moved to the relay's TCP leg", 5, mark)
    wait_for("relay.log", r"viewer moved to its TCP leg", 5)
    time.sleep(6)
    check_flowing("viewer-a.log", mark, "after the move")
    wait_for("viewer-a.log", r"relay over TCP: this PC's network merges UDP packets", 5, mark)
    finish(h, v)
    wait_for("viewer-a.log", r"relay proxy \d+/\d+ datagrams up \(UDP/TCP\), \d+/\d+ down, [1-9]\d* merged, \d+ dropped; on TCP", 5)
    absent("viewer-a.log", r"connection lost")
    print("  PASS A")

    print("B: UDP to the relay is blocked: the TCP leg carries the session from the start")
    network("udp_viewer_down")
    h, v, pipe, session = session_pair("b", 15, ["--no-direct"])
    wait_for("viewer-b.log", r"UDP to the relay is blocked: on the TCP leg", 10)
    mark = len(read("viewer-b.log"))
    time.sleep(6)
    check_flowing("viewer-b.log", 0, "over TCP only")
    finish(h, v)
    wait_for("viewer-b.log", r"relay proxy 0/\d+ datagrams up", 5)
    print("  PASS B")

    print("C: --relay-tcp: TCP from the start on a healthy network")
    network("")
    h, v, pipe, session = session_pair("c", 15, ["--no-direct", "--relay-tcp"])
    wait_for("viewer-c.log", r"TCP leg bound, carrying the session", 10)
    time.sleep(6)
    check_flowing("viewer-c.log", 0, "with --relay-tcp")
    finish(h, v)
    wait_for("viewer-c.log", r"relay proxy \d+/\d+ datagrams up \(UDP/TCP\), 0/\d+ down", 5)
    print("  PASS C")

    print("D: a relay without TCP legs: merging is seen and reported; the session stays on UDP")
    network("notcp")
    h, v, pipe, session = session_pair("d", 20, ["--no-direct"])
    wait_for("viewer-d.log", r"relay proxy: no TCP leg", 10)
    wait_for("viewer-d.log", r"\d+ fps", 15)
    network("notcp merge_viewer")
    wait_for("viewer-d.log", r"but the relay has no TCP leg: staying on UDP", 15)
    wait_for("viewer-d.log", r"this PC's network merges UDP packets \(the relay has no TCP\)", 5)
    network("")
    finish(h, v)
    print("  PASS D")

    print("E: merging on a direct path: back to the relay, onto TCP, and no more direct paths")
    network(TWO_SITES)
    h, v, pipe, session = session_pair("e", 60)
    wait_for("viewer-e.log", r"the session moved to the direct connection", 30)
    wait_for("viewer-e.log", r"relay proxy: TCP leg bound \(standby\)", 5)
    time.sleep(3)
    mark = len(read("viewer-e.log"))
    network(TWO_SITES + " merge_direct")
    wait_for("viewer-e.log", r"the direct connection: \d+ undecryptable datagrams", 20, mark)
    wait_for("viewer-e.log", r"the session moved back to the relay: this PC's network merges UDP packets", 5, mark)
    wait_for("viewer-e.log", r"moved to the relay's TCP leg", 5, mark)
    mark2 = len(read("viewer-e.log"))
    time.sleep(8)
    check_flowing("viewer-e.log", mark2, "back on the relay over TCP")
    absent("viewer-e.log", r"the session moved to the direct connection", mark2)
    network(TWO_SITES)
    finish(h, v)
    print("  PASS E")
    print("ALL PASSED")
finally:
    for p in procs:
        if p.poll() is None:
            p.terminate()
