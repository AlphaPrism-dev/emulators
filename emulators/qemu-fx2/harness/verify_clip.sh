#!/bin/bash
# verify_clip.sh <run dir>: the checks STATUS.md requires for a clip claim: which QEMU binary ran (con.log line 1),
# MEDIAPRO videoType/dur, M01 captureFps, ffprobe streams + packet counts, and ffmpeg error lines for video and audio.
d=$1; c="$d/card/C0001.MP4"
echo "binary: $(head -1 "$d/con.log" | grep -o '[^ ]*/qemu-system-aarch64')"
[ -f "$c" ] || { echo "no $c"; exit 1; }
echo "MP4: $(stat -f %z "$c") bytes, md5 $(md5 -q "$c")"
grep -o 'videoType="[^"]*"\|dur="[^"]*"' "$d/card/MEDIAPRO.XML" | tr '\n' ' '; echo
grep -o 'captureFps="[^"]*"' "$d/card/C0001M01.XML"
ffprobe -v error -count_packets -show_entries stream=index,codec_name,profile,pix_fmt,width,height,r_frame_rate,nb_read_packets,duration -of compact "$c"
echo "video error lines: $(ffmpeg -nostdin -v error -i "$c" -map 0:v -f null - 2>&1 | wc -l | tr -d ' ')"
echo "audio error lines: $(ffmpeg -nostdin -v error -i "$c" -map 0:a -f null - 2>&1 | wc -l | tr -d ' ')"
