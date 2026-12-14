// node fontglyphs.js <fonts.swf> <name-substring> <out.png>  -> renders every glyph of the matching DefineFont3 in a grid (row-major, 16 per row) and prints the codes in that order
const fs = require('fs'), zlib = require('zlib');
let b = fs.readFileSync(process.argv[2]);
if (b.toString('ascii', 0, 3) === 'CWS') b = Buffer.concat([b.subarray(0, 8), zlib.inflateSync(b.subarray(8))]);
let p = 8; const nb = b[p] >> 3; p += Math.ceil((5 + nb * 4) / 8); p += 4;
class Bits { constructor(buf, o) { this.b = buf; this.p = o; this.bit = 0; }
  u(n) { let r = 0; while (n--) { r = r * 2 + ((this.b[this.p] >> (7 - this.bit)) & 1); if (++this.bit === 8) { this.bit = 0; this.p++; } } return r; }
  s(n) { const v = this.u(n); return v >= 2 ** (n - 1) ? v - 2 ** n : v; }
  align() { if (this.bit) { this.bit = 0; this.p++; } } }
function shape(buf, off) {
  const r = new Bits(buf, off); const nf = r.u(4), nl = r.u(4); let x = 0, y = 0; const paths = []; let cur = null;
  for (;;) {
    if (r.u(1) === 0) { // style change or end
      const f = r.u(5); if (f === 0) break;
      if (f & 1) { const n = r.u(5); x = r.s(n); y = r.s(n); }
      if (f & 2) r.u(nf); if (f & 4) r.u(nf); if (f & 8) r.u(nl);
      if (f & 1) { cur = { pts: [[x, y]] }; paths.push(cur); }
    } else if (r.u(1)) { // straight
      const n = r.u(4) + 2; let dx = 0, dy = 0;
      if (r.u(1)) { dx = r.s(n); dy = r.s(n); } else if (r.u(1)) dy = r.s(n); else dx = r.s(n);
      if (!cur) { cur = { pts: [[x, y]] }; paths.push(cur); } x += dx; y += dy; cur.pts.push([x, y]);
    } else { // curve
      const n = r.u(4) + 2; const cx = x + r.s(n), cy = y + r.s(n); const ax = cx + r.s(n), ay = cy + r.s(n);
      if (!cur) { cur = { pts: [[x, y]] }; paths.push(cur); } for (let i = 1; i <= 8; i++) { const t = i / 8, u = 1 - t; cur.pts.push([u * u * x + 2 * u * t * cx + t * t * ax, u * u * y + 2 * u * t * cy + t * t * ay]); }
      x = ax; y = ay;
    }
  }
  return paths;
}
let found = null;
while (p < b.length) {
  const h = b.readUInt16LE(p); p += 2; const t = h >> 6; let l = h & 63; if (l === 63) { l = b.readUInt32LE(p); p += 4; }
  if (t === 75) {
    const o = p; const id = b.readUInt16LE(o); const fl = b[o + 2]; const nl = b[o + 4]; const name = b.toString('latin1', o + 5, o + 5 + nl);
    console.error('font', id, JSON.stringify(name), 'flags', fl.toString(16));
    if (name.toLowerCase().includes(process.argv[3].toLowerCase())) { found = { o, fl, nl, name }; break; }
  }
  p += l;
}
if (!found) throw new Error('font not found');
let q = found.o + 5 + found.nl; const wide = found.fl & 8, wcode = found.fl & 4;
const ng = b.readUInt16LE(q); q += 2; const offBase = q; const offs = [];
for (let i = 0; i < ng; i++) { offs.push(wide ? b.readUInt32LE(q) : b.readUInt16LE(q)); q += wide ? 4 : 2; }
const ctOff = wide ? b.readUInt32LE(q) : b.readUInt16LE(q); const tableStart = q; q += wide ? 4 : 2;
const codeStart = offBase + ctOff; const codes = [];
for (let i = 0; i < ng; i++) codes.push(b.readUInt16LE(codeStart + 2 * i));
let glyphs = offs.map(o => shape(b, offBase + o)); const S0 = +(process.argv[5] || 0), SN = +(process.argv[6] || ng); glyphs = glyphs.slice(S0, S0 + SN); const ngAll = ng;
const CELL = +(process.env.CELL || 72), COLS = +(process.env.COLS || 16), rows = Math.ceil(glyphs.length / COLS), W = COLS * CELL, H = rows * CELL;
const img = Buffer.alloc(W * H, 255);
const SS = 3;
glyphs.forEach((paths, gi) => {
  const cx0 = (gi % COLS) * CELL, cy0 = Math.floor(gi / COLS) * CELL;
  const sc = (CELL - 8) / 20480;
  const polys = paths.map(pa => pa.pts.map(([x, y]) => [cx0 + 4 + x * sc, cy0 + 6 + (y + 18000) * sc - 0]));
  // nonzero winding scanline with supersampling
  for (let py = cy0; py < cy0 + CELL; py++) for (let px = cx0; px < cx0 + CELL; px++) {
    let cov = 0;
    for (let sy = 0; sy < SS; sy++) for (let sx = 0; sx < SS; sx++) {
      const X = px + (sx + .5) / SS, Y = py + (sy + .5) / SS; let wn = 0;
      for (const poly of polys) for (let i = 0; i < poly.length; i++) {
        const [x1, y1] = poly[i], [x2, y2] = poly[(i + 1) % poly.length];
        if ((y1 <= Y) !== (y2 <= Y)) { const xi = x1 + (Y - y1) / (y2 - y1) * (x2 - x1); if (xi > X) wn += y2 > y1 ? 1 : -1; }
      }
      if (wn) cov++;
    }
    if (cov) img[py * W + px] = 255 - Math.round(255 * cov / (SS * SS));
  }
  // light grid line
  for (let i = 0; i < CELL; i++) { img[cy0 * W + cx0 + i] = Math.min(img[cy0 * W + cx0 + i], 200); img[(cy0 + i) * W + cx0] = Math.min(img[(cy0 + i) * W + cx0], 200); }
});
// PNG (8-bit grayscale)
function crc(buf) { let c, t = []; for (let n = 0; n < 256; n++) { c = n; for (let k = 0; k < 8; k++) c = c & 1 ? 0xedb88320 ^ (c >>> 1) : c >>> 1; t[n] = c >>> 0; } let r = 0xffffffff; for (const x of buf) r = t[(r ^ x) & 255] ^ (r >>> 8); return (r ^ 0xffffffff) >>> 0; }
function chunk(type, data) { const len = Buffer.alloc(4); len.writeUInt32BE(data.length); const td = Buffer.concat([Buffer.from(type), data]); const c = Buffer.alloc(4); c.writeUInt32BE(crc(td)); return Buffer.concat([len, td, c]); }
const raw = Buffer.alloc((W + 1) * H); for (let y = 0; y < H; y++) { raw[y * (W + 1)] = 0; img.copy(raw, y * (W + 1) + 1, y * W, (y + 1) * W); }
const ihdr = Buffer.alloc(13); ihdr.writeUInt32BE(W, 0); ihdr.writeUInt32BE(H, 4); ihdr[8] = 8; ihdr[9] = 0;
fs.writeFileSync(process.argv[4], Buffer.concat([Buffer.from([137, 80, 78, 71, 13, 10, 26, 10]), chunk('IHDR', ihdr), chunk('IDAT', zlib.deflateSync(raw)), chunk('IEND', Buffer.alloc(0))]));
for (let r = 0; r < rows; r++) console.log('row', r + ':', codes.slice(r * COLS, (r + 1) * COLS).map(c => c < 128 && c > 32 ? String.fromCharCode(c) : 'U+' + c.toString(16)).join(' '));
