"""Loopback A/B bench: two builds (or two sets of flags) against the same impaired links, runs
interleaved (A, B, A, B, ...), one PC, synthetic source, headless viewer. No capture, no windows,
no firewall changes.

    python -I qr/tools/bench_loopback.py --side A=BIN_DIR --side "B=BIN_DIR|--quality-vs-speed 50"
        [--runs 5] [--seconds 20] [--links direct,loss1,cap5,cap2,steps,spike,wifi] [--psnr-every 10]
        [--viewer-flags "..."] --work WORK_DIR

A side is a build's Release folder, optionally followed by "|" and extra host flags (after a
second "|", extra viewer flags). With --psnr-every N the host dumps every Nth new picture's luma
(--dump-y) and the viewer compares what it decoded (--psnr): PSNR p5/min and the pictures under
30 dB show blocks, smears and garbled frames the delay numbers can't. Dumping stalls the host for
a few ms on those pictures, the same on both sides; --psnr-every 0 measures delay alone.

Writes WORK/bench.csv (one line per run) and prints each link's medians per side.
"""
import argparse
import csv
import os
import re
import shutil
import statistics
import subprocess
import sys
import time

LINKS = {
    "direct": [],
    "loss1": ["--delay", "20", "--loss", "1"],                      # 40 ms RTT, 1% loss
    "cap5": ["--delay", "20", "--rate", "5000"],                    # 5 Mbit/s, 40 ms
    "cap2": ["--delay", "30", "--rate", "2000"],                    # 2 Mbit/s, 60 ms
    "steps": ["--delay", "15", "--rate-steps", "20000,2000,20000,2000", "--step-seconds", "5"],
    "spike": ["--delay", "22", "--spike", "250", "--spike-every", "3"],
    "wifi": ["--delay", "30", "--jitter", "10", "--loss", "1", "--rate", "8000"],  # 60 ms +-10, 1%, 8 Mbit/s
}

FIELDS = ["link", "side", "run", "mbps", "pics_per_s", "drawn_p50", "drawn_p95", "stamp_p50", "stamp_p95",
          "frames", "keyframes", "keys_asked", "gaps", "jumps", "sheds", "concealed", "reduced", "reduced_min", "decode_errors", "psnr_p5", "psnr_p50", "psnr_min",
          "psnr_under30", "psnr_n", "stills", "still_p5", "still_p50", "still_min", "still_under30"]


def parse_report(text):
    r = {}

    def grab(pattern, names, conv=float):
        m = re.search(pattern, text, re.M)
        if m:
            for n, v in zip(names, m.groups()):
                r[n] = conv(v)

    grab(r"^rate\s+([\d.]+) new pictures/s, ([\d.]+) Mbit/s", ["pics_per_s", "mbps"])
    grab(r"^(?:drawn|on screen)\s+p50\s+([\d.]+) ms\s+p95\s+([\d.]+) ms", ["drawn_p50", "drawn_p95"])
    grab(r"^stamp\s+p50\s+([\d.]+) ms\s+p95\s+([\d.]+) ms", ["stamp_p50", "stamp_p95"])
    grab(r"^frames\s+(\d+) \(\d+ new pictures, (\d+) still resends, (\d+) keyframes\)", ["frames", "stills", "keyframes"], int)
    # Build 29 and older: "N gaps skipped" (a frame missing 500 ms was given up on).
    grab(r"^problems\s+(\d+) decode errors, \d+ draw errors, (\d+) gaps skipped(?:, (\d+) keyframes asked for)?",
         ["decode_errors", "gaps", "keys_asked"], lambda v: int(v) if v else 0)
    # Build 30: concealed pictures, and the frame queue's recovery line.
    grab(r"^problems\s+(\d+) decode errors, \d+ draw errors, (\d+) concealed pictures, (\d+) keyframes asked for",
         ["decode_errors", "concealed", "keys_asked"], int)
    grab(r"^recovery\s+(\d+) jumps to a keyframe, (\d+) times a second behind", ["jumps", "sheds"], int)
    grab(r"^reduced\s+(\d+) new pictures below their display's size \(down to (\d+)%\)", ["reduced", "reduced_min"], int)
    grab(r"^psnr new\s+p5\s+([\d.]+) dB\s+p50\s+([\d.]+) dB\s+min\s+([\d.]+) dB\s+(\d+) under 30 dB\s+\((\d+)\)",
         ["psnr_p5", "psnr_p50", "psnr_min", "psnr_under30", "psnr_n"])
    if not re.search(r"^psnr still.*\(0\)\s*$", text, re.M):  # no still pictures: leave the columns empty
        grab(r"^psnr still\s+p5\s+([\d.]+) dB\s+p50\s+([\d.]+) dB\s+min\s+([\d.]+) dB\s+(\d+) under 30 dB",
             ["still_p5", "still_p50", "still_min", "still_under30"])
    return r


def wait_for(path, pattern, timeout):
    end = time.time() + timeout
    while time.time() < end:
        try:
            m = re.search(pattern, open(path, encoding="utf-8", errors="replace").read())
            if m:
                return m
        except OSError:
            pass
        time.sleep(0.1)
    return None


def stop(p):
    if p and p.poll() is None:
        p.kill()
        try:
            p.wait(5)
        except subprocess.TimeoutExpired:
            pass


