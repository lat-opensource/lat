#!/usr/bin/env python3
"""Serve the deterministic Wine64 Chrome interaction and display fixtures."""

from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer

DOWNLOAD = b"LATX-GOAL10-DOWNLOAD\\n" * 4096
PAGE = b"""<!doctype html><meta charset="utf-8"><title>goal10</title>
<style>
#display-proof { display: flex; position: fixed; bottom: 24px; right: 24px;
                 pointer-events: none; }
#display-proof i { width: 16px; height: 16px; }
#display-proof i:nth-child(1) { background: #17c58d; }
#display-proof i:nth-child(2) { background: #ed579c; }
#display-proof i:nth-child(3) { background: #365de9; }
</style>
<div id="display-proof" aria-hidden="true"><i></i><i></i><i></i></div>
<h1 id="result">initial</h1>
<label>Name <input id="name" autocomplete="off"></label>
<button id="apply">Apply</button>
<a id="download" href="/download/fixture.bin" download="goal10-fixture.bin">Download</a>
<script>
const value = [1, 2, 3].reduce((sum, n) => sum + n * n, 0);
window.goal10Events = {mousedown: [], click: [], keydown: []};
window.goal10FrameTicks = 0;
requestAnimationFrame(function frame() {
  window.goal10FrameTicks++;
  requestAnimationFrame(frame);
});
for (const type of ['mousedown', 'click']) {
  document.addEventListener(type, (event) => window.goal10Events[type].push({
    target: event.target.id, tag: event.target.tagName, x: event.clientX, y: event.clientY,
    trusted: event.isTrusted
  }));
}
document.addEventListener('keydown', (event) => {
  if (event.isTrusted) window.goal10Events.keydown.push(event.key);
});
document.title = `WINCHROME-JS-${value}`;
document.getElementById('result').textContent = document.title;
fetch('/javascript/' + value, {cache: 'no-store'});
document.getElementById('apply').onclick = () => {
  const name = document.getElementById('name').value;
  document.getElementById('result').textContent = `hello ${name}`;
  document.title = `GOAL10-INPUT-${name}`;
  fetch(`/proof/input/${encodeURIComponent(name)}`, {cache: 'no-store'});
};
document.getElementById('download').addEventListener('click', () => {
  fetch('/proof/download-click', {cache: 'no-store'});
});
</script>"""
TAB = b"""<!doctype html><meta charset="utf-8"><title>goal10-tab</title>
<p id="tab">tab-ready</p><script>
document.title = 'GOAL10-TAB-READY';
fetch('/proof/tab', {cache: 'no-store'});
</script>"""


class Handler(BaseHTTPRequestHandler):
    def log_message(self, fmt, *args):
        pass

    def send_bytes(self, body, content_type, disposition=None):
        self.send_response(200)
        self.send_header("Content-Type", content_type)
        self.send_header("Content-Length", str(len(body)))
        self.send_header("Cache-Control", "no-store")
        if disposition:
            self.send_header("Content-Disposition", disposition)
        self.end_headers()
        self.wfile.write(body)

    def do_GET(self):
        if self.path in ("/", "/?nav=1"):
            self.send_bytes(PAGE, "text/html; charset=utf-8")
        elif self.path == "/tab":
            self.send_bytes(TAB, "text/html; charset=utf-8")
        elif self.path == "/download/fixture.bin":
            self.send_bytes(DOWNLOAD, "application/octet-stream",
                            "attachment; filename=goal10-fixture.bin")
        elif self.path == "/javascript/14" or self.path in (
            "/proof/input/codex", "/proof/download-click", "/proof/tab"
        ):
            if self.path == "/javascript/14":
                print("WINCHROME-JS-14", self.headers.get("User-Agent", ""), flush=True)
            else:
                print("WINCHROME-PROOF", self.path, flush=True)
            self.send_response(204)
            self.end_headers()
        else:
            self.send_error(404)


if __name__ == "__main__":
    with ThreadingHTTPServer(("127.0.0.1", 0), Handler) as server:
        print(server.server_port, flush=True)
        server.serve_forever()
