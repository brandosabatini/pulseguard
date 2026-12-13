# On-target runs: QNX 8.0 in QEMU

Target: `QNX noname 8.0.0 2026/10/30 x86pc x86_64`, image built with `mkqnximage --type=qemu --arch=x86_64` (SDP 8.0 Build 141, qcc gcc 12.2.0), QEMU/KVM on a Fedora desktop. Run with `scripts/qnx-deploy.sh`, which builds with `qnx/Makefile` and runs `qnx/run-on-target.sh` on the VM. All timing is **measured** (real workload, `pg_demo` without `--sim`).

| File | Run |
|---|---|
| `results-2ms.jsonl` | `PERIOD=2 ./scripts/qnx-deploy.sh <ip>`: 2 ms period and deadline, run 1. |
| `results-2ms-run2.jsonl` | Same command, run 2 (the one shown in the video and the screenshots). |
| `console-1ms.txt` | Full console of the 1 ms run (`./scripts/qnx-deploy.sh <ip>`). |

Notes, kept honest:
- QEMU on a desktop is not a hard real-time platform: even with no load, 0.7 to 1.4% (2 ms) and 1.9% (1 ms) of deadlines are missed. The calm check in each run records this.
- Because of that, the guard kept the loop in degraded mode for most of both runs (the full-work forecast stays above the deadline). On a quieter target it should trip only during interference; that has not been measured yet.
- `ClockPeriod()` returned "Not supported" on this image, so timers ran on the default 1 ms tick. `pg_demo` takes its release phase from the first timer expiry (median release latency 1.5 to 15 µs).
- Pulse alert latency seen by `pg_watch` (event to pulse received) ranged from 27 µs to 1.8 ms, mostly under 1 ms: the daemon analyses on a 1 ms tick.

- The dashboard counts only the cycles the daemon saw, so its baseline miss count is lower than pg_demo's by the number of lost releases (for example 2,485 vs 2,714 = 2,485 + 229 lost releases).

![QNX dashboard, ramp](../screenshots/qnx-dashboard-ramp.png)
![QNX dashboard, noisy neighbour](../screenshots/qnx-dashboard-noisy.png)

## Recorded take (demo video)

The run in the demo video was recorded with a screen recorder running on the same Fedora host, which made the VM much noisier: the calm check missed 622 of 2,500 deadlines (25%) with no load. Under that load the ramp went from 4,585 misses (baseline) to 1,924 (guarded), and the noisy neighbour baseline had 4,974 misses. The clean runs above are the reference numbers.
