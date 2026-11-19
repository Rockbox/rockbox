#!/bin/sh
# One-time setup, as root, so that usb_torture.py --kernel runs unattended
# with no sudo: vhci-hcd loads at boot, and members of the group "usbip" may
# attach and detach USB/IP devices and use the RBVP USB disk (1209:0001).
#
#   sudo utils/qemu-rbvp/setup-usbip-perms.sh [USER]     (default: $SUDO_USER)
#   sudo utils/qemu-rbvp/setup-usbip-perms.sh --remove
#
# Then log in again, or run "newgrp usbip", for the group to take effect.
#
# What this grants: writing vhci-hcd's attach file lets a group member give the
# kernel any connected socket as a USB device, so a member can attach any
# USB/IP device to this machine, as root could with "usbip attach". Only add
# users you would let plug arbitrary USB devices in.
set -e
RULES=/etc/udev/rules.d/70-rbvp-usbip.rules
MODLOAD=/etc/modules-load.d/rbvp-vhci-hcd.conf

if [ "$(id -u)" != 0 ]; then
    echo "run as root: sudo $0" >&2
    exit 1
fi

if [ "$1" = --remove ]; then
    rm -f "$RULES" "$MODLOAD"
    udevadm control --reload
    echo "removed $RULES and $MODLOAD; the group usbip is left in place"
    exit 0
fi

user=${1:-$SUDO_USER}
[ -n "$user" ] || { echo "usage: $0 USER" >&2; exit 2; }

getent group usbip > /dev/null || groupadd --system usbip
usermod -aG usbip "$user"

echo vhci-hcd > "$MODLOAD"

cat > "$RULES" << 'EOF'
# RBVP USB testing (Rockbox utils/qemu-rbvp): let the group usbip use vhci-hcd.
ACTION=="add", SUBSYSTEM=="platform", KERNEL=="vhci_hcd.*", \
  RUN+="/bin/chgrp usbip /sys%p/attach /sys%p/detach", \
  RUN+="/bin/chmod g+w /sys%p/attach /sys%p/detach"
# The RBVP device's disk and HID nodes, only when attached through vhci-hcd.
# The desktop must not automount it while the tests write raw sectors.
SUBSYSTEM=="block", DEVPATH=="*/vhci_hcd.*", ENV{ID_VENDOR_ID}=="1209", \
  ENV{ID_MODEL_ID}=="0001", GROUP="usbip", MODE="0660", ENV{UDISKS_IGNORE}="1"
SUBSYSTEM=="hidraw", DEVPATH=="*/vhci_hcd.*", GROUP="usbip", MODE="0660"
# Optional: USB captures with Wireshark (group wireshark), for triage.
SUBSYSTEM=="usbmon", GROUP="wireshark", MODE="0640"
EOF

udevadm control --reload
modprobe vhci-hcd
modprobe usbmon 2> /dev/null || true
# The vhci platform devices already exist: apply the rule to them now.
udevadm trigger --action=add --subsystem-match=platform \
    --sysname-match='vhci_hcd.*'
udevadm trigger --action=add --subsystem-match=usbmon 2> /dev/null || true
udevadm settle

ls -l /sys/devices/platform/vhci_hcd.0/attach /sys/devices/platform/vhci_hcd.0/detach
echo "done: $user is in group usbip (log in again or run: newgrp usbip)"
