#!/usr/bin/env python3
"""
Local stand-in for POST /api/ingest, for c5node test builds. Nothing here
talks to production. Each batch is appended to a JSONL file exactly as
received, with the headers that matter (the node token is never stored).

    test_ingest.py --out batches.jsonl              # port 8099
    test_ingest.py --out batches.jsonl --fail-every 4
        # answer every 4th batch with 503, to exercise retries: the retry
        # must carry the same Idempotency-Key and events, and a fresh
        # sent_uptime_s

Point a board at it from its console:  ingest http://<this-host>:8099/api
"""

import argparse
import json
import time
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--port", type=int, default=8099)
    ap.add_argument("--out", default="batches.jsonl")
    ap.add_argument("--fail-every", type=int, default=0)
    a = ap.parse_args()

    state = {"n": 0, "seen": {}}

    class H(BaseHTTPRequestHandler):
        def log_message(self, *args):
            pass

        def _reply(self, code, obj):
            body = json.dumps(obj).encode()
            self.send_response(code)
            self.send_header("Content-Type", "application/json")
            self.send_header("Content-Length", str(len(body)))
            self.end_headers()
            self.wfile.write(body)

        def do_POST(self):
            if self.path.rstrip("/") != "/api/ingest":
                return self._reply(404, {"detail": "not found"})
            raw = self.rfile.read(int(self.headers.get("Content-Length", 0)))
            now = time.time()
            state["n"] += 1
            key = self.headers.get("Idempotency-Key")
            try:
                body = json.loads(raw)
            except ValueError:
                body = None
            failing = a.fail_every and state["n"] % a.fail_every == 0
            rec = {
                "received_at": round(now, 3),
                "status": 503 if failing else 200,
                "idempotency_key": key,
                "retry_of_earlier": key in state["seen"],
                "has_node_token": bool(self.headers.get("X-Node-Token")),
                "content_type": self.headers.get("Content-Type"),
                "body": body if body is not None else raw.decode("utf-8", "replace"),
            }
            with open(a.out, "a") as f:
                f.write(json.dumps(rec) + "\n")

            if body is None:
                print(f"{time.strftime('%H:%M:%S')} batch #{state['n']}: NOT JSON ({len(raw)} bytes)")
                return self._reply(422, {"detail": "body is not JSON"})
            ev = body.get("events", [])
            radios = {}
            for e in ev:
                radios[e.get("radio")] = radios.get(e.get("radio"), 0) + 1
            print(f"{time.strftime('%H:%M:%S')} batch #{state['n']} key={key} "
                  f"{'RETRY ' if rec['retry_of_earlier'] else ''}events={len(ev)} {radios} "
                  f"sent_uptime_s={body.get('sent_uptime_s')} boot_id={body.get('boot_id')} "
                  f"-> {rec['status']}")
            state["seen"][key] = now
            if failing:
                return self._reply(503, {"detail": "test failure, please retry"})
            return self._reply(200, {"status": "ok", "accepted": len(ev)})

    srv = ThreadingHTTPServer(("0.0.0.0", a.port), H)
    print(f"test ingest listening on :{a.port}, writing {a.out}"
          + (f", failing every {a.fail_every}th batch" if a.fail_every else ""))
    srv.serve_forever()


if __name__ == "__main__":
    main()
