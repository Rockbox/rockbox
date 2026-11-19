#!/usr/bin/env python3
"""Torture the RBVP USB device, running Rockbox, as a demanding host would.

usage: usb_torture.py ROCKBOX_BUILD_DIR [--qemu QEMU_DIR] [--arch mips]
                      [--seed N] [--iterations N] [--only CASE[,CASE]]
                      [--keep DIR] [--list] [--kernel]

The host side imitates what Windows does over usbip-win2 (64-byte device
descriptor reads, 0xEE strings, HID and mass storage requests queued together,
an interrupt IN always pending, URBs cancelled on timeouts, bulk-only reset
recovery), then goes beyond it with malformed traffic. No root needed, except
for --kernel, which also drives the device through the Linux vhci-hcd driver
(see setup-usbip-perms.sh).

Each line is PASS, WARN or FAIL. FAIL means the device broke: it hung, crashed,
corrupted data or stopped working until power-cycled. WARN means a deviation
from USB 2.0 or bulk-only transport that a strict host may not forgive, but
from which this host could recover. After every case a health probe checks the
device; if it is broken the machine is restarted, so one bug does not hide the
next. The exit code is the number of FAILs.
"""
import argparse
import json
import os
import random
import select
import shutil
import socket
import struct
import subprocess
import sys
import tempfile
import time
import traceback

sys.dont_write_bytecode = True
HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
import qemu_tree  # noqa: E402  (puts the QEMU tree's helpers on sys.path)
import usbip  # noqa: E402
from rbvp_vm import RBVP  # noqa: E402

BLOCK = 512
# The partition starts after a scratch area that the tests may overwrite.
PART_LBA = 65536
DISK_MB = 160
BOOT_TIMEOUT = 90
URB_TIMEOUT = 5.0           # a host gives up on a URB after this, and unlinks
CBW_SIG, CSW_SIG = 0x43425355, 0x53425355

# USB request types
STD_DEV_IN, STD_DEV_OUT = 0x80, 0x00
STD_IF_IN, STD_IF_OUT = 0x81, 0x01
STD_EP_IN, STD_EP_OUT = 0x82, 0x02
CLASS_IF_IN, CLASS_IF_OUT = 0xa1, 0x21


class DeviceBroken(Exception):
    """The device stopped answering in a way a host could not recover."""


class Timeout(Exception):
    pass


# Host side

class Host(usbip.Connection):
    """A USB/IP host that times out URBs as a real host does, and traces."""

    def __init__(self, address, trace):
        super().__init__(address, timeout=URB_TIMEOUT * 2)
        self.trace = trace
        self.t0 = time.time()
        self.log(op='connect')

    def log(self, **kw):
        kw['t'] = round(time.time() - self.t0, 4)
        self.trace.write(json.dumps(kw) + '\n')

    def submit(self, ep, dir_in, data=b'', length=0, setup=bytes(8), flags=0):
        seq = super().submit(ep, dir_in, data, length, setup, flags)
        self.log(op='submit', seq=seq, ep=ep, dir='in' if dir_in else 'out',
                 len=length if dir_in else len(data), setup=setup.hex(),
                 flags=flags, data=data[:32].hex())
        return seq

    def unlink(self, victim):
        seq = super().unlink(victim)
        self.log(op='unlink', seq=seq, victim=victim)
        return seq

    def read_reply(self):
        cmd, seq, status, actual = super().read_reply()
        self.log(op='ret_submit' if cmd == usbip.RET_SUBMIT else 'ret_unlink',
                 seq=seq, status=status, actual=actual)
        return cmd, seq, status, actual

    def poll(self, timeout):
        """Collect replies for up to timeout seconds; return after one."""
        end = time.time() + timeout
        got = False
        while True:
            left = 0 if got else end - time.time()
            if left < 0:
                return
            r, _, _ = select.select([self.sock], [], [], left)
            if not r:
                return
            got = True
            if not r:
                return
            cmd, rseq, status, actual = self.read_reply()
            if cmd == usbip.RET_UNLINK:
                self.unlinked[rseq] = status
                continue
            data = self.recv_exact(actual) if self.pending_in.get(rseq) else b''
            self.done[rseq] = (status, data, actual)

    def wait_for(self, seq, timeout=URB_TIMEOUT):
        """Wait for one URB. On timeout, unlink it as a host does."""
        end = time.time() + timeout
        while seq not in self.done:
            left = end - time.time()
            if left <= 0:
                u = self.unlink(seq)
                deadline = time.time() + URB_TIMEOUT
                while u not in self.unlinked and seq not in self.done:
                    if time.time() > deadline:
                        raise DeviceBroken('unlink of seq %d got no answer'
                                           % seq)
                    self.poll(0.2)
                self.unlinked.pop(u, None)
                if seq in self.done:     # it completed while we unlinked
                    break
                raise Timeout('seq %d timed out' % seq)
            self.poll(min(left, 0.2))
        return self.done.pop(seq)

    def urb(self, ep, dir_in, data=b'', length=0, setup=bytes(8), flags=0,
            timeout=URB_TIMEOUT):
        seq = self.submit(ep, dir_in, data, length, setup, flags)
        status, rdata, actual = self.wait_for(seq, timeout)
        if status:
            raise usbip.UrbError(-status, rdata)
        return rdata if dir_in else actual

    def control(self, request_type, request, value=0, index=0, data=b'',
                length=0, timeout=URB_TIMEOUT):
        dir_in = bool(request_type & 0x80)
        wlength = length if dir_in else len(data)
        setup = struct.pack('<BBHHH', request_type, request, value, index,
                            wlength)
        return self.urb(0, dir_in, data, length, setup, timeout=timeout)

    def submit_control(self, request_type, request, value=0, index=0,
                       length=0, data=b''):
        dir_in = bool(request_type & 0x80)
        setup = struct.pack('<BBHHH', request_type, request, value, index,
                            length if dir_in else len(data))
        return self.submit(0, dir_in, data, length, setup)

    def bulk_out(self, ep, data, zero_packet=False, timeout=URB_TIMEOUT):
        return self.urb(ep, False, data, timeout=timeout,
                        flags=usbip.URB_ZERO_PACKET if zero_packet else 0)

    def bulk_in(self, ep, length, timeout=URB_TIMEOUT):
        return self.urb(ep, True, length=length, timeout=timeout)


class Device:
    """What enumeration found: the interfaces and endpoints."""

    def __init__(self, config):
        self.config = config
        self.msc_if = self.hid_if = None
        self.bulk_in = self.bulk_out = self.int_in = None
        self.hid_report_len = 0
        off, cur = 0, None
        while off + 2 <= len(config) and config[off]:
            ln, dt = config[off], config[off + 1]
            if dt == 4:
                cur = config[off + 5]
                if cur == 8:
                    self.msc_if = config[off + 2]
                elif cur == 3:
                    self.hid_if = config[off + 2]
            elif dt == 0x21:
                self.hid_report_len = struct.unpack(
                    '<H', config[off + 7:off + 9])[0]
            elif dt == 5:
                addr, attr = config[off + 2], config[off + 3] & 3
                if cur == 8 and attr == 2:
                    if addr & 0x80:
                        self.bulk_in = addr
                    else:
                        self.bulk_out = addr
                elif cur == 3 and attr == 3 and addr & 0x80:
                    self.int_in = addr
            off += ln


