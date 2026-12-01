#!/usr/bin/env python3
"""showrunner.py — a demo helper that starts whole shows on request.

    python3 tools/showrunner.py            then open http://127.0.0.1:8080

It is NOT part of the swarm. In the swarm "nothing starts anything": no center, captain,
performer, viewer or swarmctl ever starts another program. This helper does what a person (or
demo.sh) does by hand: it starts the programs one by one, and stops them. So the web viewer's
"New show" button does not start anything itself: the page asks this helper (a small HTTP
server on 127.0.0.1:8081), and the helper starts the processes.

At start it runs one web viewer (it stays up and follows every new show on the same address)
and a first show. Then:

    GET  /state                         {"running": true, "show": "heart", "drop": 0, ...}
    POST /start?show=heart&drop=20      stop the show that runs (cleanly), start a new one
    POST /stop                          stop the show that runs

Shows: heart (show.score, 4 x 46), smile (smile.score, 4 x 46), short (short.score, 2 x 4).
Every show gets one standby captain and one spare performer, so failures can be tried from the
page (crash a captain). Ctrl-C stops everything.
"""
import json
import os
import signal
import subprocess
import sys
import threading
import time
import webbrowser
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from urllib.parse import parse_qs, urlparse

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
CENTER = "tcp:127.0.0.1:9000"
WEB = "tcp:127.0.0.1:8080"
PAGE = "http://127.0.0.1:8080"
PORT = 8081
SHOWS = {
    "heart": ("data/scores/show.score", 4, 46),
    "smile": ("data/scores/smile.score", 4, 46),
    "short": ("data/scores/short.score", 2, 4),
}

lock = threading.Lock()           # one start or stop at a time
show = {"name": None, "drop": 0, "since": None}
procs = []                        # the processes of the show that runs
center = None
viewer = None
quiet = {"stdout": subprocess.DEVNULL, "stderr": subprocess.DEVNULL}


def run(args, env=None):
    return subprocess.Popen([os.path.join(ROOT, args[0])] + args[1:], cwd=ROOT,
                            env=dict(os.environ, **(env or {})), **quiet)


def stop_show():
    """SIGTERM to the center: it ends the show cleanly (captains land their performers). Then
    whatever is still running after a few seconds is killed."""
    global center
    if center is not None and center.poll() is None:
        center.terminate()
        try:
            center.wait(timeout=5)
        except subprocess.TimeoutExpired:
            center.kill()
    deadline = time.time() + 3
    for p in procs:
        try:
            p.wait(timeout=max(0.1, deadline - time.time()))
        except subprocess.TimeoutExpired:
            p.kill()
    procs.clear()
    center = None
    show["name"] = None


def start_show(name, drop):
    global center
    score, caps, followers = SHOWS[name]
    stop_show()
    center = run(["bin/center", "--listen", "tcp::9000", "--score", score, "--captains", str(caps),
                  "--followers", str(followers), "--wait", "30"])
    time.sleep(0.4)                                  # the center listens first
    env = {"SWARM_DROP": str(drop)} if drop else {}
    for _ in range(caps + 1):                        # + a standby
        procs.append(run(["bin/captain", "--center", CENTER, "--radio", "udp::0"], env))
    time.sleep(0.3)
    for _ in range(caps * followers + 1):            # + a spare
        procs.append(run(["bin/performer", "--center", CENTER], env))
    show.update(name=name, drop=drop, since=time.time())


class Handler(BaseHTTPRequestHandler):
    def cors(self):
        origin = self.headers.get("Origin", "")
        if origin in (PAGE, "http://localhost:8080"):   # only the viewer's page may ask us
            self.send_header("Access-Control-Allow-Origin", origin)
            self.send_header("Access-Control-Allow-Methods", "GET, POST")
            self.send_header("Access-Control-Allow-Headers", "X-Swarm")

    def answer(self, code, body):
        data = (json.dumps(body) + "\n").encode()
        self.send_response(code)
        self.send_header("Content-Type", "application/json")
        self.send_header("Content-Length", str(len(data)))
        self.cors()
        self.end_headers()
        self.wfile.write(data)

    def do_OPTIONS(self):                            # the browser asks first (CORS preflight)
        self.send_response(204)
        self.cors()
        self.end_headers()

    def do_GET(self):
        if urlparse(self.path).path != "/state":
            return self.answer(404, {"error": "not found"})
        running = center is not None and center.poll() is None
        self.answer(200, {"running": running, "show": show["name"] if running else None,
                          "drop": show["drop"], "shows": list(SHOWS)})

    def do_POST(self):
        if self.headers.get("X-Swarm") != "1":
            return self.answer(403, {"error": "needs X-Swarm: 1"})
        url = urlparse(self.path)
        q = parse_qs(url.query)
        if url.path == "/start":
            name = q.get("show", ["heart"])[0]
            drop = int(q.get("drop", ["0"])[0] or 0)
            if name not in SHOWS or not 0 <= drop <= 50:
                return self.answer(400, {"error": "unknown show or bad drop"})
            with lock:
                start_show(name, drop)
            return self.answer(200, {"ok": True, "show": name, "drop": drop})
        if url.path == "/stop":
            with lock:
                stop_show()
            return self.answer(200, {"ok": True})
        self.answer(404, {"error": "not found"})

    def log_message(self, *args):
        pass


def main():
    global viewer
    for exe in ("bin/center", "bin/captain", "bin/performer", "bin/viewer"):
        if not os.access(os.path.join(ROOT, exe), os.X_OK):
            sys.exit(f"showrunner: {exe} is missing: run 'make' first")
    server = ThreadingHTTPServer(("127.0.0.1", PORT), Handler)
    viewer = run(["bin/viewer", "--from", CENTER, "--web", WEB])
    start_show("heart", 0)
    print(f"showrunner: open {PAGE}  (the 'Show' panel starts new shows; Ctrl-C stops all)")
    if not os.environ.get("SHOWRUNNER_NO_BROWSER"):
        webbrowser.open(PAGE)

    def bye(*_):
        with lock:
            stop_show()
        viewer.terminate()
        sys.exit(0)

    signal.signal(signal.SIGINT, bye)
    signal.signal(signal.SIGTERM, bye)
    server.serve_forever()


if __name__ == "__main__":
    main()
