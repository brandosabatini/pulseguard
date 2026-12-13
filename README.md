# PulseGuard

**Predicts deadline misses before they happen, on QNX 8.0.**

PulseGuard watches the timing of real-time control loops and learns, online and in bounded time, where each loop's response time is heading. When a conformal forecast says the deadline will be crossed within the next ~200 ms, it tells the loop to *degrade gracefully* (skip optional work) **before** the miss, and tells a supervisor with a QNX pulse. When it is safe to restore full work, it says so too.

It runs on the target as a QNX resource manager. Prometheus metrics, status and incidents are plain files under `/dev/pulseguard`, so `cat /dev/pulseguard/metrics` works on the target and Prometheus or Grafana can scrape the same data from a host.

![dashboard](docs/screenshots/dashboard.png)

**Measured on QNX 8.0** (QEMU x86_64 image from `mkqnximage`, real workload, 2 ms period and deadline, 18 s per run, full logs in [`docs/qnx-run/`](docs/qnx-run/)):

| Interference | baseline misses | guarded misses | reduction |
|---|---:|---:|---:|
| synthetic ramp (`pg_demo --scenario ramp`) | **2,638** | **34** | −98.7% |
| real noisy neighbour (`pg_noisy`, higher SCHED_FIFO priority, same CPU) | **3,033** | **31** | −99.0% |

A second 2 ms run gave 2,714 → 39 and 3,394 → 46. At 1 ms on the same VM: 6,410 → 94 (ramp) and 6,554 → 204 (noisy neighbour). Caveat: this VM misses 0.7 to 1.4% of 2 ms deadlines even when idle, so the guard kept the loop degraded for most of each run. Details and limits in [`docs/qnx-run/README.md`](docs/qnx-run/README.md).

![PulseGuard dashboard served from the QNX VM](docs/screenshots/qnx-dashboard-ramp.png)

On a host with simulated timing (`scripts/run-host-demo.sh`, reproduced in CI by `tests/test_integration.py`), where only the injected ramp matters, the guard trips only while in danger:

| Same ramp, 1 kHz loop, 1 ms deadline, **simulated timing** | deadline misses | degraded cycles |
|---|---:|---:|
| baseline (advice ignored) | 4,736 | 0 |
| guarded (follows `pg_advice()`) | 0 | 6,592 |

---

## Why this needs a real-time OS

Watchdogs fire **after** a deadline is missed. In a robot arm, an infusion pump or a vehicle controller, that's too late. Slow, creeping interference (thermal throttling, memory or bus contention, a log storm, a growing queue) usually announces itself long before the first miss. PulseGuard turns that drift into a warning with a measured lead time.

That only works if the guard itself is deterministic:

- **The hot path is free.** Instrumented tasks write one sample per cycle into a lock-free single-producer/single-consumer ring in shared memory, and read one atomic advice word. No system calls, no locks, no allocation.
- **The learning is bounded.** Every model update has a fixed worst case: no allocation, fixed-size state, O(trees × depth) work. The daemon measures its own cost with `ClockCycles()` and exports it (`pulseguard_model_update_seconds`).
- **Priorities do the rest.** The daemon runs at a SCHED_FIFO priority below the loops it protects. It can be starved without hurting them, and QNX's priority scheduling guarantees that.

## How it works

```
 RT task (SCHED_FIFO 40)            pulseguardd (QNX resource manager, SCHED_FIFO 30)
 ───────────────────────            ───────────────────────────────────────────────
 every cycle:                       timer_create(SIGEV_PULSE) ─► pulse_attach() tick
   pg_cycle(release,start,end) ──►  shared-memory SPSC ring ─► per-task model:
   if (pg_advice()) skip optional      • HDR latency histogram (p50/p99/p999)
          ▲                            • Half-Space Trees anomaly score
          │ atomic advice word         • split-conformal p-value  (α = 0.01)
          └──────────────────────────  • RLS AR(4) + Holt forecast of window peaks
                                       • conformal upper bound per horizon  ─► trip / clear
 pg_watch (supervisor)              MsgDeliverEvent() ─► pulse on predicted miss, anomaly,
   MsgRegisterEvent + _IO_MSG  ◄──   clear, miss burst
 cat /dev/pulseguard/metrics  ◄──   resmgr read: metrics | status | incidents | trace | ctl
 pg_exporter :9464 ─► Prometheus / Grafana / browser dashboard / pgexplain (LLM review)
```

