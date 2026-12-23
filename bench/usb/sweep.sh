#!/bin/bash
# Flash each build variant on board C and measure it.  bash sweep.sh ntb2x3200 ntb4x4800 ...
# Every image keeps the dead-man timer; the console "download" command is the normal way back.
cd "$(dirname "$0")"; export PYTHONIOENCODING=utf-8
FW=$(cd "$(dirname "$0")/../../firmware/m2_ncm" && pwd)
for v in "$@"; do
  echo "=== $v $(date +%T)"
  [ -f $FW/build_$v/m2_ncm.bin ] || { echo "no build for $v"; continue; }
  if [ -z "$(python board.py ports | grep usj)" ]; then python board.py download || { echo "download failed"; exit 1; }; fi
  python board.py flash $FW/build_$v || exit 1
  python board.py wait tinyusb 40 || exit 1
  for i in $(seq 1 30); do ping -n 1 -w 500 192.168.77.1 | grep -q "Reply from 192.168.77.1" && break; sleep 1; done
  python usb_bench.py ctl "timer 3600"
  python usb_bench.py ${TESTS:-down up both echo tunnel} --runs 3 --secs 12 --tag $v --out results/runs.jsonl
done
echo "=== done $(date +%T)"
