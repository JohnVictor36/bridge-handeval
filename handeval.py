#!/usr/bin/env python3
"""Hand evaluator: double-dummy Monte Carlo for a bridge hand (DDS 3.1.1).

    python handeval.py                start the web UI at http://127.0.0.1:8765
    python handeval.py run job.txt    run a job in the terminal and print the tables
    python handeval.py --port 9000    web UI on another port; --no-browser to not open it

The work is done by build/handeval(.exe) (build it with `python build.py`).
Finished and stopped runs are saved under runs/ as JSON.
"""
import argparse
import datetime
import http.server
import json
import math
import os
import re
import subprocess
import sys
import threading
import time
import uuid
import webbrowser

ROOT = os.path.dirname(os.path.abspath(__file__))
ENGINE = os.path.join(ROOT, "build", "handeval" + (".exe" if os.name == "nt" else ""))
RUNS = os.path.join(ROOT, "runs")
UI = os.path.join(ROOT, "ui", "index.html")

STRAINS = "SHDCN"        # engine order
DECLS = ["N", "E", "S", "W", "NS", "EW"]


# ---------------------------------------------------------------- statistics
def stats(hist_row, n):
    """Mean tricks and its standard error from a 14-bin histogram."""
    if n == 0:
        return 0.0, 0.0
    m = sum(t * c for t, c in enumerate(hist_row)) / n
    v = sum(c * (t - m) ** 2 for t, c in enumerate(hist_row)) / max(1, n - 1)
    return m, math.sqrt(v / n)


def make_prob(hist_row, n, level):
    return sum(hist_row[level + 6:]) / n if n else 0.0


def wilson(p, n, z=1.96):
    if n == 0:
        return 0.0, 1.0
    d = 1 + z * z / n
    c = (p + z * z / (2 * n)) / d
    h = z * math.sqrt(p * (1 - p) / n + z * z / (4 * n * n)) / d
    return max(0.0, c - h), min(1.0, c + h)


def engine_job(text):
    """Contract lines are for the UI/CLI only: hand them to the engine as comments."""
    return re.sub(r"(?im)^\s*contract\s", "# contract ", text)


CONTRACT_RE = re.compile(r"^\s*([1-7])\s*(NT|N|S|H|D|C|♠|♥|♦|♣)\s*(?:[-/ ]|BY)?\s*(NS|EW|N|E|S|W)?\s*$", re.I)


def parse_contract(text):
    m = CONTRACT_RE.match(text.upper())
    if not m:
        raise ValueError(f"cannot read contract '{text}' (try 4S N, 3NT S, 6H NS)")
    strain = {"♠": "S", "♥": "H", "♦": "D", "♣": "C", "NT": "N"}.get(m.group(2), m.group(2))
    return int(m.group(1)), strain, (m.group(3) or "N")


# ---------------------------------------------------------------- engine runs
class Run:
    def __init__(self, job_text, label, save_deals):
        self.id = uuid.uuid4().hex[:12]
        self.stamp = datetime.datetime.now().strftime("%Y%m%d-%H%M%S")
        job_text = engine_job(job_text)
        self.job_text = job_text
        self.label = label
        self.setup = None
        self.latest = None
        self.error = None
        self.state = "running"
        self.saved = None
        self.dump = None
        os.makedirs(RUNS, exist_ok=True)
        if save_deals:
            self.dump = os.path.join(RUNS, f"{self.stamp}_deals.txt")
            job_text += f"\ndump {self.dump}\n"
        self.proc = subprocess.Popen([ENGINE, "run", "-"], stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                                     stderr=subprocess.PIPE, text=True, cwd=ROOT)
        self.proc.stdin.write(job_text)
        self.proc.stdin.close()
        threading.Thread(target=self._read, daemon=True).start()

    def _read(self):
        for line in self.proc.stdout:
            try:
                msg = json.loads(line)
            except json.JSONDecodeError:
                continue
            t = msg.get("type")
            if t == "setup":
                self.setup = msg
            elif t in ("progress", "done"):
                self.latest = msg
            elif t == "error":
                self.error = msg.get("message")
        self.proc.wait()
        err = self.proc.stderr.read().strip()
        if self.state == "stopping":
            self.state = "stopped"
        elif self.error or self.proc.returncode != 0:
            self.state = "error"
            self.error = self.error or err or f"engine exited with code {self.proc.returncode}"
        else:
            self.state = "done"
        if self.latest and self.latest.get("done"):
            self.save()

    def stop(self):
        if self.state == "running":
            self.state = "stopping"
            self.proc.terminate()

    def save(self):
        path = os.path.join(RUNS, f"{self.stamp}.json")
        with open(path, "w", encoding="utf-8") as f:
            json.dump({"label": self.label, "job": self.job_text, "state": self.state, "setup": self.setup,
                       "result": self.latest, "dump": self.dump, "saved": self.stamp}, f)
        self.saved = os.path.relpath(path, ROOT)

    def view(self):
        return {"id": self.id, "state": self.state, "setup": self.setup, "result": self.latest,
                "error": self.error, "saved": self.saved,
                "dump": os.path.relpath(self.dump, ROOT) if self.dump else None}


