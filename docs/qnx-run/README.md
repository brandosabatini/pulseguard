# On-target runs: QNX 8.0 in QEMU

Target: `QNX noname 8.0.0 2026/10/30 x86pc x86_64`, image built with `mkqnximage --type=qemu --arch=x86_64` (SDP 8.0 Build 141, qcc gcc 12.2.0), QEMU/KVM on a Fedora desktop. Run with `scripts/qnx-deploy.sh`, which builds with `qnx/Makefile` and runs `qnx/run-on-target.sh` on the VM. All timing is **measured** (real workload, `pg_demo` without `--sim`).

| File | Run |
|---|---|
| `results-2ms.jsonl` | `PERIOD=2 ./scripts/qnx-deploy.sh <ip>`: 2 ms period and deadline. Main result. |
| `console-1ms.txt` | Full console of the 1 ms run (`./scripts/qnx-deploy.sh <ip>`). |

Notes, kept honest:
- QEMU on a desktop is not a hard real-time platform: even with no load, 0.7% (2 ms) and 1.9% (1 ms) of deadlines are missed. The calm check in each run records this.
- Because of that, the guard kept the loop in degraded mode for most of both runs (the full-work forecast stays above the deadline). On a quieter target it should trip only during interference; that has not been measured yet.
- `ClockPeriod()` returned "Not supported" on this image, so timers ran on the default 1 ms tick. `pg_demo` takes its release phase from the first timer expiry (median release latency 1.5 to 15 µs).
- Pulse alert latency seen by `pg_watch` (event to pulse received) ranged from 27 µs to 1.8 ms, mostly under 1 ms: the daemon analyses on a 1 ms tick.
