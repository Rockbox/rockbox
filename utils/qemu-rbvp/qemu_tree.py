"""Find the QEMU tree these tests run against.

That is a checkout of the rbvp branch of git://git.rockbox.org/qemu, built in
its build/ directory. It is given with --qemu DIR on the command line or in the
RBVP_QEMU environment variable. Importing this module puts the tree's
tests/rbvp/ on sys.path, for its helpers rbvp_vm.py (runs a machine) and
usbip.py (a USB/IP host), and fails with a clear message if it finds no tree.
"""
import os
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
ROCKBOX_DIR = os.path.normpath(os.path.join(HERE, '..', '..'))
HELP = ('the QEMU tree: rbvp branch of git://git.rockbox.org/qemu, built in '
        'its build/ directory (default: $RBVP_QEMU)')


def _find(argv):
    path = None
    for i, arg in enumerate(argv):
        if arg == '--qemu' and i + 1 < len(argv):
            path = argv[i + 1]
        elif arg.startswith('--qemu='):
            path = arg.split('=', 1)[1]
    path = path or os.environ.get('RBVP_QEMU')
    if not path:
        sys.exit('Give the QEMU tree with --qemu DIR or RBVP_QEMU: %s' % HELP)
    path = os.path.abspath(os.path.expanduser(path))
    helpers = os.path.join(path, 'tests', 'rbvp')
    if not os.path.isfile(os.path.join(helpers, 'rbvp_vm.py')):
        sys.exit('%s is not an RBVP QEMU tree: no tests/rbvp/rbvp_vm.py' % path)
    sys.path.insert(0, helpers)
    return path


QEMU_DIR = _find(sys.argv)
