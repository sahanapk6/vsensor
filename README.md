# vsensor — a virtual sensor Linux kernel driver

A Linux kernel module that exposes a **simulated temperature sensor** as a
character device, `/dev/vsensor`. It behaves like a real sensor driver: a
periodic "data ready" event produces timestamped samples into a hardware-style
FIFO, and user space reads them with `read`, waits with `poll`, and configures
the device with `ioctl`. No hardware needed.

```
   kernel space                                        user space
 ┌──────────────────────────────────────────────┐
 │  timer_list (softirq, every period_ms)        │
 │   = fake "data ready" IRQ                     │
 │        │ produce                              │
 │        ▼                                      │
 │  kfifo[64] of vsensor_sample  ◄─ spinlock ─┐  │   read()  ──► samples
 │   (full → drop oldest, count overrun)      │  │   poll()  ──► POLLIN when ready
 │        │ wake_up                           │  │   ioctl() ──► period / stats / flush
 │        ▼                                   │  │
 │  wait queue ──► vsensor_read / vsensor_poll┘  │◄── /dev/vsensor (misc device)
 └──────────────────────────────────────────────┘
```

## Features

| Feature | How |
|---|---|
| Character device | `misc_register`, dynamic minor, `/dev/vsensor` |
| Producer / consumer | `timer_list` callback (softirq) → `kfifo` → `read()` (process context) |
| Locking | `spin_lock` in the timer, `spin_lock_bh` in process context |
| Blocking + non-blocking I/O | wait queue + `wait_event_interruptible`; `O_NONBLOCK` → `-EAGAIN` |
| `poll` / `select` / `epoll` | `poll_wait` on the same wait queue |
| ioctl ABI | shared uapi header, `_IOW`/`_IOR`, `compat_ptr_ioctl` for 32-bit apps |
| Overrun handling | full FIFO drops the oldest sample; `seq` gaps make drops visible |
| Power-aware | sampling starts on first `open`, stops on last `close` |

### Sample format

```c
struct vsensor_sample {
    __u64 timestamp_ns; // CLOCK_MONOTONIC
    __u32 seq;          // +1 per sample; a gap means samples were dropped
    __s32 value_mc;     // milli-degrees C (integer math only in the kernel)
};
```

### ioctls

| ioctl | Meaning |
|---|---|
| `VSENSOR_IOC_SET_PERIOD` | set sampling period, 10–10000 ms (`-EINVAL` otherwise) |
| `VSENSOR_IOC_GET_PERIOD` | read current period |
| `VSENSOR_IOC_GET_STATS` | produced / consumed / overruns / FIFO level |
| `VSENSOR_IOC_FLUSH` | empty the FIFO |

## Build and run

Needs a Linux machine (or VM) with headers for the running kernel:

```bash
sudo apt install build-essential linux-headers-$(uname -r)
make                      # builds driver/vsensor.ko and tools/vsensor_cli
make load                 # insmod with period_ms=50
./tools/vsensor_cli read 10
./tools/vsensor_cli poll 10
./tools/vsensor_cli period 200
./tools/vsensor_cli stats
make unload
sudo dmesg | grep vsensor
```

Example output:

```
seq=0      t=5123.402118733  22.731 C
seq=1      t=5123.452131904  23.104 C
seq=2      t=5123.502127310  23.388 C
```

## Tests

`make test` (root) loads the module and checks blocking reads, poll reads,
period validation, FIFO overrun behavior, flush, and clean unload.
GitHub Actions builds the module against the runner's kernel and runs the
same test on every push.

## Design notes

- **Why a timer instead of a thread?** A timer callback is the closest
  stand-in for a hardware interrupt: short, non-sleeping, atomic context. It
  forces the same locking rules a real IRQ handler would.
- **Why `spin_lock_bh` in read/ioctl?** The timer runs in softirq context. If
  process context held a plain spinlock and the softirq fired on the same CPU,
  it would spin forever: a deadlock. `_bh` disables softirqs while holding it.
- **Why drop the oldest sample on overflow?** That's what most sensor FIFOs do
  in "stream" mode: fresh data is worth more than stale data. The `seq` field
  lets the reader see exactly how many samples it missed.
- **Why copy to a stack buffer before `copy_to_user`?** `copy_to_user` can
  sleep (page fault), and you must never sleep while holding a spinlock.
- **Stopping the timer safely:** clear `active` first so the callback stops
  re-arming itself, then `timer_delete_sync` waits for any running callback.

## Ideas for next steps

- `mmap` a ring buffer to user space for zero-copy reads
- sysfs attributes (`/sys/class/misc/vsensor/period_ms`)
- per-open-file readers, each with its own FIFO
- a platform driver + device tree binding, ported to a Raspberry Pi with a
  real I2C temperature sensor

## License

GPL-2.0
