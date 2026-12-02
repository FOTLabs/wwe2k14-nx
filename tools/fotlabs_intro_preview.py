"""Encode the shared C++ intro renderer after building preview.exe (see docs)."""
from pathlib import Path
import subprocess
import shutil
import wave

root = Path(__file__).resolve().parents[1]
out = root / 'out/fotlabs-intro'
exe = out / 'preview.exe'
ffmpeg = shutil.which('ffmpeg')
if not ffmpeg:
    raise SystemExit('ffmpeg must be on PATH')
audio = subprocess.run([str(exe), 'audio'], capture_output=True, check=True).stdout
with wave.open(str(out / 'intro.wav'), 'wb') as f:
    f.setparams((1, 2, 48000, 0, 'NONE', 'not compressed'))
    f.writeframes(audio)
renderer = subprocess.Popen([str(exe)], stdout=subprocess.PIPE)
try:
    subprocess.run([ffmpeg, '-hide_banner', '-loglevel', 'error', '-y',
                    '-f', 'rawvideo', '-pixel_format', 'rgba', '-video_size', '1280x720',
                    '-framerate', '30', '-i', 'pipe:0', '-i', str(out / 'intro.wav'),
                    '-c:v', 'libx264', '-crf', '18', '-pix_fmt', 'yuv420p',
                    '-c:a', 'aac', '-b:a', '128k', '-shortest', '-movflags', '+faststart',
                    str(out / 'fotlabs-intro.mp4')], stdin=renderer.stdout, check=True)
finally:
    renderer.stdout.close()
    result = renderer.wait()
if result:
    raise SystemExit(f'Renderer failed (including framebuffer guard check): {result}')
print(out / 'fotlabs-intro.mp4')
