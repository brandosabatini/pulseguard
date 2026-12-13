#!/usr/bin/env python3
"""PulseGuard incident explainer.

Reads the trace and incidents from a running pg_exporter (QNX target or host),
or from a recording, and writes an incident report:

  * Offline (always available, deterministic): a rule-based analysis of the
    timeline -- when the forecast tripped, how much lead time it gave, whether
    a miss was avoided, which anomaly episodes were seen, what the model cost.
  * With --llm: the same structured facts are sent to Claude (Anthropic
    Messages API, official `anthropic` SDK) to write a root-cause hypothesis
    and QNX-specific remediation ideas. Only aggregated timing facts leave the
    machine, never raw samples. Needs `pip install anthropic` and credentials
    (`ant auth login`, or ANTHROPIC_API_KEY).

    python3 host/pgexplain.py --url http://TARGET:9464
    python3 host/pgexplain.py --recording web/recordings/host-sim.json --llm
"""
from __future__ import annotations

import argparse
import json
import sys
import urllib.request

MODEL = "claude-opus-5-5"


def load(args) -> dict:
    if args.recording:
        with open(args.recording) as f:
            frames = json.load(f)["frames"]
        # merge every frame so long recordings keep their full history
        last = frames[-1]
        hist: dict[str, list] = {}
        for fr in frames:
            for t in fr["tasks"]:
                h = hist.setdefault(t["name"], [])
                seen = h[-1][0] if h else -1
                h.extend(r for r in t["trace"] if r[0] > seen)
        tasks = {}
        for fr in frames:
            for t in fr["tasks"]:
                tasks[t["name"]] = dict(t, trace=hist[t["name"]])
        incidents = {i["id"]: i for fr in frames for i in fr["incidents"]}
        return {"self": last["self"], "tasks": list(tasks.values()),
                "incidents": sorted(incidents.values(), key=lambda i: i["id"])}
    with urllib.request.urlopen(args.url.rstrip("/") + "/trace", timeout=5) as r:
        return json.loads(r.read())


def facts(d: dict) -> dict:
    out = {"model_cost_ns": {k: d["self"][k] for k in ("update_ns_p50", "update_ns_p99", "update_ns_max")},
           "clock": d["self"]["clock"], "tasks": []}
    for t in d["tasks"]:
        tr = t["trace"]
        inc = [i for i in d["incidents"] if i["task"] == t["name"]]
        first_pred = next((i for i in inc if i["kind"] == "predicted_miss"), None)
        first_miss = next((i for i in inc if i["kind"] == "deadline_miss"), None)
        degraded_windows = sum(1 for r in tr if r[6])
        out["tasks"].append({
            "task": t["name"], "period_ms": t["period_ms"], "deadline_ms": t["deadline_ms"],
            "cycles": t["samples"], "deadline_misses": t["misses"], "degraded_cycles": t["degraded"],
            "predicted_miss_events": t["predicted"], "anomaly_episodes": t["anomalies"],
            "p50_us": t["p50_us"], "p99_us": t["p99_us"], "max_us": t["max_us"],
            "peak_ratio_max": round(max((r[1] for r in tr), default=0), 3),
            "first_prediction": first_pred and {"t_s": round(first_pred["t_ms"] / 1e3, 3),
                                                "lead_ms": first_pred["lead_ms"], "bound": first_pred["ub"]},
            "first_miss_t_s": first_miss and round(first_miss["t_ms"] / 1e3, 3),
            "degrade_share_of_trace": round(degraded_windows / max(1, len(tr)), 3),
            "anomaly_times_s": [round(i["t_ms"] / 1e3, 2) for i in inc if i["kind"] == "anomaly"][:12],
            "restore_cost_ratio": t["restore_cost"],
        })
    return out


