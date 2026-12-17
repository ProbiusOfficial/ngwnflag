#!/usr/bin/env python3
import json
import os
import socket
import subprocess
import sys
import tempfile
import threading

binary = sys.argv[1]
tmproot = tempfile.mkdtemp(prefix="ngwn_mock_")
sockpath = os.path.join(tmproot, "docker.sock")
logpath = os.path.join(tmproot, "requests.log")
records = []
srv = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
srv.bind(sockpath)
srv.listen(8)
stop = threading.Event()


def handle(conn):
    data = b""
    conn.settimeout(1)
    while b"\r\n\r\n" not in data:
        chunk = conn.recv(65536)
        if not chunk:
            return
        data += chunk
    head, rest = data.split(b"\r\n\r\n", 1)
    headers = head.decode("latin1").split("\r\n")
    method, path, _ = headers[0].split(" ", 2)
    clen = 0
    for h in headers[1:]:
        if h.lower().startswith("content-length:"):
            clen = int(h.split(":", 1)[1].strip())
    while len(rest) < clen:
        rest += conn.recv(65536)
    body = rest[:clen].decode("utf-8", "replace")
    records.append({"method": method, "path": path, "body": body})

    if method == "GET" and path.startswith("/version"):
        resp = b'{"ApiVersion":"1.41","Version":"mock"}\r\n'
        status = "200 OK"
    elif method == "GET" and path.startswith("/images/json"):
        resp = b'[{"Id":"sha256:deadbeef","RepoTags":["debian:12"]}]\r\n'
        status = "200 OK"
    elif method == "POST" and path.startswith("/containers/create"):
        resp = b'{"Id":"cid123","Warnings":[]}\r\n'
        status = "201 Created"
    elif method == "POST" and path.startswith("/containers/cid123/start"):
        resp = b""
        status = "204 No Content"
    else:
        resp = b'{"message":"not found"}\r\n'
        status = "404 Not Found"
    out = f"HTTP/1.1 {status}\r\nContent-Type: application/json\r\nContent-Length: {len(resp)}\r\nConnection: close\r\n\r\n".encode() + resp
    conn.sendall(out)
    conn.close()


def serve():
    srv.settimeout(0.5)
    while not stop.is_set():
        try:
            conn, _ = srv.accept()
        except socket.timeout:
            continue
        except OSError:
            break
        handle(conn)


t = threading.Thread(target=serve, daemon=True)
t.start()
try:
    p = subprocess.run([binary, "docker-sock", "--socket", sockpath,
                        "--lhost", "127.0.0.1", "--lport", "4444"],
                       capture_output=True, text=True, timeout=15)
finally:
    stop.set()
    t.join(timeout=2)
    srv.close()

if p.returncode != 0:
    print("docker-sock mock failed rc=", p.returncode)
    print(p.stdout, p.stderr)
    sys.exit(1)

methods = [(r["method"], r["path"]) for r in records]
assert any(m == "GET" and p_.startswith("/version") for m, p_ in methods), methods
assert any(m == "GET" and p_.startswith("/images/json") for m, p_ in methods), methods
create = [r for r in records if r["method"] == "POST" and r["path"].startswith("/containers/create")]
assert create, methods
body = json.loads(create[0]["body"])
assert body["Image"] == "sha256:deadbeef"
hc = body["HostConfig"]
assert hc["Privileged"] is True
assert hc["PidMode"] == "host"
assert hc["NetworkMode"] == "host"
assert "/:/host" in hc["Binds"]
assert any(m == "POST" and p_.startswith("/containers/cid123/start") for m, p_ in methods), methods
print("docker-sock mock OK")
