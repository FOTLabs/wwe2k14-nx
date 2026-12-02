# FOTLabs startup intro

An original 5.2-second motion identity: forest ridges, cartographic contours,
a turning brass compass, a traced route, and the FOTLabs wordmark and GitHub URL.
The notice uses Thorhax's wording: "If you paid for this, you got scammed".
The ambient wind and three-note chime are synthesized; no video, soundtrack,
or branding assets from Thorhax's intro are used.

The intro runs before game display/audio setup, then closes its framebuffer and
audio service and releases its artwork and scratch buffers. It adds startup time
but no ongoing match work. It runs at 30 fps using elapsed time and changes no
CPU/GPU clocks. A, B, + or - skips after the first 0.35 seconds.

Optional `sa2.toml` settings:

```toml
fotlabs_intro = false        # skip the intro altogether (default true)
fotlabs_intro_audio = false  # silence only the intro (default true)
```

Global `audio_mute` also silences the intro. Failure to acquire a framebuffer
continues into normal startup; failure to acquire audio leaves visuals enabled.

## Preview and regenerate

The checked-in masks build without font tools. To regenerate, run
`python tools/make_fotlabs_intro_assets.py` with Pillow and the installed fonts,
or pass `--serif` and `--sans`. No font files are bundled.

From the repository root in the Windows compiler environment:

```powershell
. tools/win/env.ps1
New-Item -ItemType Directory -Force out/fotlabs-intro | Out-Null
clang++ -std=c++20 -O2 tools/fotlabs_intro_preview.cpp -o out/fotlabs-intro/preview.exe
python tools/fotlabs_intro_preview.py
```

The preview uses exactly the runtime renderer and sound generator. Its guarded
framebuffer checks every row and both ends while producing all 156 frames.
The MP4 is a review artifact; the Switch build renders directly, without a video
decoder or external asset files.