def offline_report(f: dict) -> str:
    lines = ["# PulseGuard incident report", "",
             f"Model cost per cycle ({f['clock']}): p50 {f['model_cost_ns']['update_ns_p50']} ns, "
             f"p99 {f['model_cost_ns']['update_ns_p99']} ns, worst {f['model_cost_ns']['update_ns_max']} ns.", ""]
    for t in f["tasks"]:
        lines.append(f"## {t['task']} (period {t['period_ms']} ms, deadline {t['deadline_ms']} ms)")
        lines.append(f"- {t['cycles']:,} cycles, {t['deadline_misses']:,} deadline misses, "
                     f"{t['degraded_cycles']:,} cycles in degraded mode.")
        lines.append(f"- Response time p50 {t['p50_us']} us, p99 {t['p99_us']} us, max {t['max_us']} us "
                     f"(worst window peak {t['peak_ratio_max']:.0%} of the deadline).")
        fp = t["first_prediction"]
        if fp:
            lines.append(f"- First predicted miss at {fp['t_s']} s: conformal bound {fp['bound']:.2f} "
                         f"crossed the deadline about {fp['lead_ms']:.0f} ms ahead.")
            if t["first_miss_t_s"] is not None:
                gap = t["first_miss_t_s"] - fp["t_s"]
                lines.append(f"- The first actual miss came {gap * 1e3:.0f} ms after the warning "
                             f"({'the advice was not followed' if t['degraded_cycles'] == 0 else 'despite degrading'}).")
            elif t["degraded_cycles"]:
                lines.append("- The task followed the advice and no deadline was missed.")
        else:
            lines.append("- No predicted miss: the forecast never crossed the deadline.")
        if t["anomaly_episodes"]:
            lines.append(f"- {t['anomaly_episodes']} anomaly episodes (conformal p < 0.01 in 3 of 5 cycles) "
                         f"at {', '.join(map(str, t['anomaly_times_s']))} s.")
        if t["restore_cost_ratio"]:
            lines.append(f"- Optional work costs about {t['restore_cost_ratio']:.0%} of the deadline "
                         f"(measured at the mode switch).")
        if t["deadline_misses"] and not t["degraded_cycles"]:
            lines.append("- Suggestion: honour pg_advice() in this loop, or give it a higher priority "
                         "than the interfering thread.")
        lines.append("")
    return "\n".join(lines)


SYSTEM = (
    "You are a real-time systems engineer reviewing timing incidents from PulseGuard, a deadline "
    "monitor running on QNX 8.0 (resource manager, pulses, SCHED_FIFO tasks). You get aggregated "
    "facts only. Write a short incident review in Markdown: what happened, the most likely root "
    "cause given the shape of the data (gradual drift vs sudden spike), whether PulseGuard's "
    "advice prevented misses, and 3 concrete QNX-specific remediations (priorities, CPU runmasks, "
    "scheduler partitions, interrupt handling, memory locking). Say plainly what the data cannot show."
)


def llm_report(f: dict) -> str:
    try:
        import anthropic
    except ImportError:
        raise SystemExit("pgexplain: --llm needs the official SDK: pip install anthropic")
    client = anthropic.Anthropic()
    resp = client.beta.messages.create(
        model=MODEL,
        max_tokens=16000,
        betas=["server-side-fallback-2026-07-01"],
        fallbacks="default",
        output_config={"effort": "medium"},
        system=SYSTEM,
        messages=[{"role": "user", "content": "PulseGuard facts (JSON):\n" + json.dumps(f, indent=1)}],
    )
    if resp.stop_reason == "refusal":
        raise SystemExit("pgexplain: the model declined this request")
    return "".join(b.text for b in resp.content if b.type == "text")


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    src = ap.add_mutually_exclusive_group()
    src.add_argument("--url", default="http://127.0.0.1:9464")
    src.add_argument("--recording")
    ap.add_argument("--llm", action="store_true", help="ask Claude for a root-cause review")
    ap.add_argument("--json", action="store_true", help="print the extracted facts only")
    a = ap.parse_args()
    f = facts(load(a))
    if a.json:
        print(json.dumps(f, indent=2))
        return 0
    print(offline_report(f))
    if a.llm:
        print("\n---\n## LLM review (" + MODEL + ")\n")
        print(llm_report(f))
    return 0


if __name__ == "__main__":
    sys.exit(main())
