// Streaming ZIP64 writer (stored / method 0) supporting archives larger than 4 GB.
// Slice-by-8 CRC-32 for high throughput in JS.

const CRC_TABLE = (() => {
  const table = new Uint32Array(256 * 8);
  for (let i = 0; i < 256; i++) {
    let c = i;
    for (let k = 0; k < 8; k++) c = c & 1 ? 0xedb88320 ^ (c >>> 1) : c >>> 1;
    table[i] = c >>> 0;
  }
  for (let i = 0; i < 256; i++) {
    for (let t = 1; t < 8; t++) {
      table[t * 256 + i] =
        (table[(t - 1) * 256 + i] >>> 8) ^ table[table[(t - 1) * 256 + i] & 0xff];
    }
  }
  return table;
})();

export function crc32Update(crc, data) {
  let c = ~crc >>> 0;
  let i = 0;
  const n = data.length;
  const t = CRC_TABLE;
  for (; i + 8 <= n; i += 8) {
    c ^= data[i] | (data[i + 1] << 8) | (data[i + 2] << 16) | (data[i + 3] << 24);
    c =
      t[7 * 256 + (c & 0xff)] ^
      t[6 * 256 + ((c >>> 8) & 0xff)] ^
      t[5 * 256 + ((c >>> 16) & 0xff)] ^
      t[4 * 256 + (c >>> 24)] ^
      t[3 * 256 + data[i + 4]] ^
      t[2 * 256 + data[i + 5]] ^
      t[256 + data[i + 6]] ^
      t[data[i + 7]];
  }
  for (; i < n; i++) {
    c = t[(c ^ data[i]) & 0xff] ^ (c >>> 8);
  }
  return ~c >>> 0;
}

function dosDateTime(date = new Date()) {
  const yr = Math.max(1980, date.getFullYear());
  const time = (date.getHours() << 11) | (date.getMinutes() << 5) | Math.floor(date.getSeconds() / 2);
  const day = ((yr - 1980) << 9) | ((date.getMonth() + 1) << 5) | date.getDate();
  return { time, day };
}

const enc = new TextEncoder();

export function zipSize(entries) {
  let offset = 0;
  let directory = 0;
  for (const e of entries) {
    const nameLen = enc.encode(e.path).length;
    const needZip64Off = offset >= 0xffffffff;
    const needZip64Sz = e.size >= 0xffffffff;
    const extraLen = (needZip64Off || needZip64Sz) ? 4 + (needZip64Sz ? 16 : 0) + (needZip64Off ? 8 : 0) : 0;
    directory += 46 + nameLen + extraLen;
    offset += 30 + nameLen + e.size + (needZip64Sz ? 24 : 16);
  }
  return offset + directory + 56 + 20 + 22;
}

export class ZipWriter {
  constructor(sink) {
    this.sink = sink;
    this.offset = 0;
    this.entries = [];
    this.stamp = dosDateTime(new Date());
  }

  async write(bytes) {
    await this.sink.write(bytes);
    this.offset += bytes.length;
  }

  async addFile(path, size, chunks, onChunk = null) {
    if (size >= 0xffffffff) {
      throw new Error(`${path} exceeds 4 GB single-entry limit`);
    }
    const name = enc.encode(path);
    const start = this.offset;

    const header = new DataView(new ArrayBuffer(30));
    header.setUint32(0, 0x04034b50, true); // local file header sig
    header.setUint16(4, 20, true);         // version needed
    header.setUint16(6, 0x0808, true);     // data descriptor + UTF-8
    header.setUint16(8, 0, true);          // method 0 (stored)
    header.setUint16(10, this.stamp.time, true);
    header.setUint16(12, this.stamp.day, true);
    header.setUint16(26, name.length, true);
    await this.write(new Uint8Array(header.buffer));
    await this.write(name);

    let crc = 0;
    let written = 0;
    for await (const chunk of chunks) {
      if (!chunk || chunk.length === 0) continue;
      const u8 = chunk instanceof Uint8Array ? chunk : new Uint8Array(chunk);
      crc = crc32Update(crc, u8);
      written += u8.length;
      if (onChunk) onChunk(u8);
      await this.write(u8);
    }
    if (written !== size) {
      throw new Error(`${path}: expected ${size} bytes, got ${written}`);
    }

    const desc = new DataView(new ArrayBuffer(16));
    desc.setUint32(0, 0x08074b50, true); // data descriptor sig
    desc.setUint32(4, crc, true);
    desc.setUint32(8, size, true);
    desc.setUint32(12, size, true);
    await this.write(new Uint8Array(desc.buffer));

    this.entries.push({ name, crc, size, start });
  }

