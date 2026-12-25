"""Serves the tuning page on http://localhost:8765 and stores finished runs in logs/.

    python serve.py

Web Serial only works on a secure origin, which localhost is; opening index.html
as a file does not work.
"""
import http.server, os, time

HERE = os.path.dirname(os.path.abspath(__file__))


class Handler(http.server.SimpleHTTPRequestHandler):
    def __init__(self, *args, **kwargs):
        super().__init__(*args, directory=HERE, **kwargs)

    def do_POST(self):
        if self.path != '/save':
            self.send_error(404)
            return
        size = int(self.headers.get('content-length', 0))
        if size > 20_000_000:
            self.send_error(413)
            return
        logs = os.path.join(HERE, 'logs')
        os.makedirs(logs, exist_ok=True)
        name = time.strftime('%Y%m%d_%H%M%S.json')
        with open(os.path.join(logs, name), 'wb') as f:
            f.write(self.rfile.read(size))
        self.send_response(200)
        self.end_headers()
        self.wfile.write(('logs/' + name).encode())

    def log_message(self, *args):
        pass


print('http://localhost:8765')
http.server.ThreadingHTTPServer(('127.0.0.1', 8765), Handler).serve_forever()
