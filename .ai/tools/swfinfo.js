// read-only SWF inspector: node swfinfo.js <file.swf> -> tag counts, SymbolClass/ExportAssets, ABC string pool
const fs = require('fs'), zlib = require('zlib');
let b = fs.readFileSync(process.argv[2]);
const sig = b.toString('ascii', 0, 3);
if (sig === 'CWS') b = Buffer.concat([b.subarray(0, 8), zlib.inflateSync(b.subarray(8))]);
let p = 8; const nb = b[p] >> 3; p += Math.ceil((5 + nb * 4) / 8); p += 4; // rect, rate, frames
const counts = {}, syms = [], strs = [];
function u30(buf, o) { let r = 0, s = 0, i = 0; for (;;) { const c = buf[o.p++]; r |= (c & 0x7f) << s; s += 7; if (!(c & 0x80)) break; if (++i > 5) break; } return r >>> 0; }
function abc(buf) {
  const o = { p: 4 }; // minor, major
  if (buf.toString('ascii', 0, 0) === '') { }
  let n = u30(buf, o); for (let i = 1; i < n; i++) u30(buf, o);           // int (s32 same encoding)
  n = u30(buf, o); for (let i = 1; i < n; i++) u30(buf, o);               // uint
  n = u30(buf, o); for (let i = 1; i < n; i++) o.p += 8;                  // double
  n = u30(buf, o); for (let i = 1; i < n; i++) { const l = u30(buf, o); strs.push(buf.toString('utf8', o.p, o.p + l)); o.p += l; }
}
const names = { 0:'End',1:'ShowFrame',2:'DefineShape',9:'SetBackgroundColor',12:'DoAction',39:'DefineSprite',43:'FrameLabel',56:'ExportAssets',57:'ImportAssets',69:'FileAttributes',70:'PlaceObject3',76:'SymbolClass',82:'DoABC',72:'DoABC1',87:'DefineBinaryData',88:'DefineFont4',37:'DefineEditText',34:'DefineButton2',26:'PlaceObject2',14:'DefineSound',75:'DefineFont3',20:'DefineBitsLossless',36:'DefineBitsLossless2',35:'DefineBitsJPEG3',83:'DefineShape4',84:'DefineMorphShape2' };
while (p < b.length) {
  const h = b.readUInt16LE(p); p += 2; let t = h >> 6, l = h & 63;
  if (l === 63) { l = b.readUInt32LE(p); p += 4; }
  const nm = names[t] || ('tag' + t); counts[nm] = (counts[nm] || 0) + 1;
  const d = b.subarray(p, p + l);
  if (t === 76) { let q = 0; const c = d.readUInt16LE(q); q += 2; for (let i = 0; i < c; i++) { const id = d.readUInt16LE(q); q += 2; const e = d.indexOf(0, q); syms.push(id + ':' + d.toString('utf8', q, e)); q = e + 1; } }
  if (t === 56) { let q = 0; const c = d.readUInt16LE(q); q += 2; for (let i = 0; i < c; i++) { const id = d.readUInt16LE(q); q += 2; const e = d.indexOf(0, q); syms.push('export ' + id + ':' + d.toString('utf8', q, e)); q = e + 1; } }
  if (t === 82) { let q = 4; const e = d.indexOf(0, q); abc(d.subarray(e + 1)); }
  if (t === 72) abc(d);
  if (t === 0) break;
  p += l;
}
console.log('SIG', sig, 'tags', JSON.stringify(counts));
console.log('--- symbols/exports (' + syms.length + ')'); console.log(syms.join('\n'));
console.log('--- ABC strings (' + strs.length + ')'); console.log(strs.join('\n'));
