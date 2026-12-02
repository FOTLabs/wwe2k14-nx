#!/usr/bin/env python3
"""Builds the installer's GitHub Pages site: installer/ plus the release's NRO and settings, and release.json with
their SHA-256 hashes, so the page downloads them from its own origin and checks them.

  python tools/installer_site.py <release zip> <output folder>

The release zip is the one attached to the GitHub release (switch/wwe2k14-nx/wwe2k14-nx.nro and wwe2k14.toml). The site
never holds game files: the page makes game_root from the player's own disc.
"""
import hashlib
import json
import re
import shutil
import sys
import zipfile
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
SITE_FILES = ['index.html', 'app.js', 'core.js', 'style.css', 'game.json']
IN_ZIP = {'nro': 'switch/wwe2k14-nx/wwe2k14-nx.nro', 'config': 'switch/wwe2k14-nx/wwe2k14.toml'}


def main():
    if len(sys.argv) != 3:
        sys.exit(__doc__)
    release_zip, out = Path(sys.argv[1]), Path(sys.argv[2])
    version = re.search(r'(\d+\.\d+\.\d+)', release_zip.name)
    if not version:
        sys.exit('installer_site: the zip name carries no version (e.g. WWE2K14-NX-1.0.1.zip)')
    if out.exists():
        shutil.rmtree(out)
    (out / 'release').mkdir(parents=True)
    for name in SITE_FILES:
        shutil.copy2(ROOT / 'installer' / name, out / name)

    manifest = {'version': version.group(1)}

    def publish(key, data, name):
        (out / 'release' / name).write_bytes(data)
        manifest[key] = {'url': './release/' + name, 'sha256': hashlib.sha256(data).hexdigest(), 'size': len(data)}

    with zipfile.ZipFile(release_zip) as z:
        publish('nro', z.read(IN_ZIP['nro']), 'wwe2k14-nx.nro')
        publish('config', z.read(IN_ZIP['config']), 'wwe2k14.toml')
    publish('license', (ROOT / 'LICENSE').read_bytes(), 'LICENSE.txt')
    notices = (ROOT / 'THIRD_PARTY_NOTICES.md').read_bytes()
    publish('notices', notices, 'THIRD_PARTY_NOTICES.md')
    (out / 'THIRD_PARTY_NOTICES.md').write_bytes(notices)  # the page's "Credits & licenses" link
    (out / '.nojekyll').write_text('')
    (out / 'release.json').write_text(json.dumps(manifest, indent=2) + '\n')
    print('installer site %s: NRO %s' % (manifest['version'], manifest['nro']['sha256']))


if __name__ == '__main__':
    main()
