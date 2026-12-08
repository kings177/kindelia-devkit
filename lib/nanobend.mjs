// devkit/lib/nanobend.mjs — Generic NanoBend template resolver, safe minifier, Tx size estimator & val_text AST parser

export function resolveTemplate(source, bookMap) {
  return source.replace(/\{\{([A-Z0-9_]+)\.([a-zA-Z0-9_]+)\}\}/g, (m, ns, sym) => {
    const idx = bookMap?.[ns]?.[sym];
    if (idx === undefined) {
      throw new Error(`Unresolved Book reference: ${m}`);
    }
    return `@${idx}`;
  });
}

export function minifyNanoBend(code) {
  const noComments = code
    .split('\n')
    .map((line) => {
      const i = line.indexOf('//');
      return i >= 0 ? line.slice(0, i) : line;
    })
    .join('\n');

  let s = noComments.replace(/\s+/g, ' ').trim();
  s = s.replace(/\s*([(),;{}[\]=→&|])\s*/g, '$1');
  s = s.replace(/\s*:\s*/g, ':');
  s = s.replace(/\.\s+/g, '.');
  s = s.replace(/λ!\s+/g, 'λ!');
  s = s.replace(/λ\$\s+/g, 'λ$');
  return s;
}

export function estimateDeployTxBytes(minifiedText, defnCells = 0) {
  const bytes = Buffer.byteLength(minifiedText, 'utf8');
  const numbers = Math.ceil(bytes / 8);
  const bodyEst = 120 + numbers * 22;
  const txBytes = 1128 + bodyEst;
  return { fileBytes: bytes, numbers, estTxBytes: txBytes, estTotalSize: txBytes + defnCells * 16 };
}

export function parseVal(text) {
  let i = 0;
  const n = text.length;

  function parse() {
    while (i < n && text[i] <= ' ') i++;
    if (i >= n) throw new Error('Unexpected end of val_text');
    const ch = text[i];
    if (ch === '$') {
      i++;
      return { tag: 'unit' };
    }
    if (ch === '-') {
      i++;
      return { tag: 'inl', val: parse() };
    }
    if (ch === '+') {
      i++;
      return { tag: 'inr', val: parse() };
    }
    if (ch === '(') {
      i++;
      const a = parse();
      if (text[i] !== ',') throw new Error(`Expected ',' at ${i} in ${text.slice(Math.max(0, i - 10), i + 10)}`);
      i++;
      const b = parse();
      if (text[i] !== ')') throw new Error(`Expected ')' at ${i} in ${text.slice(Math.max(0, i - 10), i + 10)}`);
      i++;
      return { tag: 'pair', a, b };
    }
    if (ch >= '0' && ch <= '9') {
      const start = i;
      while (i < n && text[i] >= '0' && text[i] <= '9') i++;
      return BigInt(text.slice(start, i));
    }
    throw new Error(`Unexpected char '${ch}' at ${i}`);
  }

  return parse();
}

export function tupleToArray(node, count) {
  const out = [];
  let cur = node;
  for (let k = 0; k < count - 1; k++) {
    if (!cur || cur.tag !== 'pair') {
      throw new Error(`Expected pair at tuple element ${k}/${count}`);
    }
    out.push(cur.a);
    cur = cur.b;
  }
  out.push(cur);
  return out;
}

export function hashToHex(u64s) {
  const buf = Buffer.alloc(32);
  for (let i = 0; i < 4; i++) {
    buf.writeBigUInt64LE(BigInt(u64s[i]), i * 8);
  }
  return buf.toString('hex');
}