RUNS_BY_ID = {}


def engine_check(job_text):
    r = subprocess.run([ENGINE, "check", "-"], input=engine_job(job_text), capture_output=True, text=True, cwd=ROOT,
                       timeout=60)
    for line in r.stdout.splitlines():
        try:
            return json.loads(line)
        except json.JSONDecodeError:
            pass
    return {"type": "error", "message": r.stderr.strip() or "engine gave no answer"}


def list_saved():
    if not os.path.isdir(RUNS):
        return []
    out = []
    for name in sorted(os.listdir(RUNS), reverse=True):
        if not re.fullmatch(r"\d{8}-\d{6}\.json", name):
            continue
        try:
            with open(os.path.join(RUNS, name), encoding="utf-8") as f:
                d = json.load(f)
            done = (d.get("result") or {}).get("done", 0)
            out.append({"name": name[:-5], "label": d.get("label") or "", "done": done})
        except (OSError, json.JSONDecodeError):
            continue
    return out[:200]


class Handler(http.server.BaseHTTPRequestHandler):
    def log_message(self, fmt, *args):  # keep the terminal quiet
        pass

    def _send(self, code, body, ctype="application/json"):
        data = body if isinstance(body, bytes) else json.dumps(body).encode()
        self.send_response(code)
        self.send_header("Content-Type", ctype)
        self.send_header("Content-Length", str(len(data)))
        self.send_header("Cache-Control", "no-store")
        self.end_headers()
        self.wfile.write(data)

    def _body(self):
        n = int(self.headers.get("Content-Length") or 0)
        return json.loads(self.rfile.read(n) or b"{}")

    def do_GET(self):
        path = self.path.split("?")[0]
        if path in ("/", "/index.html"):
            with open(UI, "rb") as f:
                return self._send(200, f.read(), "text/html; charset=utf-8")
        if path == "/api/saved":
            return self._send(200, list_saved())
        m = re.fullmatch(r"/api/saved/(\d{8}-\d{6})", path)
        if m:
            p = os.path.join(RUNS, m.group(1) + ".json")
            if os.path.exists(p):
                with open(p, "rb") as f:
                    return self._send(200, f.read())
            return self._send(404, {"error": "not found"})
        m = re.fullmatch(r"/api/run/([0-9a-f]+)", path)
        if m and m.group(1) in RUNS_BY_ID:
            return self._send(200, RUNS_BY_ID[m.group(1)].view())
        self._send(404, {"error": "not found"})

    def do_POST(self):
        path = self.path.split("?")[0]
        try:
            body = self._body()
        except (ValueError, json.JSONDecodeError):
            return self._send(400, {"error": "bad JSON"})
        if path == "/api/check":
            return self._send(200, engine_check(body.get("job", "")))
        if path == "/api/run":
            if any(r.state in ("running", "stopping") for r in RUNS_BY_ID.values()):
                return self._send(409, {"error": "a run is already in progress"})
            run = Run(body.get("job", ""), body.get("label", ""), bool(body.get("saveDeals")))
            RUNS_BY_ID[run.id] = run
            return self._send(200, {"id": run.id})
        m = re.fullmatch(r"/api/run/([0-9a-f]+)/stop", path)
        if m and m.group(1) in RUNS_BY_ID:
            RUNS_BY_ID[m.group(1)].stop()
            return self._send(200, {"ok": True})
        self._send(404, {"error": "not found"})


