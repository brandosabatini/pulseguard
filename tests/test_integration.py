"""End-to-end tests of the POSIX build: daemon + exporter + demo + explainer.

Run with:  make all && python3 -m pytest -q tests/test_integration.py
"""
import json
import os
import socket
import subprocess
import sys
import time
import urllib.request

import pytest

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
B = os.path.join(ROOT, "build", "host")


def free_port():
    s = socket.socket()
    s.bind(("127.0.0.1", 0))
    p = s.getsockname()[1]
    s.close()
    return p


@pytest.fixture(scope="module")
def stack(tmp_path_factory):
    out = str(tmp_path_factory.mktemp("pg"))
    shm = f"/pg_it_{os.getpid()}"
    port = free_port()
    pgd = subprocess.Popen([f"{B}/pulseguardd", "-s", shm, "-m", out, "-t", "1000"],
                           stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
    time.sleep(0.4)
    exp = subprocess.Popen([f"{B}/pg_exporter", "--src", out, "--web", os.path.join(ROOT, "web"),
                            "--port", str(port)], stdout=subprocess.DEVNULL)
    time.sleep(0.3)
    runs = {}
    procs = []
    for name, guard in (("base", "--no-guard"), ("guard", "--guard")):
        j = os.path.join(out, f"{name}.json")
        procs.append((name, j, subprocess.Popen(
            [f"{B}/pg_demo", "--sim", guard, "--name", name, "--shm", shm, "--duration", "14", "--quiet",
             "--json", j], stdout=subprocess.DEVNULL)))
    for name, j, p in procs:
        assert p.wait(timeout=60) == 0
        runs[name] = json.load(open(j))
    time.sleep(0.5)
    yield {"port": port, "runs": runs, "out": out}
    exp.terminate()
    pgd.terminate()
    pgd.wait(timeout=5)


def get(port, path):
    with urllib.request.urlopen(f"http://127.0.0.1:{port}{path}", timeout=3) as r:
        return r.status, r.headers.get("Content-Type"), r.read().decode()


def test_guard_prevents_misses(stack):
    base, guard = stack["runs"]["base"], stack["runs"]["guard"]
    assert base["misses"] > 500
    assert guard["misses"] == 0
    assert 0 < guard["degraded_cycles"] < guard["cycles"]


def test_metrics_are_valid_prometheus(stack):
    from prometheus_client.parser import text_string_to_metric_families
    status, ctype, body = get(stack["port"], "/metrics")
    assert status == 200 and ctype.startswith("text/plain")
    fams = {f.name: f for f in text_string_to_metric_families(body)}
    for name in ("pulseguard_up", "pulseguard_samples", "pulseguard_deadline_misses",
                 "pulseguard_predicted_misses", "pulseguard_response_seconds", "pulseguard_model_update_seconds"):
        assert name in fams, name
    misses = {s.labels["task"]: s.value for s in fams["pulseguard_deadline_misses"].samples}
    assert misses["guard"] == 0 and misses["base"] > 500


def test_trace_and_incidents(stack):
    _, ctype, body = get(stack["port"], "/trace")
    d = json.loads(body)
    names = {t["name"] for t in d["tasks"]}
    assert {"base", "guard"} <= names
    kinds = {i["kind"] for i in d["incidents"]}
    assert "predicted_miss" in kinds
    _, _, inc = get(stack["port"], "/incidents")
    rows = [json.loads(l) for l in inc.splitlines() if l.strip()]
    pred = [r for r in rows if r["kind"] == "predicted_miss" and r["task"] == "guard"]
    assert pred and pred[0]["lead_ms"] >= 16


def test_dashboard_served(stack):
    status, ctype, body = get(stack["port"], "/")
    assert status == 200 and "PulseGuard" in body and ctype.startswith("text/html")
    with pytest.raises(urllib.error.HTTPError):
        get(stack["port"], "/../etc/passwd")


def test_explainer_offline(stack):
    r = subprocess.run([sys.executable, os.path.join(ROOT, "host", "pgexplain.py"),
                        "--url", f"http://127.0.0.1:{stack['port']}"], capture_output=True, text=True, timeout=30)
    assert r.returncode == 0, r.stderr
    assert "## guard" in r.stdout and "no deadline was missed" in r.stdout
