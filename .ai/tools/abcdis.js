// minimal ABC disassembler: node abcdis.js <file.swf> <class-name-regex>
const fs = require('fs'), zlib = require('zlib');
let b = fs.readFileSync(process.argv[2]);
if (b.toString('ascii', 0, 3) === 'CWS') b = Buffer.concat([b.subarray(0, 8), zlib.inflateSync(b.subarray(8))]);
let p = 8; const nb = b[p] >> 3; p += Math.ceil((5 + nb * 4) / 8); p += 4;
const abcs = [];
while (p < b.length) {
  const h = b.readUInt16LE(p); p += 2; const t = h >> 6; let l = h & 63;
  if (l === 63) { l = b.readUInt32LE(p); p += 4; }
  const d = b.subarray(p, p + l);
  if (t === 82) { const e = d.indexOf(0, 4); abcs.push(d.subarray(e + 1)); }
  if (t === 72) abcs.push(d);
  if (t === 0) break;
  p += l;
}
const rx = new RegExp(process.argv[3] || 'ButtonManager');

function parse(buf) {
  const o = { p: 4 };
  const u30 = () => { let r = 0, s = 0; for (;;) { const c = buf[o.p++]; r |= (c & 0x7f) << s; s += 7; if (!(c & 0x80)) break; } return r >>> 0; };
  const s32 = () => u30() | 0;
  const cp = { ints: [0], uints: [0], dbl: [0], str: [''], ns: [{}], nss: [[]], mn: [{}] };
  let n = u30(); for (let i = 1; i < n; i++) cp.ints.push(s32());
  n = u30(); for (let i = 1; i < n; i++) cp.uints.push(u30());
  n = u30(); for (let i = 1; i < n; i++) { cp.dbl.push(buf.readDoubleLE(o.p)); o.p += 8; }
  n = u30(); for (let i = 1; i < n; i++) { const l = u30(); cp.str.push(buf.toString('utf8', o.p, o.p + l)); o.p += l; }
  n = u30(); for (let i = 1; i < n; i++) { const k = buf[o.p++]; cp.ns.push({ k, name: u30() }); }
  n = u30(); for (let i = 1; i < n; i++) { const c = u30(); const a = []; for (let j = 0; j < c; j++) a.push(u30()); cp.nss.push(a); }
  n = u30(); for (let i = 1; i < n; i++) {
    const k = buf[o.p++]; const m = { k };
    if (k === 0x07 || k === 0x0D) { m.ns = u30(); m.name = u30(); }
    else if (k === 0x0F || k === 0x10) { m.name = u30(); }
    else if (k === 0x11 || k === 0x12) { }
    else if (k === 0x09 || k === 0x0E) { m.name = u30(); m.nss = u30(); }
    else if (k === 0x1B || k === 0x1C) { m.nss = u30(); }
    else if (k === 0x1D) { m.base = u30(); const c = u30(); m.params = []; for (let j = 0; j < c; j++) m.params.push(u30()); }
    cp.mn.push(m);
  }
  const mname = (i) => { const m = cp.mn[i]; if (!m) return '?' + i; if (m.k === 0x1D) return mname(m.base) + '<' + m.params.map(mname).join(',') + '>'; const nm = m.name !== undefined ? cp.str[m.name] : '*'; const ns = m.ns !== undefined ? cp.str[cp.ns[m.ns].name] : ''; return (ns ? ns + '::' : '') + nm; };
  const methods = [];
  n = u30(); for (let i = 0; i < n; i++) {
    const pc = u30(); u30(); const ptypes = []; for (let j = 0; j < pc; j++) ptypes.push(u30());
    const name = u30(); const flags = buf[o.p++];
    if (flags & 0x08) { const oc = u30(); for (let j = 0; j < oc; j++) { u30(); o.p++; } }
    if (flags & 0x80) { for (let j = 0; j < pc; j++) u30(); }
    methods.push({ pc, ptypes, name: cp.str[name], flags });
  }
  n = u30(); for (let i = 0; i < n; i++) { u30(); const c = u30(); for (let j = 0; j < c * 2; j++) u30(); }
  const trait = () => {
    const name = u30(); const kind = buf[o.p++]; const k = kind & 0xf; const t = { name: mname(name), kind: k };
    if (k === 0 || k === 6) { u30(); u30(); const vk = u30(); if (vk) o.p++; }
    else if (k === 1 || k === 2 || k === 3) { u30(); t.method = u30(); }
    else if (k === 4) { u30(); u30(); }
    else if (k === 5) { u30(); u30(); }
    if (kind & 0x40) { const c = u30(); for (let j = 0; j < c; j++) u30(); }
    return t;
  };
  const ic = u30(); const inst = [];
  for (let i = 0; i < ic; i++) {
    const name = u30(); const sup = u30(); const fl = buf[o.p++]; if (fl & 8) u30();
    const ic2 = u30(); for (let j = 0; j < ic2; j++) u30();
    const iinit = u30(); const tc = u30(); const traits = []; for (let j = 0; j < tc; j++) traits.push(trait());
    inst.push({ name: mname(name), sup: mname(sup), iinit, traits });
  }
  const classes = [];
  for (let i = 0; i < ic; i++) { const cinit = u30(); const tc = u30(); const traits = []; for (let j = 0; j < tc; j++) traits.push(trait()); classes.push({ cinit, traits }); }
  n = u30(); for (let i = 0; i < n; i++) { u30(); const tc = u30(); for (let j = 0; j < tc; j++) trait(); }
  const bodies = {};
  n = u30(); for (let i = 0; i < n; i++) {
    const m = u30(); const ms = u30(), lc = u30(), isd = u30(), msd = u30(); const cl = u30(); const code = buf.subarray(o.p, o.p + cl); o.p += cl;
    const ec = u30(); for (let j = 0; j < ec; j++) { u30(); u30(); u30(); u30(); u30(); }
    const tc = u30(); for (let j = 0; j < tc; j++) trait();
    bodies[m] = { code, ms, lc };
  }
  return { cp, methods, inst, classes, bodies, mname };
}