def serve(port, open_browser):
    if not os.path.exists(ENGINE):
        sys.exit(f"engine not built: run  python {os.path.join(ROOT, 'build.py')}")
    srv = http.server.ThreadingHTTPServer(("127.0.0.1", port), Handler)
    url = f"http://127.0.0.1:{port}/"
    print(f"Hand evaluator running at {url}  (Ctrl+C to quit)")
    if open_browser:
        threading.Timer(0.5, lambda: webbrowser.open(url)).start()
    try:
        srv.serve_forever()
    except KeyboardInterrupt:
        pass
    finally:
        for r in RUNS_BY_ID.values():
            r.stop()


# ---------------------------------------------------------------- terminal
def print_tables(result, contracts):
    n = result["done"]
    h = result["hist"]
    order = [4, 0, 1, 2, 3]  # NT S H D C
    names = {0: "S", 1: "H", 2: "D", 3: "C", 4: "NT"}
    print(f"\nExpected tricks over {n} deals (+- is the 95% interval)")
    print("        " + "".join(f"{d:>13}" for d in ["North", "South", "East", "West", "N/S best"]))
    for st in order:
        if sum(h[st][0]) == 0:
            continue
        cells = []
        for dc in (0, 2, 1, 3, 4):
            m, se = stats(h[st][dc], n)
            cells.append(f"{m:6.2f} +-{1.96 * se:4.2f}")
        print(f"  {names[st]:>4}  " + "".join(f"{c:>13}" for c in cells))
    for decl_i, decl_name in ((0, "North"), (2, "South"), (4, "N/S best")):
        print(f"\nProbability of making, declarer {decl_name}")
        print("  level " + "".join(f"{names[st]:>7}" for st in order if sum(h[st][0])))
        for lvl in range(1, 8):
            row = [f"{100 * make_prob(h[st][decl_i], n, lvl):6.1f}%" for st in order if sum(h[st][0])]
            print(f"  {lvl:>5} " + "".join(f"{c:>7}" for c in row))
    if contracts:
        print("\nContracts")
        for c in contracts:
            lvl, strain, decl = parse_contract(c)
            row = h[STRAINS.index(strain)][DECLS.index(decl)]
            p = make_prob(row, n, lvl)
            lo, hi = wilson(p, n)
            print(f"  {lvl}{'NT' if strain == 'N' else strain} by {decl:<2}  makes {100 * p:5.1f}%  "
                  f"(95% {100 * lo:.1f}-{100 * hi:.1f}%)")


def run_cli(job_path):
    if not os.path.exists(ENGINE):
        sys.exit(f"engine not built: run  python {os.path.join(ROOT, 'build.py')}")
    with open(job_path, encoding="utf-8") as f:
        lines = f.read().splitlines()
    is_ct = re.compile(r"^\s*#?\s*contract\s+(.+)$", re.I)  # "contract 4S N" or "# contract 4S N"
    contracts = [is_ct.match(ln).group(1).strip() for ln in lines if is_ct.match(ln)]
    job = "\n".join(ln for ln in lines if not is_ct.match(ln))
    p = subprocess.Popen([ENGINE, "run", "-"], stdin=subprocess.PIPE, stdout=subprocess.PIPE, text=True)
    p.stdin.write(job)
    p.stdin.close()
    result = None
    for line in p.stdout:
        msg = json.loads(line)
        if msg["type"] == "setup":
            prob = msg.get("probability")
            extra = f", constraint set covers {100 * prob:.4g}% of deals" if prob is not None else ""
            print(f"DDS {msg['dds']}, {msg['threads']} threads, {msg['sampler']} sampler, seed {msg['seed']}{extra}")
        elif msg["type"] in ("progress", "done"):
            result = msg
            rate = msg["done"] / max(msg["elapsed"], 1e-9)
            sys.stderr.write(f"\r  {msg['done']}/{msg['samples']} deals, {rate:.1f}/s   ")
        elif msg["type"] == "error":
            sys.exit("error: " + msg["message"])
    p.wait()
    sys.stderr.write("\n")
    if result:
        s, d = result["sample_s"], result["dd_s"]
        print(f"time: sampling {s:.3f} s, double dummy {d:.1f} s")
        print_tables(result, contracts)


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("cmd", nargs="?", default="serve", choices=["serve", "run"])
    ap.add_argument("job", nargs="?")
    ap.add_argument("--port", type=int, default=8765)
    ap.add_argument("--no-browser", action="store_true")
    a = ap.parse_args()
    if a.cmd == "run":
        if not a.job:
            sys.exit("usage: python handeval.py run job.txt")
        run_cli(a.job)
    else:
        serve(a.port, not a.no_browser)


if __name__ == "__main__":
    main()
