"""Smoke-test a local Hephaestus AppImage with temporary settings and no models."""

import json
import os
from pathlib import Path
import signal
import socket
import subprocess
import sys
import tempfile
import time
import urllib.error
import urllib.request


def exercise(image, home, restart):
    with socket.socket() as sock:
        sock.bind(("127.0.0.1", 0))
        port = sock.getsockname()[1]
    base = f"http://127.0.0.1:{port}"
    env = dict(os.environ, XDG_DATA_HOME=str(home))
    http = urllib.request.build_opener(urllib.request.ProxyHandler({}))

    def request(path, data=None, status=200):
        body = json.dumps(data).encode() if data is not None else None
        req = urllib.request.Request(base + path, body, {"Content-Type": "application/json"})
        try:
            response = http.open(req, timeout=5)
        except urllib.error.HTTPError as error:
            response = error
        with response:
            raw = response.read()
            assert response.status == status, (path, response.status, raw[:256])
            return json.loads(raw) if path.startswith(("/api/", "/v1/")) else raw

    proc = subprocess.Popen([image, "--no-open", "--port", str(port)], env=env,
                            cwd=home, start_new_session=True)
    try:
        deadline = time.monotonic() + 10
        while True:
            try:
                state = request("/api/state")
                break
            except urllib.error.URLError:
                if proc.poll() is not None or time.monotonic() >= deadline:
                    raise
                time.sleep(0.1)
        root = home / "Hephaestus"
        assert state["hardware"]["models_dir"] == str(root / "data/models")
        assert state["contexts"]["dir"] == str(root / "contexts")
        assert state["engine"]["ok"] and state["media_engine"]["ok"], state
        assert state["worker"]["state"] == "stopped" and not state["models"]
        assert request("/v1/models")["data"] == []
        context = request("/api/contexts/file?id=general.md")
        if restart:
            assert state["settings"]["threads"] == 2
            assert context["text"] == "# Local edit"
            return

        assert b"Hephaestus" in request("/")
        for path in ("/app.css", "/app.js", "/icon.svg"):
            assert request(path)
        assert request("/api/contexts/file?id=coding.md")["text"]
        assert request("/api/model/load", {}, 409)["error"]["code"] == "no_model"
        chat = {"messages": [{"role": "user", "content": "Hello"}]}
        for path in ("chat/completions", "images/generations", "videos/generations"):
            body = chat if path.startswith("chat") else {"prompt": "A boat"}
            assert request("/v1/" + path, body, 409)["error"]["code"] == "no_model"
        request("/api/settings", {"threads": 2})
        request("/api/contexts/save", {"id": "general.md", "text": "# Local edit",
                                       "expect_modified_ms": context["modified_ms"]})
        deadline = time.monotonic() + 5
        while not request("/api/metrics")["samples"]:
            assert time.monotonic() < deadline, "No live metrics"
            time.sleep(0.2)
    finally:
        if proc.poll() is None:
            # In extract-and-run mode the runtime waits for the server as a child.
            # Signal just the server so that the runtime can clean up its files.
            server = proc.pid
            children = Path(f"/proc/{proc.pid}/task/{proc.pid}/children")
            for child in children.read_text().split():
                if Path(f"/proc/{child}/exe").resolve().name == "hephaestus":
                    server = int(child)
                    break
            os.kill(server, signal.SIGINT)
            try:
                proc.wait(timeout=10)
            except subprocess.TimeoutExpired:
                os.killpg(proc.pid, signal.SIGKILL)
                proc.wait()
                raise
        assert proc.returncode == 0, proc.returncode


if __name__ == "__main__":
    image = Path(sys.argv[1]).resolve()
    with tempfile.TemporaryDirectory(prefix="Hephaestus test ") as tmp:
        for restart in (False, True):
            exercise(image, Path(tmp).resolve(), restart)
    print("AppImage startup, UI, engines, empty model library, metrics and persistence passed.")
