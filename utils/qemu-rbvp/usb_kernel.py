"""Drive the RBVP USB device through the Linux kernel: vhci-hcd, usb-storage.

Used by usb_torture.py --kernel. No usbip binary and no root: this opens the
USB/IP connection itself, imports the device, and hands the socket to vhci-hcd
by writing "port sockfd devid speed" to its sysfs attach file. That file and
the disk node need the permissions setup-usbip-perms.sh sets up once.
"""
import glob
import mmap
import os
import subprocess
import threading
import time

import usbip

VHCI = '/sys/devices/platform/vhci_hcd.0'
BLOCK = 512
SPEED_HIGH = 3
# What the kernel logs when a device misbehaves
KERNEL_ERRORS = ('reset high-speed', 'timeout', 'descriptor read', 'error -',
                 'not accepting address', 'unable to enumerate',
                 'Unhandled error code', 'I/O error', 'rejecting I/O',
                 'device offline', 'stall')


class NotSetUp(Exception):
    pass


def check_setup():
    if not os.path.exists(VHCI):
        raise NotSetUp('vhci-hcd is not loaded')
    for f in ('attach', 'detach'):
        if not os.access(os.path.join(VHCI, f), os.W_OK):
            raise NotSetUp('%s/%s is not writable' % (VHCI, f))


def free_port():
    """A free high-speed vhci port."""
    with open(os.path.join(VHCI, 'status')) as f:
        for line in f:
            fields = line.split()
            # hub port sta spd dev sockfd local_busid; sta 4 is free
            if fields[0] == 'hs' and int(fields[2]) == 4:
                return int(fields[1])
    raise RuntimeError('no free vhci port')


def find_disk(timeout=20):
    """The block device of the vhci-attached mass storage interface."""
    end = time.time() + timeout
    while time.time() < end:
        for b in glob.glob('/sys/block/sd*'):
            if 'vhci_hcd' in os.path.realpath(b):
                dev = '/dev/' + os.path.basename(b)
                if os.path.exists(dev) and os.access(dev, os.R_OK | os.W_OK):
                    with open(os.path.join(b, 'size')) as f:
                        if int(f.read()):
                            return dev
        time.sleep(0.2)
    return None


def kernel_log_since(stamp):
    """Kernel messages since a time, readable by the adm group."""
    out = subprocess.run(['journalctl', '-k', '-o', 'short-monotonic',
                          '--no-pager', '--since', '@%d' % int(stamp)],
                         capture_output=True, text=True)
    return [line for line in out.stdout.splitlines()
            if any(e in line for e in KERNEL_ERRORS) and
            ('usb' in line or 'sd ' in line or 'vhci' in line)]


class Attached:
    def __init__(self, rig):
        if not rig.wait_listed(20):
            raise RuntimeError('device not listed')
        self.conn = usbip.Connection(rig.vm.usbip_path)
        dev = self.conn.attach('1-1')
        self.port = free_port()
        devid = dev['busnum'] << 16 | dev['devnum']
        with open(os.path.join(VHCI, 'attach'), 'w') as f:
            f.write('%d %d %d %d' % (self.port, self.conn.sock.fileno(), devid,
                                     SPEED_HIGH))
        # vhci-hcd holds its own reference to the socket now.
        self.conn.sock.detach()

    def detach(self):
        try:
            with open(os.path.join(VHCI, 'detach'), 'w') as f:
                f.write(str(self.port))
        except OSError:
            pass


def aligned(n):
    return mmap.mmap(-1, n)


def pread_direct(fd, lba, count):
    buf = aligned(count * BLOCK)
    n = os.preadv(fd, [buf], lba * BLOCK)
    return bytes(buf[:n])


def pwrite_direct(fd, lba, data):
    buf = aligned(len(data))
    buf.write(data)
    return os.pwritev(fd, [buf], lba * BLOCK)


def run(rig, results, rng):
    try:
        check_setup()
    except NotSetUp as e:
        results.report('WARN', 'kernel tests skipped', '%s; run '
                       'setup-usbip-perms.sh once as root' % e)
        return
    start = time.time() - 1
    print('--- kernel: vhci-hcd and usb-storage', flush=True)

    # Attach and detach repeatedly: the kernel enumerates the device each time.
    bad = []
    for i in range(20):
        a = Attached(rig)
        disk = find_disk()
        if not disk:
            bad.append('#%d: no disk' % i)
        else:
            fd = os.open(disk, os.O_RDONLY | os.O_DIRECT)
            if pread_direct(fd, 0, 1) != rig.mbr:
                bad.append('#%d: sector 0 differs' % i)
            os.close(fd)
        a.detach()
        time.sleep(0.5)
        if bad:
            break
    results.check('kernel: 20 attach, read, detach cycles', not bad,
                  '; '.join(bad))

    a = Attached(rig)
    disk = find_disk()
    if not results.check('kernel: disk node appears', disk is not None):
        a.detach()
        return
    fd = os.open(disk, os.O_RDWR | os.O_DIRECT)
    try:
        # Written through the kernel, read back with the cache bypassed.
        errors = []
        written = {}
        for i in range(200):
            count = rng.choice([1, 8, 64, 240, 256, 1024, 2048])
            lba = rng.randrange(1, 65536 - count)
            data = os.urandom(count * BLOCK)
            pwrite_direct(fd, lba, data)
            os.fsync(fd)
            if pread_direct(fd, lba, count) != data:
                errors.append('#%d: %d sectors at %d' % (i, count, lba))
            for k in range(count):
                written[lba + k] = data[k * BLOCK:(k + 1) * BLOCK]
        results.check('kernel: 200 direct writes and reads verified',
                      not errors, '; '.join(errors[:3]))
        rig.shadow.update(written)

        # Several readers at once: usb-storage queues them on one device.
        errs = []

        def reader(seed):
            r2 = __import__('random').Random(seed)
            fd2 = os.open(disk, os.O_RDONLY | os.O_DIRECT)
            try:
                for _ in range(50):
                    lba = r2.choice(list(written))
                    if pread_direct(fd2, lba, 1) != written[lba]:
                        errs.append(lba)
            except OSError as e:
                errs.append(str(e))
            finally:
                os.close(fd2)
        threads = [threading.Thread(target=reader, args=(k,))
                   for k in range(4)]
        for t in threads:
            t.start()
        for t in threads:
            t.join(120)
        results.check('kernel: 4 parallel readers', not errs,
                      str(errs[:3]))
    finally:
        os.close(fd)

    # Detach in the middle of a large read.
    def big_read():
        try:
            fd2 = os.open(disk, os.O_RDONLY | os.O_DIRECT)
            for _ in range(100):
                pread_direct(fd2, 0, 2048)
            os.close(fd2)
        except OSError:
            pass
    t = threading.Thread(target=big_read)
    t.start()
    time.sleep(0.3)
    a.detach()
    t.join(60)
    results.check('kernel: detached during I/O, the reader returns',
                  not t.is_alive())
    time.sleep(1)
    from usb_torture import health
    results.check('kernel: device healthy after the detach',
                  health(rig, results, 'kernel detach'))

    log = kernel_log_since(start)
    results.check('kernel log has no USB errors', not log,
                  ' | '.join(log[:5]), warn=True)
