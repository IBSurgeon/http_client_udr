"""Local HTTP server for the HTTP Client UDR tests.

Only the Python standard library is used. Each endpoint gives one
well-defined behaviour (normal, slow, broken, very large, ...).
"""
import base64
import hashlib
import http.server
import json
import socket
import struct
import sys
import threading
import time
from urllib.parse import parse_qs, urlsplit

CHUNK = b"x" * 65536


class Handler(http.server.BaseHTTPRequestHandler):
    protocol_version = "HTTP/1.1"
    server_version = "udr-test"
    sys_version = ""

    def log_message(self, *args):
        pass

    # ----------------------------------------------------------- helpers
    def _read_body(self):
        length = self.headers.get("Content-Length")
        encoding = (self.headers.get("Transfer-Encoding") or "").lower()
        if length is not None:
            return self.rfile.read(int(length))
        body = b""
        if "chunked" in encoding:
            while True:
                size = int(self.rfile.readline().split(b";")[0].strip() or b"0", 16)
                if size == 0:
                    while self.rfile.readline().strip():
                        pass
                    break
                body += self.rfile.read(size)
                self.rfile.readline()
        return body

    def _send(self, code, body=b"", ctype="text/plain", headers=(), reason=None):
        self.send_response(code, reason)
        if ctype:
            self.send_header("Content-Type", ctype)
        for name, value in headers:
            self.send_header(name, value)
        self.send_header("Content-Length", str(len(body)))
        self.end_headers()
        if self.command != "HEAD":
            self.wfile.write(body)

    def _raw(self, data):
        self.close_connection = True
        self.wfile.write(data)
        self.wfile.flush()

    # ---------------------------------------------------------- dispatch
    def _dispatch(self):
        url = urlsplit(self.path)
        query = {k: v[0] for k, v in parse_qs(url.query).items()}
        path = url.path
        body = self._read_body()

        if path == "/echo":
            info = {
                "method": self.command,
                "path": path,
                "query": url.query,
                "headers": {k.lower(): v for k, v in self.headers.items()},
                "header_list": [[k, v] for k, v in self.headers.items()],
                "body_len": len(body),
                "body_sha256": hashlib.sha256(body).hexdigest(),
            }
            if len(body) <= 4096:
                info["body_b64"] = base64.b64encode(body).decode()
            return self._send(200, json.dumps(info).encode(), "application/json")

        if path.startswith("/status/"):
            code = int(path.rsplit("/", 1)[1])
            data = b"" if code in (204, 304) else b"status %d" % code
            return self._send(code, data)

        if path == "/reason":
            return self._send(int(query.get("code", 200)), b"ok", reason=query.get("text", "OK"))

        if path.startswith("/redirect/"):
            hops = int(path.rsplit("/", 1)[1])
            target = "/echo" if hops <= 1 else "/redirect/%d" % (hops - 1)
            code = int(query.get("code", 302))
            return self._send(code, b"go", headers=[("Location", target), ("X-Hop", str(hops))])

        if path == "/redirect-to":
            return self._send(302, b"go", headers=[("Location", query.get("url", "/echo"))])

        if path == "/redirect-loop":
            return self._send(302, b"go", headers=[("Location", "/redirect-loop")])

        if path == "/slow":
            time.sleep(int(query.get("ms", 1000)) / 1000.0)
            return self._send(200, b"slow done")

        if path == "/big":
            total = int(float(query.get("mb", 1)) * 1024 * 1024)
            self.send_response(200)
            self.send_header("Content-Type", "application/octet-stream")
            self.send_header("Content-Length", str(total))
            self.end_headers()
            while total > 0:
                part = CHUNK[: min(total, len(CHUNK))]
                self.wfile.write(part)
                total -= len(part)
            return None

        if path == "/chunked":
            count, size = int(query.get("n", 10)), int(query.get("size", 1000))
            self.send_response(200)
            self.send_header("Transfer-Encoding", "chunked")
            self.end_headers()
            for _ in range(count):
                self.wfile.write(b"%x\r\n" % size + CHUNK[:size] + b"\r\n")
            self.wfile.write(b"0\r\n\r\n")
            return None

        if path == "/binary":
            return self._send(200, bytes(range(256)) * int(query.get("n", 4)), "application/octet-stream")

        if path == "/empty":
            return self._send(200, b"")

        if path == "/long-header":
            return self._send(200, b"ok", headers=[("X-Long", "a" * int(query.get("n", 2000)))])

        if path == "/many-headers":
            extra = [("X-H%d" % i, str(i)) for i in range(int(query.get("n", 100)))]
            return self._send(200, b"ok", headers=extra)

        if path == "/latin1":
            # bytes that are not valid UTF-8 in the reason text and in Content-Type
            return self._raw(b"HTTP/1.1 200 caf\xe9\r\nContent-Type: text/plain; x=\xff\xfe\r\n"
                             b"Content-Length: 2\r\nConnection: close\r\n\r\nok")

        if path == "/no-length":
            return self._raw(b"HTTP/1.1 200 OK\r\nContent-Type: text/plain\r\n"
                             b"Connection: close\r\n\r\nbody without length")

        if path == "/no-headers":
            return self._raw(b"HTTP/1.1 200 OK\r\n\r\n")

        if path == "/garbage":
            return self._raw(b"\x00\x01\x02 this is not HTTP \xff\xfe\r\n\r\n" * 20)

        if path == "/reset":
            self.wfile.write(b"HTTP/1.1 200 OK\r\nContent-Length: 100000\r\n\r\npartial")
            self.wfile.flush()
            self.close_connection = True
            self.connection.setsockopt(socket.SOL_SOCKET, socket.SO_LINGER, struct.pack("ii", 1, 0))
            self.connection.close()
            return None

        return self._send(404, b"no such test endpoint")

    do_GET = do_HEAD = do_POST = do_PUT = do_PATCH = do_DELETE = do_OPTIONS = do_TRACE = _dispatch


class Server(http.server.ThreadingHTTPServer):
    daemon_threads = True
    request_queue_size = 128

    def handle_error(self, request, client_address):
        pass  # broken connections are a normal part of these tests


def start(host="127.0.0.1", port=0):
    """Start the server in a background thread. Return (server, base_url)."""
    server = Server((host, port), Handler)
    threading.Thread(target=server.serve_forever, daemon=True).start()
    return server, "http://%s:%d" % (host, server.server_address[1])


if __name__ == "__main__":
    # httpserver.py [port]; port 0 takes a free port. The first output line is the base URL.
    srv, base = start(port=int(sys.argv[1]) if len(sys.argv) > 1 else 8765)
    print(base, flush=True)
    threading.Event().wait()
