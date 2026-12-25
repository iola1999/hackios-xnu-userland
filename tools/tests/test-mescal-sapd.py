#!/usr/bin/env python3
"""Host test for the sapd forward client (src/inject/mescal_sapd.c).

Compiles the client with a small driver under ASan/UBSan and runs it against a
stand-in loopback server that reproduces each sapd outcome: a signed reply, a
reply with no Content-Length, 503, an empty 200 body, a stall (timeout), a
refused port, concurrent requests, and a check that the request line, length
and binary body arrive intact. It does not exercise dyld injection, the Swift
entry rewrite, or real FairPlay; those are device concerns.
"""
import socket
import socketserver
import subprocess
import sys
import tempfile
import threading
import time
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
SRC = ROOT / "userland/src/inject/mescal_sapd.c"
INC = ROOT / "userland/src/inject"

DRIVER = r'''
#include "mescal_sapd.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
/* argv: port [timeout_ms]; stdin = bytes to sign; stdout = signature; exit 0 ok, 1 fail. */
int main(int argc, char **argv) {
    if (argc < 2) return 2;
    uint16_t port = (uint16_t)strtoul(argv[1], NULL, 10);
    int timeout = argc > 2 ? atoi(argv[2]) : 4000;
    size_t cap = 65536, len = 0;
    unsigned char *buf = malloc(cap);
    for (;;) {
        if (len == cap) { cap *= 2; buf = realloc(buf, cap); }
        ssize_t n = read(0, buf + len, cap - len);
        if (n < 0) return 3;
        if (n == 0) break;
        len += (size_t)n;
    }
    void *out = NULL; size_t outlen = 0;
    int rc = mescal_sapd_sign(port, buf, len, &out, &outlen, timeout);
    free(buf);
    if (rc != 0) return 1;
    if (outlen) fwrite(out, 1, outlen, stdout);
    free(out);
    return 0;
}
'''


def build(tmp):
    driver_c = tmp / "driver.c"
    driver_c.write_text(DRIVER)
    binary = tmp / "driver"
    cmd = ["cc", "-fsanitize=address,undefined", "-fno-sanitize-recover=all",
           "-Wall", "-Wextra", "-Werror", "-O1", "-I", str(INC),
           str(driver_c), str(SRC), "-o", str(binary)]
    subprocess.run(cmd, check=True)
    return binary


class Handler(socketserver.BaseRequestHandler):
    def handle(self):
        cfg = self.server.cfg
        conn = self.request
        conn.settimeout(5)
        # Read the request headers, then the body per Content-Length.
        data = b""
        try:
            while b"\r\n\r\n" not in data:
                chunk = conn.recv(4096)
                if not chunk:
                    return
                data += chunk
            head, _, rest = data.partition(b"\r\n\r\n")
            clen = 0
            for line in head.split(b"\r\n"):
                if line.lower().startswith(b"content-length:"):
                    clen = int(line.split(b":", 1)[1])
            body = rest
            while len(body) < clen:
                chunk = conn.recv(4096)
                if not chunk:
                    break
                body += chunk
        except socket.timeout:
            return
        self.server.last_request = (head, body)

        mode = cfg["mode"]
        if mode == "stall":
            time.sleep(cfg.get("stall_s", 3.0))
            return
        if mode == "503":
            conn.sendall(b"HTTP/1.1 503 Service Unavailable\r\n"
                         b"Content-Length: 11\r\nConnection: close\r\n\r\nno session\n")
            return
        if mode == "empty":
            conn.sendall(b"HTTP/1.1 200 OK\r\nContent-Length: 0\r\n"
                         b"Connection: close\r\n\r\n")
            return
        sig = cfg["sig"]
        if mode == "ok":
            conn.sendall(b"HTTP/1.1 200 OK\r\nContent-Type: application/octet-stream\r\n"
                         b"Content-Length: %d\r\nConnection: close\r\n\r\n" % len(sig) + sig)
        elif mode == "ok_no_length":
            conn.sendall(b"HTTP/1.1 200 OK\r\n"
                         b"Content-Type: application/octet-stream\r\nConnection: close\r\n\r\n" + sig)
        conn.close()


class Server(socketserver.ThreadingTCPServer):
    allow_reuse_address = True
    daemon_threads = True


def serve(mode, sig=b"", stall_s=3.0):
    srv = Server(("127.0.0.1", 0), Handler)
    srv.cfg = {"mode": mode, "sig": sig, "stall_s": stall_s}
    srv.last_request = None
    threading.Thread(target=srv.serve_forever, daemon=True).start()
    return srv, srv.server_address[1]


def run(binary, port, body, timeout=4000):
    return subprocess.run([str(binary), str(port), str(timeout)],
                          input=body, capture_output=True)


def main():
    failures = []

    def check(name, cond):
        print(("PASS" if cond else "FAIL") + " " + name)
        if not cond:
            failures.append(name)

    with tempfile.TemporaryDirectory() as td:
        tmp = Path(td)
        binary = build(tmp)

        payload = b"JWT-header.payload-with-\x00-nul-and-\xffbinary"
        sig = b"\x30\x82\x01\x00signature-bytes-\x00-\xde\xad\xbe\xef"

        srv, port = serve("ok", sig)
        r = run(binary, port, payload)
        check("signed roundtrip exit 0", r.returncode == 0)
        check("signed roundtrip returns exact signature", r.stdout == sig)
        head, got_body = srv.last_request
        check("server saw POST /sign", head.split(b"\r\n")[0] == b"POST /sign HTTP/1.1")
        check("server received exact binary body", got_body == payload)
        srv.shutdown()

        srv, port = serve("ok_no_length", sig)
        r = run(binary, port, payload)
        check("no-Content-Length read-until-close returns signature",
              r.returncode == 0 and r.stdout == sig)
        srv.shutdown()

        srv, port = serve("503")
        r = run(binary, port, payload)
        check("503 falls back (exit 1)", r.returncode == 1 and r.stdout == b"")
        srv.shutdown()

        srv, port = serve("empty")
        r = run(binary, port, payload)
        check("empty 200 body falls back (exit 1)", r.returncode == 1)
        srv.shutdown()

        srv, port = serve("stall", stall_s=3.0)
        start = time.monotonic()
        r = run(binary, port, payload, timeout=500)
        elapsed = time.monotonic() - start
        check("stall times out and falls back (exit 1)", r.returncode == 1)
        check("stall honoured the 500 ms timeout (< 2 s)", elapsed < 2.0)
        srv.shutdown()

        # Refused port: nothing listening. Bind then close to get a free port.
        s = socket.socket()
        s.bind(("127.0.0.1", 0))
        dead_port = s.getsockname()[1]
        s.close()
        r = run(binary, dead_port, payload, timeout=1000)
        check("connection refused falls back (exit 1)", r.returncode == 1)

        # Concurrency: many simultaneous drivers against the threaded server.
        srv, port = serve("ok", sig)
        results = [None] * 12
        def worker(i):
            results[i] = run(binary, port, payload + bytes([i]))
        threads = [threading.Thread(target=worker, args=(i,)) for i in range(12)]
        for t in threads:
            t.start()
        for t in threads:
            t.join()
        check("12 concurrent requests all succeed",
              all(x is not None and x.returncode == 0 and x.stdout == sig for x in results))
        srv.shutdown()

    if failures:
        print("\nFAILED: " + ", ".join(failures))
        sys.exit(1)
    print("\nmescal-sapd forward client: all checks passed")


if __name__ == "__main__":
    main()
