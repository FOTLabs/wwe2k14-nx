// node --test installer/tests/*.test.js        (WWE_ISO=<disc image> also runs the real-disc test)
import { test } from 'node:test';
import assert from 'node:assert/strict';
import { openAsBlob, openSync, readSync, fstatSync } from 'node:fs';
import { writeFile, mkdtemp } from 'node:fs/promises';
import { execFileSync } from 'node:child_process';
import { tmpdir } from 'node:os';
import { join } from 'node:path';
import { safePath, crc32, uniqueFiles, discFiles, validateGame, ZipWriter, SECTOR } from '../core.js';

test('paths that could leave the folder or alias a file are refused', () => {
  for (const p of ['../a', '/a', 'a/../b', 'a\\b', 'a//b', 'a/', 'C:a', 'a.', 'a ', 'a\u0001']) assert.throws(() => safePath(p));
  assert.equal(safePath('pac/evt/evtmov.pac'), 'pac/evt/evtmov.pac');
  assert.throws(() => uniqueFiles([{ path: 'a' }, { path: 'A' }]));
});

test('CRC-32 check value', () => {
  assert.equal((crc32(new TextEncoder().encode('123456789')) ^ 0xffffffff) >>> 0, 0xcbf43926);
});

/** A tiny XGD3 image: partition at 0x2080000, root folder with default.xex and an empty folder. */
function syntheticDisc() {
  const base = 0x2080000;
  const data = new Uint8Array(base + 40 * SECTOR);
  const v = new DataView(data.buffer);
  const desc = base + 32 * SECTOR;
  const root = base + 34 * SECTOR;
  data.set(new TextEncoder().encode('MICROSOFT*XBOX*MEDIA'), desc);
  v.setUint32(desc + 20, 34, true);
  v.setUint32(desc + 24, 64, true);
  const entry = (at, right, sector, size, attr, name) => {
    const n = new TextEncoder().encode(name);
    v.setUint16(root + at + 2, right / 4, true);
    v.setUint32(root + at + 4, sector, true);
    v.setUint32(root + at + 8, size, true);
    data[root + at + 12] = attr;
    data[root + at + 13] = n.length;
    data.set(n, root + at + 14);
  };
  entry(0, 28, 36, 4, 0x80, 'default.xex');
  entry(28, 0, 0, 0, 0x10, 'empty');
  data.set([0x58, 0x45, 0x58, 0x32], base + 36 * SECTOR); // "XEX2"
  return data;
}

test('reads an XGD3 image and validates its executable', async () => {
  const files = await discFiles(new Blob([syntheticDisc()]));
  assert.deepEqual(files.map((f) => f.path), ['default.xex']);
  assert.equal(await files[0].blob.text(), 'XEX2');
  await assert.rejects(() => validateGame(files, { title: 't', xexSha256: '0' }), /Unsupported game version/);
  await assert.rejects(() => discFiles(new Blob([new Uint8Array(70000)])), /not an Xbox 360 disc/);
});

test('a ZIP that Python reads back, byte for byte', async () => {
  const chunks = [];
  const zip = new ZipWriter({ write: async (b) => chunks.push(b.slice()) });
  await zip.add('switch/wwe2k14-nx/wwe2k14.toml', new Blob(['log_level = "critical"\n']));
  await zip.add('switch/wwe2k14-nx/game_root/empty.bin', new Blob([]));
  await zip.add('switch/wwe2k14-nx/game_root/big.bin', new Blob([new Uint8Array(9 * 1024 * 1024).fill(7)]));
  await zip.finish();
  const dir = await mkdtemp(join(tmpdir(), 'wwe-zip-'));
  const file = join(dir, 'test.zip');
  await writeFile(file, Buffer.concat(chunks));
  const out = execFileSync(process.env.PYTHON || 'python', [
    '-I',
    '-c',
    'import sys,zipfile;z=zipfile.ZipFile(sys.argv[1]);assert z.testzip() is None;print(*[f"{i.filename}:{i.file_size}" for i in z.infolist()])',
    file,
  ]).toString();
  assert.equal(
    out.trim(),
    'switch/wwe2k14-nx/wwe2k14.toml:23 switch/wwe2k14-nx/game_root/empty.bin:0 switch/wwe2k14-nx/game_root/big.bin:9437184',
  );
});

test('past 4 GiB the central directory switches to ZIP64', async () => {
  const chunks = [];
  const zip = new ZipWriter({ write: async (b) => chunks.push(b.slice()) });
  zip.offset = 2 ** 32 + 100; // as if 4 GiB of game files came first
  await zip.add('late.bin', new Blob(['x']));
  await zip.finish();
  const data = Buffer.concat(chunks);
  const central = data.indexOf(Buffer.from([0x50, 0x4b, 0x01, 0x02]));
  assert.equal(data.readUInt32LE(central + 42), 0xffffffff);
  assert.equal(data.readUInt16LE(central + 46 + 8), 1); // ZIP64 extra field tag
  assert.equal(data.readBigUInt64LE(central + 46 + 8 + 4), BigInt(2 ** 32 + 100));
  assert.ok(data.indexOf(Buffer.from([0x50, 0x4b, 0x06, 0x06])) > 0); // ZIP64 end record
  assert.ok(data.indexOf(Buffer.from([0x50, 0x4b, 0x06, 0x07])) > 0); // and its locator
});

/** The part of Blob the reader uses, over a file. (Node's openAsBlob wraps sizes past 4 GiB; browser Files do not.) */
class FileSlice {
  constructor(fd, start, end) {
    Object.assign(this, { fd, start, size: Math.max(0, end - start) });
  }
  slice(a, b = this.size) {
    return new FileSlice(this.fd, this.start + a, this.start + Math.min(b, this.size));
  }
  async arrayBuffer() {
    const buf = Buffer.alloc(this.size);
    readSync(this.fd, buf, 0, this.size, this.start);
    return buf.buffer.slice(buf.byteOffset, buf.byteOffset + buf.length);
  }
}

test('the real disc', { skip: !process.env.WWE_ISO && 'set WWE_ISO to run' }, async () => {
  const game = JSON.parse(await (await openAsBlob(new URL('../game.json', import.meta.url))).text());
  const fd = openSync(process.env.WWE_ISO, 'r');
  const files = await validateGame(await discFiles(new FileSlice(fd, 0, fstatSync(fd).size)), game);
  const total = files.reduce((n, f) => n + f.blob.size, 0);
  console.log(files.length + ' files, ' + total + ' bytes');
  assert.ok(files.some((f) => f.path === 'default.xex'));
  assert.ok(files.length > 100);
});
