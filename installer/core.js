// wwe2k14-nx installer: reads an Xbox 360 disc image (XDVDFS) in the browser and writes the Switch folder, either
// straight to a folder (the microSD card) or as a ZIP. Nothing is uploaded. Adapted from the buffy-nx installer (MIT).

export const SECTOR = 2048;
const MAGIC = 'MICROSOFT*XBOX*MEDIA';
// Where the game partition starts: plain XDVDFS image, XGD3, XGD2, XGD1.
const PARTITIONS = [0, 0x2080000, 0xfd90000, 0x18300000];

/** Rejects paths that could leave the target folder or alias another file on a FAT32/exFAT card. */
export function safePath(path) {
  const bad =
    !path ||
    path.startsWith('/') ||
    path.includes('\\') ||
    path.includes(':') ||
    [...path].some((c) => c.charCodeAt(0) < 32) ||
    path.split('/').some((part) => !part || part === '.' || part === '..' || /[. ]$/.test(part));
  if (bad) throw Error('Unsafe file path: ' + path);
  return path;
}

const u16 = (b, p) => new DataView(b.buffer, b.byteOffset, b.byteLength).getUint16(p, true);
const u32 = (b, p) => new DataView(b.buffer, b.byteOffset, b.byteLength).getUint32(p, true);
const bytesOf = async (blob, start, end) => new Uint8Array(await blob.slice(start, end).arrayBuffer());

/** Lists the files of an Xbox 360 disc image as {path, blob} (blob is a lazy slice of the image). */
export async function discFiles(image) {
  let base = -1;
  let descriptor;
  for (const candidate of PARTITIONS) {
    const at = candidate + 32 * SECTOR;
    if (at + SECTOR > image.size) continue;
    const bytes = await bytesOf(image, at, at + SECTOR);
    if (new TextDecoder().decode(bytes.slice(0, 20)) === MAGIC) {
      base = candidate;
      descriptor = bytes;
      break;
    }
  }
  if (base < 0) throw Error('This is not an Xbox 360 disc image.');

  const files = [];
  const visited = new Set();
  async function directory(sector, size, prefix, depth) {
    if (size === 0) return; // empty folder
    if (depth > 32 || size > 16 * 1024 * 1024 || visited.has(sector)) throw Error('Invalid disc directory');
    visited.add(sector);
    const start = base + sector * SECTOR;
    if (start + size > image.size) throw Error('The disc image is incomplete (folder /' + prefix + ').');
    const table = await bytesOf(image, start, start + size);
    const pending = [0];
    const seen = new Set();
    while (pending.length) {
      const at = pending.pop();
      if (seen.has(at)) throw Error('Invalid disc directory');
      seen.add(at);
      if (at + 14 > table.length) throw Error('Invalid disc directory');
      // child offsets in 4-byte units; 0 and 0xffff both mean "none"
      for (const child of [u16(table, at), u16(table, at + 2)]) if (child && child !== 0xffff) pending.push(child * 4);
      const length = table[at + 13];
      if (!length || at + 14 + length > table.length) throw Error('Invalid disc directory');
      const path = safePath(prefix + new TextDecoder('windows-1252').decode(table.slice(at + 14, at + 14 + length)));
      const fileSector = u32(table, at + 4);
      const fileSize = u32(table, at + 8);
      if (table[at + 12] & 0x10) {
        await directory(fileSector, fileSize, path + '/', depth + 1);
      } else {
        const offset = base + fileSector * SECTOR;
        if (offset + fileSize > image.size) throw Error('The disc image is incomplete (' + path + ').');
        files.push({ path, blob: image.slice(offset, offset + fileSize) });
        if (files.length > 100000) throw Error('Too many files on the disc');
      }
    }
  }
  await directory(u32(descriptor, 20), u32(descriptor, 24), '', 0);
  return uniqueFiles(files);
}