def one_run(side, link, run, args, port):
    bin_dir, host_extra, viewer_extra = side["bin"], side["host"], side["viewer"]
    tag = f"{link}-{side['name']}-{run}"
    dump = os.path.join(args.work, "dump")
    shutil.rmtree(dump, ignore_errors=True)
    os.makedirs(dump, exist_ok=True)
    host_log = os.path.join(args.work, f"{tag}.host.txt")
    host_args = [os.path.join(bin_dir, "qr_host.exe"), "--source", "synthetic", "--port", str(port), "--once",
                 "--no-firewall", "--no-direct"]
    if args.psnr_every > 0:
        host_args += ["--dump-y", str(args.psnr_every), dump]
    host_args += host_extra
    hf = open(host_log, "w")
    host = subprocess.Popen(host_args, stdout=hf, stderr=subprocess.STDOUT, cwd=args.work)
    impair = None
    try:
        m = wait_for(host_log, r"fingerprint ([0-9a-fA-F]{64})", 30)
        if not m:
            print(f"  {tag}: host gave no fingerprint")
            return None
        target = port
        if LINKS[link]:
            target = port + 1
            impair = subprocess.Popen([os.path.join(bin_dir, "qr_impair.exe"), "--listen", f"127.0.0.1:{target}",
                                       "--to", f"127.0.0.1:{port}", "--seed", str(run + 1)] + LINKS[link],
                                      stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL, cwd=args.work)
            time.sleep(0.3)
        viewer_args = [os.path.join(bin_dir, "QuicRemoteViewer.exe"), "--connect", f"127.0.0.1:{target}",
                       "--pin", m.group(1), "--headless", "--seconds", str(args.seconds), "--same-clock", "--stamp"]
        if args.psnr_every > 0:
            viewer_args += ["--psnr", dump]
        viewer_args += viewer_extra + args.viewer_flags.split()
        try:
            out = subprocess.run(viewer_args, capture_output=True, text=True, timeout=args.seconds + 60, cwd=args.work)
        except subprocess.TimeoutExpired:
            print(f"  {tag}: viewer timed out")
            return None
        text = out.stdout + out.stderr
        open(os.path.join(args.work, f"{tag}.viewer.txt"), "w", encoding="utf-8").write(text)
        r = parse_report(text)
        if "mbps" not in r or not r.get("frames"):
            print(f"  {tag}: no report (exit {out.returncode})")
            return None
        r.update(link=link, side=side["name"], run=run)
        return r
    finally:
        stop(impair)
        stop(host)
        hf.close()


def med(rows, key):
    v = [r[key] for r in rows if key in r and r[key] is not None]
    return statistics.median(v) if v else None


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--side", action="append", required=True, help="NAME=BIN_DIR[|host flags[|viewer flags]]")
    ap.add_argument("--runs", type=int, default=5)
    ap.add_argument("--seconds", type=int, default=20)
    ap.add_argument("--links", default="direct,loss1,cap5,cap2,steps,spike,wifi")
    ap.add_argument("--psnr-every", type=int, default=10)
    ap.add_argument("--viewer-flags", default="")
    ap.add_argument("--work", required=True)
    ap.add_argument("--port", type=int, default=51700)
    args = ap.parse_args()
    os.makedirs(args.work, exist_ok=True)

    sides = []
    for s in args.side:
        name, rest = s.split("=", 1)
        parts = rest.split("|")
        sides.append({"name": name, "bin": parts[0], "host": parts[1].split() if len(parts) > 1 else [],
                      "viewer": parts[2].split() if len(parts) > 2 else []})
    links = [l for l in args.links.split(",") if l]
    for l in links:
        if l not in LINKS:
            sys.exit(f"unknown link {l}; known: {', '.join(LINKS)}")

    rows = []
    out_csv = os.path.join(args.work, "bench.csv")
    with open(out_csv, "w", newline="") as f:
        w = csv.DictWriter(f, fieldnames=FIELDS, extrasaction="ignore")
        w.writeheader()
        port = args.port
        for link in links:
            for run in range(args.runs):
                for side in sides:
                    port += 4
                    r = one_run(side, link, run, args, port)
                    if not r:  # e.g. the port was still taken: once more on another
                        port += 4
                        r = one_run(side, link, run, args, port)
                    if r:
                        rows.append(r)
                        w.writerow(r)
                        f.flush()
                        print(f"  {link} {side['name']} #{run}: {r.get('mbps', 0):.2f} Mbit/s, drawn p50/p95 "
                              f"{r.get('drawn_p50', 0):.1f}/{r.get('drawn_p95', 0):.1f} ms, keys {r.get('keyframes', 0)} "
                              f"(asked {r.get('keys_asked', 0)}), gaps {r.get('gaps', 0)}, jumps {r.get('jumps', 0)}, psnr p5/min "
                              f"{r.get('psnr_p5', 0):.1f}/{r.get('psnr_min', 0):.1f} dB, <30 dB {r.get('psnr_under30', 0)}",
                              flush=True)

    print("\nmedians")
    keys = ["mbps", "drawn_p50", "drawn_p95", "keyframes", "keys_asked", "gaps", "jumps", "reduced", "psnr_p5", "psnr_min", "psnr_under30",
            "stills", "still_p5", "still_p50"]
    print(f"{'link':8} {'side':5} " + " ".join(f"{k:>12}" for k in keys))
    for link in links:
        for side in sides:
            sel = [r for r in rows if r["link"] == link and r["side"] == side["name"]]
            vals = [med(sel, k) for k in keys]
            print(f"{link:8} {side['name']:5} " + " ".join(f"{'-' if v is None else round(v, 2):>12}" for v in vals))
    print(f"\n{len(rows)} runs; {out_csv}")


if __name__ == "__main__":
    main()
