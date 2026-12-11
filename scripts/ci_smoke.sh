#!/bin/bash
# One-command end-to-end test: build, boot QNX in QEMU, check the virtual I2C
# and CAN devices with stock QNX tools, then play the fault scenario.
set -euo pipefail

cd "$(dirname "$0")/.."
SDP=${QNX_SDP:-$HOME/qnx800}

# Every step is bounded, so a hung target cannot hang the test.
target() { timeout 60 bash scripts/run_qemu.sh ssh "$@"; }
fail() { echo "FAIL: $*"; exit 1; }
# expect TEXT REGEX: TEXT must have a line matching REGEX
expect() { grep -Eq -- "$2" <<<"$1" || fail "expected: $2"; }

set +u
# shellcheck disable=SC1091
source "$SDP/qnxsdp-env.sh" >/dev/null
set -u

make test
python3 -B tests/test_report.py
make
bash scripts/run_qemu.sh start

# Stop anything left by a previous run, and wait until it is really gone.
# shellcheck disable=SC2016
target 'slay -f ekod demo-ecu can-monitor eko-worker >/dev/null 2>&1
    while [ -e /dev/i2c0 ] || [ -e /dev/can0/tx0 ]; do
        sleep 1; slay -f eko-worker >/dev/null 2>&1
    done; sleep 1'

# isendrecv and canctl come from the local SDP; they are not redistributed.
bash scripts/run_qemu.sh push build/x86_64/* configs/* scripts/fault_demo.sh \
    "$QNX_TARGET/x86_64/bin/isendrecv" "$QNX_TARGET/x86_64/bin/canctl"

echo "--- hello"
target /tmp/hello

echo "--- virtual I2C bus"
target 'on -d /tmp/eko-worker -t i2c -c /tmp/i2c_demo.ini -U 1200:1200 >/dev/null 2>&1
    on -d /tmp/eko-worker -t can -U 1201:1201 >/dev/null 2>&1
    waitfor /dev/eko/i2c0 5 && waitfor /dev/eko/can0 5
    ls -l /dev/i2c0 /dev/can0 /dev/eko'
target /tmp/i2c-probe

echo "--- isendrecv (stock QNX utility): WHO_AM_I, then temperature"
out=$(target '/tmp/isendrecv -n /dev/i2c0 -a 0x68 -l 1 0x75')
echo "$out"
expect "$out" '^Data recvd: *68h'
out=$(target '/tmp/isendrecv -n /dev/i2c0 -a 0x48 -l 2 0x00')
echo "$out"
expect "$out" '^Data recvd:( *[0-9a-f]+h){2}'
if target '/tmp/isendrecv -n /dev/i2c0 -a 0x10 -l 1 0x00' >/dev/null 2>&1; then
    fail "absent slave 0x10 answered"
fi

echo "--- canctl (stock QNX utility)"
out=$(target '/tmp/canctl -u0,tx0 -y 0x123,0,eKo; /tmp/canctl -u0,rx0 -n -r;
    /tmp/canctl -u0,rx0 -i')
echo "$out"
expect "$out" 'TX_FRAME_RAW: OK'
expect "$out" '^ +dat = .*65 4b 6f'
expect "$out" 'Loopback: +INTERNAL'

echo "--- invalid commands are rejected"
target 'cd /tmp; for c in "fault bogus delay 1" "fault imu drop" "fault imu delay -1" "hello"; do
        if echo "$c" 2>/dev/null >/dev/eko/i2c0; then echo "accepted: $c"; exit 1; fi
    done; echo none accepted' || fail "invalid command accepted"

target 'slay -f eko-worker >/dev/null; sleep 1'

echo "--- fault scenario (about 20 s)"
out=$(target 'sh /tmp/fault_demo.sh')
echo "$out"
for cause in late bus-error corrupt timeout stuck no-driver; do
    expect "$out" "cause: $cause"
done
[ "$(grep -c -- '-> OK' <<<"$out")" -ge 7 ] || fail "demo-ecu did not recover each time"
expect "$out" 'i2c0 +restart +pid'
expect "$out" 'can0 +up +pid=[0-9]+ +restarts=0'
expect "$out" '^CAN frames=[0-9]+ lost=0$'
expect "$out" 'sent=[0-9]+ failed=0'

target 'slay -f ekod >/dev/null; sleep 1; [ ! -e /dev/i2c0 ]' || fail "ekod left workers behind"

echo "--- verdict"
mkdir -p build/report
for f in ecu events; do target "cat /tmp/$f.csv" >"build/report/$f.csv"; done
python3 scripts/report.py build/report/ecu.csv build/report/events.csv \
    -o build/report/report.html || fail "the application did not survive the faults"
echo "report: build/report/report.html"
echo "SMOKE TEST PASSED"
