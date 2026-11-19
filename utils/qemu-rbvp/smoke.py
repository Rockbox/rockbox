#!/usr/bin/env python3
"""RBVP end-to-end smoke test: runs a Rockbox build headless and unattended.

usage: smoke.py ROCKBOX_BUILD_DIR [--qemu QEMU_DIR] [--arch mips] [--keep DIR]

Each check prints PASS or FAIL. The exit code is the number of failures.
"""
import argparse
import filecmp
import hashlib
import math
import os
import shutil
import struct
import subprocess
import sys
import tempfile
import time
import wave

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
import qemu_tree  # noqa: E402  (puts the QEMU tree's helpers on sys.path)
import usbip  # noqa: E402
from rbvp_vm import RBVP  # noqa: E402

SECOND_FRAMES = 44100
TONE_FRAMES = 3 * SECOND_FRAMES
# Main menu: Files, Database, Resume, Settings, [FM Radio,] Playlists, Plugins
MENU_RADIO_POS = 4
RADIO_BASE = 0x10008000
# The disk image's partition starts here; the sectors before it are unused.
PARTITION_LBA = 2048
USB_SCRATCH_LBA = 2000
BOOT_TIMEOUT = 60


class Checks:
    def __init__(self):
        self.failures = 0

    def check(self, name, ok, detail=''):
        print('%s  %s%s' % ('PASS' if ok else 'FAIL', name,
                            ' (%s)' % detail if detail else ''), flush=True)
        if not ok:
            self.failures += 1
        return ok


def make_tone(path):
    """Write a stereo tone with a different frequency in each channel."""
    with wave.open(path, 'wb') as w:
        w.setnchannels(2)
        w.setsampwidth(2)
        w.setframerate(SECOND_FRAMES)
        w.writeframes(b''.join(struct.pack(
            '<hh',
            int(20000 * math.sin(2 * math.pi * 440 * i / SECOND_FRAMES)),
            int(20000 * math.sin(2 * math.pi * 1000 * i / SECOND_FRAMES)))
            for i in range(TONE_FRAMES)))


def read_frames(path):
    with wave.open(path, 'rb') as w:
        return w.readframes(w.getnframes())


