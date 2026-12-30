#!/usr/bin/env python3
"""A chat-only stand-in for the Hephaestus server, to test the admin screen (ui/) without a model.

It simulates docs/api.md in memory: downloads, loading, streaming answers, metrics, benchmarks and errors.
Nothing is downloaded and nothing is written to the disk. Only the Python standard library is used.

    python tests/mock_server.py --port 7861 --scenario first-run --speed 40

Scenarios: first-run, downloading, stopped, ready, failed, no-engine, no-contexts
Switches:  --fail-load     loading fails half way
           --offline-hf    asking Hugging Face fails
           --no-gpu        a computer without a measurable graphics card
           --small-disk    too little free space for most packs
           --speed N       downloads and loading run N times faster than real life

Words in a chat message that change the answer: short, long, hostile, queue, overflow, break, drop, limit, quiet.

The server can also be changed while it runs (POST with JSON, not part of the real API):
    /mock/set    {"fail_load": true, "speed": 5, "offline_hf": false, "download_error": true, "hang": 20}
    /mock/touch  {"id": "general.md", "text": "..."}    someone else edits a context file ("text": null deletes it)
    /mock/log    GET: broken rules the mock noticed, for example an assistant message that came back changed
"""
import argparse
import json
import math
import os
import random
import re
import sys
import threading
import time
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from urllib.parse import parse_qs, urlsplit

UI = os.path.join(os.path.dirname(os.path.dirname(os.path.abspath(__file__))), "ui")
TYPES = {".html": "text/html; charset=utf-8", ".css": "text/css; charset=utf-8",
         ".js": "text/javascript; charset=utf-8", ".svg": "image/svg+xml"}
GB = 10 ** 9
REPO = "unsloth/Qwen4-35B-A3B-GGUF"
TABLE = 11_520_258_240  # the lookup table all small packs share
PACKS = [("UD-IQ1_M", 21.9), ("UD-Q2_K_XL", 25.4), ("UD-IQ3_S", 28.1), ("UD-Q3_K_XL", 31.0), ("UD-IQ4_XS", 33.2),
         ("UD-Q4_K_XL", 36.239364384), ("UD-Q5_K_XL", 41.7), ("UD-Q6_K_XL", 49.8), ("UD-Q8_K_XL", 61.4), ("BF16", 94.2)]

GENERAL = """# General assistant

You work for Brandt Joinery, a workshop with twelve people in Kassel.

- Answer in the language of the question.
- Prices are net unless the question says otherwise.
- If you are not sure, say so and name who in the company would know.
"""
CODING = """# Coding rules

- PowerShell 5.1 and Python 3.12 are installed on every computer.
- Never write a script that deletes files without asking first.
"""

THINK = ("The user wants a comparison, so a small table will help. I should keep the numbers apart from the advice. "
         "Leasing keeps cash free, buying costs less over the whole time. The mileage limit is the part people forget. "
         "I will add a short script for the calculation and one clear recommendation at the end. ")
ANSWER = """For a van you keep **longer than five years**, buying is usually cheaper. Leasing makes sense when *cash is short* or the van has to be new.

### Side by side

| | Lease | Buy |
|:--|--:|--:|
| Up front | 0 EUR | 38,000 EUR |
| Per month | 520 EUR | 0 EUR |
| After 5 years | 31,200 EUR | 38,000 EUR minus the resale value |
| Mileage limit | 20,000 km a year | none |

What to check before you sign:

1. The price per extra kilometre
2. Who pays for wear at the end
   - scratches in the cargo area
   - tyres and brakes
3. Whether insurance is included

This little script compares both for your own numbers:

```python
def total_lease(rate, months):
    return rate * months

def total_buy(price, resale):
    return price - resale

months = 60
print("lease", total_lease(520, months))
print("buy  ", total_buy(38_000, 14_000))
```

Run it with `python van.py`. The tax office explains the depreciation rules in [AfA table for vehicles](https://www.bundesfinanzministerium.de/afa), section 4.2.

> Recommendation: buy, unless you need the 38,000 EUR for something else this year.
"""
HOSTILE = """# <img src=x onerror="window.pwned=1"> heading

<script>window.pwned = 2</script> and **bold <b onmouseover="window.pwned=3">html</b>** text.

[click me](javascript:window.pwned=4) and ![picture](https://evil.example/track.png)

| a <i>x</i> | b |
|---|---|
| <iframe src="https://evil.example"></iframe> | `</code><script>window.pwned=5</script>` |

```html" onload="window.pwned=6
<script>window.pwned = 7</script>
</code></pre><img src=x onerror=window.pwned=8>
```

- [ ] open task <svg onload=window.pwned=9>
- [x] done task

Unclosed **bold and `code and [link](http://a

~~~
a fence that never closes
"""
LONG = "\n\n".join(
    f"## Part {i}\n\nParagraph {i} with **some weight** and `inline code`, long enough to wrap on most screens so that "
    f"scrolling can be tested while the text is still arriving from the model.\n\n- first point of part {i}\n- second point"
    for i in range(1, 60))


