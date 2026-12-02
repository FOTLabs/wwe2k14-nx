"""Package an existing game ISO and current Switch build without a second extracted copy."""
import argparse
import hashlib
from pathlib import Path, PurePosixPath
import shutil
import zipfile

from extract_iso import SECTOR, find_partition, read_volume_descriptor, walk

ROOT = Path(__file__).resolve().parents[1]


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('iso', type=Path)
    parser.add_argument('--nro', type=Path, required=True)
    parser.add_argument('--config', type=Path, required=True)
    parser.add_argument('--output', type=Path, required=True)
    args = parser.parse_args()
    if args.output.exists():
        raise SystemExit('Output already exists; choose a new name')
    partial = args.output.with_suffix('.partial.zip')
    if partial.exists():
        raise SystemExit('Partial archive already exists; inspect it before retrying')
    prefix = 'switch/wwe2k14-nx/'
    hashes = []
    args.output.parent.mkdir(parents=True, exist_ok=True)
    with args.iso.open('rb') as iso:
        base, _ = find_partition(iso)
        sector, size = read_volume_descriptor(iso, base)
        entries = list(walk(iso, base, sector, size))
        files = [(name, entry) for name, entry in entries if not entry['is_dir']]
        total = sum(entry['size'] for _, entry in files)
        for name, _ in entries:
            if any(p in ('', '.', '..') for p in name.split('/')) or '\\' in name or ':' in name:
                raise SystemExit(f'Unsafe ISO path: {name}')
        if shutil.disk_usage(args.output.parent).free < total + args.nro.stat().st_size + (256 << 20):
            raise SystemExit('Insufficient disk space for worst-case ZIP size')
        xex = next(entry for name, entry in files if name.lower() == 'default.xex')
        iso.seek(base + xex['sector'] * SECTOR)
        if hashlib.sha256(iso.read(xex['size'])).digest() != hashlib.sha256((ROOT/'assets/game_root/default.xex').read_bytes()).digest():
            raise SystemExit('ISO executable does not match the project executable')
        print(f'Packaging {len(files)} game files ({total:,} bytes)', flush=True)
        with zipfile.ZipFile(partial, 'w', zipfile.ZIP_DEFLATED, compresslevel=1, allowZip64=True) as archive:
            def add_stream(name, source, length):
                digest = hashlib.sha256()
                with archive.open(name, 'w', force_zip64=True) as dest:
                    while length:
                        chunk = source.read(min(length, 1 << 20))
                        if not chunk:
                            raise EOFError(f'Short input: {name}')
                        dest.write(chunk)
                        digest.update(chunk)
                        length -= len(chunk)
                hashes.append(f'{digest.hexdigest()}  {name}')

            for path, name in [(args.nro, 'wwe2k14-nx.nro'), (args.config, 'sa2.toml')]:
                with path.open('rb') as source:
                    add_stream(prefix+name, source, path.stat().st_size)
            for name, entry in entries:
                if entry['is_dir']:
                    archive.mkdir(prefix+'game_root/'+name+'/')
            for i, (name, entry) in enumerate(files, 1):
                iso.seek(base + entry['sector'] * SECTOR)
                add_stream(prefix+'game_root/'+name, iso, entry['size'])
                if i % 50 == 0 or i == len(files):
                    print(f'{i}/{len(files)} game files', flush=True)
            archive.writestr('SHA256SUMS.txt', '\n'.join(hashes)+'\n')
            archive.writestr('README.txt',
                'WWE 2K14 - FOTLabs Switch test build\n\n'
                'Extract the ZIP to the root of the other Switch microSD card.\n'
                'Expected executable: /switch/wwe2k14-nx/wwe2k14-nx.nro\n'
                'Keep game_root and sa2.toml beside the NRO.\n'
                'Launch through the same full-memory homebrew method used on the first Switch.\n'
                'The included settings match the current tested console configuration.\n'
                'The FOTLabs intro includes: If you paid for this, you got scammed\n'
                'Game files, newest NRO and settings are included; existing saves are not transferred.\n'
                'Shader programs are embedded; runtime caches are rebuilt on the other Switch.\n'
                'SHA256SUMS.txt lists the NRO, settings and all game files.\n')
    print('Checking every ZIP entry for CRC/decompression errors...', flush=True)
    with zipfile.ZipFile(partial) as archive:
        bad = archive.testzip()
        if bad:
            raise SystemExit(f'ZIP verification failed: {bad}')
        if len(archive.namelist()) != len(entries)+4:
            raise SystemExit('Unexpected archive entry count')
    partial.rename(args.output)
    with args.output.open('rb') as source:
        digest = hashlib.file_digest(source, 'sha256').hexdigest()
    args.output.with_suffix('.zip.sha256').write_text(f'{digest}  {args.output.name}\n')
    print(f'Verified ZIP: {args.output} ({args.output.stat().st_size:,} bytes)', flush=True)
    print(f'SHA256: {digest}', flush=True)


if __name__ == '__main__':
    main()
