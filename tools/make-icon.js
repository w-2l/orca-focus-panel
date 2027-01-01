// Generates src/app.ico (and design/icon-256.png preview) for Orca 指挥台.
// Pure Node.js, no dependencies. Draws a rounded dark square with three
// dotted list lines (matching the in-app header logo) with supersampling.
// Usage: node tools/make-icon.js
const fs = require('fs');
const path = require('path');
const zlib = require('zlib');

const BG = [0x17, 0x17, 0x17];
const FG = [0xf5, 0xf5, 0xf5];

const clamp01 = (v) => (v < 0 ? 0 : v > 1 ? 1 : v);

// Signed-distance style coverage helpers on normalized [0,1] coordinates.
function insideRoundRect(x, y, r) {
  if (x < 0 || x > 1 || y < 0 || y > 1) return false;
  const dx = Math.max(r - x, 0, x - (1 - r));
  const dy = Math.max(r - y, 0, y - (1 - r));
  if (dx === 0 || dy === 0) return true;
  return dx * dx + dy * dy <= r * r;
}

function distToSegment(px, py, ax, ay, bx, by) {
  const vx = bx - ax, vy = by - ay;
  const wx = px - ax, wy = py - ay;
  const len2 = vx * vx + vy * vy;
  let t = len2 > 0 ? (wx * vx + wy * vy) / len2 : 0;
  t = clamp01(t);
  const cx = ax + vx * t, cy = ay + vy * t;
  return Math.hypot(px - cx, py - cy);
}

function renderRGBA(size) {
  const ss = size <= 32 ? 8 : size <= 64 ? 4 : 3;
  const out = Buffer.alloc(size * size * 4);
  const r = 0.225;
  const rows = [0.32, 0.5, 0.68];
  const t = Math.max(0.075, 1.35 / size);          // line thickness
  const dotR = Math.max(t * 0.74, 0.85 / size);    // dot radius
  const dotX = 0.3;
  const lineX0 = 0.435;
  const lineX1 = 0.75;
  for (let py = 0; py < size; py++) {
    for (let px = 0; px < size; px++) {
      let sr = 0, sg = 0, sb = 0, sa = 0;
      for (let sy = 0; sy < ss; sy++) {
        for (let sx = 0; sx < ss; sx++) {
          const x = (px + (sx + 0.5) / ss) / size;
          const y = (py + (sy + 0.5) / ss) / size;
          if (!insideRoundRect(x, y, r)) continue;
          let fg = false;
          for (const cy of rows) {
            if (Math.hypot(x - dotX, y - cy) <= dotR) { fg = true; break; }
            if (distToSegment(x, y, lineX0, cy, lineX1, cy) <= t / 2) { fg = true; break; }
          }
          const c = fg ? FG : BG;
          sr += c[0]; sg += c[1]; sb += c[2]; sa += 1;
        }
      }
      const i = (py * size + px) * 4;
      if (sa > 0) {
        out[i] = Math.round(sr / sa);
        out[i + 1] = Math.round(sg / sa);
        out[i + 2] = Math.round(sb / sa);
        out[i + 3] = Math.round((sa / (ss * ss)) * 255);
      }
    }
  }
  return out;
}

function dibImage(size, rgba) {
  const rowBytes = size * 4;
  const andStride = ((Math.ceil(size / 32) * 4)); // bytes per AND row
  const andSize = andStride * size;
  const dataSize = rowBytes * size + andSize;
  const buf = Buffer.alloc(40 + dataSize);
  buf.writeUInt32LE(40, 0);
  buf.writeInt32LE(size, 4);
  buf.writeInt32LE(size * 2, 8);
  buf.writeUInt16LE(1, 12);
  buf.writeUInt16LE(32, 14);
  buf.writeUInt32LE(0, 16);
  buf.writeUInt32LE(dataSize, 20);
  let o = 40;
  for (let y = size - 1; y >= 0; y--) {
    for (let x = 0; x < size; x++) {
      const i = (y * size + x) * 4;
      buf[o++] = rgba[i + 2];
      buf[o++] = rgba[i + 1];
      buf[o++] = rgba[i];
      buf[o++] = rgba[i + 3];
    }
  }
  for (let y = size - 1; y >= 0; y--) {
    let bit = 0, byte = 0, written = 0;
    for (let x = 0; x < size; x++) {
      const a = rgba[(y * size + x) * 4 + 3];
      if (a === 0) byte |= 0x80 >> bit;
      bit++;
      if (bit === 8) { buf[o++] = byte; written++; byte = 0; bit = 0; }
    }
    if (bit > 0) { buf[o++] = byte; written++; }
    while (written < andStride) { buf[o++] = 0; written++; }
  }
  return buf;
}