def tone_plays_exactly(out_path, tone_path):
    """The whole tone must appear unbroken and unchanged in the output."""
    try:
        out = read_frames(out_path)
    except (wave.Error, EOFError) as e:
        return False, 'output is not a valid WAV: %s' % e
    tone = read_frames(tone_path)
    pos = out.find(tone)
    if pos < 0:
        return False, 'tone not found in %d output frames' % (len(out) // 4)
    return True, '%d frames match at frame %d' % (len(tone) // 4, pos // 4)


def screen_hash(vm, path):
    vm.screenshot(path)
    with open(path, 'rb') as f:
        return hashlib.sha256(f.read()).hexdigest()


def wait_for_stable_screen(vm, path, timeout=BOOT_TIMEOUT):
    """Wait until something is drawn and has stopped changing."""
    blank = None
    last = None
    deadline = time.time() + timeout
    while time.time() < deadline:
        if vm.proc.poll() is not None:
            return False
        current = screen_hash(vm, path)
        if blank is None:
            blank = current
        elif current == last and current != blank:
            return True
        last = current
        time.sleep(1)
    return False


def build_features(build_dir):
    """The build's feature list, or none if rockbox-info.txt is missing."""
    try:
        with open(os.path.join(build_dir, 'rockbox-info.txt')) as f:
            for line in f:
                if line.startswith('Features:'):
                    return line.split(':', 1)[1].strip().split(':')
    except FileNotFoundError:
        print('note: no rockbox-info.txt, assuming no optional features')
    return []


def usb_mass_storage(vm, checks, disk, work, shot, menu):
    """Plug USB in, use the disk over USB/IP as a host would, then unplug."""
    vm.usb_vbus(True)
    devices = []
    for _ in range(50):
        conn = usbip.Connection(vm.usbip_path)
        devices = conn.devlist()
        conn.close()
        if devices:
            break
        time.sleep(0.2)
    if not checks.check('USB device appears to a host', devices != [],
                        '%d listed' % len(devices)):
        vm.usb_vbus(False)
        return
    dev = devices[0]
    checks.check('it offers mass storage',
                 (8, 6, 0x50) in dev['interface_list'],
                 str(dev['interface_list']))

    conn = usbip.Connection(vm.usbip_path)
    conn.attach('1-1')
    config = conn.get_descriptor(2, length=255)
    conn.set_configuration(1)
    bulk = [(a, t) for a, t, _ in usbip.endpoints(config) if t == 2]
    ms = usbip.MassStorage(conn, next(a for a, _ in bulk if a & 0x80),
                           next(a for a, _ in bulk if not a & 0x80))
    for _ in range(40):
        if ms.test_unit_ready() == 0:
            break
        time.sleep(0.25)
    sectors, _ = ms.read_capacity()
    checks.check('its capacity is the disk size',
                 sectors * 512 == os.path.getsize(disk), str(sectors))

    # The first 128 KiB of the partition: boot sector and FAT.
    data = ms.read(PARTITION_LBA, 256)
    with open(disk, 'rb') as f:
        f.seek(PARTITION_LBA * 512)
        expected = f.read(256 * 512)
    checks.check('reading over USB matches the disk', data == expected)

    # A sector outside the partition, so the filesystem is not touched.
    pattern = bytes((i * 31 + 7) & 0xff for i in range(512))
    ms.write(USB_SCRATCH_LBA, pattern)
    back = ms.read(USB_SCRATCH_LBA, 1)
    vm.screenshot(shot)
    shutil.copy(shot, os.path.join(work, '1-usb.png'))
    usb_screen = screen_hash(vm, shot)
    conn.close()
    vm.usb_vbus(False)
    with open(disk, 'rb') as f:
        f.seek(USB_SCRATCH_LBA * 512)
        on_disk = f.read(512)
    checks.check('writing over USB reaches the disk',
                 back == pattern and on_disk == pattern)
    checks.check('Rockbox shows its USB screen', usb_screen != menu)
    wait_for_stable_screen(vm, shot, 20)
    checks.check('unplugging returns to the menu', screen_hash(vm, shot) == menu)


def read_reg(vm, addr):
    reply = vm.qmp('human-monitor-command',
                   **{'command-line': 'xp /1wx 0x%x' % addr})
    return int(reply.split(':')[1], 16)


def tone_level(samples, freq):
    """Amplitude of one frequency in a list of samples at 44.1 kHz."""
    re = sum(v * math.cos(2 * math.pi * freq * i / SECOND_FRAMES)
             for i, v in enumerate(samples))
    im = sum(v * math.sin(2 * math.pi * freq * i / SECOND_FRAMES)
             for i, v in enumerate(samples))
    return math.hypot(re, im) * 2 / len(samples)


def set_battery(vm, prop, value):
    vm.qmp('qom-set', path='/machine/battery', property=prop, value=value)


def press_sequence(vm, keys, pause=0.4):
    for key in keys:
        vm.press(key)
        time.sleep(pause)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('build_dir')
    parser.add_argument('--qemu', help=qemu_tree.HELP)
    parser.add_argument('--arch', default='mips')
    parser.add_argument('--cpu', help='CPU model, default is the board\'s')
    parser.add_argument('--machine-opts', default='',
                        help='for example lcd-width=240,lcd-height=320')
    parser.add_argument('--slow', action='store_true',
                        help='also test the low-battery shutdown, about 2 min')
    parser.add_argument('--keep', help='copy screenshots and output here')
    args = parser.parse_args()

    checks = Checks()
    features = build_features(args.build_dir)
    radio = 'radio' in features
    usb = 'usbstack' in features
    plugins_pos = MENU_RADIO_POS + 1 + radio
    work = tempfile.mkdtemp(prefix='rbvp-smoke-')
    elf = os.path.join(args.build_dir, 'rockbox.elf')
    disk = os.path.join(work, 'disk.img')
    tone = os.path.join(work, 'tone.wav')
    out = os.path.join(work, 'out.wav')
    vm = None
    extra = ['-cpu', args.cpu] if args.cpu else []

    try:
        checks.check('register header identical in both trees', filecmp.cmp(
            os.path.join(qemu_tree.QEMU_DIR, 'include/hw/rbvp/rbvp-regs.h'),
            os.path.join(qemu_tree.ROCKBOX_DIR, 'firmware/export/rbvp-regs.h'),
            shallow=False))

        small = RBVP(elf, arch=args.arch, memory='32M',
                     machine_opts=args.machine_opts, extra=extra)
        rc = small.wait_exit(30)
        checks.check('too little RAM stops with a panic',
                     rc == 1 and '*PANIC*' in small.uart(), 'exit %s' % rc)
        small.close()

        # A machine that differs from the build must say so, not show garbage.
        mismatch = RBVP(elf, arch=args.arch, extra=extra,
                        machine_opts='lcd-width=16,lcd-height=16')
        rc = mismatch.wait_exit(30)
        checks.check('LCD mismatch stops with a clear panic',
                     rc == 1 and 'this build needs' in mismatch.uart(),
                     mismatch.uart().strip()[:100])
        mismatch.close()

        make_tone(tone)
        subprocess.run([os.path.join(HERE, 'mkdisk.sh'), disk, '128',
                        os.path.join(args.build_dir, 'rockbox.zip'), tone],
                       check=True)

        vm = RBVP(elf, disk=disk, arch=args.arch, wav=out,
                  machine_opts=args.machine_opts, extra=extra, usbip=usb)
        shot = os.path.join(work, 'screen.png')
        if not checks.check('boots to a stable screen',
                            wait_for_stable_screen(vm, shot)):
            return checks.failures
        shutil.copy(shot, os.path.join(work, '1-menu.png'))
        menu = screen_hash(vm, shot)

        vm.press('down')
        time.sleep(0.5)
        checks.check('a key press changes the screen',
                     screen_hash(vm, shot) != menu)
        vm.press('up')
        time.sleep(0.5)

        # The status bar takes up to a second to show the lock icon.
        vm.press('l')
        time.sleep(2)
        locked = screen_hash(vm, shot)
        checks.check('LOCK shows on the status bar', locked != menu)
        vm.press('down')
        time.sleep(1)
        checks.check('keys are ignored while locked',
                     screen_hash(vm, shot) == locked)
        vm.press('l')
        time.sleep(2)
        checks.check('unlocking restores the same screen',
                     screen_hash(vm, shot) == menu)

        # A plug icon appears on the status bar while a charger is connected.
        set_battery(vm, 'charger', True)
        time.sleep(3)
        charging = screen_hash(vm, shot)
        set_battery(vm, 'charger', False)
        time.sleep(3)
        checks.check('connecting a charger shows on the status bar',
                     charging != menu and screen_hash(vm, shot) == menu)

        if usb:
            usb_mass_storage(vm, checks, disk, work, shot, menu)

        # Main menu > Plugins > Games > first game. Running one proves a .rock
        # file can be loaded from disk and relocated.
        press_sequence(vm, ['down'] * plugins_pos + ['ret', 'ret'])
        games = screen_hash(vm, shot)
        shutil.copy(shot, os.path.join(work, '2-games.png'))
        vm.press('ret')
        time.sleep(3)
        plugin_ok = screen_hash(vm, shot) != games and vm.proc.poll() is None
        shutil.copy(shot, os.path.join(work, '3-plugin.png'))
        checks.check('plugin runs', plugin_ok)
        press_sequence(vm, ['up', 'ret'], pause=1)  # "Quit" is the last item
        checks.check('plugin exits back to the list',
                     screen_hash(vm, shot) == games)
        shutil.copy(shot, os.path.join(work, '4-after-plugin.png'))

        # Back to the main menu, then Files > the tone.
        press_sequence(vm, ['left', 'left'], pause=1)
        press_sequence(vm, ['up'] * plugins_pos + ['ret'])
        vm.screenshot(os.path.join(work, '5-files.png'))
        vm.press('ret')
        time.sleep(1)       # let the file start and the output settle
        start_time, start_size = time.time(), os.path.getsize(out)
        time.sleep(1.5)
        rate = ((os.path.getsize(out) - start_size) / 4 /
                (time.time() - start_time))
        checks.check('audio plays in real time',
                     abs(rate / SECOND_FRAMES - 1) < 0.05,
                     '%.0f frames/s, expected %d' % (rate, SECOND_FRAMES))
        time.sleep(TONE_FRAMES / SECOND_FRAMES + 2)
        vm.screenshot(os.path.join(work, '6-playback.png'))

        if radio:
            # Back to the main menu, open FM Radio, and accept the autoscan it
            # offers on first use. The scan should stop on the first default
            # station: 89.1 MHz, stereo, with RDS.
            press_sequence(vm, ['left'], pause=1)
            press_sequence(vm, ['down'] * MENU_RADIO_POS + ['ret'], pause=0.4)
            time.sleep(3)
            vm.press('ret')
            time.sleep(15)
            freq = read_reg(vm, RADIO_BASE + 0x04)
            status = read_reg(vm, RADIO_BASE + 0x08)
            checks.check('radio autoscan tunes the first station',
                         freq == 89100000 and status == 7,
                         '%d Hz, status %#x' % (freq, status))
            # Rockbox forgets RDS not renewed for 10 s, so the station name
            # must still be on screen well after that. Compare with the screen
            # after moving off the station, where there is no RDS.
            time.sleep(12)
            tuned_shot = os.path.join(work, '7-radio.png')
            tuned = screen_hash(vm, tuned_shot)
            vm.press('right')        # step 0.1 MHz, off the station
            time.sleep(2)
            off = screen_hash(vm, os.path.join(work, '7-radio-off.png'))
            vm.press('left')
            time.sleep(14)
            back = screen_hash(vm, shot)
            checks.check('radio keeps showing RDS',
                         tuned == back and tuned != off)
            radio_start = os.path.getsize(out)
            time.sleep(3)

        if args.slow:
            # Rockbox averages battery readings, so it takes a while to act.
            set_battery(vm, 'voltage-mv', 3300)
            start = time.time()
            try:
                rc = vm.wait_exit(300)
            except subprocess.TimeoutExpired:
                rc = None
            checks.check('a flat battery shuts down cleanly', rc == 0,
                         'exit %s after %.0f s' % (rc, time.time() - start))
        else:
            vm.press('p', hold_ms=4000)
            rc = vm.wait_exit(30)
            checks.check('long press of POWER shuts down cleanly', rc == 0,
                         'exit %s' % rc)
        uart = vm.uart()
        checks.check('no panic in the log', '*PANIC*' not in uart,
                     uart.strip()[:200])
        ok, detail = tone_plays_exactly(out, tone)
        checks.check('audio output matches the file exactly', ok, detail)
        if radio:
            # The station sends 440 Hz on the left and 880 Hz on the right.
            start = (radio_start - 44) & ~3     # 44-byte header
            frames = read_frames(out)[start:][:SECOND_FRAMES * 4]
            pcm = struct.unpack('<%dh' % (len(frames) // 2), frames)
            left, right = pcm[0::2][:4410], pcm[1::2][:4410]
            levels = (tone_level(left, 440), tone_level(left, 880),
                      tone_level(right, 880), tone_level(right, 440))
            checks.check('radio plays the station in stereo',
                         levels[0] > 1000 and levels[2] > 1000 and
                         levels[1] < 100 and levels[3] < 100,
                         'L 440/880 Hz %.0f/%.0f, R 880/440 Hz %.0f/%.0f'
                         % levels)

        with open(disk, 'rb') as f:
            f.seek(1024 * 1024)
            part = os.path.join(work, 'part.img')
            with open(part, 'wb') as p:
                shutil.copyfileobj(f, p)
        fsck = subprocess.run(['/usr/sbin/fsck.vfat', '-n', part],
                              capture_output=True, text=True)
        checks.check('filesystem is clean after the run', fsck.returncode == 0,
                     fsck.stdout.strip().splitlines()[-1])
        os.unlink(part)
    finally:
        if vm:
            vm.close()
        if args.keep:
            shutil.copytree(work, args.keep, dirs_exist_ok=True,
                            ignore=shutil.ignore_patterns('disk.img'))
        shutil.rmtree(work, ignore_errors=True)

    print('%d failure(s)' % checks.failures)
    return checks.failures


if __name__ == '__main__':
    sys.exit(main())
