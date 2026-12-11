#!/bin/sh
# Runs on the QNX target: kill the I2C driver 50 times under load.
cd /tmp || exit 1
cat >stress.ini <<INI
[device i2c0]
type = i2c
uid = 1200
[device can0]
type = can
uid = 1201
INI
./ekod -c stress.ini -l stress.csv >stress.log 2>&1 &
ekod=$!
waitfor /dev/eko/ctl 5 || exit 1
ls /proc/$ekod >/dev/null || exit 1

./can-monitor -t 33 >can.log 2>&1 &
monitor=$!
./demo-ecu -t 30 -o stress_ecu.csv >stress_ecu.log 2>&1 &
ecu=$!

# Three impatient clients, killed while the driver withholds their replies.
./ekoctl fault temp hang 5000 >/dev/null
i=0
while [ $i -lt 3 ]; do
    ./isendrecv -n /dev/i2c0 -a 0x48 -l 2 0x00 >/dev/null 2>&1 &
    i=$((i + 1))
done
sleep 1
slay -f -s KILL isendrecv >/dev/null 2>&1
sleep 1
./ekoctl clear >/dev/null
./ekoctl status | grep hung_now

i=0
while [ $i -lt 50 ]; do
    ./ekoctl kill i2c0 >/dev/null || echo "kill $i refused"
    sleep 0.4
    i=$((i + 1))
done
sleep 1

# A CAN fault must not disturb the sensors.
./ekoctl fault can errno EIO count=5 >/dev/null
wait $ecu
wait $monitor
tail -n 5 stress_ecu.log
tail -n 1 can.log
./ekoctl status
echo "restarts: $(grep -c ',restart,' stress.csv)"
grep ',restart,' stress.csv | sed 's/.*in //; s/ ms//' | sort -n | sed -n '1p;25p;50p'
kill $ekod
sleep 1
pidin ar | grep '[e]ko' && echo "LEFTOVER PROCESS"
[ -e /dev/i2c0 ] && echo "LEFTOVER DEVICE"
echo "stress done"
