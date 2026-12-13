#!/bin/sh
# Host demo (Linux/macOS): daemon + exporter + dashboard + two control loops
# running the same ramp scenario side by side, one ignoring PulseGuard's
# advice (baseline) and one following it (guarded).
#
#   ./scripts/run-host-demo.sh            # simulated timing (default: hosts are not real-time)
#   MODE=real ./scripts/run-host-demo.sh  # execute the real workload on this host
#
# Then open http://127.0.0.1:9464/ while it runs.
set -eu
cd "$(dirname "$0")/.."
B=build/host
[ -x $B/pulseguardd ] || make all
MODE=${MODE:-sim}
DUR=${DUR:-20}
OUT=${OUT:-/tmp/pulseguard}
SIMFLAG=""; [ "$MODE" = "sim" ] && SIMFLAG="--sim"
cleanup() { kill $PGD $EXP 2>/dev/null || true; }
trap cleanup EXIT INT TERM
$B/pulseguardd -v -t 1000 -m "$OUT" & PGD=$!
sleep 0.3
$B/pg_exporter --src "$OUT" --web web --port ${PORT:-9464} & EXP=$!
sleep 0.2
echo "dashboard: http://127.0.0.1:${PORT:-9464}/"
$B/pg_demo $SIMFLAG --no-guard --name baseline --duration "$DUR" --json /tmp/pg_baseline.json --quiet &
D1=$!
$B/pg_demo $SIMFLAG --guard --name guarded --duration "$DUR" --json /tmp/pg_guarded.json --quiet &
D2=$!
wait $D1 $D2
sleep ${LINGER:-1}
echo
echo "== result ($MODE timing) =="
python3 - <<'PY'
import json
for n in ("baseline", "guarded"):
    r = json.load(open(f"/tmp/pg_{n}.json"))
    print(f"{n:9s} cycles={r['cycles']:6d}  deadline misses={r['misses']:5d}  degraded cycles={r['degraded_cycles']:6d}  p99={r['p99_us']:.0f} us  ({r['timing']})")
PY
