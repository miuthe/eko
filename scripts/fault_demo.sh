#!/bin/sh
# Runs on the QNX target: play the brake_test scenario against demo-ecu.
cd /tmp || exit 1

./ekod -c brake_test.ini -l events.csv >ekod.log 2>&1 &
waitfor /dev/eko/ctl 5
./can-monitor -t 18 >can.log 2>&1 &
monitor=$!

./demo-ecu -t 17 -o ecu.csv
wait $monitor

echo "--- ekod"
cat ekod.log
echo "--- CAN bus (last frames)"
tail -n 4 can.log
echo "--- ekoctl status"
./ekoctl status
