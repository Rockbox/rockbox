# Rockbox virtual platform (RBVP)

RBVP is a QEMU machine for testing real, cross-compiled Rockbox firmware
without hardware. It has simple peripherals designed for this purpose, not
models of any real SoC, and it favours simplicity over speed and realism.

> **Provenance.** The QEMU side of RBVP was written with AI assistance. QEMU's
> policy (`docs/devel/code-provenance.rst`) does not accept such contributions,
> so it is **not proposed to QEMU**. It is kept on Rockbox's own QEMU mirror
> only so that anyone can build the emulator and run the `rbvp` Rockbox targets.

## Getting the QEMU side

The QEMU side lives on the `rbvp` branch of Rockbox's QEMU mirror, as a few
commits on top of one upstream QEMU commit:

| | |
|---|---|
| Repository | `git://git.rockbox.org/qemu`, branch **`rbvp`** |
| Based on | upstream QEMU `f29ccc287a6cfdd51d3a4fd17fbe9af3310a0ac5` (`v11.1.0-3637-gf29ccc287a`, 2026-11-03) |

```sh
git clone -b rbvp git://git.rockbox.org/qemu
cd qemu
```

The branch adds the machine and devices in `hw/rbvp/`, the three boards
(`hw/mips/rbvp.c`, `hw/arm/rbvp.c`, `hw/m68k/rbvp.c`), a few ColdFire CPU fixes
the target needs (`target/m68k/`), and bare-metal tests of the machine in
`tests/rbvp/` (see the README there). This README is the documentation for
the machine; the tests that run Rockbox on it are next to it, in this
directory (see Tests). Rockbox developers with a Gerrit account
can push to it at `ssh://<user>@gerrit.rockbox.org:29418/qemu`.

On the Rockbox side the targets are `rbvpmips` (MIPS32r2), `rbvparm` (ARMv5)
and `rbvpcf` (ColdFire). They were last checked against Rockbox master at
`c6593ee254`; the register map is `firmware/export/rbvp-regs.h`, an exact copy
of `include/hw/rbvp/rbvp-regs.h` on the `rbvp` branch (the smoke test checks that they
stay identical).

## Status

| Architecture | QEMU binary | Default CPU | State |
|---|---|---|---|
| MIPS32r2 little-endian | `qemu-system-mipsel` | `4KEc` | Working |
| ARMv5 little-endian | `qemu-system-arm` | `arm926` | Working |
| ColdFire | `qemu-system-m68k` | `m5208` | Working |

The peripherals in this directory are shared by every architecture. The boards
are `hw/mips/rbvp.c`, `hw/arm/rbvp.c` and `hw/m68k/rbvp.c`, and the Rockbox
targets are `rbvpmips`, `rbvparm` and `rbvpcf`. All three machines are called
`rbvp`.

## Quick start

You need a cross-compiler, `mipsel-elf-gcc`, `arm-elf-eabi-gcc` or
`m68k-elf-gcc`, plus
`libsdl2-dev` for a window, `dosfstools` and `mtools` for disk images. Rockbox's
`tools/rockboxdev.sh` builds the compilers, without root if you give it a
prefix:

```sh
RBDEV_PREFIX=$HOME/rockboxdev tools/rockboxdev.sh --target=a   # a: ARM, m: MIPS, m68k: x
export PATH=$HOME/rockboxdev/bin:$PATH
```

Build QEMU, in the `rbvp` checkout from above:

```sh
mkdir -p build && cd build
../configure --target-list=mipsel-softmmu,arm-softmmu,m68k-softmmu --enable-sdl
ninja qemu-system-mipsel qemu-system-arm qemu-system-m68k
```

Build Rockbox from an empty directory, using a Rockbox tree that contains the
RBVP targets (this one). Use `--target=rbvparm` for ARM and `--target=rbvpcf`
for ColdFire:

```sh
/path/to/rockbox/tools/configure --target=rbvpmips --type=n --ram=64
make -j4
make zip
```

Create a disk and run, with `qemu-system-arm` or `qemu-system-m68k` for the
other architectures:

```sh
/path/to/rockbox/utils/qemu-rbvp/mkdisk.sh disk.img 256 /path/to/build/rockbox.zip music/

build/qemu-system-mipsel -M rbvp -m 64M \
    -kernel /path/to/build/rockbox.elf \
    -drive format=raw,file=disk.img \
    -audiodev sdl,id=a -machine audiodev=a \
    -display sdl -serial stdio
```

## Command line

