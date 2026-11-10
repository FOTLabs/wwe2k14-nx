#!/bin/bash
# WWE 2K14 on the PC: boots, goes through the menus by script and fights, then keeps the log and a contact sheet.
#   tools/win/wwe_play.sh <xenos|renut> <out folder name under F:/ufc3-work/wwe2k14> <seconds, 270 is enough for a stretch of fight> [more flags]
cd "$(dirname "$0")/../.." || exit 1
rm -f out/pc/logs/sa2_*.log
# Title, past the storage notices, "No" to a new save and "Yes" to going without one, then the default match.
S="16:START,20:START,24:START,36:A,39:LEFT,41:A"
for t in $(seq 50 6 124); do S="$S,$t:A"; done
# Entrance skipped with A and X, then strike, grapple and walk.
t=130; n=0; B=(X A LX+ X RT LX- A X LY+ X A LY-)
while [ "$t" -lt "$3" ]; do
  b=${B[$((n % 12))]}
  case $b in LX* | LY*) S="$S,$t:$b:1" ;; *) S="$S,$t:$b" ;; esac
  t=$((t + 2)); n=$((n + 1))
done
frames=$((($3 - 125) / 5))
powershell -NoProfile -ExecutionPolicy Bypass -File tools/win/boot_pc.ps1 -Out "F:/ufc3-work/wwe2k14/$2" -Seconds "$3" \
  -Extra "--sa2_renderer=$1 --input_script=$S --sa2_video_s=120 --sa2_video_frames=$frames --sa2_video_every=300 --sa2_video_lockstep=false $4"
cp out/pc/captures/video_120s.rgba "F:/ufc3-work/wwe2k14/$2/v.rgba"
cd "F:/ufc3-work/wwe2k14/$2" || exit 1
ffmpeg -y -loglevel error -f rawvideo -pix_fmt rgb0 -s 640x360 -i v.rgba -vf "scale=240:135,tile=8x8:padding=3" -frames:v 1 sheet.png
