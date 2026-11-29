#!/usr/bin/env python3
"""Local static server for gc-webgpu. Adds the cross-origin-isolation headers that
SharedArrayBuffer / WebAssembly threads need. Usage: serve.py [port] (serves this project folder)."""
import http.server, os, sys

class Handler(http.server.SimpleHTTPRequestHandler):
    extensions_map = {**http.server.SimpleHTTPRequestHandler.extensions_map,
                      ".wasm": "application/wasm", ".js": "text/javascript", ".mjs": "text/javascript"}
    def end_headers(self):
        self.send_header("Cross-Origin-Opener-Policy", "same-origin")
        self.send_header("Cross-Origin-Embedder-Policy", "require-corp")
        self.send_header("Cross-Origin-Resource-Policy", "same-origin")
        self.send_header("Cache-Control", "no-store")
        super().end_headers()
    def do_PUT(self):  # testing aid: store a file under _t/ (git-ignored), e.g. a save state
        name = os.path.basename(self.path.split("?")[0])
        if not name or self.client_address[0] != "127.0.0.1":
            self.send_error(403); return
        data = self.rfile.read(int(self.headers.get("Content-Length", 0)))
        with open(os.path.join("_t", name), "wb") as f: f.write(data)
        self.send_response(204); self.end_headers()

if __name__ == "__main__":
    port = int(sys.argv[1]) if len(sys.argv) > 1 else 8772
    os.chdir(os.path.join(os.path.dirname(os.path.abspath(__file__)), ".."))
    http.server.ThreadingHTTPServer(("127.0.0.1", port), Handler).serve_forever()
