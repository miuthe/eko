# Simulate an I2C sensor on QNX 8.0 with a resource manager

You will build a temperature sensor that does not exist, talk to it with QNX's own
I2C tool, and then break it on purpose. No board, no wiring, about 120 lines of C.

**Time:** 45 minutes. **You need:** basic C, and a PC running Ubuntu 24.04 (native,
or under WSL2 on Windows) with KVM.

**You will learn** how to:

- own a name under `/dev` with a resource manager;
- answer the same `devctl()` command as a real I2C driver;
- inject a fault, to see how a client copes.

## 1. Set up

Get the free QNX SDP 8.0 through
[QNX Everywhere](https://www.qnx.com/products/everywhere/) and install it in
`~/qnx800`. Then:

    git clone https://github.com/miuthe/eko.git && cd eko
    bash setup/1-ubuntu.sh
    source ~/qnx800/qnxsdp-env.sh
    bash scripts/run_qemu.sh start

If `setup/1-ubuntu.sh` just gave you access to KVM, restart Ubuntu before going on.
The last command builds a QNX image and boots it in QEMU. It ends with a line like:

    VM ready: QNX ekovm 8.0.0 ... x86pc x86_64

## 2. Why this works

On QNX, a driver is not part of the kernel. It is an ordinary program, called a
*resource manager*, that owns a path such as `/dev/i2c1`. When a client calls
`devctl()` on that path, the kernel delivers a message to the program, which
replies.

So a client cannot tell whether the program drives a chip or makes the numbers up.
We will make the numbers up.

## 3. Own a name

Open [`step1.c`](step1.c). Two parts matter. First, fill two tables of functions
with the default behaviour of a file:

```c
    iofunc_func_init(_RESMGR_CONNECT_NFUNCS, &connect_funcs,
                     _RESMGR_IO_NFUNCS, &io_funcs);
```

Then claim the path:

```c
    iofunc_attr_init(&attr, S_IFCHR | 0666, NULL, NULL);
    memset(&rattr, 0, sizeof(rattr));
    rattr.nparts_max   = 1;
    rattr.msg_max_size = 2048;
    if (resmgr_attach(dpp, &rattr, PATH, _FTYPE_ANY, 0,
                      &connect_funcs, &io_funcs, &attr) == -1) {
        perror(PATH);
        return EXIT_FAILURE;
    }
```

The rest is a loop: `dispatch_block()` waits for a message, `dispatch_handler()`
calls the right function. Build it, and copy it to QNX with `isendrecv`, the I2C
tool that ships with the SDP:

    mkdir -p build
    qcc -Vgcc_ntox86_64 -D_QNX_SOURCE -Wall -Wextra -o build/step1 codelab/step1.c
    bash scripts/run_qemu.sh push build/step1 $QNX_TARGET/x86_64/bin/isendrecv
    bash scripts/run_qemu.sh ssh

You are now on QNX. Start the driver, and look:

    cd /tmp
    on -d ./step1
    ls -l /dev/i2c7
    ./isendrecv -n /dev/i2c7 -a 0x48 -l 2 0x00

The name exists, but nothing answers I2C commands yet:

    crw-rw-rw-  1 root root 0,   1 2026-12-11 08:27 /dev/i2c7
    SENDRECV: Inappropriate I/O control operation

That is the default behaviour, and it is correct. Stop the driver and leave:

    slay -f step1
    exit

## 4. Answer like a sensor

An I2C client sends `DCMD_I2C_SENDRECV`: write a few bytes, then read a few. The
message holds an `i2c_sendrecv_t` header, followed by the data.
[`step2.c`](step2.c) handles it:

```c
/* One I2C transaction: write send_len bytes, then read recv_len bytes. */
static int io_devctl(resmgr_context_t *ctp, io_devctl_t *msg, RESMGR_OCB_T *ocb)
{
    i2c_sendrecv_t req;
    uint8_t       *data;
    int            status = iofunc_devctl_default(ctp, msg, ocb);

    if (status != (int)_RESMGR_DEFAULT) {
        return status;
    }
    if ((unsigned)msg->i.dcmd != (unsigned)DCMD_I2C_SENDRECV) {
        return ENOSYS;
    }

    /* Never trust the client: is the whole request really there? */
    if ((size_t)ctp->info.msglen < ctp->offset + sizeof(msg->i) + sizeof(req)) {
        return EINVAL;
    }
    memcpy(&req, _IO_INPUT_PAYLOAD(msg), sizeof(req));
    if (req.recv_len > MAX_DATA) {
        return EINVAL;
    }
    if (req.slave.addr != SENSOR_ADDR) {
        return EIO;                 /* nobody at this address */
    }

    /* The answer goes right after the request header. */
    data = (uint8_t *)_IO_OUTPUT_PAYLOAD(msg) + sizeof(req);
    for (uint32_t i = 0; i < req.recv_len; i++) {
        data[i] = i < sizeof(temperature) ? temperature[i] : 0xFF;
    }
    memset(&msg->o, 0, sizeof(msg->o));
    msg->o.nbytes  = sizeof(req) + req.recv_len;
    msg->o.ret_val = req.recv_len;
    return _RESMGR_PTR(ctp, &msg->o, sizeof(msg->o) + msg->o.nbytes);
}
```

Three details are easy to get wrong:

- **`<sys/iofunc.h>` comes before `<sys/dispatch.h>`.** Otherwise `RESMGR_OCB_T` is
  `void`, and the compiler errors are baffling.
- **Check the length.** A client may announce more than it sends.
- **Set `ret_val`.** It becomes the `dev_info` result of `devctl()`. `isendrecv`
  prints that many bytes: leave it at 0 and you will see no data, and no error.

Finally, `main()` installs the function in the table:

```c
    io_funcs.devctl = io_devctl;
```

Build and run it:

    qcc -Vgcc_ntox86_64 -D_QNX_SOURCE -Wall -Wextra -o build/step2 codelab/step2.c
    bash scripts/run_qemu.sh push build/step2
    bash scripts/run_qemu.sh ssh

On QNX:

    cd /tmp
    on -d ./step2
    ./isendrecv -n /dev/i2c7 -a 0x48 -l 2 0x00

    Data recvd: 19h 80h

`0x1980` is 6528, and 6528 / 256 = **25.5 °C**. A tool written for real hardware
just read a sensor that does not exist. Try an address where nobody lives:

    ./isendrecv -n /dev/i2c7 -a 0x10 -l 2 0x00

    SENDRECV: Input/output error

Then stop it, and leave:

    slay -f step2
    exit

## 5. Break it

Here is what real hardware cannot do: fail exactly when you ask.
[`step3.c`](step3.c) also accepts text, through a `write()` handler:

```c
static int broken;

/* "echo break" or "echo fix" into the device. */
static int io_write(resmgr_context_t *ctp, io_write_t *msg, RESMGR_OCB_T *ocb)
{
    char   word[16] = "";
    size_t n;
    int    status = iofunc_write_verify(ctp, msg, ocb, NULL);

    if (status != EOK) {
        return status;
    }
    n = _IO_WRITE_GET_NBYTES(msg);
    if (n >= sizeof(word) ||
        resmgr_msgget(ctp, word, n, sizeof(msg->i)) != (ssize_t)n) {
        return EINVAL;
    }
    if (strncmp(word, "break", 5) == 0) {
        broken = 1;
    } else if (strncmp(word, "fix", 3) == 0) {
        broken = 0;
    } else {
        return EINVAL;
    }
    _IO_SET_WRITE_NBYTES(ctp, (long)n);
    return _RESMGR_NPARTS(0);
}
```

and `io_devctl()` gains three lines:

```c
    if (broken) {
        return EIO;                 /* the wire is cut */
    }
```

Build and run it:

    qcc -Vgcc_ntox86_64 -D_QNX_SOURCE -Wall -Wextra -o build/step3 codelab/step3.c
    bash scripts/run_qemu.sh push build/step3
    bash scripts/run_qemu.sh ssh

On QNX:

    cd /tmp
    on -d ./step3
    ./isendrecv -n /dev/i2c7 -a 0x48 -l 2 0x00
    echo break > /dev/i2c7
    ./isendrecv -n /dev/i2c7 -a 0x48 -l 2 0x00
    echo fix > /dev/i2c7
    ./isendrecv -n /dev/i2c7 -a 0x48 -l 2 0x00

The reading works, fails with `Input/output error`, and works again. Clean up:

    slay -f step3
    exit

Back on Ubuntu, power the VM off:

    bash scripts/run_qemu.sh stop

## Your turn

- Make the temperature rise by one degree at each read.
- Add `echo freeze`: the sensor keeps answering, but its value stops changing. Can a
  client notice?
- Make the sensor answer 5 ms late. Why must a real driver not simply `sleep()`
  here? (Hint: who serves the other clients?)

For a complete version, with crashed drivers and a CAN bus, see [the rest of this
repository](../README.md).

## If something goes wrong

| Symptom | Cause |
|---|---|
| `qcc: command not found` | Run `source ~/qnx800/qnxsdp-env.sh` in this terminal. |
| `Resource busy` or `Text file busy` while pushing | The program still runs on QNX: `slay -f step2`. |
| `KVM is not available` | Restart Ubuntu after `setup/1-ubuntu.sh` (WSL: `wsl --shutdown`). |
| `VM did not answer on SSH` | Is another VM using port 2222? Set `QNX_SSH_PORT`. |
| `isendrecv` shows no data | `ret_val` is not set. |