// opcodes: name and operand kinds (u = u30, b = byte, s = s24 branch, x = special)
const OP = {
  0x01: ['bkpt'], 0x02: ['nop'], 0x03: ['throw'], 0x04: ['getsuper', 'u'], 0x05: ['setsuper', 'u'], 0x06: ['dxns', 'u'], 0x07: ['dxnslate'], 0x08: ['kill', 'u'], 0x09: ['label'],
  0x0C: ['ifnlt', 's'], 0x0D: ['ifnle', 's'], 0x0E: ['ifngt', 's'], 0x0F: ['ifnge', 's'], 0x10: ['jump', 's'], 0x11: ['iftrue', 's'], 0x12: ['iffalse', 's'], 0x13: ['ifeq', 's'], 0x14: ['ifne', 's'],
  0x15: ['iflt', 's'], 0x16: ['ifle', 's'], 0x17: ['ifgt', 's'], 0x18: ['ifge', 's'], 0x19: ['ifstricteq', 's'], 0x1A: ['ifstrictne', 's'], 0x1B: ['lookupswitch', 'x'],
  0x1C: ['pushwith'], 0x1D: ['popscope'], 0x1E: ['nextname'], 0x1F: ['hasnext'], 0x20: ['pushnull'], 0x21: ['pushundefined'], 0x23: ['nextvalue'], 0x24: ['pushbyte', 'b'], 0x25: ['pushshort', 'u'],
  0x26: ['pushtrue'], 0x27: ['pushfalse'], 0x28: ['pushnan'], 0x29: ['pop'], 0x2A: ['dup'], 0x2B: ['swap'], 0x2C: ['pushstring', 'str'], 0x2D: ['pushint', 'int'], 0x2E: ['pushuint', 'u'], 0x2F: ['pushdouble', 'u'],
  0x30: ['pushscope'], 0x31: ['pushnamespace', 'u'], 0x32: ['hasnext2', 'u', 'u'], 0x40: ['newfunction', 'u'], 0x41: ['call', 'u'], 0x42: ['construct', 'u'], 0x43: ['callmethod', 'u', 'u'], 0x44: ['callstatic', 'u', 'u'],
  0x45: ['callsuper', 'mn', 'u'], 0x46: ['callproperty', 'mn', 'u'], 0x47: ['returnvoid'], 0x48: ['returnvalue'], 0x49: ['constructsuper', 'u'], 0x4A: ['constructprop', 'mn', 'u'], 0x4C: ['callproplex', 'mn', 'u'],
  0x4E: ['callsupervoid', 'mn', 'u'], 0x4F: ['callpropvoid', 'mn', 'u'], 0x55: ['newobject', 'u'], 0x56: ['newarray', 'u'], 0x57: ['newactivation'], 0x58: ['newclass', 'u'], 0x59: ['getdescendants', 'mn'],
  0x5A: ['newcatch', 'u'], 0x5D: ['findpropstrict', 'mn'], 0x5E: ['findproperty', 'mn'], 0x60: ['getlex', 'mn'], 0x61: ['setproperty', 'mn'], 0x62: ['getlocal', 'u'], 0x63: ['setlocal', 'u'], 0x64: ['getglobalscope'],
  0x65: ['getscopeobject', 'b'], 0x66: ['getproperty', 'mn'], 0x68: ['initproperty', 'mn'], 0x6A: ['deleteproperty', 'mn'], 0x6C: ['getslot', 'u'], 0x6D: ['setslot', 'u'], 0x70: ['convert_s'], 0x71: ['esc_xelem'],
  0x72: ['esc_xattr'], 0x73: ['convert_i'], 0x74: ['convert_u'], 0x75: ['convert_d'], 0x76: ['convert_b'], 0x77: ['convert_o'], 0x78: ['checkfilter'], 0x80: ['coerce', 'mn'], 0x82: ['coerce_a'], 0x85: ['coerce_s'],
  0x86: ['astype', 'mn'], 0x87: ['astypelate'], 0x90: ['negate'], 0x91: ['increment'], 0x92: ['inclocal', 'u'], 0x93: ['decrement'], 0x94: ['declocal', 'u'], 0x95: ['typeof'], 0x96: ['not'], 0x97: ['bitnot'],
  0xA0: ['add'], 0xA1: ['subtract'], 0xA2: ['multiply'], 0xA3: ['divide'], 0xA4: ['modulo'], 0xA5: ['lshift'], 0xA6: ['rshift'], 0xA7: ['urshift'], 0xA8: ['bitand'], 0xA9: ['bitor'], 0xAA: ['bitxor'],
  0xAB: ['equals'], 0xAC: ['strictequals'], 0xAD: ['lessthan'], 0xAE: ['lessequals'], 0xAF: ['greaterthan'], 0xB0: ['greaterequals'], 0xB1: ['instanceof'], 0xB2: ['istype', 'mn'], 0xB3: ['istypelate'], 0xB4: ['in'],
  0xC0: ['increment_i'], 0xC1: ['decrement_i'], 0xC2: ['inclocal_i', 'u'], 0xC3: ['declocal_i', 'u'], 0xC4: ['negate_i'], 0xC5: ['add_i'], 0xC6: ['subtract_i'], 0xC7: ['multiply_i'],
  0xD0: ['getlocal0'], 0xD1: ['getlocal1'], 0xD2: ['getlocal2'], 0xD3: ['getlocal3'], 0xD4: ['setlocal0'], 0xD5: ['setlocal1'], 0xD6: ['setlocal2'], 0xD7: ['setlocal3'],
  0xEF: ['debug', 'b', 'u', 'b', 'u'], 0xF0: ['debugline', 'u'], 0xF1: ['debugfile', 'str'],
};