/** Folder picked with <input webkitdirectory>: the files under the folder that holds default.xex. */
export function folderFiles(list) {
  const files = Array.from(list).map((blob) => ({ path: blob.webkitRelativePath || blob.name, blob }));
  const executables = files.filter((f) => /(^|\/)default\.xex$/i.test(f.path));
  if (executables.length !== 1) throw Error('Choose the extracted game folder that holds one default.xex.');
  const prefix = executables[0].path.slice(0, -'default.xex'.length);
  return uniqueFiles(
    files.filter((f) => f.path.startsWith(prefix)).map((f) => ({ ...f, path: f.path.slice(prefix.length) })),
  );
}

export function uniqueFiles(files) {
  const seen = new Set();
  for (const f of files) {
    const key = safePath(f.path).toLowerCase();
    if (seen.has(key)) throw Error('Duplicate path: ' + f.path);
    seen.add(key);
  }
  return files;
}

export async function sha256(blob) {
  const hash = await crypto.subtle.digest('SHA-256', await blob.arrayBuffer());
  return Array.from(new Uint8Array(hash), (v) => v.toString(16).padStart(2, '0')).join('');
}

/** Checks that the disc is the revision the port was recompiled from (its default.xex). */
export async function validateGame(files, game) {
  const xex = files.find((f) => f.path.toLowerCase() === 'default.xex');
  if (!xex) throw Error('default.xex is missing: this is not the WWE 2K14 disc.');
  if (xex.blob.size > 64 * 1024 * 1024 || (await sha256(xex.blob)) !== game.xexSha256)
    throw Error('Unsupported game version. The port needs the ' + game.title + ' disc.');
  return files.map((f) => (f === xex ? { ...f, path: 'default.xex' } : f));
}

// --- ZIP (stored, streamed, ZIP64 when the archive passes 4 GiB) -----------------------------------------------------

const CRC_TABLE = Uint32Array.from({ length: 256 }, (_, n) => {
  for (let i = 0; i < 8; i++) n = n & 1 ? 0xedb88320 ^ (n >>> 1) : n >>> 1;
  return n >>> 0;
});
export function crc32(bytes, crc = 0xffffffff) {
  for (let i = 0; i < bytes.length; i++) crc = CRC_TABLE[(crc ^ bytes[i]) & 255] ^ (crc >>> 8);
  return crc >>> 0;
}

const MAX32 = 0xffffffff;
const CHUNK = 4 * 1024 * 1024;

function record(size, signature) {
  const bytes = new Uint8Array(size);
  const view = new DataView(bytes.buffer);
  view.setUint32(0, signature, true);
  return { bytes, view };
}

export class ZipWriter {
  /** sink: anything with an async write(Uint8Array), e.g. a FileSystemWritableFileStream. */
  constructor(sink) {
    this.sink = sink;
    this.offset = 0;
    this.entries = [];
    this.names = new Set();
  }

  async write(bytes) {
    await this.sink.write(bytes);
    this.offset += bytes.length;
  }

  async add(path, blob, progress) {
    safePath(path);
    if (this.names.has(path.toLowerCase())) throw Error('Duplicate ZIP path: ' + path);
    this.names.add(path.toLowerCase());
    if (blob.size >= MAX32) throw Error('A file over 4 GiB cannot be packed: ' + path);
    const name = new TextEncoder().encode(path);
    const offset = this.offset;
    // Local header: version 2.0, UTF-8 name, sizes and CRC in the data descriptor that follows the data.
    const local = record(30, 0x04034b50);
    local.view.setUint16(4, 20, true);
    local.view.setUint16(6, 0x0808, true);
    local.view.setUint16(12, 0x21, true); // 1980-01-01
    local.view.setUint16(26, name.length, true);
    await this.write(local.bytes);
    await this.write(name);
    let crc = 0xffffffff;
    for (let at = 0; at < blob.size; at += CHUNK) {
      const bytes = await bytesOf(blob, at, at + CHUNK);
      crc = crc32(bytes, crc);
      await this.write(bytes);
      if (progress) progress(at + bytes.length);
    }
    crc = (crc ^ 0xffffffff) >>> 0;
    const descriptor = record(16, 0x08074b50);
    descriptor.view.setUint32(4, crc, true);
    descriptor.view.setUint32(8, blob.size, true);
    descriptor.view.setUint32(12, blob.size, true);
    await this.write(descriptor.bytes);
    this.entries.push({ name, offset, crc, size: blob.size });
  }

