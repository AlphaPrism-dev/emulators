#!/bin/bash
# readcard.sh <img>: attach read-only, list every file with size, detach.
img=$1; mp=$(mktemp -d /tmp/fx2card.XXXX)
dev=$(hdiutil attach -readonly -imagekey diskimage-class=CRawDiskImage -nomount "$img" | awk 'NR==1{print $1}')
diskutil mount readOnly -mountPoint "$mp" ${dev}s1 >/dev/null && find "$mp" -exec ls -ld {} \; | sed "s#$mp##"
diskutil unmount "$mp" >/dev/null 2>&1; hdiutil detach $dev >/dev/null; rmdir "$mp"