  async addBytes(path, bytes) {
    const u8 = bytes instanceof Uint8Array ? bytes : new Uint8Array(bytes);
    await this.addFile(path, u8.length, [u8]);
  }

  async finish() {
    const cdStart = this.offset;
    for (const e of this.entries) {
      const zip64 = e.start >= 0xffffffff;
      const extra = zip64 ? 12 : 0;
      const rec = new DataView(new ArrayBuffer(46));
      rec.setUint32(0, 0x02014b50, true); // central dir sig
      rec.setUint16(4, 45, true);         // version made by
      rec.setUint16(6, zip64 ? 45 : 20, true);
      rec.setUint16(8, 0x0808, true);     // data descriptor + UTF-8
      rec.setUint16(10, 0, true);         // stored
      rec.setUint16(12, this.stamp.time, true);
      rec.setUint16(14, this.stamp.day, true);
      rec.setUint32(16, e.crc, true);
      rec.setUint32(20, e.size, true);
      rec.setUint32(24, e.size, true);
      rec.setUint16(28, e.name.length, true);
      rec.setUint16(30, extra, true);
      rec.setUint32(42, zip64 ? 0xffffffff : e.start, true);
      await this.write(new Uint8Array(rec.buffer));
      await this.write(e.name);
      if (zip64) {
        const extraBuf = new DataView(new ArrayBuffer(12));
        extraBuf.setUint16(0, 0x0001, true);
        extraBuf.setUint16(2, 8, true);
        extraBuf.setBigUint64(4, BigInt(e.start), true);
        await this.write(new Uint8Array(extraBuf.buffer));
      }
    }

    const cdSize = this.offset - cdStart;
    const count = this.entries.length;

    // ZIP64 End of Central Directory Record (56 bytes)
    const z64EocdOffset = this.offset;
    const z64Eocd = new DataView(new ArrayBuffer(56));
    z64Eocd.setUint32(0, 0x06064b50, true);
    z64Eocd.setBigUint64(4, 44n, true);
    z64Eocd.setUint16(12, 45, true);
    z64Eocd.setUint16(14, 45, true);
    z64Eocd.setUint32(16, 0, true);
    z64Eocd.setUint32(20, 0, true);
    z64Eocd.setBigUint64(24, BigInt(count), true);
    z64Eocd.setBigUint64(32, BigInt(count), true);
    z64Eocd.setBigUint64(40, BigInt(cdSize), true);
    z64Eocd.setBigUint64(48, BigInt(cdStart), true);
    await this.write(new Uint8Array(z64Eocd.buffer));

    // ZIP64 End of Central Directory Locator (20 bytes)
    const z64Loc = new DataView(new ArrayBuffer(20));
    z64Loc.setUint32(0, 0x07064b50, true);
    z64Loc.setUint32(4, 0, true);
    z64Loc.setBigUint64(8, BigInt(z64EocdOffset), true);
    z64Loc.setUint32(16, 1, true);
    await this.write(new Uint8Array(z64Loc.buffer));

    // Standard EOCD (22 bytes) with 0xFFFF/0xFFFFFFFF sentinels pointing to ZIP64
    const eocd = new DataView(new ArrayBuffer(22));
    eocd.setUint32(0, 0x06054b50, true);
    eocd.setUint16(4, 0, true);
    eocd.setUint16(6, 0, true);
    eocd.setUint16(8, count >= 0xffff ? 0xffff : count, true);
    eocd.setUint16(10, count >= 0xffff ? 0xffff : count, true);
    eocd.setUint32(12, cdSize >= 0xffffffff ? 0xffffffff : cdSize, true);
    eocd.setUint32(16, cdStart >= 0xffffffff ? 0xffffffff : cdStart, true);
    eocd.setUint16(20, 0, true);
    await this.write(new Uint8Array(eocd.buffer));
  }
}
