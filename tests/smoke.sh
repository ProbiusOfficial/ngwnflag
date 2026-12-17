#!/bin/sh
set -eu
cd "$(dirname "$0")/.."
[ -x dist/ngwnflag ] || { echo "build dist/ngwnflag first"; exit 1; }
echo "[*] --help"
./dist/ngwnflag --help >/dev/null
echo "[*] recon"
./dist/ngwnflag recon > /tmp/ngwnflag_recon.txt 2>&1
grep -q "环境侦察" /tmp/ngwnflag_recon.txt
rm -f /tmp/ngwnflag_recon.txt
echo "[*] revshell"
python3 tests/test_revshell.py ./dist/ngwnflag
echo "[*] docker-sock mock"
python3 tests/test_docker_mock.py ./dist/ngwnflag
echo "[*] host-mount overwrite"
python3 tests/test_overwrite.py ./dist/ngwnflag
echo "[+] all smoke tests passed"
