# eKo

[![Watch the eKo video](docs/eko.jpg)](https://youtu.be/xdhlcmIMwbg)

**[Watch the video (1 min 39)](https://youtu.be/xdhlcmIMwbg)** | **[Follow the codelab](codelab/CODELAB.md)**

**Test QNX software without hardware, and break that hardware on purpose.**

eKo runs virtual I2C and CAN devices on QNX OS 8.0. They answer the same
`devctl()` commands as real QNX drivers, so applications and stock QNX tools use
them unchanged. Faults are injected while the application runs: latency, bus
errors, corrupted data, frozen sensors, silent drivers, crashed drivers.

## Why

The code that matters most in an ECU, the code that handles a failing sensor, is
the hardest to test: a bench sensor rarely fails on demand, and never the same
way twice. eKo makes those failures repeatable and scriptable, in QEMU, on
any laptop.

QNX makes this possible. Drivers are ordinary processes reached by message
passing, so a virtual driver can take a real one's place in the pathname space,
and killing it harms nothing else.

## See it work

You need Ubuntu 24.04 (native, or WSL2 on Windows) with KVM, and
[QNX SDP 8.0](https://www.qnx.com/products/everywhere/) (free) in `~/qnx800`.

    git clone https://github.com/miuthe/eko.git && cd eko
    bash setup/1-ubuntu.sh        # once, then restart Ubuntu
    bash scripts/ci_smoke.sh

This builds everything, boots QNX 8.0 in QEMU without root access, checks the
devices with the stock `isendrecv` and `canctl` utilities, then plays
[`configs/brake_test.ini`](configs/brake_test.ini) against `demo-ecu`, a 100 Hz
control loop. Extract of a real run:

    [   9.00s] OK       -> DEGRADED  cause: timeout
    [   9.09s] DEGRADED -> SAFE      cause: timeout
    [  10.09s] SAFE     -> OK        after 1090 ms
    [  11.19s] OK       -> DEGRADED  cause: stuck
    [  12.09s] SAFE     -> OK        after 900 ms
    [  13.00s] OK       -> DEGRADED  cause: no-driver
    [  13.10s] DEGRADED -> OK        after 100 ms
    ekod: i2c0   restart  pid 1949720 back in 2.71 ms
    CAN frames=170 lost=0

The I2C driver was killed at 13.00 s. `ekod` restarted it in 2.71 ms, `demo-ecu`
missed a single 10 ms cycle, and the CAN device lost nothing.

### A verdict, not just a log

The test ends with a PASS or FAIL for each fault: did the application detect it,
and did it recover? Leaving `OK` with no fault injected is a failure too. Run
[`scripts/report.py`](scripts/report.py) on your own logs to use it in CI; it also
writes an HTML report.

          fault                             detected as    detected in  recovered in
    PASS  i2c0 temp hang 500                timeout               3 ms         94 ms
    PASS  i2c0 imu stuck                    stuck               205 ms         93 ms
    PASS  i2c0 driver killed                no-driver             2 ms        101 ms
    PASS  no false alarm

The application only needs to log its time, state and diagnosis, as `demo-ecu`
does.

### Break it yourself

    bash scripts/demo.sh

opens `eko-tui`, a live ASCII console: press a key to inject a fault or kill a
driver, and watch the application react.

## Measurements

QNX 8.0 x86_64 in QEMU with KVM, under WSL2. Absolute times depend on the host.

| Measurement | Result |
|---|---|
| I2C service time inside the driver, no fault (p50 / p99) | 1.6 µs / 8.2 µs |
| Restart after `SIGKILL`, 50 kills (min / median / max) | 1.82 / 2.41 / 4.61 ms |
| `demo-ecu` cycles lost over those 50 kills | 50 of 3000 |

Reproduce the last two with `scripts/stress_target.sh`.

## Architecture

               demo-ecu, eko-tui, isendrecv, canctl, your application
                               | devctl()          | devctl()
                         /dev/i2c0            /dev/can0/{rx0,tx0}
                               |                   |
                      eko-worker (uid 1200)   eko-worker (uid 1201)
                               |                   |
    ekoctl --write()-->  /dev/eko/i2c0       /dev/eko/can0
                               ^                   ^
                               +------ ekod -------+   spawns, watches, restarts,
                                                       plays the fault timeline

| QNX feature | How it is used | Where |
|---|---|---|
| Resource managers | Every device and control node is a native path | [`worker.c`](src/workers/worker.c), [`ctlnode.c`](src/common/ctlnode.c) |
| Driver interfaces | `DCMD_I2C_*` and `CAN_DEVCTL_*` | [`i2c_dev.c`](src/workers/i2c_dev.c), [`can_dev.c`](src/workers/can_dev.c) |
| Message passing | Delayed replies by `rcvid` model a hung bus and blocking reads | [`worker.c`](src/workers/worker.c), [`can_dev.c`](src/workers/can_dev.c) |
| Unblock pulses | A client that times out or dies is always released | [`worker.c`](src/workers/worker.c) |
| Kernel timeouts | `TimerTimeout()` bounds each I/O of the control loop | [`demo_ecu.c`](src/demo/demo_ecu.c) |
| Process isolation | One process per device, restarted on death | [`ekod.c`](src/ekod/ekod.c) |
| Least privilege | `procmgr_ability()` locks, then root is dropped and the result checked | [`worker.c`](src/workers/worker.c) |

## Build

- **Target:** QNX OS 8.0, x86_64, in QEMU
- **Toolchain:** QNX SDP 8.0, `qcc -Vgcc_ntox86_64`
- **Host:** Ubuntu 24.04, native or WSL2, with KVM, and `setup/1-ubuntu.sh` run once

The SDP is free for non-commercial use through
[QNX Everywhere](https://www.qnx.com/products/everywhere/). The scripts expect it
in `~/qnx800`; set `QNX_SDP` otherwise.

    source ~/qnx800/qnxsdp-env.sh
    make            # cross-compile for QNX
    make test       # unit tests of the portable code, on the host

## Use

    bash scripts/run_qemu.sh start
    bash scripts/run_qemu.sh push build/x86_64/* configs/*
    bash scripts/run_qemu.sh ssh

Then, on the target:

    cd /tmp
    printf '[device i2c0]\ntype = i2c\n[device can0]\ntype = can\n' > my.ini
    ./ekod -c my.ini &
    ./demo-ecu -t 60 &

    ./ekoctl fault imu delay 2000         # 2 ms of extra latency
    ./ekoctl fault imu errno EIO rate=10  # 10% of transactions fail
    ./ekoctl fault all bitflip 8          # corrupt 8 random bits
    ./ekoctl fault temp hang 500          # withhold the reply for 500 ms
    ./ekoctl fault imu stuck              # repeat the same sample
    ./ekoctl fault can drop rate=5        # lose 5% of CAN frames
    ./ekoctl clear
    ./ekoctl kill i2c0                    # crash the driver
    ./ekoctl watch                        # live status

Control nodes are ordinary paths, so a shell is enough:

    echo "fault imu errno EIO" > /dev/eko/i2c0
    cat /dev/eko/i2c0

## Learn how it works

[Simulate an I2C sensor on QNX 8.0](codelab/CODELAB.md) builds a small virtual driver
from scratch, step by step.

## Virtual devices

| Device | Model |
|---|---|
| I2C `0x68` | IMU with the MPU-6050 data registers |
| I2C `0x48` | Temperature sensor with the TMP102 registers |
| CAN | Controller in internal loopback: frames sent to `tx0` arrive on `rx0` |

Sensor values come from a constant, a sine or a CSV recording: see
[`configs/i2c_demo.ini`](configs/i2c_demo.ini).

## Limits

- I2C bus speed and `DCMD_I2C_SENDS`, `STATUS` and `REGACC` are not modelled.
- Each CAN frame goes to one reader, and CAN FD is not supported.
- `demo-ecu` is a demonstration, not a certified safety function. It cannot see
  corruption that stays within plausible values.

## License

MIT, see [LICENSE](LICENSE).
