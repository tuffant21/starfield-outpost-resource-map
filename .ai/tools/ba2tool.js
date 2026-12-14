// read-only BA2 (GNRL) lister/extractor: node ba2tool.js <archive> list <regex> | extract <regex> <outdir>
const fs = require('fs'), zlib = require('zlib'), path = require('path');
const [,, arc, cmd, rx, out] = process.argv;
const fd = fs.openSync(arc, 'r');
const rd = (off, len) => { const b = Buffer.alloc(len); fs.readSync(fd, b, 0, len, off); return b; };
const h = rd(0, 40);
const ver = h.readUInt32LE(4), type = h.toString('ascii', 8, 12), count = h.readUInt32LE(12);
const nameOff = Number(h.readBigUInt64LE(16));
const hdr = ver === 3 ? 36 : 32;
console.error('version', ver, 'type', type, 'files', count, 'nameOff', nameOff, 'compression', ver === 3 ? h.readUInt32LE(32) : 'zlib');
if (type !== 'GNRL') throw new Error('not GNRL');
const recs = rd(hdr, count * 36);
const nt = rd(nameOff, fs.fstatSync(fd).size - nameOff);
let p = 0; const names = [];
for (let i = 0; i < count; i++) { const l = nt.readUInt16LE(p); names.push(nt.toString('latin1', p + 2, p + 2 + l)); p += 2 + l; }
const re = new RegExp(rx, 'i');
let n = 0;
for (let i = 0; i < count; i++) {
  if (!re.test(names[i])) continue;
  const r = recs.subarray(i * 36, i * 36 + 36);
  const off = Number(r.readBigUInt64LE(16)), packed = r.readUInt32LE(24), unpacked = r.readUInt32LE(28);
  n++;
  if (cmd === 'list') { console.log(names[i], unpacked); continue; }
  let data = rd(off, packed || unpacked);
  if (packed) data = zlib.inflateSync(data);
  const dest = path.join(out, names[i].replace(/\\/g, '/'));
  fs.mkdirSync(path.dirname(dest), { recursive: true });
  fs.writeFileSync(dest, data);
  console.log('extracted', names[i], data.length);
}
console.error('matched', n);