| Option | Meaning |
|---|---|
| `-kernel FILE` | ELF to run. There is no boot ROM, so without this nothing runs. |
| `-m SIZE` | RAM, default 64M, maximum 256M. |
| `-cpu MODEL` | CPU model. MIPS: default `4KEc`, `24Kc` also tested. ARM: `arm926`. ColdFire: `m5208`. |
| `-drive format=raw,file=FILE` | Disk image. No `if=` is needed. |
| `-audiodev ...,id=a -machine audiodev=a` | Audio output: `sdl`, `wav,path=out.wav` or `none`. |
| `-display sdl`, `-display none` | Window, or headless. |
| `-serial stdio`, `-serial file:log` | Where the debug UART goes. |
| `-M rbvp,lcd-width=W,lcd-height=H,lcd-format=F` | LCD size, 1 to 4096 per side, and format. |
| `-M rbvp,radio-stations=FILE` | FM stations, instead of the built-in ones. See [RADIO](#radio-fm-tuner). |
| `-global rbvp-sys.panic-exit=on` | Exit with code 1 when firmware panics. |
| `-global rbvp-battery.voltage-mv=MV` | Starting battery voltage, default 3900. |
| `-global rbvp-battery.charger=on` | Start with a charger connected. |
| `-M rbvp,usbip=ID` | Export the USB device over USB/IP on the socket chardev `ID`. See [USB](#usb-device-controller-and-usbip). |
| `-global rbvp-usb.vbus=on` | Start with the USB cable plugged in. |
| `-global rbvp-usb.high-speed=off` | Connect at full speed instead of high speed. |
| `-rtc base=2026-01-01T00:00:00,clock=vm` | Start the clock at a fixed time and run it on the virtual clock, for repeatable runs. See [RTC](#rtc-real-time-clock). |

`-M rbvp,help` lists the machine options.

### Exit codes

| Code | Cause |
|---|---|
| 0 | Firmware wrote `SYS_POWEROFF`, for example after a long press of POWER |
| 1 | Firmware panicked with `panic-exit=on`, or QEMU rejected its options |
| N | Firmware wrote N to `SYS_EXIT` |

Without `panic-exit=on`, a panic leaves QEMU running with the panic screen up.
The message always goes to the UART as `*PANIC* ...`.

### Keys

The same keys work from the keyboard while the window has focus, and from QMP.

| Key | Press | QMP name | Register bit |
|---|---|---|---|
| Left | Left arrow | `left` | 0 |
| Right | Right arrow | `right` | 1 |
| Up | Up arrow | `up` | 2 |
| Down | Down arrow | `down` | 3 |
| Select | Enter | `ret` | 4 |
| Volume down | Page Down | `pgdn` | 5 |
| Volume up | Page Up | `pgup` | 6 |
| Power | P | `p` | 7 |
| Lock | L | `l` | 8 |

Lock acts as a switch, so each press toggles it. Host auto-repeat is ignored.

On the FM Radio screen:

| Key | Action |
|---|---|
| Left, Right | Step down or up. Hold to seek to the next station |
| Up | Pause or resume |
| Down | Switch between scan and preset mode |
| Select | Presets. Hold for the radio menu |
| Volume down, Volume up | Volume |
| Power | Leave the screen, with the radio still playing |

### Running headless

Add `-display none -qmp unix:qmp.sock,server=on,wait=off`, then:

| QMP command | Use |
|---|---|
| `screendump` | Save the screen to a PPM file |
| `send-key` | Press and release a key, with `hold-time` in ms for a long press |
| `input-send-event` | Send a press or a release separately |
| `human-monitor-command` | For example `xp /1wx 0x10003000` reads the key state |
| `qom-set` | Change the battery, for example `{"path": "/machine/battery", "property": "voltage-mv", "value": 3500}`, or plug USB in with `{"path": "/machine/udc", "property": "vbus", "value": true}` |

`screendump` pads each row to 4 bytes, so the PPM is malformed at widths that
are not a multiple of 4. `read_ppm` in the QEMU tree's `tests/rbvp/rbvp_vm.py`
handles this.

## Rockbox builds

**RAM size, LCD size and LCD format are fixed when Rockbox is built**, and the
machine must match. To use another size, rebuild with matching options:

```sh
tools/configure --target=rbvpmips --type=n --ram=64 \
    --lcdwidth=128 --lcdheight=64 --lcdformat=mono

qemu-system-mipsel -M rbvp,lcd-width=128,lcd-height=64,lcd-format=mono ...
```

| QEMU `lcd-format` | Rockbox `--lcdformat` | Depth | Tested at |
|---|---|---|---|
| `rgb565` (default) | `rgb565` | 16 | 320x240 (default), 240x320 |
| `rgb565-swapped` | `rgb565swapped` | 16 | 320x240 |
| `rgb888` | `rgb888` | 24 | 320x240 |
| `xrgb8888` | `xrgb8888` | 32 | 320x240, 480x272 |
| `mono` | `mono` | 1 | 128x64 |
| `grey-vertical` | `greyvertical` | 2 | 160x128 |
| `grey-horizontal` | `greyhorizontal` | 2 | 160x128 |
| `grey-interleaved` | `greyinterleaved` | 2 | 128x96 |

On a mismatch, the firmware stops with a panic on the UART:

```
*PANIC* LCD is 240x320 format 0, this build needs 320x240 format 0
```

More RAM than the build expects is fine, but it goes unused. Less RAM panics.

Builds with little RAM are configured like real players of that size. With
`--ram=8` or less the plugin and codec buffers are 512 KiB, so `doom` and the
`duke3d` overlay do not fit and `make zip` stops at them. With `--ram=4` there
is no `utf8proc`, as on 4 MiB players such as the iriver E150, which keeps its
tuner as these builds do.

After a change that moves the memory layout, run `make clean`. Rockbox's
makefiles do not regenerate the plugin and codec linker scripts when the layout
changes, so the old ones would link plugins for the wrong address.
QEMU accepts sizes that Rockbox may not build for, because plugins and themes
only cover common screen sizes.

The target's drivers are in `firmware/drivers/rbvp/`, shared across
architectures, and `firmware/target/mips/rbvp/`. The keypad reuses
`AGPTEK_ROCKER_PAD`, and storage appears as `STORAGE_NAND` with no translation
layer. The tuner is a type of its own, `RBVP_TUNER`, and the codec driver
`HAVE_RBVP_CODEC` replaces the dummy codec, adding radio volume and input
routing. USB is `USBOTG_RBVP`, with the pid.codes test ID `1209:0001`.

## Hardware reference

All registers are 32 bits wide, accessed as aligned words, in the guest's byte
order. Addresses are physical. On MIPS, add `0xA0000000` to reach them through
KSEG1. `include/hw/rbvp/rbvp-regs.h` is the definitive map, and Rockbox keeps an
identical copy in `firmware/export/rbvp-regs.h`.

In the tables, "W1C" means a read returns the bits and writing 1 clears them.

### Memory map

| Address | Size | Block |
|---|---|---|
| `0x0000_0000` | `-m`, up to 256 MiB | RAM on MIPS. Nothing on ARM or ColdFire |
| `0x1000_0000` | 4 KiB | SYS |
| `0x1000_1000` | 4 KiB | INTC |
| `0x1000_2000` | 4 KiB | TIMER |
| `0x1000_3000` | 4 KiB | KEYS |
| `0x1000_4000` | 4 KiB | LCD |
| `0x1000_5000` | 4 KiB | DMA |
| `0x1000_6000` | 4 KiB | STORAGE registers |
| `0x1000_7000` | 4 KiB | AUDIO |
| `0x1000_8000` | 4 KiB | RADIO |
| `0x1000_9000` | 4 KiB | BATTERY |
| `0x1000_A000` | 4 KiB | USB |
| `0x1000_B000` | 4 KiB | RTC |
| `0x1000_C000` | 4 KiB | BACKLIGHT |
| `0x1010_0000` | 64 KiB | STORAGE window |
| `0x2000_0000` | `-m`, up to 256 MiB | RAM on ARM and ColdFire |
| `0xFFFF_0000` | 4 KiB | Exception vectors on ARM, RAM |

### Interrupts

| Source | Device |
|---|---|
| 0, 1 | Timer channels 0, 1 |
| 2 | Keys |
| 3 | Storage |
| 4, 5 | DMA channels 0, 1 |
| 6 | Audio |
| 7 | UART receive |
| 8 | USB |

### MIPS specifics

- The interrupt controller drives hardware interrupt 0, which is `Cause.IP2`.
- QEMU loads the ELF and starts at its entry point with `Status.ERL` clear.
  `Status.BEV` is still set, so firmware must clear it before taking exceptions.
- The board sets `Config7.WII` on every CPU model, so `WAIT` wakes on a pending
  interrupt even with interrupts disabled. Rockbox's `core_sleep` relies on this.
- Follow every write to `Status` with `EHB`. If `MTC0 Status` lands in a branch
  delay slot, QEMU does not check for a pending interrupt there.
- Caches are not modelled, and `CACHE` instructions have no effect.

### ARM specifics

- The interrupt controller drives IRQ. FIQ is not connected.
- Nothing answers at address 0, so a null pointer access takes a data abort, or
  a prefetch abort for a jump. RAM starts at `0x2000_0000` instead.
- The CPU uses high vectors at `0xFFFF_0000`, as if its `VINITHI` pin were tied
  high. That page is RAM, and firmware copies its vectors there. The vectors must
  not use relative branches, so Rockbox's use `ldr pc, =handler`.
- QEMU loads the ELF and starts at its entry point, in SVC mode with IRQ and FIQ
  masked.
- Rockbox leaves the MMU off, which also leaves the ARM926 data cache off.
  Addresses are physical, and the registers need no offset.
- `WFI` (`mcr p15, 0, rN, c7, c0, 4`) wakes on a pending interrupt even while
  IRQ is masked, as on hardware.
- Rockbox builds for `arm926ej-s` and uses ARMv5TE instructions, so it needs an
  ARMv5 CPU. An ARMv4 CPU such as `ti925t` would need a build for ARMv4.
- A CPU exception, such as a data abort, shows on the screen. The UART only says
  `*PANIC* unhandled exception, see the screen`.

### SYS: identification, debug UART, power

| Offset | Name | Access | Description |
|---|---|---|---|
| `0x00` | `ID` | R | `0x52425650`, "RBVP" |
| `0x04` | `VERSION` | R | 1 |
| `0x08` | `RAM_SIZE` | R | RAM in bytes |
| `0x0c` | `POWEROFF` | W | Any value exits QEMU with code 0 |
| `0x10` | `RESET` | W | Any value resets the machine |
| `0x14` | `EXIT` | W | Exits QEMU with this code |
| `0x18` | `UART_DATA` | R/W | Write transmits a byte, read receives one |
| `0x1c` | `UART_STATUS` | R | Bit 0: a received byte is waiting |
| `0x20` | `UART_CTRL` | R/W | Bit 0: interrupt while a byte is waiting |
| `0x24` | `PANIC` | W | Exits with code 1 if `panic-exit=on`, otherwise ignored |

Transmit never blocks, so there is no transmit-ready flag.

### INTC: interrupt controller

Sources are level-triggered and stay pending until their device clears them, so
there is nothing to acknowledge here. The output is the OR of the pending,
enabled sources.

| Offset | Name | Access | Description |
|---|---|---|---|
| `0x00` | `PENDING` | R | Current level of each source |
| `0x04` | `ENABLE` | R/W | Bitmask of enabled sources |
| `0x08` | `CLAIM` | R | Lowest pending enabled source, or `0xFFFFFFFF` if none |

### TIMER

Two down-counters and a free-running counter, all at 1 MHz of QEMU's virtual
clock.

| Offset | Name | Access | Description |
|---|---|---|---|
| `0x00` | `COUNTER` | R | Microseconds since reset, wraps at 32 bits |

Channel `n` starts at `0x10 + n * 0x10`:

| Offset | Name | Access | Description |
|---|---|---|---|
| `0x00` | `LOAD` | R/W | Period in microseconds, used when `CTRL` is written |
| `0x04` | `VALUE` | R | Current count |
| `0x08` | `CTRL` | R/W | Bit 0: enable. Bit 1: periodic, otherwise one-shot. Bit 2: interrupt enable |
| `0x0c` | `STATUS` | W1C | Bit 0: expired |

A channel with `LOAD` at 0 does not run. A one-shot clears its enable bit when
it expires.

### KEYS

| Offset | Name | Access | Description |
|---|---|---|---|
| `0x00` | `STATE` | R | Bit set while pressed. Bit 8 is set while locked |
| `0x04` | `CHANGED` | W1C | Bit set when a key changes. Lock sets it on each toggle |
| `0x08` | `CTRL` | R/W | Bit 0: interrupt while `CHANGED` is non-zero |

See [Keys](#keys) for the bit numbers. Lock keeps its position over a reset, as a
physical switch would. Rockbox polls `STATE` from its tick, so it does not use
the interrupt.

### LCD

The device scans out from guest memory, and rows have no padding. Rockbox draws
to its own buffer and copies finished frames to the scanout buffer.

| Offset | Name | Access | Description |
|---|---|---|---|
| `0x00` | `WIDTH` | R | Pixels |
| `0x04` | `HEIGHT` | R | Pixels |
| `0x08` | `FB_ADDR` | R/W | Physical address of the framebuffer |
| `0x0c` | `CTRL` | R/W | Bit 0: enable |
| `0x10` | `FORMAT` | R | Format number, below |

| Number | Format | Layout |
|---|---|---|
| 0 | RGB565 | 16 bits per pixel, guest byte order |
| 1 | RGB565 swapped | 16 bits per pixel, opposite byte order |
| 2 | RGB888 | Bytes in memory: B, G, R |
| 3 | XRGB8888 | Bytes in memory: B, G, R, unused |
| 4 | Mono | 1 byte per column per 8 rows, bit 0 at the top. Set means black |
| 5 | Grey vertical | 1 byte per column per 4 rows, bits 1:0 at the top |
| 6 | Grey horizontal | 1 byte per 4 columns, bits 7:6 at the left |
| 7 | Grey interleaved | 16 bits per column per 8 rows, guest byte order |

Greyscale levels run from 0 (white, 255) through 1 (170) and 2 (85) to 3 (black,
0). In grey interleaved, bit `n` of each byte belongs to row `n`: the low byte
holds bit 0 of the level, and the high byte holds bit 1.

While disabled, the device shows a framebuffer of zeros, which is black in colour
formats and white in mono and greyscale. Screens with bright pixels on a dark
background, like the Sansa Clip's, are not modelled.

### DMA

Two memory-to-memory channels. Both addresses always increment, and either can
point anywhere on the bus, including the storage window. A copy runs after the
write that starts it returns, from a QEMU bottom half.

Channel `n` starts at `n * 0x20`:

| Offset | Name | Access | Description |
|---|---|---|---|
| `0x00` | `SRC` | R/W | Physical source address |
| `0x04` | `DST` | R/W | Physical destination address |
| `0x08` | `LEN` | R/W | Bytes |
| `0x0c` | `CTRL` | R/W | Bit 0: start, reads as 0. Bit 1: interrupt enable |
| `0x10` | `STATUS` | R, W1C | Bit 0: done. Bit 1: bus error. Bit 2: busy, read-only |

Starting a busy channel does nothing. The interrupt stays raised while done or
error is set and the interrupt is enabled.

### STORAGE

A linear array of 512-byte sectors, with no card or flash protocol. A command
moves up to 128 sectors between the disk and the start of the 64 KiB window at
`0x1010_0000`, which behaves like RAM. To read, issue the command and then copy
from the window. To write, fill the window and then issue the command.

| Offset | Name | Access | Description |
|---|---|---|---|
| `0x00` | `LBA` | R/W | First sector |
| `0x04` | `COUNT` | R/W | Sectors, 1 to 128 |
| `0x08` | `CMD` | W | 1: read to window. 2: write from window. 3: flush |
| `0x0c` | `STATUS` | W1C | Bit 0: done. Bit 1: error |
| `0x10` | `CAPACITY` | R | Sectors, 0 if there is no disk |
| `0x14` | `CTRL` | R/W | Bit 0: interrupt while `STATUS` is non-zero |

Commands finish before the write to `CMD` returns, so there is no busy flag.
A bad range, or no disk, sets the error bit. Rockbox checks `STATUS` straight
after each command and moves the data with DMA channel 0.

### AUDIO

Plays S16 stereo in guest byte order, reading buffers directly from guest memory
into a 16 KiB FIFO.

| Offset | Name | Access | Description |
|---|---|---|---|
| `0x00` | `BUF_ADDR` | R/W | Physical address of the buffer |
| `0x04` | `BUF_LEN` | R/W | Bytes. Writing this while enabled starts the buffer |
| `0x08` | `RATE` | R/W | Hz, default 44100. Applies from the next buffer |
| `0x0c` | `CTRL` | R/W | Bit 0: enable. Bit 1: interrupt enable |
| `0x10` | `STATUS` | R, W1C | Bit 0: done. Bit 1: taking a buffer, read-only |

Done means the FIFO has taken the whole buffer, not that it has finished playing,
so the next buffer should follow straight away. Samples already in the FIFO keep
playing after enable is cleared. Changing the rate discards them.

Rockbox builds for this target output 44.1 kHz only.

### RADIO: FM tuner

A tuner with a fixed set of stations. Like the analogue path on a real player,
its audio goes to the host through its own QEMU voice and never passes through
guest memory, so QEMU mixes it with the AUDIO device's output. It plays while
power and output are set, mute is clear, and a station is tuned.

| Offset | Name | Access | Description |
|---|---|---|---|
| `0x00` | `CTRL` | R/W | Bit 0: power. Bit 1: mute. Bit 2: force mono. Bit 3: route audio to the output |
| `0x04` | `FREQ` | R/W | Hz. Writing it tunes |
| `0x08` | `STATUS` | R | Bit 0: tuned. Bit 1: stereo. Bit 2: RDS available |
| `0x0c` | `RSSI` | R | 60 on a station, 10 between stations, 0 while powered off |
| `0x10` | `VOLUME` | R/W | Centibels, 0 is full scale. -740 or lower is silent. Positive values are ignored |
| `0x100 + 4 * i` | `NAME` | R | RDS station name, one character per register, 8 characters |
| `0x200 + 4 * i` | `TEXT` | R | RDS radio text, one character per register, 64 characters |

A station is tuned within 25 kHz of its frequency. `STATUS` reads 0 while powered
off. The RDS registers read 0 unless the tuned station has RDS.

Without a station file, these stations exist:

| Frequency | RDS name | Audio |
|---|---|---|
| 89.1 MHz | RBVP 1 | 440 Hz left, 880 Hz right |
| 95.5 MHz | RBVP 2 | 1 kHz mono |
| 99.5 MHz | RBVP 3 | 330 Hz left, 660 Hz right |
| 103.7 MHz | none | 523 Hz mono |

They are on odd tenths of a MHz, so every Rockbox region can tune them.

A station file has one station per line, as `MHz;name;text;source`. The source
is `tone:LEFT_HZ[:RIGHT_HZ]`, or the path of a 16-bit PCM WAV file, mono or
stereo, at any rate, which plays in a loop. An empty name means the station
has no RDS. Lines starting with `#` are ignored.

```
# MHz;name;text;source
90.0;JAZZ;Late night jazz;/home/me/jazz.wav
100.2;;;tone:250
```

Rockbox reads the station name and text when it tunes, and pushes them to its
RDS layer already decoded. It forgets RDS that is not renewed within 10 seconds,
so, like a station repeating its RDS, the driver pushes it again every second. The radio cannot be recorded, because its audio does
not pass through the guest.

### BATTERY

A battery voltage and a charger, both set by the host. Nothing changes on its
own, so a battery never drains or charges by itself and tests stay repeatable.

| Offset | Name | Access | Description |
|---|---|---|---|
| `0x00` | `VOLTAGE` | R | Millivolts |
| `0x04` | `STATUS` | R | Bit 0: charger connected. Bit 1: charging |

Charging is set while a charger is connected and the voltage is below 4150 mV.

The device has two properties, `voltage-mv`, up to 5000, and `charger`. Set them
with `-global rbvp-battery.NAME=VALUE` at start, or with `qom-set` on
`/machine/battery` while running.

Rockbox treats it as a single lithium cell. It works out the percentage from the
voltage, shows a plug on the status bar while a charger is connected, and
estimates the time left from a typical draw of 30 mA. It shuts down below
3400 mV, but because it averages battery readings, that takes about two minutes
after the voltage drops.

| Voltage | Discharging | Charging |
|---|---|---|
| 3400 mV | 0% | |
| 3500 mV | | 0% |
| 3720 mV | 50% | |
| 3830 mV | 70% | 50% |
| 4150 mV | 100% | 100% |

### BACKLIGHT

On or off. While it is off the LCD shows black, whatever the pixel format and
the framebuffer hold. It is on after reset, so firmware that does not use it
still shows its screen. There is no brightness control.

| Offset | Name | Access | Description |
|---|---|---|---|
| `0x00` | `CTRL` | R/W | Bit 0: on |

The device has a property `on`, read or set with `qom-get` or `qom-set` on
`/machine/backlight` while running. Setting it acts as the firmware writing
`CTRL`. Rockbox turns the backlight off after the backlight timeout in its
settings, and on again at a key press.

### RTC: real-time clock

A count of seconds since 1970-01-01 00:00:00 UTC, unsigned, so it lasts until
2106.

| Offset | Name | Access | Description |
|---|---|---|---|
| `0x00` | `TIME` | R/W | Seconds |

It follows QEMU's `-rtc` option: by default it starts at the host time and runs
with the host clock. `-rtc base=2026-01-01T00:00:00,clock=vm` starts it at a
fixed time and runs it on the virtual clock, so with `-icount` a run is
repeatable. A written time keeps running from the value written and, as with a
battery-backed clock, survives a machine reset, but not a restart of QEMU.

Rockbox has no time zones, so it shows UTC until the time is set in its
settings.

### USB: device controller and USB/IP

Firmware is the USB device. QEMU exports it over USB/IP, as one device with bus
ID `1-1`, so a Linux host can attach it with `vhci-hcd`. Nothing of QEMU's own
USB emulation is involved.

```sh
qemu-system-mipsel -M rbvp,usbip=usbip ... \
    -chardev socket,id=usbip,host=127.0.0.1,port=3240,server=on,wait=off \
    -qmp unix:qmp.sock,server=on,wait=off
# plug the cable in: qom-set /machine/udc vbus true
usbip list -r 127.0.0.1                     # no root needed
sudo modprobe vhci-hcd
sudo usbip attach -r 127.0.0.1 -b 1-1       # then mount it, as any USB disk
sudo usbip detach -p 0
```

Rockbox enters USB mode when VBUS appears, and offers mass storage and HID. The
device is listed only once the firmware connects with VBUS present. One host can
have the device at a time, and only one connection is served at a time, so a
`usbip list` must finish before an attach.

`vhci-hcd` never sends SET_ADDRESS, and listing a device needs its descriptors.
So when firmware sets CONNECT with VBUS present, QEMU enumerates the device
itself, as a host would: bus reset, device descriptor, SET_ADDRESS 2 and the
configuration descriptor, starting again after a timeout. When a host lets go
by closing the connection, or QEMU drops it after a request it cannot follow,
QEMU resets the bus and enumerates again, so the next host finds an
unconfigured device.

| Offset | Name | Access | Meaning |
|---|---|---|---|
| `0x00` | CTRL | RW | Bit 0 CONNECT, the pull-up. Bit 1 IRQEN |
| `0x04` | STATUS | RO | Bit 0 VBUS. Bit 1 high speed. Bit 2 a host has the device |
| `0x08` | INT | W1C | Bit 0 bus reset, bit 1 SETUP, bit 2 VBUS changed |
| `0x0C` | INTEN | RW | Which INT bits interrupt |
| `0x10` | EPINT | W1C | Bit n: an IN transfer on EP n ended. Bit 16+n: OUT |
| `0x14` | EPINTEN | RW | Which EPINT bits interrupt |
| `0x18` | SETUP_ADDR | RW | Where each 8-byte SETUP packet is written |
| `0x1C` | ADDRESS | RW | Device address, for information only |
| `0x100 + n*0x20` | EP n OUT | | ADDR, LEN, CTRL, ACTUAL at +0, +4, +8, +0xC |
| `0x110 + n*0x20` | EP n IN | | The same, for IN |

There are 4 endpoints, each with both directions, and EP0 is control. In an
endpoint's CTRL, bit 0 ARM starts a transfer and clears when it ends, and
writing 0 cancels it. Bit 1 is STALL, bits 5-4 the transfer type and bits 26-16
the maximum packet size, where 0 means 64 on EP0 and 512 (high speed) or 64
(full speed) on the others. ACTUAL is the byte count of the last transfer.

Data moves between guest memory and the host's requests packet by packet, as on
a real bus:

- An IN transfer of LEN bytes sends LEN / max packet packets, rounded up, or one
  empty packet if LEN is 0. A host request ends when it is full or a short
  packet arrives, so firmware must send an empty packet where USB needs one.
- An OUT transfer ends when LEN bytes have arrived, or a short packet has.
- EP0 runs SETUP, data and status stages. SETUP raises INT bit 1, and firmware
  ends a request with a status packet: an empty IN transfer, or an empty OUT
  one after IN data. A stall in either direction fails the request, and the
  next SETUP clears it. One leniency: the end of a control IN transfer ends the
  data stage even on a packet boundary.
- As in a real controller, a SETUP flushes EP0, and EP0 NAKs until firmware
  clears INT bit 1. Clearing it also drops whatever was armed on EP0 since the
  SETUP arrived, so firmware arms its reply after acknowledging the SETUP. A
  host may abandon a control request (USB/IP CMD_UNLINK, as Windows sends on a
  timeout); a transfer still armed for it never answers the next one.

ColdFire Rockbox builds have no USB, because Rockbox's USB stack does no
byte-order conversion. The controller itself works there, as the QEMU tree's
`tests/rbvp/usbdev.c` shows.

### ColdFire specifics

- The CPU is big-endian, so the registers are too, and LCD pixels are in the
  CPU's byte order.
- The interrupt controller raises an autovectored level 3 interrupt, vector 27.
  Rockbox masks interrupts at level 5 and above, so the level must be 5 or less.
- QEMU loads the ELF and starts at its entry point in supervisor mode with
  interrupts masked. There is no reset vector fetch: firmware sets `VBR` to its
  own table.
- Nothing answers at address 0, so a null pointer access takes an access error,
  vector 2. An access error while the CPU is stacking another exception halts
  the CPU, as a double fault does on hardware, and QEMU logs the address with
  `-d guest_errors`.
- The default CPU is `m5208`, which QEMU models with the EMAC unit Rockbox's
  codecs and DSP use. There is no IRAM, so Rockbox puts its IRAM sections in RAM.
- QEMU's EMAC needed several fixes on this branch, all marked
  `RBVP local change` in `target/m68k/`:
  - In integer mode, MACSR S/U set means unsigned, as Motorola defines it.
    QEMU had it the other way round.
  - Fractional products are signed, shifted left one bit before the scale
    factor, and rounded as the hardware does. Signed integer products use an
    arithmetic shift for `>>`.
  - `MSAC` takes its subtract bit from the extension word, and the
    multiply-with-load form takes a data register `Rx` from the extension word.
  - Moving a signed accumulator to a register saturates and rounds correctly,
    in both modes.
  - Multiply-with-load applies `MASK` only when the instruction asks, and dual
    accumulate is decoded from the right bits.
  - Reset sets the upper half of `MASK`, which always reads as ones.

  `emac.c` and `emacmath.c` in the QEMU tree's `tests/rbvp/` check these.
  Most codecs now decode within one LSB of MIPS, and lossless ones bit for
  bit; see Limitations.

## Tests

There are two sets of tests:

- **The machine itself**, with bare-metal programs and no Rockbox: LCD,
  radio, RTC, USB controller, interrupts, faults and the ColdFire EMAC. They
  are in the QEMU tree, in `tests/rbvp/`, which has its own README.
- **Rockbox on the machine**, in this directory:

| File | Purpose |
|---|---|
| `smoke.py` | Runs a Rockbox build unattended, end to end |
| `usb_torture.py` | Drives Rockbox's USB stack as a demanding host, Windows-like, would |
| `usb_kernel.py` | Part of `usb_torture.py --kernel`: the same device through Linux's `vhci-hcd` |
| `setup-usbip-perms.sh` | One-time root setup so that `--kernel` runs without sudo |
| `mkdisk.sh` | Creates a FAT32 disk image, optionally with a build's `rockbox.zip` |
| `qemu_tree.py` | Finds the QEMU tree the tests run against |

The tests here use the QEMU binaries in a built `rbvp` checkout (see Getting
the QEMU side) and the helpers in its `tests/rbvp/` (`rbvp_vm.py` runs a
machine, `usbip.py` is the USB/IP host). Give its top directory with
`--qemu DIR`, or once in the environment:

```sh
export RBVP_QEMU=/path/to/qemu
```

### Smoke test

After `make zip` in the Rockbox build directory:

```sh
python3 utils/qemu-rbvp/smoke.py /path/to/build
python3 utils/qemu-rbvp/smoke.py /path/to/build --cpu 24Kc
python3 utils/qemu-rbvp/smoke.py /path/to/arm-build --arch arm
python3 utils/qemu-rbvp/smoke.py /path/to/cf-build --arch coldfire
python3 utils/qemu-rbvp/smoke.py /path/to/build \
    --machine-opts lcd-width=128,lcd-height=64,lcd-format=mono
```

Its exit code is the number of failures, and `--keep DIR` saves its screenshots
and audio. `--slow` ends the run with a flat battery instead of the POWER key,
which takes about two more minutes. It checks:

- the register header is identical in both trees
- too little RAM and an LCD mismatch each stop with a clear panic
- Rockbox boots to a stable screen and responds to keys, including LOCK
- a plugin loads from disk, runs and exits
- FM Radio autoscan tunes 89.1 MHz, keeps showing its RDS, and plays in stereo
- connecting a charger shows on the status bar
- with USB plugged in, a host finds mass storage, reads the disk and writes a
  sector outside the filesystem, Rockbox shows its USB screen, and unplugging
  returns to the menu
- audio plays in real time and matches the source file exactly
- a long press of POWER exits with code 0, with no panic in the log
- the filesystem passes `fsck.vfat` afterwards

Run it on an otherwise idle machine, because heavy load can fail the real-time
audio check. It also compares screens only with each other, so look at the saved
screenshots when changing LCD code.

### USB torture test

`usb_torture.py` runs a build with the USB stack (MIPS or ARM; `make zip`
first) and drives it as a host would, over USB/IP with no root needed. The
host side imitates what Windows does through usbip-win2: 64-byte device
descriptor reads, `0xEE` strings, HID and mass storage requests queued
together, an interrupt IN always pending, requests cancelled on timeouts, and
bulk-only reset recovery. It then goes further with malformed traffic.

```sh
python3 utils/qemu-rbvp/usb_torture.py /path/to/build             # --arch arm
python3 utils/qemu-rbvp/usb_torture.py /path/to/build --seed 7 --iterations 2000
python3 utils/qemu-rbvp/usb_torture.py --list                     # the cases
python3 utils/qemu-rbvp/usb_torture.py /path/to/build --only hid,bulk --keep /tmp/t
```

The cases cover enumeration, standard requests, every `wLength`, cancelled
control requests, concurrent requests, bulk transfers queued and cancelled,
the bulk-only transport data cases and bad CBWs, the SCSI commands Windows
sends, reconnects, malformed USB/IP input, VBUS changes, HID key reports in
every keypad mode (it presses the keys) and a seeded random soak. Data written
goes to a scratch area in front of the partition and is checked byte for byte
against a copy, and against the disk image.

Each line is PASS, WARN or FAIL. FAIL means the device broke: it hung,
crashed, corrupted data or needed a power cycle. WARN is a deviation from USB
2.0 or the bulk-only transport that a strict host may not forgive. After every
case a health check connects as a new host and reads back the data; if the
device is broken the machine restarts, so one bug does not hide the next. The
exit code is the number of FAILs. `--keep DIR` keeps, for each failing case,
a trace of every USB/IP message, the UART log and a screenshot.

`--kernel` adds runs through the real Linux host stack: attach and detach
cycles, direct I/O on the block device checked against known data, parallel
readers, and a detach during I/O, with the kernel log scanned for USB errors.
It needs `vhci-hcd` and permission to use it, set up once as root:

```sh
sudo utils/qemu-rbvp/setup-usbip-perms.sh          # --remove undoes it
```

This loads `vhci-hcd` at boot, creates the group `usbip` with you in it (log in
again), lets that group attach devices through vhci-hcd's sysfs files, and
gives it the Rockbox disk and HID nodes while keeping the desktop from
mounting them. After that, `--kernel` runs without sudo.

## Limitations

- **Caches:** not modelled, so missing cache maintenance will not show up here.
- **Timing:** instruction timing is not realistic, so this says nothing about
  real-time performance on a real device.
- **SoC drivers:** the real Ingenic, PortalPlayer and similar driver code is not
  exercised, only the drivers written for this platform.
- **No backlight brightness or recording.** This includes recording from the
  radio.
- **USB:** no isochronous transfers, so no USB audio, and a USB/IP host only
  on Linux. The USB charging current is not modelled.
- **WAV output skips silence:** QEMU's WAV backend writes nothing while no voice
  is active, so a paused radio leaves no gap in the file.
- **Grey library flicker:** it makes intermediate shades by switching pixels
  rapidly between black and white, so screenshots show dither and the window may
  flicker.

Not yet exercised by any test:

- timer channel 1, UART receive and DMA channel 1
- the keys and storage interrupts, because Rockbox polls those devices
- `SYS_RESET`
- `lcd_blit_mono` in the Rockbox driver
- saving a changed setting to `config.cfg`
- decoding correctness for most codecs. On ColdFire, 16 test files were
  compared with MIPS output: FLAC, APE, TTA and WavPack match bit for bit, and
  MP3, Vorbis, AAC, WMA, WMA Pro, MPC, Opus, Cook, AC3 and MP2 within 1 to 3
  LSB. ATRAC3 differs by up to 102, probably from its lower-precision ColdFire
  code. HE-AAC on ColdFire plays at twice the level: `sbr_qmf.c`'s ColdFire
  synthesis loop leaves out the `FAAD_SYNTHESIS_SCALE` shift that the C and ARM
  versions apply. This looks like a Rockbox bug, not an emulation one.
