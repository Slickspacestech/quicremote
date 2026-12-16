"""Loopback test of QuicRemote direct connections: a session that starts through the relay moves
to a direct path, falls back to the relay when the direct path stops, moves back when it returns,
outlives the relay, and stays relayed when no direct path can be made. Synthetic host, headless
viewer: no windows, no capture, no firewall changes (--no-firewall).

The fake relay plays the network: `seen_viewer=127.0.0.2` makes the two ends two sites, `nat`
puts the host's direct port behind a forwarding port the test can cut (`blackhole_direct`), and
`blackhole` cuts the relayed path. Usage: python -I qr/tests/e2e/direct_e2e.py BUILD_DIR WORK_DIR"""
import os
import re
import subprocess
import sys
import time

BUILD, WORK = sys.argv[1], sys.argv[2]
HERE = os.path.dirname(os.path.abspath(__file__))
REPO = os.path.normpath(os.path.join(HERE, "..", "..", ".."))
os.makedirs(WORK, exist_ok=True)
PORT = 47453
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


def session_pair(name, seconds, perms="0xFF", viewer_args=()):
    """A host listening for one platform session and a viewer in it, both through the relay."""
    pipe = rf"\\.\pipe\qrdirect-{name}"
    session = os.urandom(16).hex()
    grant = os.path.join(WORK, f"grant-{name}.hex")
    elixir_mint("--device", DEVICE, "--kind", "1", "--session", session, "--ttl", "600", "--perms", perms, "--out", grant)
    h = start("qr_host.exe", ["--source", "synthetic", "--no-listen", "--no-notice", "--no-firewall", "--control-pipe", pipe,
                              "--device-id", DEVICE, "--grant-key", PUB, "--fps", "15"], f"host-{name}.log")
    fp = wait_for(f"host-{name}.log", r"fingerprint ([0-9a-f]{64})", 30).group(1)
    time.sleep(1.5)
    r = ctl(pipe, op="listen", session=session, relay=RELAY, relay_token=relay_mint("host", session, 3600),
            permissions=str(int(perms, 16)), approval="0")
    assert r.get("ok") == "1", r
    v = start("QuicRemoteViewer.exe", ["--headless", "--status-log", "--seconds", str(seconds), "--relay", RELAY,
                                       "--token", relay_mint("viewer", session, 3600), "--pin", fp, "--grant-file", grant]
              + list(viewer_args), f"viewer-{name}.log")
    v.deadline = time.time() + seconds + 30  # its --seconds run from its start
    wait_for(f"host-{name}.log", r"viewer connected through the relay", 20)
    return h, v, pipe, session


def finish(h, v):
    v.wait(max(5, v.deadline - time.time()))
    h.terminate()
    h.wait(30)


try:
    network("")
    procs.append(subprocess.Popen([sys.executable, "-I", os.path.join(HERE, "fake_relay.py"), str(PORT), CTL],
                                  stdout=open(os.path.join(WORK, "relay.log"), "w"), stderr=subprocess.STDOUT))
    PUB = elixir_mint("--pub")

    print("A: two sites: the session moves to a direct path; the relayed connection waits")
    network(TWO_SITES)
    h, v, pipe, session = session_pair("a", 120)
    wait_for("viewer-a.log", r"the session moved to the direct connection", 30)
    wait_for("host-a.log", r"direct listener on port \d+", 5)
    wait_for("host-a.log", r"viewer connected directly", 5)
    wait_for("host-a.log", r"carried by the viewer's direct connection now", 10)
    absent("viewer-a.log", r"same network")
    time.sleep(2)
    assert ctl(pipe, op="sessions")["direct"] == session
    print("  PASS A")

    print("B: the direct path stops: back to the relay at once, and direct again once it returns")
    network(TWO_SITES + " blackhole_direct")
    mark_v, mark_h = len(read("viewer-a.log")), len(read("host-a.log"))
    t = time.time()
    wait_for("viewer-a.log", r"the session moved back to the relay", 15, mark_v)
    print(f"  back on the relay after {time.time() - t:.1f} s")
    wait_for("host-a.log", r"carried by the viewer's relayed connection now", 5, mark_h)
    wait_for("viewer-a.log", r"direct: [^\n]*trying again in 15 s", 5, mark_v)
    assert ctl(pipe, op="sessions")["direct"] == ""
    network(TWO_SITES)
    wait_for("viewer-a.log", r"the session moved to the direct connection", 40, mark_v)
    # The old direct connection went by the idle timeout, or by the new try if that came first.
    wait_for("host-a.log", r"the viewer looks for a new direct path; the old one goes|direct listener on port \d+ closed", 5, mark_h)
    absent("host-a.log", r"the viewer of session [0-9a-f]+ is back", mark_h)
    wait_for("host-a.log", r"carried by the viewer's direct connection now", 10, mark_h)
    print("  PASS B")

    print("C: the relay goes; the session goes on over the direct path")
    mark_v, mark_h = len(read("viewer-a.log")), len(read("host-a.log"))
    network(TWO_SITES + " blackhole")
    wait_for("host-a.log", r"the viewer's relayed connection is gone; its direct one goes on", 60, mark_h)
    time.sleep(5)
    absent("host-a.log", r"lost the connection; waiting", mark_h)
    absent("viewer-a.log", r"connection lost|moved back to the relay", mark_v)
    assert ctl(pipe, op="sessions")["direct"] == session
    frames = re.findall(r"(\d+(?:\.\d+)?) s  ", read("viewer-a.log")[mark_v:])
    print(f"  {len(frames)} status lines while the relay was down")
    network(TWO_SITES)
    finish(h, v)
    tail = read("viewer-a.log")
    assert "the direct connection:" in tail, tail[-2000:]
    print("  PASS C")

    print("D: the direct path never opens: the session stays relayed and the PC's listener goes")
    network(TWO_SITES + " blackhole_direct")
    h, v, pipe, session = session_pair("d", 25)
    wait_for("viewer-d.log", r"direct: [^\n]*trying again in 15 s", 30)
    wait_for("host-d.log", r"the viewer gave up on the direct listener on port \d+", 10)
    absent("viewer-d.log", r"the session moved to the direct connection")
    assert ctl(pipe, op="sessions")["direct"] == ""
    finish(h, v)
    print("  PASS D")

    print("E: a relay without PROBE: the viewer stays on the relay for the session")
    network("noprobe")
    h, v, pipe, session = session_pair("e", 15)
    wait_for("viewer-e.log", r"direct: [^\n]*staying on the relay", 15)
    absent("host-e.log", r"direct listener")
    finish(h, v)
    print("  PASS E")

    print("F: a session without the direct permission stays relayed")
    network(TWO_SITES)
    h, v, pipe, session = session_pair("f", 12, perms="0x7F")
    finish(h, v)
    absent("viewer-f.log", r"direct:")
    absent("host-f.log", r"direct listener")
    print("  PASS F")

    print("G: one site: LAN addresses are swapped and the viewer reaches the PC on its own network")
    network("")
    h, v, pipe, session = session_pair("g", 20)
    wait_for("viewer-g.log", r"direct: on the PC's network", 20)
    wait_for("viewer-g.log", r"the session moved to the direct connection", 20)
    wait_for("viewer-g.log", r"direct \(same network\)", 10)
    finish(h, v)
    print("  PASS G")
    print("ALL PASSED")
finally:
    for p in procs:
        if p.poll() is None:
            p.terminate()