### The ML, and why it is shaped this way

All of it is in [`src/core/pg_model.c`](src/core/pg_model.c), pure C11 with no OS calls.

1. **Streaming Half-Space Trees** (Tan, Ting & Liu, IJCAI 2011). 20 random trees of depth 8 over 4 features: response/deadline, execution/deadline, release jitter/period, and the change in response. Mass-based scoring, a fixed window of 256, constant memory and constant time per sample.
2. **Split-conformal calibration.** HST scores have no natural scale, so PulseGuard turns them into **p-values** with a provable false-alarm rate. Calibration scores come from the window *before* the reference window (out-of-sample), and are re-scored incrementally, 8 per sample, after each rotation. Ties are broken with the smoothed conformal p-value. Measured false-alarm rate on stationary data: **1.0% for α = 1%** (`tests/test_core.c`).
3. **Forecasting with conformal bounds.** Peaks of 16-cycle windows feed a recursive-least-squares AR(4) model and a Holt trend model. The pessimistic ensemble is wrapped in a **per-horizon conformal upper bound**, learned from the model's own past errors at each horizon. A predicted miss is the first horizon whose bound crosses 1.0.
4. **Counterfactual forecasting** (the part that makes it usable). Once a task degrades, its response time drops, and a naive forecaster would see that drop as recovery, clear the advice, and flap. PulseGuard measures the cost of the optional work at the moment of the switch (interference cancels out on both sides). From then on it forecasts the load the task *would* see at full work. That removes flapping: one trip and one clear per episode, enforced in the tests. It also answers the real question when clearing: "is full work safe now?"
5. **An LLM where it belongs: off the real-time path.** `host/pgexplain.py` turns the trace and incidents into structured facts, writes a deterministic report offline, and with `--llm` asks Claude (Anthropic Messages API) for a root-cause review with QNX-specific remediations. Only aggregated facts are sent.

## QNX-specific technology (where to look)

| QNX feature | Where |
|---|---|
| Resource manager: `dispatch_create_channel`, `resmgr_attach` ×5, `iofunc_func_init`, custom `io_read` with per-OCB snapshots, `iofunc_close_ocb_default` | [`src/qnx/pulseguardd_qnx.c`](src/qnx/pulseguardd_qnx.c) |
| Native message passing: `_IO_MSG` handler with private `mgrid` (`PG_IOMGR`), client `MsgSend` | `pg_msg()` in the daemon, [`include/pulseguard_qnx.h`](include/pulseguard_qnx.h), [`src/qnx/pg_watch.c`](src/qnx/pg_watch.c) |
| Secure event delivery: `MsgRegisterEvent`, `SIGEV_PULSE_INIT`, `SIGEV_MAKE_UPDATEABLE`, `MsgDeliverEvent`, `MsgReceivePulse` | `on_incident()` in the daemon, `pg_watch.c` |
| Pulse-driven timers: `timer_create(CLOCK_MONOTONIC, SIGEV_PULSE)` with `pulse_attach` and `message_connect` (daemon), and `ChannelCreate`/`ConnectAttach` with `MsgReceivePulse` (demo loop) | daemon `main()`, [`src/tools/pg_demo.c`](src/tools/pg_demo.c) |
| Cycle-accurate self-timing: `ClockCycles()` and `SYSPAGE_ENTRY(qtime)->cycles_per_sec` | `qnx_clock_ns()` in the daemon |
| CPU pinning: `ThreadCtl(_NTO_TCTL_RUNMASK)`; SCHED_FIFO priorities | `pin_cpu()` in `pg_demo.c` and `pg_noisy.c` |
| `procmgr_daemon()` | daemon `-d` |
| QNX build: `qcc -Vgcc_ntox86_64` / `-Vgcc_ntoaarch64le`, `-lsocket` | [`qnx/Makefile`](qnx/Makefile) |
| On-target run script | [`qnx/run-on-target.sh`](qnx/run-on-target.sh), [`scripts/qnx-deploy.sh`](scripts/qnx-deploy.sh) |