class BOT:
    """Bulk-only mass storage with a host's error recovery."""

    def __init__(self, host, dev, lun=0):
        self.host, self.dev, self.lun = host, dev, lun
        self.tag = random.getrandbits(16) << 8
        self.warnings = []

    def cbw(self, cdb, length, dir_in, lun=None, tag=None):
        self.tag += 1
        return struct.pack('<IIIBBB', CBW_SIG, tag or self.tag, length,
                           0x80 if dir_in else 0,
                           self.lun if lun is None else lun,
                           len(cdb)) + cdb.ljust(16, b'\0')

    def reset_recovery(self):
        """Bulk-only mass storage reset, then clear both halts (BOT 5.3.4)."""
        h, d = self.host, self.dev
        h.control(CLASS_IF_OUT, 0xff, 0, d.msc_if)
        h.clear_halt(d.bulk_in)
        h.clear_halt(d.bulk_out)

    def read_csw(self):
        """Read the CSW, clearing one stall first as a host does."""
        h, d = self.host, self.dev
        for attempt in range(2):
            try:
                csw = h.bulk_in(d.bulk_in, 13)
                break
            except usbip.UrbError as e:
                if e.status != usbip.EPIPE or attempt:
                    raise
                h.clear_halt(d.bulk_in)
        if len(csw) != 13:
            raise DeviceBroken('CSW of %d bytes: %s' % (len(csw), csw.hex()))
        sig, tag, residue, status = struct.unpack('<IIIB', csw)
        if sig != CSW_SIG or tag != self.tag:
            raise DeviceBroken('bad CSW %s (want tag %08x)' % (csw.hex(),
                                                              self.tag))
        return status, residue

    def command(self, cdb, data_in=0, data_out=b'', length=None,
                dir_in=None):
        """Run a command. Returns (data, status, residue). length and dir_in
        override what goes in the CBW, to make mismatched cases."""
        h, d = self.host, self.dev
        if dir_in is None:
            dir_in = bool(data_in)
        if length is None:
            length = data_in or len(data_out)
        h.bulk_out(d.bulk_out, self.cbw(cdb, length, dir_in))
        data = b''
        try:
            if length and dir_in:
                data = h.bulk_in(d.bulk_in, length)
            elif length:
                h.bulk_out(d.bulk_out, data_out.ljust(length, b'\0'))
        except usbip.UrbError as e:
            if e.status != usbip.EPIPE:
                raise
            data = e.data
            h.clear_halt(d.bulk_in if dir_in else d.bulk_out)
        status, residue = self.read_csw()
        if status == 2:
            self.reset_recovery()
        return data, status, residue

    def sense(self):
        data, status, _ = self.command(bytes([0x03, 0, 0, 0, 18, 0]), 18)
        return (data[2] & 0xf, data[12], data[13]) if len(data) >= 14 else None

    def inquiry(self):
        return self.command(bytes([0x12, 0, 0, 0, 36, 0]), 36)

    def tur(self):
        return self.command(bytes(6))[1]

    def capacity(self):
        data, status, _ = self.command(bytes([0x25] + [0] * 9), 8)
        if status or len(data) != 8:
            raise DeviceBroken('READ CAPACITY failed: %d %s' % (status,
                                                                data.hex()))
        last, size = struct.unpack('>II', data)
        return last + 1, size

    def read(self, lba, count):
        cdb = struct.pack('>BBIBHB', 0x28, 0, lba, 0, count, 0)
        data, status, residue = self.command(cdb, count * BLOCK)
        if status:
            raise DeviceBroken('READ(10) %d+%d: status %d sense %s'
                               % (lba, count, status, self.sense()))
        return data

    def write(self, lba, data):
        cdb = struct.pack('>BBIBHB', 0x2a, 0, lba, 0, len(data) // BLOCK, 0)
        _, status, _ = self.command(cdb, data_out=data)
        if status:
            raise DeviceBroken('WRITE(10) %d+%d: status %d sense %s'
                               % (lba, len(data) // BLOCK, status,
                                  self.sense()))


# The run

class Results:
    def __init__(self):
        self.counts = {'PASS': 0, 'WARN': 0, 'FAIL': 0}
        self.failed_cases = []

    def report(self, kind, name, detail=''):
        self.counts[kind] += 1
        print('%s  %s%s' % (kind, name, ' (%s)' % detail if detail else ''),
              flush=True)

    def check(self, name, ok, detail='', warn=False):
        self.report('PASS' if ok else ('WARN' if warn else 'FAIL'), name,
                    detail)
        return ok


class Rig:
    """The machine, its disk and what the host knows about the device."""

    def __init__(self, args, work):
        self.args, self.work = args, work
        self.elf = os.path.join(args.build_dir, 'rockbox.elf')
        self.disk = os.path.join(work, 'disk.img')
        self.vm = None
        self.dev = None
        self.shadow = {}        # lba -> bytes written to the scratch area
        self.trace = None
        self.boots = 0

    def make_disk(self):
        """An MBR disk: a scratch area, then a FAT32 partition for Rockbox."""
        d = self.disk
        if os.path.exists(d):
            os.remove(d)
        with open(d, 'wb') as f:
            f.truncate(DISK_MB << 20)
        env = dict(os.environ, PATH=os.environ['PATH'] + ':/usr/sbin:/sbin',
                   MTOOLS_SKIP_CHECK='1')
        subprocess.run(['sfdisk', '-q', d], input=b'start=%d, type=c\n'
                       % PART_LBA, check=True, env=env)
        part_kib = (DISK_MB << 10) - PART_LBA // 2
        subprocess.run(['mkfs.vfat', '-F', '32', '--offset=%d' % PART_LBA,
                        '-n', 'ROCKBOX', d, str(part_kib)], check=True,
                       env=env, stdout=subprocess.DEVNULL)
        tmp = tempfile.mkdtemp(dir=self.work)
        subprocess.run(['unzip', '-q', os.path.join(self.args.build_dir,
                                                    'rockbox.zip'), '-d', tmp],
                       check=True)
        subprocess.run(['mcopy', '-s', '-i', '%s@@%d' % (d, PART_LBA * BLOCK),
                        os.path.join(tmp, '.rockbox'), '::/'], check=True,
                       env=env)
        shutil.rmtree(tmp)
        with open(d, 'rb') as f:
            self.mbr = f.read(BLOCK)
        self.sectors = (DISK_MB << 20) // BLOCK

    def boot(self):
        self.close()
        self.boots += 1
        self.vm = RBVP(self.elf, disk=self.disk, arch=self.args.arch,
                       usbip=True, panic_exit=False,
                       extra=self.args.qemu_extra)
        shot = os.path.join(self.work, 'boot.png')
        import smoke
        if not smoke.wait_for_stable_screen(self.vm, shot, BOOT_TIMEOUT):
            raise RuntimeError('Rockbox did not boot:\n' + self.vm.uart())
        self.vm.usb_vbus(True)
        if not self.wait_listed(20):
            raise RuntimeError('no USB device after VBUS:\n' + self.vm.uart())

    def close(self):
        if self.vm:
            self.vm.close()
            self.vm = None

    def devlist(self):
        c = usbip.Connection(self.vm.usbip_path, timeout=5)
        try:
            return c.devlist()
        finally:
            c.close()

    def wait_listed(self, timeout=10):
        end = time.time() + timeout
        while time.time() < end:
            try:
                if self.devlist():
                    return True
            except (OSError, usbip.UsbipError):
                pass
            time.sleep(0.1)
        return False

    def connect(self, enumerate_=True):
        """Import the device. With enumerate_, configure it as Windows does."""
        if not self.wait_listed():
            raise DeviceBroken('device not listed')
        h = Host(self.vm.usbip_path, self.trace)
        h.attach('1-1')
        if enumerate_:
            windows_enumerate(h, self)
        return h

    def bot(self, h):
        return BOT(h, self.dev)


def windows_enumerate(h, rig, extra=True):
    """The requests, in order, that Windows sends to a new USB 2.0 device."""
    dev = h.get_descriptor(1, length=64)
    if len(dev) != 18:
        raise DeviceBroken('device descriptor of %d bytes' % len(dev))
    h.get_descriptor(1, length=18)
    head = h.get_descriptor(2, length=9)
    total = struct.unpack('<H', head[2:4])[0]
    config = h.get_descriptor(2, length=255)
    if len(config) != total:
        raise DeviceBroken('config %d bytes, wTotalLength %d' % (len(config),
                                                                 total))
    if extra:
        h.get_descriptor(3, 0, 255)
        if dev[16]:
            h.get_descriptor(3, dev[15], 255, 0x0409)
        try:
            h.get_descriptor(0x06, length=10)       # device qualifier
        except usbip.UrbError:
            pass
        try:
            h.get_descriptor(3, 0xee, 0x12)         # MS OS descriptor
        except usbip.UrbError:
            pass
        if dev[16]:
            h.get_descriptor(3, dev[16], 255, 0x0409)
    h.set_configuration(1)
    rig.dev = Device(config)
    d = rig.dev
    if d.hid_if is not None:
        h.control(CLASS_IF_OUT, 0x0a, 0, d.hid_if)          # SET_IDLE
        h.control(STD_IF_IN, 6, 0x2200, d.hid_if,
                  length=d.hid_report_len + 0x40)
    if d.msc_if is not None:
        h.control(CLASS_IF_IN, 0xfe, 0, d.msc_if, length=1)  # GET_MAX_LUN
    return d


def health(rig, results, name):
    """Can a new host still use the device, and is its data right?"""
    why = None
    rig.trace.write('{"op": "health"}\n')
    try:
        if rig.vm.proc.poll() is not None:
            why = 'QEMU exited with %s' % rig.vm.proc.returncode
        elif '*PANIC*' in rig.vm.uart():
            why = 'Rockbox panicked'
        else:
            h = rig.connect()
            try:
                bot = rig.bot(h)
                for _ in range(5):          # a reset may leave it not ready
                    if bot.tur() == 0:
                        break
                    bot.sense()
                blocks, size = bot.capacity()
                if (blocks, size) != (rig.sectors, BLOCK):
                    why = 'capacity %d x %d' % (blocks, size)
                elif bot.read(0, 1) != rig.mbr:
                    why = 'sector 0 differs from the image'
                else:
                    for lba in random.sample(sorted(rig.shadow),
                                             min(8, len(rig.shadow))):
                        if bot.read(lba, 1) != rig.shadow[lba]:
                            why = 'scratch sector %d lost its data' % lba
                            break
            finally:
                h.close()
    except (DeviceBroken, Timeout, usbip.UsbipError, OSError) as e:
        why = '%s: %s' % (type(e).__name__, e)
    if why:
        results.report('FAIL', '%s: device healthy afterwards' % name, why)
    return why is None


# Cases. Each takes (rig, results, rng) and reports its own checks; raising
# DeviceBroken, Timeout or a URB error is a FAIL of the case.

def case_enumeration(rig, r, rng):
    """Windows enumeration, many times over, with SET_ADDRESS as well."""
    for i in range(10):
        h = rig.connect(enumerate_=False)
        try:
            if i % 2:
                # usbip-win2 may pass SET_ADDRESS through; Linux never does.
                h.control(STD_DEV_OUT, 5, 2)
            windows_enumerate(h, rig)
            bot = rig.bot(h)
            data, status, _ = bot.inquiry()
            ok = status == 0 and len(data) == 36
        finally:
            h.close()
        if not ok:
            r.check('enumeration %d, then INQUIRY' % i, False)
            return
    r.check('Windows enumeration, 10 times, with and without SET_ADDRESS',
            True)


def case_standard_requests(rig, r, rng):
    """Chapter 9 requests a host may send, valid or not."""
    h = rig.connect()
    d = rig.dev
    def ask(name, t, req, val, idx, ln, want=None):
        """A request every device must answer. A stall is a WARN."""
        try:
            got = h.control(t, req, val, idx, length=ln)
        except usbip.UrbError as e:
            r.check(name, False, 'stalled (%d)' % e.status, warn=True)
            return None
        r.check(name, len(got) == ln and (want is None or got == want),
                got.hex(), warn=True)
        return got

    try:
        ask('GET_STATUS device', STD_DEV_IN, 0, 0, 0, 2)
        ask('GET_STATUS interface', STD_IF_IN, 0, 0, d.msc_if, 2, b'\0\0')
        for ep in (d.bulk_in, d.bulk_out, d.int_in):
            ask('GET_STATUS ep %02x' % ep, STD_EP_IN, 0, 0, ep, 2, b'\0\0')
        ask('GET_CONFIGURATION is 1', STD_DEV_IN, 8, 0, 0, 1, b'\x01')
        ask('GET_INTERFACE is 0', STD_IF_IN, 10, 0, d.msc_if, 1, b'\x00')
        try:
            h.control(STD_IF_OUT, 11, 0, d.msc_if)     # SET_INTERFACE 0
            r.check('SET_INTERFACE alt 0 accepted', True)
        except usbip.UrbError as e:
            r.check('SET_INTERFACE alt 0 accepted', False, 'stalled',
                    warn=True)
        for name, args in (
                ('BOS descriptor', (STD_DEV_IN, 6, 0x0f00, 0, 255)),
                ('string 0x99', (STD_DEV_IN, 6, 0x0399, 0x409, 255)),
                ('config index 5', (STD_DEV_IN, 6, 0x0205, 0, 255)),
                ('SET_INTERFACE alt 1', (STD_IF_OUT, 11, 1, 0, 0)),
                ('interface 7', (STD_IF_IN, 0, 0, 7, 2)),
                ('endpoint 0x8f', (STD_EP_IN, 0, 0, 0x8f, 2)),
                ('SET_FEATURE TEST_MODE', (STD_DEV_OUT, 3, 2, 0x0400, 0)),
                ('vendor request', (0xc0, 0x20, 0, 0, 16))):
            t, req, val, idx, ln = args
            try:
                h.control(t, req, val, idx, length=ln if t & 0x80 else 0)
                stalled = False
            except usbip.UrbError as e:
                stalled = e.status == usbip.EPIPE
            # Any answer is acceptable, as long as EP0 still works after it.
            dev = h.get_descriptor(1, length=18)
            r.check('%s, then EP0 still works%s' % (
                name, ' (stalled)' if stalled else ''), len(dev) == 18)
        # SET_FEATURE ENDPOINT_HALT, then I/O must stall until cleared.
        h.control(STD_EP_OUT, 3, 0, d.bulk_in)
        st = h.control(STD_EP_IN, 0, 0, d.bulk_in, length=2)
        r.check('SET_FEATURE HALT shows in GET_STATUS', st == b'\x01\x00',
                st.hex(), warn=True)
        h.clear_halt(d.bulk_in)
        bot = rig.bot(h)
        r.check('mass storage works after HALT is cleared',
                bot.inquiry()[1] == 0)
    finally:
        h.close()


def case_wlength_sweep(rig, r, rng):
    """Every descriptor at every wLength from 0 to 300."""
    h = rig.connect()
    d = rig.dev
    bad = []
    try:
        full = {}
        targets = [(1, 0, 0, 0x80, 6), (2, 0, 0, 0x80, 6), (6, 0, 0, 0x80, 6)]
        targets += [(3, i, 0x409, 0x80, 6) for i in range(4)]
        targets += [(0x22, 0, d.hid_if, 0x81, 6)]
        for dt, idx, windex, rt, req in targets:
            try:
                full[dt, idx] = h.control(rt, req, dt << 8 | idx, windex,
                                          length=1024)
            except usbip.UrbError:
                continue
        for (dt, idx), whole in sorted(full.items()):
            windex = 0x409 if dt == 3 else (d.hid_if if dt == 0x22 else 0)
            rt = 0x81 if dt == 0x22 else 0x80
            for wl in range(0, 301):
                try:
                    got = h.control(rt, 6, dt << 8 | idx, windex, length=wl)
                except (usbip.UrbError, Timeout) as e:
                    bad.append('type %d idx %d wLength %d: %s' % (dt, idx, wl,
                                                                  e))
                    continue
                if got != whole[:wl]:
                    bad.append('type %d idx %d wLength %d: %d bytes' % (
                        dt, idx, wl, len(got)))
        r.check('descriptors at every wLength 0-300 (%d descriptors)'
                % len(full), not bad, '; '.join(bad[:5]))
    finally:
        h.close()


def case_control_cancel(rig, r, rng):
    """A host cancels control requests at random moments (Windows does on
    timeouts), then the next request must get its own answer."""
    h = rig.connect()
    wrong = []
    try:
        dev = h.get_descriptor(1, length=18)
        cfg = h.get_descriptor(2, length=255)
        strings = [h.get_descriptor(3, i, 255, 0x409) for i in range(4)]
        for i in range(300):
            victim = rng.choice([(2, 0, 255), (3, 3, 255), (3, 2, 255),
                                 (1, 0, 64)])
            seq = h.submit_control(0x80, 6, victim[0] << 8 | victim[1],
                                   0x409 if victim[0] == 3 else 0, victim[2])
            delay = rng.choice([0, 0, 0.0005, 0.002, 0.01])
            if delay:
                time.sleep(delay)
            u = h.unlink(seq)
            end = time.time() + URB_TIMEOUT
            while u not in h.unlinked:
                if time.time() > end:
                    raise DeviceBroken('no RET_UNLINK')
                h.poll(0.1)
            h.unlinked.pop(u)
            h.done.pop(seq, None)
            want = rng.choice(['dev', 'cfg', 's1', 's3'])
            if want == 'dev':
                got, exp = h.get_descriptor(1, length=18), dev
            elif want == 'cfg':
                got, exp = h.get_descriptor(2, length=255), cfg
            else:
                n = int(want[1])
                got, exp = h.get_descriptor(3, n, 255, 0x409), strings[n]
            if got != exp:
                wrong.append('#%d after unlink at %gs: asked %s, got %s' % (
                    i, delay, want, got[:20].hex()))
        r.check('300 cancelled control requests, each next answer right',
                not wrong, '%d wrong: %s' % (len(wrong), '; '.join(wrong[:3])))
    finally:
        h.close()


def case_concurrent_controls(rig, r, rng):
    """Two drivers' control requests queued together, with the HID interrupt
    IN always pending, while mass storage runs, as on Windows."""
    h = rig.connect()
    d = rig.dev
    try:
        int_seq = h.submit(d.int_in, True, length=8)
        bot = rig.bot(h)
        cfg = h.get_descriptor(2, length=255)
        errors = []
        for i in range(100):
            seqs = [h.submit_control(0x80, 6, 0x0200, 0, 255),
                    h.submit_control(CLASS_IF_OUT, 0x0a, 0, d.hid_if),
                    h.submit_control(CLASS_IF_IN, 0xfe, 0, d.msc_if, 1)]
            data = bot.read(PART_LBA + i, 1)
            res = [h.wait_for(s) for s in seqs]
            if res[0][1] != cfg or res[0][0] or res[1][0]:
                errors.append('#%d: %r' % (i, [x[:1] for x in res]))
            if len(data) != BLOCK:
                errors.append('#%d: read %d' % (i, len(data)))
        r.check('controls queued together during mass storage I/O',
                not errors, '; '.join(errors[:3]))
        u = h.unlink(int_seq)
        h.poll(0.5)
        r.check('the pending HID interrupt IN can be unlinked',
                u in h.unlinked or int_seq in h.done)
    finally:
        h.close()


def case_bulk_queueing(rig, r, rng):
    """Big transfers, IN URBs queued ahead, odd split sizes."""
    h = rig.connect()
    d = rig.dev
    bot = rig.bot(h)
    try:
        for count in (1, 7, 64, 128, 255, 256):
            data = bytes(rng.getrandbits(8) for _ in range(count * BLOCK))
            lba = rng.randrange(1, PART_LBA - count)
            bot.write(lba, data)
            back = bot.read(lba, count)
            r.check('write and read back %d sectors' % count, back == data)
            for i in range(count):
                rig.shadow[lba + i] = data[i * BLOCK:(i + 1) * BLOCK]

        # A READ whose data arrives in several URBs, queued at once, as
        # Windows splits a large transfer, with the CSW read queued too.
        count = 64
        lba = rng.randrange(1, PART_LBA - count)
        expect = bot.read(lba, count)
        for chunk in (4096, 16384, 512, 65536 // 3 // 512 * 512):
            bot.tag += 1
            h.bulk_out(d.bulk_out, bot.cbw(struct.pack(
                '>BBIBHB', 0x28, 0, lba, 0, count, 0), count * BLOCK, True))
            seqs = []
            left = count * BLOCK
            while left:
                n = min(chunk, left)
                seqs.append(h.submit(d.bulk_in, True, length=n))
                left -= n
            csw_seq = h.submit(d.bulk_in, True, length=13)
            data = b''.join(h.wait_for(s)[1] for s in seqs)
            status, csw, _ = h.wait_for(csw_seq)
            ok = (data == expect and status == 0 and len(csw) == 13 and
                  struct.unpack('<IIIB', csw)[3] == 0)
            r.check('READ of 32 KiB in %d-byte URBs queued with the CSW'
                    % chunk, ok, 'data %s, csw %s' % (data == expect,
                                                     csw.hex()))
            if not ok:
                bot.reset_recovery()
    finally:
        h.close()


def case_bulk_cancel(rig, r, rng):
    """Cancel bulk URBs mid-command, then recover with a reset as Windows."""
    bad = []
    for i in range(40):
        h = rig.connect()
        d = rig.dev
        bot = rig.bot(h)
        try:
            count = rng.choice([1, 8, 64, 128])
            lba = rng.randrange(1, PART_LBA - count)
            write = rng.random() < 0.5
            cdb = struct.pack('>BBIBHB', 0x2a if write else 0x28, 0, lba, 0,
                              count, 0)
            h.bulk_out(d.bulk_out, bot.cbw(cdb, count * BLOCK, not write))
            if write:
                payload = bytes(rng.getrandbits(8)
                                for _ in range(count * BLOCK))
                seq = h.submit(d.bulk_out, False, payload)
            else:
                seq = h.submit(d.bulk_in, True, length=count * BLOCK)
            time.sleep(rng.choice([0, 0.001, 0.005, 0.02]))
            u = h.unlink(seq)
            h.poll(0.3)
            h.unlinked.pop(u, None)
            h.done.pop(seq, None)
            if write:
                # The sectors may or may not have been written: forget them.
                for k in range(count):
                    rig.shadow.pop(lba + k, None)
            bot.reset_recovery()
            got = bot.read(PART_LBA, 1)
            with open(rig.disk, 'rb') as f:
                f.seek(PART_LBA * BLOCK)
                if got != f.read(BLOCK):
                    bad.append('#%d: wrong data after recovery' % i)
        except (DeviceBroken, Timeout, usbip.UsbipError) as e:
            bad.append('#%d (%s, %d sectors): %s' % (
                i, 'write' if write else 'read', count, e))
            h.close()
            if not health(rig, r, 'bulk cancel #%d' % i):
                break
            continue
        h.close()
    r.check('40 cancelled bulk transfers, each recovered by a BOT reset',
            not bad, '; '.join(bad[:3]))


def case_bot_cases(rig, r, rng):
    """The thirteen cases of BOT 6.7: host and device disagree on the data."""
    h = rig.connect()
    bot = rig.bot(h)
    tur, inq = bytes(6), bytes([0x12, 0, 0, 0, 36, 0])
    rd1 = struct.pack('>BBIBHB', 0x28, 0, PART_LBA, 0, 1, 0)
    rd2 = struct.pack('>BBIBHB', 0x28, 0, PART_LBA, 0, 2, 0)
    wr1 = struct.pack('>BBIBHB', 0x2a, 0, 1, 0, 1, 0)
    wr2 = struct.pack('>BBIBHB', 0x2a, 0, 1, 0, 2, 0)
    # name, cdb, CBW length, CBW direction in, acceptable CSW statuses
    cases = [
        ('1 Hn=Dn', tur, 0, False, (0,)),
        ('2 Hn<Di', rd1, 0, False, (2,)),
        ('3 Hn<Do', wr1, 0, False, (2,)),
        ('4 Hi>Dn', tur, 512, True, (0, 1)),
        ('5 Hi>Di', inq, 1024, True, (0, 1)),
        ('6 Hi=Di', inq, 36, True, (0,)),
        ('7 Hi<Di', rd2, 512, True, (2,)),
        ('8 Hi<>Do', wr1, 512, True, (2,)),
        ('9 Ho>Dn', tur, 512, False, (0, 1)),
        ('10 Ho<>Di', rd1, 512, False, (2,)),
        ('11 Ho>Do', wr1, 1024, False, (0, 1)),
        ('12 Ho=Do', wr1, 512, False, (0,)),
        ('13 Ho<Do', wr2, 512, False, (2,)),
    ]
    try:
        with open(rig.disk, 'rb') as f:
            f.seek(BLOCK)
            sector1 = f.read(BLOCK)
        rig.shadow[1] = sector1
        for name, cdb, length, dir_in, allowed in cases:
            try:
                data_out = sector1 if not dir_in else b''
                _, status, residue = bot.command(cdb, length=length,
                                                 dir_in=dir_in,
                                                 data_in=length if dir_in
                                                 else 0,
                                                 data_out=data_out)
                ok = status in allowed
                r.check('BOT case %s: CSW status %d' % (name, status), ok,
                        'residue %d, expected status %s' % (residue, allowed),
                        warn=True)
            except (DeviceBroken, Timeout, usbip.UrbError) as e:
                r.report('WARN', 'BOT case %s' % name,
                         'needed reset recovery: %s' % e)
                h.close()
                h = rig.connect()
                bot = rig.bot(h)
            # Whatever happened, the device must work on after recovery.
            if bot.inquiry()[1] != 0:
                raise DeviceBroken('INQUIRY fails after case %s' % name)
        r.check('mass storage works after all 13 BOT cases', True)
    finally:
        h.close()


def case_bad_cbw(rig, r, rng):
    """CBWs that are not valid (BOT 6.2.1): the device must stall both
    endpoints until a reset recovery, and then work."""
    h = rig.connect()
    d = rig.dev
    bot = rig.bot(h)
    try:
        good = bot.cbw(bytes(6), 0, False)
        for name, cbw in (('30 bytes', good[:30]), ('32 bytes', good + b'\0'),
                          ('bad signature', b'XXXX' + good[4:]),
                          ('LUN 5', bot.cbw(bytes(6), 0, False, lun=5)),
                          ('CB length 0', good[:14] + b'\0' + good[15:]),
                          ('CB length 17', good[:14] + b'\x11' + good[15:]),
                          ('512 zero bytes', bytes(512))):
            try:
                h.bulk_out(d.bulk_out, cbw)
                try:
                    csw = h.bulk_in(d.bulk_in, 13, timeout=1.0)
                    what = 'answered with %s' % csw.hex()
                except usbip.UrbError as e:
                    what = 'stalled (%d)' % e.status
                except Timeout:
                    what = 'no answer'
            except usbip.UrbError as e:
                what = 'CBW stalled (%d)' % e.status
            bot.reset_recovery()
            ok = bot.inquiry()[1] == 0
            r.check('invalid CBW, %s: %s, then reset recovery works'
                    % (name, what), ok)
    finally:
        h.close()


def case_scsi_windows(rig, r, rng):
    """SCSI commands Windows and Linux send, and some nobody should."""
    h = rig.connect()
    bot = rig.bot(h)
    cmds = [
        ('READ FORMAT CAPACITIES', bytes([0x23, 0, 0, 0, 0, 0, 0, 0, 0xfc, 0]),
         0xfc),
        ('MODE SENSE(6) all pages', bytes([0x1a, 0, 0x3f, 0, 0xc0, 0]), 0xc0),
        ('MODE SENSE(6) page 1C', bytes([0x1a, 0, 0x1c, 0, 0xc0, 0]), 0xc0),
        ('MODE SENSE(10) all pages', bytes([0x5a, 0, 0x3f, 0, 0, 0, 0, 0,
                                            0xc0, 0]), 0xc0),
        ('MODE SENSE(6) page 8', bytes([0x1a, 0, 0x08, 0, 0xc0, 0]), 0xc0),
        ('REQUEST SENSE 96', bytes([0x03, 0, 0, 0, 96, 0]), 96),
        ('INQUIRY 255', bytes([0x12, 0, 0, 0, 255, 0]), 255),
        ('INQUIRY VPD 80', bytes([0x12, 1, 0x80, 0, 255, 0]), 255),
        ('INQUIRY VPD 00', bytes([0x12, 1, 0x00, 0, 255, 0]), 255),
        ('REPORT LUNS', bytes([0xa0, 0, 0, 0, 0, 0, 0, 0, 0, 16, 0, 0]), 16),
        ('READ CAPACITY(16)', bytes([0x9e, 0x10] + [0] * 11 + [32, 0, 0]),
         32),
        ('SYNCHRONIZE CACHE', bytes([0x35] + [0] * 9), 0),
        ('PREVENT MEDIUM REMOVAL', bytes([0x1e, 0, 0, 0, 1, 0]), 0),
        ('ALLOW MEDIUM REMOVAL', bytes([0x1e, 0, 0, 0, 0, 0]), 0),
        ('VERIFY(10)', bytes([0x2f, 0, 0, 0, 0, 1, 0, 0, 1, 0]), 0),
        ('READ(6) 1', bytes([0x08, 0, 0, 1, 1, 0]), 512),
        ('READ(12) 1', bytes([0xa8, 0, 0, 0, 0, 1, 0, 0, 0, 1, 0, 0]), 512),
        ('READ(16) 1', bytes([0x88, 0] + [0] * 7 + [1, 0, 0, 0, 1, 0, 0]),
         512),
        ('READ(10) 0 blocks', bytes([0x28, 0, 0, 0, 0, 1, 0, 0, 0, 0]), 0),
        ('unknown opcode 0xd5', bytes([0xd5] + [0] * 9), 0),
        ('unknown opcode, data in', bytes([0xd6] + [0] * 9), 64),
        ('LOG SENSE', bytes([0x4d, 0, 0, 0, 0, 0, 0, 0, 64, 0]), 64),
        ('GET CONFIGURATION', bytes([0x46, 0, 0, 0, 0, 0, 0, 0, 64, 0]), 64),
        ('START STOP UNIT start', bytes([0x1b, 0, 0, 0, 1, 0]), 0),
    ]
    try:
        for name, cdb, n in cmds:
            data, status, residue = bot.command(cdb, data_in=n, dir_in=n > 0)
            sense = bot.sense() if status == 1 else None
            r.check('%s: status %d, %d bytes, residue %d%s' % (
                name, status, len(data), residue,
                ', sense %x/%02x/%02x' % sense if sense else ''),
                status in (0, 1), warn=True)
        last = rig.sectors - 1
        for name, lba, count in (('the last sector', last, 1),
                                 ('past the end', last + 1, 1),
                                 ('across the end', last, 2),
                                 ('far past the end', 0xfffffff0, 1)):
            cdb = struct.pack('>BBIBHB', 0x28, 0, lba, 0, count, 0)
            data, status, residue = bot.command(cdb, count * BLOCK)
            sense = bot.sense() if status == 1 else None
            ok = status == 0 if name == 'the last sector' else status == 1
            r.check('READ(10) %s: status %d, %d bytes%s' % (
                name, status, len(data),
                ', sense %x/%02x/%02x' % sense if sense else ''), ok,
                warn=name != 'the last sector')
        r.check('mass storage still works', bot.inquiry()[1] == 0)
        # Eject last: a host does it when the user ejects the drive.
        data, status, _ = bot.command(bytes([0x1b, 0, 0, 0, 2, 0]))
        r.check('START STOP UNIT eject: status %d' % status, status == 0,
                warn=True)
    finally:
        h.close()


def case_session_chaos(rig, r, rng):
    """Hosts that come and go at bad moments."""
    # Disconnect with every kind of URB in flight.
    for what in ('control', 'bulk in', 'bulk out', 'cbw only', 'interrupt'):
        h = rig.connect()
        d = rig.dev
        bot = rig.bot(h)
        if what == 'control':
            h.submit_control(0x80, 6, 0x0200, 0, 255)
        elif what == 'bulk in':
            h.bulk_out(d.bulk_out, bot.cbw(struct.pack(
                '>BBIBHB', 0x28, 0, 0, 0, 128, 0), 128 * BLOCK, True))
            h.submit(d.bulk_in, True, length=4096)
        elif what == 'bulk out':
            h.bulk_out(d.bulk_out, bot.cbw(struct.pack(
                '>BBIBHB', 0x2a, 0, 100, 0, 64, 0), 64 * BLOCK, False))
            for k in range(64):
                rig.shadow.pop(100 + k, None)
            h.submit(d.bulk_out, False, bytes(8192))
        elif what == 'cbw only':
            h.bulk_out(d.bulk_out, bot.cbw(bytes([0x12, 0, 0, 0, 36, 0]), 36,
                                           True))
        else:
            h.submit(d.int_in, True, length=8)
        h.close()
        ok = health(rig, r, 'disconnect with %s pending' % what)
        r.check('host disconnects with %s pending, next host works' % what,
                ok)
        if not ok:
            return

    # Quick reconnects, and requests a second host should not get through.
    for i in range(30):
        h = rig.connect(enumerate_=bool(i % 3))
        h.close()
    r.check('30 quick import and disconnect cycles', health(rig, r, 'cycles'))

    h = rig.connect()
    try:
        try:
            listed = rig.devlist()
        except (OSError, usbip.UsbipError):
            listed = []         # not served while imported: fine
        r.check('not listed while imported', listed == [], str(listed),
                warn=True)
        # The server serves one connection at a time: a second one waits in
        # the backlog, which a host sees as a timeout. That is a refusal too.
        try:
            h2 = usbip.Connection(rig.vm.usbip_path, timeout=2)
            try:
                h2.attach('1-1')
                r.check('a second import is refused', False, warn=True)
            finally:
                h2.close()
        except (usbip.UsbipError, OSError):
            r.check('a second import is refused', True)
        r.check('the first host still works', rig.bot(h).inquiry()[1] == 0)
    except (OSError, usbip.UsbipError) as e:
        r.check('a second host while imported', False, str(e))
    finally:
        h.close()


def raw_session(rig):
    """An imported connection with nothing set up, for malformed input."""
    if not rig.wait_listed():
        raise DeviceBroken('device not listed')
    c = usbip.Connection(rig.vm.usbip_path, timeout=3)
    c.attach('1-1')
    return c


def case_malformed(rig, r, rng):
    """USB/IP input no real host sends. The device may drop the connection,
    but must survive and serve the next host."""
    devid = 1 << 16 | 2

    def submit_hdr(seq, ep, dir_in, length, packets=0, setup=bytes(8),
                   flags=0):
        return (struct.pack('>IIIII', 1, seq, devid, dir_in, ep) +
                struct.pack('>IIIII', flags, length, 0, packets, 0) + setup)

    tests = [
        ('unknown command 7', struct.pack('>IIIII', 7, 1, devid, 0, 0) +
         bytes(28)),
        ('endpoint 15', submit_hdr(1, 15, 1, 64)),
        ('IN of 4 GiB - 1', submit_hdr(1, 1, 1, 0xffffffff)),
        ('OUT of 64 MiB, no data', submit_hdr(1, 1, 0, 64 << 20)),
        ('ISO packet count that overflows', submit_hdr(1, 1, 0, 16,
                                                       0x10000001) + bytes(
                                                           16)),
        ('negative length', submit_hdr(1, 1, 1, -1 & 0xffffffff)),
        ('control with wLength 65535', submit_hdr(
            1, 0, 1, 65535, setup=struct.pack('<BBHHH', 0x80, 6, 0x0100, 0,
                                              65535))),
        ('control OUT, wLength bigger than the data', submit_hdr(
            1, 0, 0, 4, setup=struct.pack('<BBHHH', 0x00, 9, 1, 0, 64)) +
         bytes(4)),
        ('unlink of an unknown seq', struct.pack('>IIIIII', 2, 5, devid, 0,
                                                 0, 999) + bytes(24)),
        ('half a header, then close', submit_hdr(1, 1, 1, 64)[:20]),
        ('a SUBMIT before the import', None),
    ]
    for i in range(20):
        tests.append(('random bytes #%d' % i,
                      bytes(rng.getrandbits(8)
                            for _ in range(rng.randrange(1, 300)))))
    for name, msg in tests:
        try:
            if msg is None:
                c = usbip.Connection(rig.vm.usbip_path, timeout=3)
                c.sock.sendall(submit_hdr(1, 0, 1, 18, setup=struct.pack(
                    '<BBHHH', 0x80, 6, 0x0100, 0, 18)))
            else:
                c = raw_session(rig)
                c.sock.sendall(msg)
            c.sock.settimeout(1)
            try:
                c.sock.recv(4096)
            except (socket.timeout, OSError):
                pass
            c.close()
        except (OSError, usbip.UsbipError):
            pass
        if not health(rig, r, name):
            r.report('FAIL', 'malformed input: %s' % name)
            raise DeviceBroken('broken by %s' % name)
    r.check('%d kinds of malformed USB/IP input survived' % len(tests), True)


def case_vbus(rig, r, rng):
    """The cable is pulled during I/O and plugged back in."""
    bad = []
    for i in range(8):
        h = rig.connect()
        d = rig.dev
        bot = rig.bot(h)
        try:
            h.bulk_out(d.bulk_out, bot.cbw(struct.pack(
                '>BBIBHB', 0x28, 0, 0, 0, 255, 0), 255 * BLOCK, True))
            h.submit(d.bulk_in, True, length=255 * BLOCK)
            time.sleep(rng.choice([0, 0.002, 0.02]))
            rig.vm.usb_vbus(False)
            # Every pending URB must complete or the connection close.
            try:
                h.poll(2)
            except (usbip.UsbipError, OSError):
                pass
        finally:
            h.close()
        time.sleep(rng.choice([0.05, 0.5, 2]))
        rig.vm.usb_vbus(True)
        if not rig.wait_listed(20):
            bad.append('#%d: not listed again' % i)
            break
    r.check('cable pulled during I/O 8 times, comes back', not bad,
            '; '.join(bad))


def case_soak(rig, r, rng):
    """A random mix of everything a busy host does, checked against a shadow
    copy of the scratch area."""
    h = rig.connect()
    bot = rig.bot(h)
    n = rig.args.iterations
    errors = []
    try:
        for i in range(n):
            op = rng.random()
            if op < 0.4:
                count = rng.choice([1, 1, 2, 8, 32, 128])
                lba = rng.randrange(1, PART_LBA - count)
                data = bytes(rng.getrandbits(8) for _ in range(count * BLOCK))
                bot.write(lba, data)
                for k in range(count):
                    rig.shadow[lba + k] = data[k * BLOCK:(k + 1) * BLOCK]
            elif op < 0.8 and rig.shadow:
                lba = rng.choice(list(rig.shadow))
                if bot.read(lba, 1) != rig.shadow[lba]:
                    errors.append('#%d: sector %d wrong' % (i, lba))
            elif op < 0.85:
                bot.tur()
            elif op < 0.9:
                dt = rng.choice([1, 2, 3])
                h.get_descriptor(dt, rng.choice([0, 1, 2]) if dt == 3 else 0,
                                 rng.randrange(1, 300), 0x409)
            elif op < 0.95:
                bot.command(bytes([0x1a, 0, 0x3f, 0, 0xc0, 0]), 0xc0)
            else:
                bot.reset_recovery()
            if errors and len(errors) > 5:
                break
        r.check('soak, %d random operations' % n, not errors,
                '; '.join(errors[:5]))
    finally:
        h.close()


# HID reports that Rockbox's USB screen sends for a key, per keypad mode
# (apps/usb_keymaps.c with the AGPTEK Rocker keymap that RBVP uses). A
# consumer report is [2, usage, 0, 0, 0]; a keyboard one is [1, modifiers,
# key, 0 x 5]. Each press is followed by an all-zero release report.
def _consumer(usage):
    return bytes([2, usage, 0, 0, 0])


def _keyboard(key, modifiers=0):
    return bytes([1, modifiers, key, 0, 0, 0, 0, 0])


HID_CTRL, HID_SHIFT, HID_ALT = 0x01, 0x02, 0x04
HID_MODES = [
    ('multimedia', [
        ('pgup', 100, _consumer(0xe9)),             # volume up
        ('pgdn', 100, _consumer(0xea)),             # volume down
        ('down', 100, _consumer(0xe2)),             # mute
        ('ret', 100, _consumer(0xcd)),              # play/pause
        ('right', 100, _consumer(0xb5)),            # next track
        ('left', 100, _consumer(0xb6)),             # previous track
        ('ret', 1500, _consumer(0xb7)),             # long select: stop
    ]),
    ('presentation', [
        ('right', 100, _keyboard(0x11)),            # N, next slide
        ('left', 100, _keyboard(0x13)),             # P, previous slide
        ('ret', 100, _keyboard(0x3e)),              # F5, start slideshow
        ('up', 100, _keyboard(0x37)),               # '.', black screen
        ('down', 100, _keyboard(0x36)),             # ',', white screen
        ('pgup', 100, _keyboard(0x2b)),             # Tab, next link
        ('pgdn', 100, _keyboard(0x2b, HID_SHIFT)),  # Shift+Tab
    ]),
    ('browser', [
        ('up', 100, _keyboard(0x52)),               # up arrow
        ('down', 100, _keyboard(0x51)),             # down arrow
        ('pgup', 100, _keyboard(0x57, HID_CTRL)),   # Ctrl+keypad plus
        ('pgdn', 100, _keyboard(0x56, HID_CTRL)),   # Ctrl+keypad minus
        ('left', 100, _keyboard(0x50, HID_ALT)),    # Alt+left, back
        ('right', 100, _keyboard(0x4f, HID_ALT)),   # Alt+right, forward
        ('ret', 100, _keyboard(0x44)),              # F11, full screen
    ]),
]


def case_hid(rig, r, rng):
    """Keys pressed on the device arrive as HID reports on the interrupt IN
    endpoint, in every keypad mode, while mass storage stays usable."""
    h = rig.connect()
    d = rig.dev
    if d.hid_if is None or d.int_in is None:
        r.report('WARN', 'hid: the device has no HID interface')
        h.close()
        return
    pending = []

    def arm():
        pending.append(h.submit(d.int_in, True, length=64))

    def collect(settle):
        """Reports that arrive within settle seconds, the IN kept pending."""
        got = []
        end = time.time() + settle
        while time.time() < end:
            h.poll(0.1)
            while pending and pending[0] in h.done:
                status, data, _ = h.done.pop(pending.pop(0))
                if status:
                    raise usbip.UrbError(-status, data)
                got.append(bytes(data))
                arm()
        return got

    def press(key, hold):
        rig.vm.press(key, hold)
        return collect(1.0 + hold / 1000.0)

    try:
        arm()
        arm()                       # two queued, as a host polling hard does
        time.sleep(1.5)             # the USB screen comes up
        stray = collect(0.5)
        r.check('hid: no reports without a key press', not stray,
                ' '.join(x.hex() for x in stray))

        # The keypad mode is a saved setting: find out which one is active
        # from what volume up sends.
        current = None
        for _ in range(len(HID_MODES)):
            got = press('pgup', 100)
            current = next((i for i, (mode, keys) in enumerate(HID_MODES)
                            for k, hold, rep in keys
                            if k == 'pgup' and got and got[0] == rep), None)
            if current is not None:
                break
            press('p', 100)         # power: next mode
        if current is None:
            r.check('hid: a key press sends a report', False,
                    'got %s' % [x.hex() for x in got])
            return

        for step in range(len(HID_MODES) + 1):
            mode, keys = HID_MODES[(current + step) % len(HID_MODES)]
            if step == len(HID_MODES):
                keys = keys[:1]     # back where it started: modes cycle
            for key, hold, want in keys:
                release = bytes([want[0]]) + bytes(len(want) - 1)
                got = press(key, hold)
                r.check('hid %s: %s%s sends %s' % (
                            mode, key, ' (held)' if hold > 500 else '',
                            want.hex()),
                        got == [want, release],
                        'got %s' % [x.hex() for x in got])
            if step < len(HID_MODES):
                got = press('p', 100)
                r.check('hid: power switches the mode without a report',
                        not got, 'got %s' % [x.hex() for x in got])

        # Mass storage keeps working with the interrupt IN pending.
        bot = rig.bot(h)
        r.check('hid: mass storage still reads with reports pending',
                bot.read(0, 1) == rig.mbr)
    finally:
        for seq in pending:
            try:
                h.wait_for(seq, 0.1)
            except (Timeout, DeviceBroken):
                pass
        h.close()


CASES = [
    ('enumeration', case_enumeration),
    ('standard', case_standard_requests),
    ('wlength', case_wlength_sweep),
    ('control-cancel', case_control_cancel),
    ('concurrent', case_concurrent_controls),
    ('bulk', case_bulk_queueing),
    ('bulk-cancel', case_bulk_cancel),
    ('bot-cases', case_bot_cases),
    ('bad-cbw', case_bad_cbw),
    ('scsi', case_scsi_windows),
    ('session', case_session_chaos),
    ('malformed', case_malformed),
    ('vbus', case_vbus),
    ('hid', case_hid),
    ('soak', case_soak),
]


def run_case(rig, results, name, fn, seed, keep):
    rng = random.Random('%s:%s' % (seed, name))
    random.seed('%s:%s:probe' % (seed, name))
    case_dir = os.path.join(keep or rig.work, name)
    os.makedirs(case_dir, exist_ok=True)
    rig.trace = open(os.path.join(case_dir, 'trace.jsonl'), 'w')
    uart_start = len(rig.vm.uart())
    t = time.time()
    print('--- %s: %s' % (name, fn.__doc__.split('\n')[0]), flush=True)
    try:
        fn(rig, results, rng)
        healthy = health(rig, results, name)
    except Exception as e:      # noqa: BLE001, a test must report and go on
        results.report('FAIL', '%s raised %s' % (name, type(e).__name__),
                       str(e))
        if not isinstance(e, (DeviceBroken, Timeout, usbip.UsbipError,
                              OSError)):
            traceback.print_exc()
        healthy = health(rig, results, name)
        healthy = False
    rig.trace.close()
    with open(os.path.join(case_dir, 'uart.log'), 'w') as f:
        f.write(rig.vm.uart()[uart_start:])
    print('    %.1fs' % (time.time() - t), flush=True)
    if not healthy:
        results.failed_cases.append(name)
        try:
            rig.vm.screenshot(os.path.join(case_dir, 'screen.png'))
        except Exception:       # noqa: BLE001
            pass
        print('    evidence in %s; restarting the machine' % case_dir,
              flush=True)
        rig.boot()


def main():
    parser = argparse.ArgumentParser(
        description=__doc__, formatter_class=argparse.RawTextHelpFormatter)
    parser.add_argument('build_dir', nargs='?')
    parser.add_argument('--qemu', help=qemu_tree.HELP)
    parser.add_argument('--arch', default='mips')
    parser.add_argument('--seed', default='1')
    parser.add_argument('--iterations', type=int, default=500,
                        help='operations in the soak case')
    parser.add_argument('--only', help='comma-separated case names')
    parser.add_argument('--skip', help='comma-separated case names')
    parser.add_argument('--keep', help='keep traces and logs here')
    parser.add_argument('--list', action='store_true')
    parser.add_argument('--kernel', action='store_true',
                        help='also run usb_kernel.py checks (needs setup)')
    parser.add_argument('--qemu-arg', action='append', default=[],
                        dest='qemu_extra', help='extra QEMU argument')
    args = parser.parse_args()
    if args.list:
        for name, fn in CASES:
            print('%-15s %s' % (name, fn.__doc__.split('\n')[0]))
        return 0
    if not args.build_dir:
        parser.error('the following arguments are required: build_dir')
    cases = CASES
    if args.only:
        want = args.only.split(',')
        cases = [c for c in CASES if c[0] in want]
    if args.skip:
        cases = [c for c in cases if c[0] not in args.skip.split(',')]

    work = tempfile.mkdtemp(prefix='rbvp-torture-')
    if args.keep:
        os.makedirs(args.keep, exist_ok=True)
    results = Results()
    rig = Rig(args, work)
    try:
        rig.make_disk()
        rig.boot()
        for name, fn in cases:
            run_case(rig, results, name, fn, args.seed, args.keep)
        if args.kernel:
            import usb_kernel
            rig.trace = open(os.devnull, 'w')
            usb_kernel.run(rig, results, random.Random(args.seed))
    finally:
        if args.keep and rig.vm:
            with open(os.path.join(args.keep, 'uart-full.log'), 'w') as f:
                f.write(rig.vm.uart())
        rig.close()
        shutil.rmtree(work, ignore_errors=True)
    c = results.counts
    print('%d pass, %d warn, %d fail; broken by: %s; seed %s' % (
        c['PASS'], c['WARN'], c['FAIL'],
        ', '.join(results.failed_cases) or 'nothing', args.seed))
    return c['FAIL']


if __name__ == '__main__':
    sys.exit(main())
