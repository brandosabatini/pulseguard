#!/usr/bin/env python3
"""Record PulseGuard /trace frames from pg_exporter into a replayable JSON file.

    python3 host/pgrecord.py --url http://TARGET:9464 --seconds 25 --out web/recordings/qnx-run.json

Open web/index.html?replay=recordings/qnx-run.json to replay it (works on any
static host, e.g. GitHub Pages). Standard library only.
"""
import argparse, json, sys, time, urllib.request

def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--url", default="http://127.0.0.1:9464")
    ap.add_argument("--seconds", type=float, default=25.0)
    ap.add_argument("--interval", type=float, default=0.25)
    ap.add_argument("--label", default="")
    ap.add_argument("--out", required=True)
    a = ap.parse_args()
    frames, t_end = [], time.time() + a.seconds
    while time.time() < t_end:
        try:
            with urllib.request.urlopen(a.url.rstrip("/") + "/trace", timeout=2) as r:
                frames.append(json.loads(r.read()))
        except Exception as e:  # keep recording through transient errors
            print(f"pgrecord: {e}", file=sys.stderr)
        time.sleep(a.interval)
    with open(a.out, "w") as f:
        json.dump({"source": a.url, "label": a.label, "recorded_at": time.strftime("%Y-%m-%dT%H:%M:%SZ", time.gmtime()),
                   "frames": frames}, f, separators=(",", ":"))
    print(f"pgrecord: {len(frames)} frames -> {a.out}")
    return 0 if frames else 1

if __name__ == "__main__":
    sys.exit(main())
