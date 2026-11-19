#!/bin/bash
# Create an RBVP disk image: an MBR with one FAT32 partition, optionally filled
# from a Rockbox build's rockbox.zip and any extra files.
# Usage: mkdisk.sh IMAGE SIZE_MB [ROCKBOX_ZIP] [EXTRA_FILE_OR_DIR...]
# Needs dosfstools, util-linux and, to add files, mtools and unzip.
set -e
PATH=$PATH:/usr/sbin:/sbin

image=$1
size_mb=$2
zip=$3
[ -n "$image" ] && [ -n "$size_mb" ] ||
    { echo "usage: $0 IMAGE SIZE_MB [ROCKBOX_ZIP] [EXTRA_FILE_OR_DIR...]" >&2; exit 2; }
shift 2
[ $# -gt 0 ] && shift

part_kib=$((size_mb * 1024 - 1024))

rm -f "$image"
truncate -s "${size_mb}M" "$image"
echo 'start=2048, type=c' | sfdisk -q "$image"
mkfs.vfat -F 32 --offset=2048 -n ROCKBOX "$image" "$part_kib" > /dev/null

if [ -n "$zip" ]; then
    tmp=$(mktemp -d)
    trap 'rm -rf "$tmp"' EXIT
    unzip -q "$zip" -d "$tmp"
    MTOOLS_SKIP_CHECK=1 mcopy -s -i "$image@@1M" "$tmp/.rockbox" ::/
fi
for f in "$@"; do
    MTOOLS_SKIP_CHECK=1 mcopy -s -i "$image@@1M" "$f" ::/
done
