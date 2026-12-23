#!/bin/bash
# make_thm.sh: the stand-in thumbnail JPEGs for the plugin option mcthm=<SP>/thm/main.jpg@<SP>/thm/small.jpg:
# flat mid-gray (Y = Cb = Cr = 128, like the mcsim video) at the sizes libmpr's Exif header announces
# (main image 1280x720 in the Exif IFD, IFD1 thumbnail 160x120), baseline 4:2:2.
SP="$(cd "$(dirname "$0")" && pwd)"; mkdir -p "$SP/thm"
for s in main:1280x720 small:160x120; do
  ffmpeg -nostdin -v error -y -f lavfi -i color=c=0x808080:s=${s#*:} -frames:v 1 -pix_fmt yuvj422p -q:v 2 "$SP/thm/${s%%:*}.jpg" || exit 1
done
ls -l "$SP/thm"