The same daemon core ([`src/pgd_core.c`](src/pgd_core.c)) also builds as a POSIX program ([`src/posix/pulseguardd_posix.c`](src/posix/pulseguardd_posix.c)). Views are then files in a directory and there are no pulses. That build is for development, CI and the host demo.

## Build and run on QNX 8.0

**QNX version:** QNX SDP 8.0 (QNX Everywhere, free non-commercial licence)
**Targets:** QEMU x86_64 image built with `mkqnximage`, or Raspberry Pi 4/5 (aarch64le)
**Toolchain:** `qcc` from SDP 8.0 (`gcc_ntox86_64` / `gcc_ntoaarch64le`)

```sh
# 1. SDP environment (path depends on where you installed SDP 8.0)
source ~/qnx800/qnxsdp-env.sh

# 2. A QEMU target (once). See `mkqnximage --help` for options in your SDP version.
mkdir -p ~/qnx-vm && cd ~/qnx-vm
mkqnximage --type=qemu --arch=x86_64 --run      # boots the VM; it has ssh enabled
mkqnximage --getip                               # prints the VM's IP address

# 3. Build, copy, run the full demo on the target, fetch logs
cd /path/to/pulseguard
./scripts/qnx-deploy.sh <VM-IP>                  # QNX_USER=root by default
#    Raspberry Pi: ARCH=aarch64le ./scripts/qnx-deploy.sh <PI-IP>
```

`run-on-target.sh` runs the unit tests on the target, starts `pulseguardd` (`/dev/pulseguard/*`), `pg_exporter` and `pg_watch`, then runs two A/B experiments:
1. the synthetic ramp (same as on the host),
2. **real interference**: `pg_noisy` burns CPU at SCHED_FIFO 50 on the same core as the loop (SCHED_FIFO 40), ramping its duty cycle.

While it runs, open `http://<VM-IP>:9464/` for the live dashboard. On the target you can also run:
```sh
cat /dev/pulseguard/status
cat /dev/pulseguard/metrics
./pg_watch            # prints each pulse and its alert latency
```

Record a session for the replayable dashboard: `python3 host/pgrecord.py --url http://<VM-IP>:9464 --seconds 40 --out web/recordings/qnx.json`.

## Build and run on a Linux or macOS host

```sh
make all test            # gcc or clang; 1.14 M checks
make asan                # tests under AddressSanitizer + UBSan
make qnx-check           # type-check the QNX-only sources against stand-in headers
pip install prometheus_client pytest && python3 -m pytest -q tests/test_integration.py
./scripts/run-host-demo.sh          # dashboard at http://127.0.0.1:9464/
MODE=real ./scripts/run-host-demo.sh   # execute the real workload instead of simulated timing
python3 host/pgexplain.py --url http://127.0.0.1:9464          # offline incident report
python3 host/pgexplain.py --url http://127.0.0.1:9464 --llm    # + Claude review (pip install anthropic; ant auth login or ANTHROPIC_API_KEY)
```

A desktop OS is not real-time, so by default the host demo uses `--sim`. Releases are paced in real time, but each cycle reports a *modelled* response time (budget split plus jitter). With `MODE=real` the actual workload runs. In this project's Linux container that still cut misses from 6,846 to 172, though scheduling noise stopped it from reaching zero, which is the point of running it on QNX.

