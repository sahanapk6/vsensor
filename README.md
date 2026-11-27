# vsensor: TMP102 I2C temperature sensor driver for Linux

An out-of-tree Linux kernel driver for the **TI TMP102** I2C temperature
sensor. It binds through the device tree (or the I2C id table), talks to the
chip over SMBus, and streams timestamped samples to user space through a
character device, `/dev/vsensorN`, with `read`, `poll` and `ioctl`.

You don't need the hardware to try it: the test suite uses the kernel's
`i2c-stub` module as a fake TMP102, both in GitHub Actions and in QEMU. A
Raspberry Pi device-tree overlay is included for the real chip.

```
 user space            /dev/vsensor0 ── read() / poll() / ioctl()
 ─────────────────────────────▲───────────────────────────────────────
 kernel                       │ wake_up
                     kfifo[64] of samples   (full → drop oldest, count overrun)
                              ▲ spinlock
   ALERT pin ──► threaded IRQ ─┤
                              │ mod_delayed_work
                     delayed_work (kworker, every period_ms)
                              │ i2c_smbus_read_word_swapped()
 ─────────────────────────────▼───────────────────────────────────────
 bus                 I2C adapter ──► TMP102 @ 0x48   (or i2c-stub in tests)
```

## What it shows

| Area | Detail |
|---|---|
| I2C client driver | `module_i2c_driver`, `of_match_table` + `i2c_device_id`, `i2c_check_functionality` |
| Register access | big-endian SMBus words (`_swapped`), 12-bit two's-complement decode with `sign_extend32` |
| Power management | chip sleeps (config `SD` bit) whenever nobody has the device open |
| Deferred work | I2C sleeps, so sampling runs in a `delayed_work`, not a timer |
| Interrupts | optional ALERT pin as a threaded IRQ that triggers an immediate sample |
| Char device | one misc device per chip, numbered with an IDA |
| Producer / consumer | kfifo + spinlock + wait queue; blocking and `O_NONBLOCK` reads; `poll` |
| Device lifetime | `kref`: the chip can be unbound while files are open; readers get `-ENODEV`, not a crash |
| ioctl ABI | shared uapi header, `_IOW`/`_IOR`, `compat_ptr_ioctl` |
| Testing | `i2c-stub` fake chip; lockdep + atomic-sleep checks in QEMU; CI on every push |

## Layout

| Path | What it is |
|---|---|
| `driver/vsensor.c` | the driver |
| `include/vsensor_ioctl.h` | ioctl numbers, sample and stats structs (kernel + user) |
| `tools/vsensor_cli.c` | user-space tool: `read`, `poll`, `period`, `stats`, `flush` |
| `scripts/test.sh` | end-to-end test against `i2c-stub` (run as root) |
| `scripts/qemu-test.sh` | same test inside a QEMU VM, no root needed |
| `dts/vtmp102-overlay.dts` | Raspberry Pi overlay: I2C1 @ 0x48, ALERT on GPIO17 |
| `.github/workflows/ci.yml` | build with `-Werror`, checkpatch, load + test + unload |

## Build and test (no hardware)

On Linux 6.3 or newer:

```bash
sudo apt install build-essential linux-headers-$(uname -r) i2c-tools
sudo apt install linux-modules-extra-$(uname -r)   # Ubuntu: provides i2c-stub
make            # driver/vsensor.ko + tools/vsensor_cli
make test       # sudo ./scripts/test.sh
```

What the test checks:

- probe finds the chip and puts it to sleep
- blocking read decodes 25.000 °C, and poll read decodes −10.500 °C after the register changes
- an out-of-range period is rejected with `EINVAL`
- the chip is awake while the device is open and asleep after the last close
- FIFO overflow drops the oldest samples and counts them; flush empties the FIFO
- unbinding the chip while a reader is blocked returns `ENODEV`, the device node goes away, and the module unloads
- no kernel warnings, lockdep reports or sleep-in-atomic bugs

Or, in a VM with a debug kernel (`CONFIG_I2C_STUB=m`, `CONFIG_PROVE_LOCKING=y`):

```bash
KDIR=~/linux ./scripts/qemu-test.sh
```

## Use it by hand with the fake chip

```bash
sudo modprobe i2c-stub chip_addr=0x48
BUS=$(i2cdetect -l | awk '/SMBus stub/ {sub("i2c-","",$1); print $1}')
sudo i2cset -y $BUS 0x48 0x01 0xa060 w     # config register (byte-swapped)
sudo i2cset -y $BUS 0x48 0x00 0x0019 w     # 25.0 C
sudo insmod driver/vsensor.ko
echo vtmp102 0x48 | sudo tee /sys/bus/i2c/devices/i2c-$BUS/new_device

./tools/vsensor_cli read 5
./tools/vsensor_cli period 100
./tools/vsensor_cli stats
```

```
seq=0      t=812.402118733  25.000 C
seq=1      t=812.652131904  25.000 C
```

## On a Raspberry Pi with a real TMP102

Wire VCC to 3.3 V, GND to GND, SDA to GPIO2, SCL to GPIO3 and ADD0 to GND
(address 0x48). ALERT to GPIO17 is optional.

```bash
dtc -@ -I dts -O dtb -o vtmp102.dtbo dts/vtmp102-overlay.dts
sudo cp vtmp102.dtbo /boot/firmware/overlays/
echo "dtoverlay=vtmp102" | sudo tee -a /boot/firmware/config.txt
make && sudo insmod driver/vsensor.ko && sudo reboot
./tools/vsensor_cli read 10        # warm the sensor with your finger
```

## Design notes

- **Why a workqueue, not a timer?** I2C transfers sleep. A timer callback
  runs in softirq context, where sleeping is a bug. A `delayed_work` runs in a
  kworker thread, so it can sleep.
- **Two locks with two jobs.** A mutex guards chip access, open count and
  lifetime (all in sleepable context). A spinlock guards only the FIFO and
  counters, so `read` and `poll` never wait behind a slow bus transfer.
- **Don't touch user memory under a spinlock.** Samples go into a stack
  buffer under the lock; `copy_to_user` (which can fault and sleep) happens
  after unlocking.
- **Hot-unplug safety.** `remove()` runs in this order: deregister the misc
  device (no new opens), set `gone` under the mutex, free the IRQ, cancel the
  work, wake readers, drop the probe reference. Each open file holds its own
  `kref`, so memory is freed only when the last user is done.
- **Why not hwmon or IIO?** In mainline, a TMP102 belongs in hwmon (and the
  `tmp102` driver already exists, which is why this one binds as `vtmp102`).
  A custom char device is used here to show the full file_operations path.
  Porting to IIO with a triggered buffer is a natural next step.

## Next steps

- IIO version with a triggered buffer, then compare it with this one
- threshold ioctls (`T_LOW`/`T_HIGH`) and interrupt (not comparator) mode for ALERT
- runtime PM (`pm_runtime_*`) instead of manual shutdown on open/close
- `mmap` ring buffer for zero-copy reads

## License

GPL-2.0