const CRC_TABLE = (() => {
  const t = new Uint32Array(256);
  for (let n = 0; n < 256; n++) {
    let c = n;
    for (let k = 0; k < 8; k++) c = (c & 1) ? (0xEDB88320 ^ (c >>> 1)) : (c >>> 1);
    t[n] = c >>> 0;
  }
  return t;
})();

function crc32(buf) {
  let c = 0xFFFFFFFF;
  for (let i = 0; i < buf.length; i++) c = CRC_TABLE[(c ^ buf[i]) & 0xFF] ^ (c >>> 8);
  return (c ^ 0xFFFFFFFF) >>> 0;
}

function pngChunk(type, data) {
  const len = Buffer.alloc(4);
  len.writeUInt32BE(data.length, 0);
  const td = Buffer.concat([Buffer.from(type, 'ascii'), data]);
  const crc = Buffer.alloc(4);
  crc.writeUInt32BE(crc32(td), 0);
  return Buffer.concat([len, td, crc]);
}

function pngImage(size, rgba) {
  const sig = Buffer.from([0x89, 0x50, 0x4e, 0x47, 0x0d, 0x0a, 0x1a, 0x0a]);
  const ihdr = Buffer.alloc(13);
  ihdr.writeUInt32BE(size, 0);
  ihdr.writeUInt32BE(size, 4);
  ihdr[8] = 8; ihdr[9] = 6; ihdr[10] = 0; ihdr[11] = 0; ihdr[12] = 0;
  const raw = Buffer.alloc((size * 4 + 1) * size);
  for (let y = 0; y < size; y++) {
    raw[y * (size * 4 + 1)] = 0;
    rgba.copy(raw, y * (size * 4 + 1) + 1, y * size * 4, (y + 1) * size * 4);
  }
  return Buffer.concat([
    sig,
    pngChunk('IHDR', ihdr),
    pngChunk('IDAT', zlib.deflateSync(raw, { level: 9 })),
    pngChunk('IEND', Buffer.alloc(0)),
  ]);
}

function main() {
  const root = path.resolve(__dirname, '..');
  const sizes = [16, 20, 24, 32, 40, 48, 64, 128, 256];
  const images = [];
  for (const s of sizes) {
    const rgba = renderRGBA(s);
    const data = s >= 128 ? pngImage(s, rgba) : dibImage(s, rgba);
    images.push({ size: s, data });
    if (s === 256) fs.writeFileSync(path.join(root, 'design', 'icon-256.png'), pngImage(s, rgba));
  }
  const header = Buffer.alloc(6);
  header.writeUInt16LE(0, 0);
  header.writeUInt16LE(1, 2);
  header.writeUInt16LE(images.length, 4);
  const dir = Buffer.alloc(16 * images.length);
  let offset = 6 + dir.length;
  images.forEach((img, i) => {
    const o = i * 16;
    dir[o] = img.size >= 256 ? 0 : img.size;
    dir[o + 1] = img.size >= 256 ? 0 : img.size;
    dir[o + 2] = 0;
    dir[o + 3] = 0;
    dir.writeUInt16LE(1, o + 4);
    dir.writeUInt16LE(32, o + 6);
    dir.writeUInt32LE(img.data.length, o + 8);
    dir.writeUInt32LE(offset, o + 12);
    offset += img.data.length;
  });
  const ico = Buffer.concat([header, dir, ...images.map((i) => i.data)]);
  fs.writeFileSync(path.join(root, 'src', 'app.ico'), ico);
  console.log('wrote src/app.ico', ico.length, 'bytes;', sizes.join(','));
}

main();
