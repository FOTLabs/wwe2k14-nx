#!/bin/bash
# Lays out WWE 2K14's SD folder from the Switch build: switch/wwe2k14-nx with the NRO and its settings. The game goes beside
# them as switch/wwe2k14-nx/game_root (tools/extract_iso.py), about 8 GB and not copied here. This uploads nothing.
#   tools/win/package_wwe2k14.sh <staging folder>
set -e
root="$(cd "$(dirname "$0")/../.." && pwd)"
dest="$1/switch/wwe2k14-nx"
mkdir -p "$dest"
cp "$root/out/nx/sa2.nro" "$dest/wwe2k14-nx.nro"
cp "$root/app/sa2_switch.toml" "$dest/wwe2k14.toml"
ls -la "$dest"
