#!/bin/sh
# Runs ON the QNX 8.0 target (QEMU or Raspberry Pi), from the directory that
# holds the binaries (see scripts/qnx-deploy.sh). POSIX sh / ksh compatible.
#
#   1. unit tests on the target
#   2. pulseguardd as a resource manager at /dev/pulseguard + exporter + pulse watcher
#   3. A/B with synthetic interference  (ramp scenario, same as the host)
#   4. A/B with REAL interference: pg_noisy at a higher SCHED_FIFO priority on the same CPU
set -u
cd "$(dirname "$0")"
LOG=${LOG:-./pg-run}
mkdir -p "$LOG"
DUR=${DUR:-18}
CPU=${CPU:-0}
PERIOD=${PERIOD:-1}   # ms; e.g. PERIOD=2 if the VM cannot sustain 1 kHz
echo "== PulseGuard on $(uname -a)"
echo "== 1/4 unit tests"
./test_core | tee "$LOG/test_core.txt" || { echo "unit tests failed"; exit 1; }

echo "== 2/4 start pulseguardd (resource manager), pg_exporter, pg_watch"
./pulseguardd -v -t 500 -p 30 > "$LOG/pulseguardd.txt" 2>&1 &
PGD=$!
sleep 1
ls -l /dev/pulseguard
./pg_exporter --port 9464 --web ./web > "$LOG/exporter.txt" 2>&1 &
EXP=$!
./pg_watch > "$LOG/pg_watch.txt" 2>&1 &
WAT=$!
sleep 1
cat /dev/pulseguard/status

echo "== calm check: no interference, no guard, 5 s (shows the platform meets the deadline when idle)"
./pg_demo --period-ms "$PERIOD" --scenario none --no-guard --name calm --prio 40 --cpu "$CPU" --duration 5 --json "$LOG/calm.json"

echo "== 3/4 synthetic ramp: baseline vs guarded (period $PERIOD ms, SCHED_FIFO 40, CPU $CPU)"
./pg_demo --period-ms "$PERIOD" --scenario ramp --no-guard --name baseline --prio 40 --cpu "$CPU" --duration "$DUR" --json "$LOG/ramp_baseline.json"
./pg_demo --period-ms "$PERIOD" --scenario ramp --guard    --name guarded  --prio 40 --cpu "$CPU" --duration "$DUR" --json "$LOG/ramp_guarded.json"

echo "== 4/4 real noisy neighbour (pg_noisy at SCHED_FIFO 50 on CPU $CPU): baseline vs guarded"
./pg_noisy --period-ms "$PERIOD" --prio 50 --cpu "$CPU" --delay 3 --ramp 5 --hold 3 --max-duty 0.45 > /dev/null &
NOI=$!
./pg_demo --period-ms "$PERIOD" --scenario none --no-guard --name noisy_base --prio 40 --cpu "$CPU" --duration "$DUR" --json "$LOG/noisy_baseline.json"
wait $NOI   # only pg_noisy: a bare wait would block on the daemon
./pg_noisy --period-ms "$PERIOD" --prio 50 --cpu "$CPU" --delay 3 --ramp 5 --hold 3 --max-duty 0.45 > /dev/null &
NOI=$!
./pg_demo --period-ms "$PERIOD" --scenario none --guard --name noisy_guard --prio 40 --cpu "$CPU" --duration "$DUR" --json "$LOG/noisy_guarded.json"
wait $NOI   # only pg_noisy: a bare wait would block on the daemon

echo "== results"
cat /dev/pulseguard/status | tee "$LOG/status.txt"
cat /dev/pulseguard/metrics > "$LOG/metrics.txt"
cat /dev/pulseguard/incidents > "$LOG/incidents.jsonl"
for f in calm ramp_baseline ramp_guarded noisy_baseline noisy_guarded; do cat "$LOG/$f.json"; done
echo "== pulses received by pg_watch:"
cat "$LOG/pg_watch.txt"
kill $WAT $EXP $PGD 2>/dev/null
echo "logs in $LOG/"