function dis(A, m) {
  const body = A.bodies[m]; if (!body) return '    (no body)';
  const c = body.code; let i = 0; const out = [];
  const u30 = () => { let r = 0, s = 0; for (;;) { const x = c[i++]; r |= (x & 0x7f) << s; s += 7; if (!(x & 0x80)) break; } return r >>> 0; };
  while (i < c.length) {
    const at = i; const op = c[i++]; const d = OP[op];
    if (!d) { out.push(`    ${at}: ?0x${op.toString(16)}`); break; }
    const args = [];
    for (const k of d.slice(1)) {
      if (k === 'u') args.push(u30());
      else if (k === 'b') args.push(c[i++]);
      else if (k === 's') { let v = c[i] | (c[i + 1] << 8) | (c[i + 2] << 16); if (v & 0x800000) v -= 0x1000000; i += 3; args.push('->' + (i + v)); }
      else if (k === 'mn') { const x = u30(); args.push(A.mname(x)); }
      else if (k === 'str') { const x = u30(); args.push(JSON.stringify(A.cp.str[x])); }
      else if (k === 'int') { const x = u30(); args.push(A.cp.ints[x]); }
      else if (k === 'x') { i += 3; const n = u30() + 1; i += 3 * n; }
    }
    if (op === 0xF0 || op === 0xEF || op === 0xF1) continue; // skip debug noise
    out.push(`    ${at}: ${d[0]} ${args.join(' ')}`);
  }
  return out.join('\n');
}

for (const buf of abcs) {
  const A = parse(buf);
  A.inst.forEach((ins, idx) => {
    if (!rx.test(ins.name)) return;
    console.log('=== class', ins.name, 'extends', ins.sup);
    const showTrait = (t) => {
      const kinds = ['slot', 'method', 'getter', 'setter', 'class', 'function', 'const'];
      console.log('  ', kinds[t.kind], t.name);
      if (t.method !== undefined && t.kind >= 1 && t.kind <= 3) { console.log(dis(A, t.method)); }
    };
    console.log(' ctor:'); console.log(dis(A, ins.iinit));
    ins.traits.forEach(showTrait);
  });
}
