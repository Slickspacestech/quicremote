"""Loopback test of a QuicRemote session through a relay surviving (A) a network outage and
(B) a host restart, with the viewer's token expired by then. Synthetic host, headless viewer:
no windows, no capture. Usage: python -I qr/tests/e2e/rejoin_e2e.py BUILD_DIR WORK_DIR"""
import hashlib
import os
import re
import subprocess
import sys
import time

BUILD, WORK = sys.argv[1], sys.argv[2]
HERE = os.path.dirname(os.path.abspath(__file__))
REPO = os.path.normpath(os.path.join(HERE, "..", "..", ".."))
os.makedirs(WORK, exist_ok=True)
PORT = 47443
RELAY = f"127.0.0.1:{PORT}"
CTL = os.path.join(WORK, "relay.ctl")
DEVICE = "999"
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


def host(pipe, log):
    p = start("qr_host.exe", ["--source", "synthetic", "--no-listen", "--no-notice", "--control-pipe", pipe,
                               "--device-id", DEVICE, "--grant-key", PUB, "--fps", "15"], log)
    fp = wait_for(log, r"fingerprint ([0-9a-f]{64})", 30).group(1)
    time.sleep(1.5)
    return p, fp


def blackhole(on):
    open(CTL, "w").write("blackhole" if on else "")
    print(f"  relay: {'BLACKHOLE' if on else 'forwarding'}")


try:
    blackhole(False)
    procs.append(subprocess.Popen([sys.executable, "-I", os.path.join(HERE, "fake_relay.py"), str(PORT), CTL],
                                  stdout=open(os.path.join(WORK, "relay.log"), "w"), stderr=subprocess.STDOUT))
    PUB = elixir_mint("--pub")
    session = os.urandom(16).hex()
    host_tok = relay_mint("host", session, 20)        # expired by phase B
    viewer_tok = relay_mint("viewer", session, 3600)
    grant_file = os.path.join(WORK, "grant.hex")
    elixir_mint("--device", DEVICE, "--kind", "1", "--session", session, "--ttl", "25", "--out", grant_file)
    grant = bytes.fromhex(open(grant_file).read().strip())
    sha = hashlib.sha256(grant).hexdigest()
    print(f"session {session}, grant sha {sha[:16]}…")

    print("A: one host, a network outage longer than the idle timeout")
    h1, fp1 = host(r"\\.\pipe\qrtest1", "host1.log")
    r = ctl(r"\\.\pipe\qrtest1", op="listen", session=session, relay=RELAY, relay_token=host_tok, permissions="255", approval="0")
    port = r["port"]
    v1 = start("QuicRemoteViewer.exe", ["--headless", "--reconnect", "--seconds", "240", "--relay", RELAY, "--token", viewer_tok,
                                        "--pin", fp1, "--grant-file", grant_file], "viewer1.log")
    wait_for("host1.log", r"HELLO from [^\n]*\(permissions", 20)
    sessions = ctl(r"\\.\pipe\qrtest1", op="sessions")
    assert sessions["rejoin"] == f"{session}:{port}:{sha}", sessions
    print("  viewer in; the host reports its port and the token's hash")
    time.sleep(28)  # past the grant's 25 s
    blackhole(True)
    mark = len(read("host1.log"))
    wait_for("host1.log", r"lost the connection; waiting up to 90 s", 45, mark)
    print("  host: waiting for the viewer to come back")
    time.sleep(5)  # the viewer's own idle timeout (its log is buffered until it exits)
    blackhole(False)
    wait_for("host1.log", r"the viewer of session [0-9a-f]+ is back", 40, mark)
    wait_for("host1.log", r"HELLO from [^\n]*\(permissions", 10, mark)
    print("  PASS A: the viewer came back with its expired token")

    print("B: the host restarts; a new one listens again on the same port")
    h1.terminate()
    v1.terminate()
    time.sleep(1)
    h2, fp2 = host(r"\\.\pipe\qrtest2", "host2.log")
    r = ctl(r"\\.\pipe\qrtest2", op="listen", session=session, relay=RELAY, relay_token=host_tok, permissions="255", approval="0",
            port=port, grant=sha, rejoin="1")
    assert r.get("ok") == "1" and r["port"] == port, r
    wait_for("host2.log", r"token expired; its registration of port", 5)
    wait_for("host2.log", r"listening again through the relay", 5)
    # Someone else's expired token for this session is refused...
    other = os.path.join(WORK, "other.hex")
    elixir_mint("--device", DEVICE, "--kind", "1", "--session", session, "--ttl", "1", "--not-before-offset", "-600", "--out", other)
    v3 = start("QuicRemoteViewer.exe", ["--headless", "--seconds", "20", "--relay", RELAY, "--token", viewer_tok,
                                        "--pin", fp2, "--grant-file", other], "viewer3.log")
    wait_for("host2.log", r"(?i)refus.*expired|expired.*refus", 20)
    v3.wait(30)
    print("  another expired token: refused")
    # ...and the one the old host let in gets back in.
    v2 = start("QuicRemoteViewer.exe", ["--headless", "--seconds", "12", "--relay", RELAY, "--token", viewer_tok,
                                        "--pin", fp2, "--grant-file", grant_file], "viewer2.log")
    wait_for("host2.log", r"the viewer of session [0-9a-f]+ is back", 20)
    wait_for("host2.log", r"HELLO from [^\n]*\(permissions", 10)
    print("  PASS B: the new host let the same (expired) token in on the old port")
    v2.wait(30)
    s2 = ctl(r"\\.\pipe\qrtest2", op="sessions")
    print("ALL PASSED")
finally:
    for p in procs:
        if p.poll() is None:
            p.terminate()