class ApiError(Exception):
    def __init__(self, status, code, message):
        super().__init__(message)
        self.status, self.code, self.message = status, code, message


def now_ms():
    return int(time.time() * 1000)


class World:
    """Everything the real program would know. One lock, one thread that moves time forward."""

    def __init__(self, a):
        self.lock = threading.RLock()
        self.turn = threading.Condition(self.lock)
        self.a = a
        self.log = []
        self.sent = {}          # content of every answer -> the message as it was sent
        self.mode = "chat"
        self.modes = [
            {"id": "chat", "name": "Chat", "available": True, "note": None, "context_id": "general.md", "effort": "low",
             "temperature": None, "max_tokens": 4096},
            {"id": "code", "name": "Code", "available": True, "note": None, "context_id": "coding.md", "effort": "high",
             "temperature": None, "max_tokens": 8192},
            {"id": "image", "name": "Image", "available": False, "note": "This test server simulates chat only."},
            {"id": "video", "name": "Video", "available": False, "note": "This test server simulates chat only."},
            {"id": "music", "name": "Music", "available": False, "note": "Planned: ACE-Step 1.5."}]
        for mode in self.modes:
            mode["kind"] = "chat" if mode["available"] else None if mode["id"] == "music" else mode["id"]
        self.last_model = None
        self.settings = {"ctx": 16384, "memory": "light", "vram_reserve_mib": 1024, "draft_tokens": 2, "threads": 0,
                         "idle_unload_min": 0}
        self.loaded_with = None
        self.worker = {"state": "stopped", "asleep": False, "model_id": None, "progress": None, "error": None, "active": 0, "queued": 0,
                       "loaded_at": None}
        self.models, self.downloads = [], []
        self.ctx_dir, self.ctx_error = "D:/Hephaestus/contexts", None
        t = now_ms() - 86_400_000
        self.files = {"general.md": [GENERAL, t], "coding.md": [CODING, t - 7_200_000],
                      "price-list-2026.md": ["# Price list 2026\n\n" + "\n".join(
                          f"- Item {i}: {i * 7 + 20} EUR" for i in range(1, 160)) + "\n", t - 90_000_000]}
        self.bench = {"running": False, "progress": None, "error": None, "results": []}
        self.bench_job = None
        self.samples, self.asked = [], 0.0
        self.phase, self.tok_s, self.mapped = "idle", 0.0, 0.0
        self.disk_free = 30 * GB if a.small_disk else 110_681_362_432
        self.queue, self.ticket = [], 0

        s = a.scenario
        if s == "downloading":
            self.start_download(REPO + ":UD-Q4_K_XL")
            self.downloads[0]["bytes_done"] = 9.2 * GB
        elif s not in ("first-run", "no-engine"):
            self.install("UD-Q4_K_XL", 36_239_364_384)
            self.install("UD-IQ3_S", 28_100_000_000)
        if s == "ready":
            self.load(self.models[0]["id"])
            self.worker["progress"] = 1.0
            self.bench["results"] = [self.bench_result("fast", 96.3), self.bench_result("light", 78.4)]
        if s == "failed":
            self.worker.update(state="failed", model_id=self.models[0]["id"], error={
                "code": "vram_full", "message": "The graphics card has only 3.1 GB free, and this model needs at least "
                "6.5 GB. Close other programs that use the graphics card, or choose a smaller context size, then load "
                "the model again."})
        if s == "no-contexts":
            self.files, self.ctx_error = {}, "The folder D:/Hephaestus/contexts does not exist."
            for m in self.modes[:2]:
                m["context_id"] = None
        threading.Thread(target=self.run, daemon=True).start()

    # ---- time ----
    def run(self):
        last, next_sample = time.time(), 0.0
        while True:
            time.sleep(0.1)
            now = time.time()
            with self.lock:
                self.tick(now - last)
                if now >= next_sample:
                    next_sample = now + 1
                    if now - self.asked < 10:
                        self.sample()
            last = now

    def tick(self, dt):
        speed = self.a.speed
        for d in list(self.downloads):
            if d["state"] == "starting" and time.time() - d["_t"] > 0.8:
                d["state"] = "downloading"
            elif d["state"] == "downloading":
                rate = 91e6 * speed * (1 + 0.15 * math.sin(time.time()))
                d["bytes_done"] = min(d["bytes_total"], d["bytes_done"] + rate * dt)
                d["bytes_per_s"] = rate
                d["eta_s"] = (d["bytes_total"] - d["bytes_done"]) / rate
                if d["bytes_done"] > d["bytes_total"] * 0.5:
                    d["file"] = d["file"].replace("00001-of", "00002-of")
                if self.a.download_error and d["bytes_done"] > d["bytes_total"] * 0.3:
                    self.a.download_error = False
                    d.update(state="failed", bytes_per_s=0, eta_s=None, error={
                        "code": "network", "message": "The connection to Hugging Face was lost. The part that is already "
                        "here is kept. Check the internet connection, then resume."})
                if d["bytes_done"] >= d["bytes_total"]:
                    d.update(state="verifying", bytes_done=0, bytes_per_s=0, eta_s=None)
            elif d["state"] == "verifying":
                d["bytes_per_s"] = 1.9e9 * max(1, speed / 4)
                d["bytes_done"] = min(d["bytes_total"], d["bytes_done"] + d["bytes_per_s"] * dt)
                d["eta_s"] = (d["bytes_total"] - d["bytes_done"]) / d["bytes_per_s"]
                if d["bytes_done"] >= d["bytes_total"]:
                    self.downloads.remove(d)
                    pack = d["id"].split(":")[1]
                    self.install(pack, d["bytes_total"], d["id"].split(":")[0])
                    self.disk_free -= d["bytes_total"]
        w = self.worker
        if w["state"] == "loading":
            w["progress"] = min(1.0, w["progress"] + dt * speed / 14)
            self.phase = "load"
            self.mapped = w["progress"] * 7.1e9
            if self.a.fail_load and w["progress"] > 0.5:
                w.update(state="failed", progress=None, error={
                    "code": "vram_full", "message": "The graphics card ran out of memory while loading. Raise the spare "
                    "VRAM or choose a smaller context size, then load the model again."})
                self.phase = "idle"
            elif w["progress"] >= 1:
                w.update(state="ready", progress=None, loaded_at=now_ms())
                self.phase = "idle"
        j = self.bench_job
        if j and self.bench["running"]:
            j["t"] += dt * max(1, speed / 4)
            self.bench["progress"] = min(1.0, j["t"] / j["need"])
            reading = (j["t"] % 3.0) < 0.6
            self.phase, self.tok_s = ("prompt", 1450) if reading else ("generate", 78 + random.uniform(-3, 3))
            if j["t"] >= j["need"]:
                r = self.bench_result(self.loaded_with["memory"], 96.0 if self.loaded_with["memory"] == "fast" else 78.0)
                r.update({k: j[k] for k in ("prompt_tokens", "gen_tokens", "runs")}, at_ms=now_ms())
                self.bench["results"] = [r] + self.bench["results"][:19]
                self.stop_bench()

    def stop_bench(self):
        self.bench.update(running=False, progress=None)
        self.bench_job, self.phase, self.tok_s = None, "idle", 0.0
        if self.worker["state"] == "busy":
            self.worker["state"] = "ready"

    def sample(self):
        w, busy = self.worker, self.phase in ("prompt", "generate")
        on = w["state"] in ("ready", "busy")
        r = random.uniform
        fast = bool(self.loaded_with and self.loaded_with["memory"] == "fast")
        if not on and self.phase != "load":
            self.mapped = 0
        elif self.phase == "generate":
            self.mapped = min(19e9, self.mapped + r(0, 1.6e8))
        held = 0 if not on and self.phase != "load" else (24e9 if fast else 1.9e9) * (w["progress"] or 1)
        model_ram = held + (0 if fast else self.mapped)
        vram = 1.1e9 + (0 if held == 0 else 9.7e9 * (w["progress"] or 1)) + r(0, 5e7)
        cpu_model = {"idle": 0.1, "load": r(6, 14), "prompt": r(18, 24), "generate": r(8, 12)}[self.phase]
        gpu = {"idle": r(0, 3), "load": r(5, 30), "prompt": r(92, 99), "generate": r(64, 78)}[self.phase]
        none = self.a.no_gpu
        self.samples = self.samples[-119:] + [{
            "t": now_ms(), "cpu": round(cpu_model + r(2, 7), 1), "cpu_model": round(cpu_model, 1),
            "ram_used": int(21e9 + held + r(0, 2e8)), "ram_total": 85_489_201_152,
            "model_ram": int(model_ram), "model_private": int(held), "host_ram": 11_000_000 + int(r(0, 4e5)),
            "vram_used": None if none else int(vram), "vram_total": None if none else 12_820_938_752,
            "gpu": None if none else round(gpu), "gpu_watts": None if none else round(28 + gpu * 1.7),
            "phase": self.phase, "tok_s": round(self.tok_s, 1) if busy else 0}]

    # ---- things that exist ----
    def install(self, pack, size, repo=REPO):
        self.models.append({"id": f"{repo}:{pack}", "repo": repo, "pack": pack, "bytes": size, "files": 2, "kind": "chat", "name": None,
                            "license": "apache-2.0", "revision": "3260a77d6f04ad2a5b227b1915b6a1d148140fad",
                            "installed_ms": now_ms()})

    def bench_result(self, memory, speed):
        return {"at_ms": now_ms() - random.randint(3, 60) * 60_000, "model_id": REPO + ":UD-Q4_K_XL", "memory": memory,
                "ctx": self.settings["ctx"], "draft_tokens": self.settings["draft_tokens"], "prompt_tokens": 512,
                "gen_tokens": 128, "runs": 3, "prompt_tok_s": 1450.2, "gen_tok_s": speed, "gen_tok_s_min": speed - 2.4,
                "gen_tok_s_max": speed + 1.7, "first_token_ms": 390,
                "peak_model_ram": 24_900_000_000 if memory == "fast" else 9_400_000_000,
                "peak_model_private": 24_100_000_000 if memory == "fast" else 1_900_000_000,
                "peak_vram": None if self.a.no_gpu else 11_200_000_000, "avg_cpu": 9.5,
                "avg_gpu": None if self.a.no_gpu else 71}

    def start_download(self, id_):
        d = next((d for d in self.downloads if d["id"] == id_), None)
        if d:
            d.update(state="starting", error=None, _t=time.time())
            return
        pack = id_.split(":")[1]
        size = next((int(g * GB) for p, g in PACKS if p == pack), None)
        if size is None:
            raise ApiError(404, "pack_not_found", "This repository has no pack with that name. List the packs again.")
        self.downloads.append({"id": id_, "state": "starting", "bytes_done": 0, "bytes_total": size, "bytes_per_s": 0,
                               "eta_s": None, "file": f"Qwen4-35B-A3B-{pack}-00001-of-00002.gguf", "error": None,
                               "_t": time.time()})

    def default_id(self):
        if any(m["id"] == self.last_model for m in self.models):
            return self.last_model
        return self.models[0]["id"] if self.models else None

    def load(self, id_):
        id_ = id_ or self.default_id()
        if not any(m["id"] == id_ for m in self.models):
            raise ApiError(404, "model_not_found", "This model is not installed. Download it first.")
        self.last_model = id_
        self.loaded_with = dict(self.settings)
        self.worker.update(state="loading", model_id=id_, progress=0.0, error=None)

    def state(self):
        w = dict(self.worker)
        w["kind"] = "chat" if w["model_id"] else None
        on = w["state"] in ("ready", "busy")
        lw = self.loaded_with
        w["reload_required"] = bool(on and any(lw[k] != self.settings[k] for k in lw if k != "idle_unload_min"))
        w["info"] = {"description": "qwen4exp 35B.A3B Q4_K - Medium", "architecture": "qwen4exp", "ctx": lw["ctx"],
                     "load_ms": 14200, "vram_bytes": 9_700_000_000, "expert_cache_bytes": 7_100_000_000,
                     "draft_tokens": lw["draft_tokens"], "threads": lw["threads"] or 10, "memory": lw["memory"],
                     "gpu": "NVIDIA GeForce RTX 5070"} if on else None
        bad = self.a.scenario == "no-engine"
        items = [{"id": k, "title": next((x[2:] for x in v[0].splitlines() if x.startswith("# ")), k[:-3]),
                  "bytes": len(v[0].encode()), "modified_ms": v[1]} for k, v in sorted(self.files.items())]
        none = self.a.no_gpu
        return {
            "version": "0.1.0-mock",
            "hardware": {"cpu": "AMD Ryzen AI 9 HX 370", "cpu_cores": 12, "cpu_threads": 24, "ram_total": 85_489_201_152,
                         "gpu": None if none else "NVIDIA GeForce RTX 5070", "vram_total": None if none else 12_820_938_752,
                         "disk_free": int(self.disk_free), "models_dir": "D:/Hephaestus/data/models"},
            "engine": {"ok": not bad, "name": "llama.cpp b13726", "dir": "D:/Hephaestus/engine",
                       "error": "llama.dll is missing in D:/Hephaestus/engine. Copy the engine folder from the "
                                "installation package again." if bad else None},
            "media": [], "media_engine": {"ok": False, "name": "stable-diffusion.cpp", "dir": "D:/Hephaestus/engine-media",
                                          "error": "This test server simulates chat only."},
            "mode": self.mode, "modes": [dict(m, default_model_id=self.default_id() if m["available"] else None) for m in self.modes],
            "worker": w, "settings": self.settings, "models": self.models,
            "downloads": [{k: int(v) if isinstance(v, float) else v for k, v in d.items() if k[0] != "_"}
                          for d in self.downloads],
            "contexts": {"dir": self.ctx_dir, "error": self.ctx_error, "items": items}, "bench": self.bench}

    # ---- requests ----
    RANGES = {"ctx": (2048, 262144), "vram_reserve_mib": (256, 65536), "draft_tokens": (-1, 4), "threads": (0, 256),
              "idle_unload_min": (0, 1440)}

    def post(self, path, b):
        w = self.worker
        if path == "/api/mode":
            m = next((m for m in self.modes if m["id"] == b.get("mode")), None)
            if not m or not m["available"]:
                raise ApiError(409, "mode_not_available", "This AI is not built yet.")
            self.mode = m["id"]
        elif path == "/api/mode/settings":
            m = next((m for m in self.modes if m["id"] == b.get("mode") and m["available"]), None)
            if not m:
                raise ApiError(409, "mode_not_available", "This AI is not built yet.")
            t, n = b.get("temperature"), b.get("max_tokens", 4096)
            if (t is not None and not 0 <= t <= 2) or not isinstance(n, int) or not 16 <= n <= 131072 \
                    or b.get("effort", "low") not in ("off", "low", "high", "xhigh"):
                raise ApiError(400, "bad_setting", "That value is out of range.")
            if b.get("context_id") is not None and b["context_id"] not in self.files:
                raise ApiError(400, "bad_setting", "That context file does not exist any more.")
            m.update({k: v for k, v in b.items() if k in ("context_id", "effort", "temperature", "max_tokens")})
        elif path == "/api/settings":
            for k, v in b.items():
                lo, hi = self.RANGES.get(k, (None, None))
                ok = v in ("light", "balanced", "fast") if k == "memory" else lo is not None and isinstance(v, int) and lo <= v <= hi
                if not ok:
                    raise ApiError(400, "bad_setting", f"{k} must be between {lo} and {hi}." if lo is not None
                                   else f"{k} is not a setting.")
            self.settings.update(b)
        elif path == "/api/model/load":
            if self.a.scenario == "no-engine":
                raise ApiError(409, "engine_missing", "The AI engine is missing, so no model can be loaded.")
            self.load(b.get("model_id"))
        elif path == "/api/model/unload":
            w.update(state="stopped", model_id=None, progress=None, error=None, loaded_at=None)
            self.phase, self.tok_s = "idle", 0.0
            self.turn.notify_all()
        elif path == "/api/model/delete":
            if w["model_id"] == b.get("model_id") and w["state"] in ("ready", "busy", "loading"):
                raise ApiError(409, "model_in_use", "This model is loaded. Unload it first.")
            gone = [m for m in self.models if m["id"] == b.get("model_id")]
            if not gone:
                raise ApiError(404, "model_not_found", "This model is not installed.")
            self.models.remove(gone[0])
            self.disk_free += gone[0]["bytes"]
        elif path == "/api/downloads":
            d = next((d for d in self.downloads if d["id"] == b.get("id")), None)
            if b.get("action") == "start":
                self.start_download(b["id"])
            elif not d:
                raise ApiError(404, "not_downloading", "This download does not exist any more.")
            elif b.get("action") == "pause":
                d.update(state="paused", bytes_per_s=0, eta_s=None)
            else:
                self.downloads.remove(d)
        elif path == "/api/bench":
            if w["state"] not in ("ready", "busy"):
                raise ApiError(409, "no_model", "Load a model first.")
            if w["state"] == "busy":
                raise ApiError(409, "busy", "The model is answering right now. Try again when it is done.")
            w["state"] = "busy"
            self.bench.update(running=True, progress=0.0, error=None)
            self.bench_job = {"t": 0.0, "need": 3.0 * b["runs"], **b}
        elif path == "/api/bench/cancel":
            self.stop_bench()
        elif path == "/api/contexts/dir":
            if not re.match(r"^[A-Za-z]:[/\\]", b.get("path", "")):
                raise ApiError(400, "not_a_folder", "There is no folder at that place. Check the path and try again.")
            self.ctx_dir, self.ctx_error = b["path"].replace("\\", "/"), None
        elif path == "/api/contexts/save":
            id_, have = b["id"], self.files.get(b["id"])
            if not re.match(r'^[^/\\:*?"<>|]+\.md$', id_):
                raise ApiError(400, "bad_name", "The name must end in .md and must not contain a folder.")
            if b["expect_modified_ms"] is None and have:
                raise ApiError(409, "exists", "There is already a file with this name.")
            if b["expect_modified_ms"] is not None and (not have or have[1] != b["expect_modified_ms"]):
                raise ApiError(409, "changed_on_disk", "This file was changed by another program since it was opened.")
            self.files[id_] = [b["text"], now_ms()]
            return {"ok": True, "modified_ms": self.files[id_][1]}
        elif path == "/mock/set":
            vars(self.a).update(b)
        elif path == "/mock/touch":
            if b["text"] is None:
                self.files.pop(b["id"], None)
            else:
                self.files[b["id"]] = [b["text"], now_ms()]
        else:
            raise ApiError(404, "not_found", "Unknown address.")
        return {"ok": True}

    def get(self, path, q):
        if path == "/api/state":
            return self.state()
        if path == "/api/metrics":
            self.asked = time.time()
            after = int(q.get("after", 0))
            return {"samples": [s for s in self.samples if s["t"] > after]}
        if path == "/api/contexts/file":
            f = self.files.get(q.get("id"))
            if not f:
                raise ApiError(404, "not_found", "This file does not exist any more.")
            return {"id": q["id"], "text": f[0], "modified_ms": f[1]}
        if path == "/mock/log":
            return self.log
        raise ApiError(404, "not_found", "Unknown address.")

    def hf(self, repo):
        time.sleep(0.7)
        if self.a.offline_hf:
            raise ApiError(502, "network", "Hugging Face could not be reached. Check the internet connection.")
        if "gated" in repo:
            raise ApiError(403, "repo_gated", "This model is only for people who accepted its terms on huggingface.co. "
                           "Choose another repository.")
        if repo != REPO:
            raise ApiError(404, "repo_not_found", f"There is no repository called {repo} on Hugging Face. Check the "
                           "spelling.")
        have = {m["pack"] for m in self.models}
        return {"repo": repo, "revision": "3260a77d6f04ad2a5b227b1915b6a1d148140fad", "license": "apache-2.0",
                "gated": False, "packs": [
                    {"id": f"{repo}:{p}", "pack": p, "bytes": int(g * GB), "files": 1 if g < 24 else 2,
                     "download_bytes": 0 if p in have else int(g * GB) - (TABLE if have and g < 37 else 0),
                     "installed": p in have} for p, g in PACKS]}

    # ---- chat ----
    def check_history(self, messages):
        """The contract: an assistant message goes back exactly as it was received."""
        for m in messages:
            if m.get("role") == "assistant":
                want = self.sent.get(m.get("content"))
                if want is None:
                    self.log.append(f"unknown assistant message: {str(m.get('content'))[:60]!r}")
                elif want != m:
                    self.log.append(f"assistant message came back changed: {str(m)[:120]}")

    def chat(self, body, emit):
        messages = body["messages"]
        ask = str(messages[-1]["content"]).lower()
        has = lambda word: re.search(rf"\b{word}\b", ask) is not None
        self.check_history(messages)
        if self.worker["state"] not in ("ready", "busy"):
            raise ApiError(409, "no_model", "No model is loaded. Load one first.")
        if has("overflow"):
            raise ApiError(400, "context_overflow", "The conversation is longer than the 16,384 tokens the model can hold.")
        mode = next(m for m in self.modes if m["id"] == body.get("mode", self.mode))
        effort = body.get("reasoning_effort", mode["effort"])
        size = sum(len(str(m["content"])) + len(m.get("reasoning_content") or "") for m in messages) // 4 + 90
        cached = 0 if len(messages) == 1 else size - len(ask) // 4 - 12
        cid = f"chatcmpl-{random.randint(1, 10 ** 9)}"
        head = {"id": cid, "object": "chat.completion.chunk", "created": int(time.time()), "model": self.worker["model_id"]}

        def chunk(delta=None, finish=None, **more):
            choices = [] if delta is None else [{"index": 0, "delta": delta, "finish_reason": finish}]
            emit({**head, "choices": choices, **more})

        t0 = time.time()
        with self.lock:
            self.ticket += 1
            me = self.ticket
            self.queue.append(me)
        msg = {"role": "assistant", "content": ""}
        try:
            if has("queue"):
                for pos in (2, 1):
                    chunk(progress={"phase": "queued", "position": pos})
                    time.sleep(1.2)
            with self.lock:
                while self.queue[0] != me:
                    pos = self.queue.index(me)
                    self.worker["queued"] = len(self.queue) - 1
                    chunk(progress={"phase": "queued", "position": pos})
                    self.turn.wait(0.5)
                self.worker.update(state="busy", active=1, queued=len(self.queue) - 1)
            t1 = time.time()
            todo = max(40, size - cached)
            for i in range(1, 9):
                self.phase, self.tok_s = "prompt", 1450
                chunk(progress={"phase": "prompt", "done": cached + todo * i // 8, "total": size})
                time.sleep(min(0.35, todo / 1450))
            t2 = time.time()
            chunk({"role": "assistant"})
            think = "" if effort == "off" or has("quiet") else THINK * {"low": 1, "high": 3, "xhigh": 6}[effort]
            text = HOSTILE if has("hostile") else LONG if has("long") else "Yes, that works." if has("short") else ANSWER
            n = 0
            for field, whole in (("reasoning_content", think), ("content", text)):
                for piece in re.findall(r"\s*\S{1,7}|\s+", whole):
                    if self.worker["state"] != "busy":
                        raise ApiError(500, "worker_gone", "The model was unloaded while it was answering.")
                    msg[field] = msg.get(field, "") + piece
                    self.sent[msg["content"]] = dict(msg)
                    self.phase, self.tok_s = "generate", 78 + random.uniform(-4, 4)
                    chunk({field: piece})
                    n += 1
                    time.sleep(1 / 78)
                    if has("limit") and field == "content" and n > 120:
                        break
                    if has("break") and field == "content" and len(msg["content"]) > 200:
                        raise ApiError(500, "worker_crashed", "The model process stopped unexpectedly. Load the model again.")
                    if has("drop") and field == "content" and len(msg["content"]) > 200:
                        raise ConnectionResetError
            t3 = time.time()
            rt = len(re.findall(r"\s*\S{1,7}|\s+", think))
            chunk({}, "length" if has("limit") else "stop",
                  usage={"prompt_tokens": size, "completion_tokens": n, "total_tokens": size + n,
                         "prompt_tokens_details": {"cached_tokens": cached},
                         "completion_tokens_details": {"reasoning_tokens": rt}},
                  timings={"queue_ms": int((t1 - t0) * 1000), "prompt_ms": int((t2 - t1) * 1000),
                           "prompt_tok_s": round(todo / (t2 - t1), 1), "first_token_ms": int((t2 - t1) * 1000) + 13,
                           "gen_ms": int((t3 - t2) * 1000), "gen_tok_s": round(n / (t3 - t2), 1),
                           "draft_tokens": n, "draft_accepted": int(n * 0.7)})
        finally:
            with self.lock:
                self.queue.remove(me)
                self.phase, self.tok_s = "idle", 0.0
                self.worker.update(active=0, queued=max(0, len(self.queue) - 1))
                if self.worker["state"] == "busy" and not self.queue:
                    self.worker["state"] = "ready"
                self.turn.notify_all()


class Handler(BaseHTTPRequestHandler):
    protocol_version = "HTTP/1.1"
    world = None

    def log_message(self, *args):
        pass

    def head(self, status, ctype, length=None):
        self.send_response(status)
        self.send_header("Content-Type", ctype)
        self.send_header("Content-Security-Policy", "default-src 'self'")
        self.send_header("X-Content-Type-Options", "nosniff")
        self.send_header("Referrer-Policy", "no-referrer")
        self.send_header("Cache-Control", "no-store")
        if length is None:
            self.send_header("Connection", "close")
            self.close_connection = True
        else:
            self.send_header("Content-Length", str(length))
        self.end_headers()

    def json(self, status, value):
        data = json.dumps(value).encode()
        self.head(status, "application/json", len(data))
        self.wfile.write(data)

    def error(self, e):
        self.json(e.status, {"error": {"code": e.code, "message": e.message}})

    def allowed(self):
        port = self.server.server_address[1]
        hosts = (f"127.0.0.1:{port}", f"localhost:{port}")
        origin = self.headers.get("Origin")
        if self.headers.get("Host") not in hosts or (origin and origin not in [f"http://{h}" for h in hosts]):
            self.error(ApiError(403, "forbidden", "This server only answers its own page."))
            return False
        return True

    def do_GET(self):
        if not self.allowed():
            return
        url = urlsplit(self.path)
        q = {k: v[0] for k, v in parse_qs(url.query, keep_blank_values=True).items()}
        try:
            if url.path == "/api/state":
                time.sleep(getattr(self.world.a, "hang", 0))   # a server that accepts but does not answer
            if url.path == "/api/hf/repo":
                return self.json(200, self.world.hf(q.get("repo", "")))
            if url.path.startswith(("/api/", "/v1/", "/mock/")):
                with self.world.lock:
                    value = json.loads(json.dumps(self.world.get(url.path, q)))
                return self.json(200, value)
            name = url.path.lstrip("/") or "index.html"
            if name not in ("index.html", "app.css", "app.js", "icon.svg"):
                raise ApiError(404, "not_found", "Unknown address.")
            with open(os.path.join(UI, name), "rb") as f:
                data = f.read()
            self.head(200, TYPES[os.path.splitext(name)[1]], len(data))
            self.wfile.write(data)
        except ApiError as e:
            self.error(e)
        except OSError:
            pass

    def do_POST(self):
        if not self.allowed():
            return
        raw = self.rfile.read(int(self.headers.get("Content-Length") or 0))
        try:
            if self.headers.get("Content-Type", "").split(";")[0] != "application/json":
                raise ApiError(415, "bad_type", "Send JSON.")
            try:
                body = json.loads(raw)
            except ValueError:
                raise ApiError(400, "bad_json", "The request is not valid JSON.")
            if self.path == "/v1/chat/completions":
                return self.stream(body)
            with self.world.lock:
                value = self.world.post(self.path, body)
            self.json(200, value)
        except ApiError as e:
            self.error(e)
        except OSError:
            pass

    def stream(self, body):
        started = [False]

        def emit(value):
            if not started[0]:
                started[0] = True
                self.head(200, "text/event-stream")
            self.wfile.write(b"data: " + json.dumps(value, ensure_ascii=False).encode() + b"\n\n")
            self.wfile.flush()

        try:
            self.world.chat(body, emit)
        except ApiError as e:
            if not started[0]:
                raise
            emit({"error": {"code": e.code, "message": e.message}})
        self.wfile.write(b"data: [DONE]\n\n")


def main():
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    p.add_argument("--port", type=int, default=7861)
    p.add_argument("--scenario", default="first-run", choices=["first-run", "downloading", "stopped", "ready", "failed",
                                                               "no-engine", "no-contexts"])
    p.add_argument("--speed", type=float, default=1.0)
    for flag in ("fail-load", "offline-hf", "no-gpu", "small-disk", "download-error"):
        p.add_argument("--" + flag, action="store_true")
    a = p.parse_args()
    Handler.world = World(a)
    server = ThreadingHTTPServer(("127.0.0.1", a.port), Handler)
    server.daemon_threads = True
    print(f"mock server: http://127.0.0.1:{a.port}/ ({a.scenario})", flush=True)
    try:
        server.serve_forever()
    except KeyboardInterrupt:
        sys.exit(0)


if __name__ == "__main__":
    main()