## Using it in your own loop

```c
#include "pulseguard.h"
pg_task_t t;
pg_attach(&t, NULL, "arm_ctl", 1000000 /*period ns*/, 1000000 /*deadline ns*/);
for (;;) {
    uint64_t release = wait_for_next_period();      /* timer pulse */
    uint64_t start = pg_now_ns();
    do_required_control();
    if (pg_advice(&t) == PG_ADVICE_NORMAL) do_optional_lookahead();
    pg_cycle(&t, release, start, pg_now_ns(), pg_advice(&t) ? PG_SF_DEGRADED : 0);
}
```

## Repository map

| Path | What |
|---|---|
| `include/pulseguard.h` | client API, shared-memory layout, lock-free ring |
| `include/pulseguard_qnx.h` | `_IO_MSG` subscribe message and pulse encoding |
| `src/core/pg_model.[ch]` | histogram, Half-Space Trees, conformal, RLS, Holt, per-task model |
| `src/pgd_core.[ch]` | daemon core: drain rings, run models, incidents, render views |
| `src/qnx/` | QNX resource manager daemon and pulse supervisor |
| `src/posix/` | POSIX daemon (development/CI) |
| `src/tools/` | `pg_demo` (instrumented 1 kHz loop), `pg_noisy` (real interference), `pg_exporter` (HTTP) |
| `web/index.html` | dashboard (live or replay of `web/recordings/*.json`) |
| `host/` | `pgrecord.py` recorder, `pgexplain.py` incident report and LLM review |
| `grafana/` | Prometheus scrape config and Grafana dashboard |
| `qnx/` | QNX Makefile and on-target script |
| `tests/` | C unit/property tests, Python end-to-end tests |
| `tools/qnx-stubs/` | minimal stand-in QNX headers for `make qnx-check` only (not used by the real build) |

## Verification status

What has actually been run, and where. This table is kept honest.

| Check | Status |
|---|---|
| Host build, gcc and clang, `-Wall -Wextra`, no warnings | ✅ Linux x86_64 |
| `make test`: 1,142,913 checks (histogram bounds, conformal coverage, RLS/Holt, HST false-alarm rate, closed-loop A/B over 5 seeds, no flapping, shared-memory round trip, ring overflow, JSON escaping) | ✅ |
| `make asan` (ASan and UBSan) | ✅ |
| `make qnx-check`: QNX-only sources type-check against stand-in headers | ✅ (stand-in headers, not the SDP) |
| End-to-end: daemon, exporter, two loops, Prometheus format parsed by `prometheus_client`, dashboard served, explainer | ✅ `tests/test_integration.py` |
| `pgexplain --llm` request shape (model, fallbacks, effort) | ✅ against a local mock server; not yet called against the live API |
| `qcc` build for QNX 8.0 (x86_64), SDP 8.0 Build 141, gcc 12.2.0 | ✅ all 6 binaries built on 13 Dec 2026 |
| `test_core` on the QNX target: 1,142,913 checks | ✅ 0 failed (QEMU x86_64) |
| `pulseguardd` as resource manager, `/dev/pulseguard/*`, `pg_exporter` dashboard, `pg_watch` pulses | ✅ on QEMU x86_64 |
| A/B runs on QNX, real workload, 1 ms and 2 ms | ✅ see [`docs/qnx-run/`](docs/qnx-run/) |
| Raspberry Pi (aarch64le) | ⏳ builds with `ARCH=aarch64le`, not run |

## Built with

C11, POSIX, the QNX Neutrino APIs listed above, Python 3 (standard library), Prometheus exposition format, Grafana, and optionally the Anthropic Python SDK. This project was developed with Claude Code (Anthropic) as an AI pair programmer.

## License

MIT. See [LICENSE](LICENSE).