  async finish() {
    const start = this.offset;
    for (const e of this.entries) {
      const zip64 = e.offset >= MAX32;
      const extra = zip64 ? 12 : 0; // ZIP64 extra field holding the 8-byte local header offset
      const h = record(46 + extra, 0x02014b50);
      h.view.setUint16(4, zip64 ? 45 : 20, true);
      h.view.setUint16(6, zip64 ? 45 : 20, true);
      h.view.setUint16(8, 0x0808, true);
      h.view.setUint16(14, 0x21, true);
      h.view.setUint32(16, e.crc, true);
      h.view.setUint32(20, e.size, true);
      h.view.setUint32(24, e.size, true);
      h.view.setUint16(28, e.name.length, true);
      h.view.setUint16(30, extra, true);
      h.view.setUint32(42, zip64 ? MAX32 : e.offset, true);
      await this.write(h.bytes.subarray(0, 46));
      await this.write(e.name);
      if (zip64) {
        h.view.setUint16(46, 0x0001, true);
        h.view.setUint16(48, 8, true);
        h.view.setBigUint64(50, BigInt(e.offset), true);
        await this.write(h.bytes.subarray(46));
      }
    }
    const end = this.offset;
    const size = end - start;
    const count = this.entries.length;
    const zip64 = start >= MAX32 || end >= MAX32 || count >= 0xffff;
    if (zip64) {
      const r = record(56, 0x06064b50); // ZIP64 end of central directory
      r.view.setBigUint64(4, 44n, true);
      r.view.setUint16(12, 45, true);
      r.view.setUint16(14, 45, true);
      r.view.setBigUint64(24, BigInt(count), true);
      r.view.setBigUint64(32, BigInt(count), true);
      r.view.setBigUint64(40, BigInt(size), true);
      r.view.setBigUint64(48, BigInt(start), true);
      await this.write(r.bytes);
      const locator = record(20, 0x07064b50);
      locator.view.setBigUint64(8, BigInt(end), true);
      locator.view.setUint32(16, 1, true);
      await this.write(locator.bytes);
    }
    const eocd = record(22, 0x06054b50);
    eocd.view.setUint16(8, zip64 ? 0xffff : count, true);
    eocd.view.setUint16(10, zip64 ? 0xffff : count, true);
    eocd.view.setUint32(12, zip64 ? MAX32 : size, true);
    eocd.view.setUint32(16, zip64 ? MAX32 : start, true);
    await this.write(eocd.bytes);
  }
}

// --- Folder output (File System Access API) --------------------------------------------------------------------------

/** Writes into a picked folder. A game file already there with the same size is skipped, so a stopped run resumes. */
export class FolderWriter {
  constructor(root) {
    this.root = root;
    this.dirs = new Map();
  }

  async dir(parts) {
    let handle = this.root;
    let key = '';
    for (const part of parts) {
      key += '/' + part.toLowerCase();
      let next = this.dirs.get(key);
      if (!next) {
        next = await handle.getDirectoryHandle(part, { create: true });
        this.dirs.set(key, next);
      }
      handle = next;
    }
    return handle;
  }

  async exists(path) {
    const parts = safePath(path).split('/');
    try {
      const dir = await this.dir(parts.slice(0, -1));
      return await (await dir.getFileHandle(parts.at(-1))).getFile();
    } catch {
      return null;
    }
  }

  /** Returns false when the file was already complete (never with replace: the port's own files are always rewritten). */
  async add(path, blob, progress, replace = false) {
    const existing = replace ? null : await this.exists(path);
    if (existing && existing.size === blob.size) return false;
    const parts = path.split('/');
    const dir = await this.dir(parts.slice(0, -1));
    const out = await (await dir.getFileHandle(parts.at(-1), { create: true })).createWritable();
    try {
      for (let at = 0; at < blob.size; at += CHUNK) {
        const bytes = await bytesOf(blob, at, at + CHUNK);
        await out.write(bytes);
        if (progress) progress(at + bytes.length);
      }
      await out.close(); // the file only appears, complete, on close
    } catch (error) {
      await out.abort().catch(() => {});
      throw error;
    }
    return true;
  }

  async finish() {}
}
