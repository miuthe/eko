#!/bin/sh
# Runs on the QNX target: devices, demo application and console.
cd /tmp || exit 1

slay -f ekod demo-ecu eko-worker >/dev/null 2>&1
while [ -e /dev/i2c0 ]; do sleep 1; done

cat >demo.ini <<INI
[device i2c0]
type = i2c
uid = 1200
[device can0]
type = can
uid = 1201
INI
./ekod -c demo.ini >ekod.log 2>&1 &
waitfor /dev/eko/ctl 5 || exit 1
./demo-ecu >ecu.log 2>&1 &

./eko-tui "$@"

slay -f demo-ecu ekod >/dev/null 2>&1
exit 0
