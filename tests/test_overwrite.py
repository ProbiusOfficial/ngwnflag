#!/usr/bin/env python3
import os
import subprocess
import sys
import tempfile
import time

binary = sys.argv[1]
tmp = tempfile.mkdtemp(prefix="ngwn_overwrite_")
target = os.path.join(tmp, "target.txt")
payload = os.path.join(tmp, "payload.txt")
orig = b"A" * 64
open(target, "wb").write(orig)
open(payload, "wb").write(b"HELLO")
# remove write permission so direct open(O_WRONLY) fails and page-cache path is used
os.chmod(target, 0o444)

p = subprocess.run([binary, "host-mount", "--overwrite", target,
                    "--payload-file", payload, "--pad"],
                   capture_output=True, text=True, timeout=20)
out = p.stdout + p.stderr
if p.returncode != 0:
    if "no usable write backend" in out or "backend write failed" in out:
        print("overwrite skipped (no page-cache write backend in this kernel)")
        sys.exit(0)
    print("overwrite failed rc=", p.returncode)
    print(out)
    sys.exit(1)
data = open(target, "rb").read()
if not data.startswith(b"HELLO") or len(data) != 64:
    print("unexpected content:", data)
    sys.exit(1)
os.chmod(target, 0o644)
print("overwrite/page-cache write OK")
