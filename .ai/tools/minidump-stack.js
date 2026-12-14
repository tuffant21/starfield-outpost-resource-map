// Reads a Windows minidump (Starfield writes them to %LOCALAPPDATA%\CrashDumps) and prints where the crash happened, with the return addresses found on the crashing
// thread's stack mapped to functions of our DLL.
//
//   node minidump-stack.js <Starfield.exe.NNNN.dmp> [OutpostResourceMapCore.map]
//
// The map file comes from linking the SAME source with /MAP (set the environment variable _LINK_=/MAP when building; build-dev\Release\OutpostResourceMapCore.map).
// Rebuilding unchanged source gives the same layout, so the offsets of a crash can be mapped afterwards. The hot-reload copy of the crashed DLL is in
// %TEMP%\OutpostResourceMapDev. No dependencies.
const fs = require('fs');
const [, , dumpFile, mapFile] = process.argv;
if (!dumpFile) { console.error('usage: node minidump-stack.js <dump> [map]'); process.exit(1); }
const b = fs.readFileSync(dumpFile);
const streams = {};
for (let i = 0, n = b.readUInt32LE(8), dir = b.readUInt32LE(12); i < n; i++) {
  const o = dir + i * 12;
  streams[b.readUInt32LE(o)] = { size: b.readUInt32LE(o + 4), rva: b.readUInt32LE(o + 8) };
}
const modules = [];
{
  const s = streams[4];
  for (let i = 0, n = b.readUInt32LE(s.rva); i < n; i++) {
    const o = s.rva + 4 + i * 108;
    const nameRva = b.readUInt32LE(o + 20);
    const name = b.toString('utf16le', nameRva + 4, nameRva + 4 + b.readUInt32LE(nameRva)).split('\\').pop();
    modules.push({ base: b.readBigUInt64LE(o), size: BigInt(b.readUInt32LE(o + 8)), name });
  }
}
const ex = streams[6];
const threadId = b.readUInt32LE(ex.rva);
const code = b.readUInt32LE(ex.rva + 8);
const ctx = b.readUInt32LE(ex.rva + 164);
const rsp = b.readBigUInt64LE(ctx + 0x98), rip = b.readBigUInt64LE(ctx + 0xf8);
const moduleOf = (a) => modules.find((m) => a >= m.base && a < m.base + m.size);
let symbols = [];
if (mapFile) {
  const text = fs.readFileSync(mapFile, 'utf8').split(/\r?\n/);
  const preferred = BigInt('0x' + /Preferred load address is ([0-9a-f]+)/.exec(text.join('\n'))[1]);
  for (const line of text) {
    const m = /^\s*[0-9a-f]{4}:[0-9a-f]{8}\s+(\S+)\s+([0-9a-f]{16})\s/.exec(line);
    if (m) symbols.push([BigInt('0x' + m[2]) - preferred, m[1]]);
  }
  symbols.sort((x, y) => (x[0] < y[0] ? -1 : 1));
}
const describe = (rva) => {
  let best = null;
  for (const s of symbols) { if (s[0] <= rva) best = s; else break; }
  return best ? `${best[1].slice(0, 70)}+0x${(rva - best[0]).toString(16)}` : '';
};
console.log(`exception 0x${code.toString(16)} on thread ${threadId}`);
console.log('  0xC0000005 access violation, 0xC0000409 stack-cookie failure (a local buffer was overwritten), 0xC0000374 heap corruption');
const rm = moduleOf(rip);
console.log(`rip ${rip.toString(16)} in ${rm ? rm.name + '+0x' + (rip - rm.base).toString(16) : 'no module (code or data outside any module: a smashed return address or function pointer)'}`);
let stack = null;
{
  const s = streams[3];
  for (let i = 0, n = b.readUInt32LE(s.rva); i < n; i++) {
    const o = s.rva + 4 + i * 48;
    if (b.readUInt32LE(o) === threadId) stack = { base: b.readBigUInt64LE(o + 24), size: b.readUInt32LE(o + 32), rva: b.readUInt32LE(o + 36) };
  }
}
if (!stack) { console.log('no stack in the dump'); process.exit(0); }
console.log('words on the crashing thread\'s stack that point into Starfield.exe or our DLL (return addresses, innermost first):');
let shown = 0;
for (let o = Math.max(0, Number(rsp - stack.base)); o + 8 <= stack.size && shown < 40; o += 8) {
  const v = b.readBigUInt64LE(stack.rva + o);
  const m = moduleOf(v);
  if (!m || !(m.name === 'Starfield.exe' || m.name.startsWith('Outpost'))) continue;
  const rva = v - m.base;
  console.log(`  rsp+0x${o.toString(16).padStart(4, '0')}  ${m.name}+0x${rva.toString(16)}  ${m.name.startsWith('Outpost') ? describe(rva) : ''}`);
  shown++;
}
