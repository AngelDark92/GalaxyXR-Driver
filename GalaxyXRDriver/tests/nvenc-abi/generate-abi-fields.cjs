'use strict';
// Emits an X-macro field list for the structs named on the command line, parsed
// from the 11.1 NVENC header (the layout vrlink compiles against). The ABI
// test compiles that list against the real 11.1 and 12.1 headers, so a field
// added to or moved in a struct the tap only retags cannot be missed by a
// hand-maintained list.
//
//   node generate-abi-fields.cjs <nvEncodeAPI11.h> <out.inc> <StructName>...
//
// Output lines:
//   ABI_STRUCT(Name)               sizeof recorded
//   ABI_FIELD(Name, member)        offsetof/sizeof recorded (non-bitfield)
//   ABI_BITS(Name, member)         bit position/width recorded (bitfield)
const fs = require('node:fs');

const [headerPath, outPath, ...structs] = process.argv.slice(2);
if (!headerPath || !outPath || structs.length === 0) {
  console.error('usage: node generate-abi-fields.cjs <header> <out.inc> <Struct>...');
  process.exit(2);
}

const source = fs.readFileSync(headerPath, 'utf8')
  .replace(/\/\*[\s\S]*?\*\//g, ' ')
  .replace(/\/\/[^\n]*/g, ' ');

// typedef name -> body, for every `typedef struct|union [_Tag] { ... } Name;`
const bodies = new Map();
{
  const re = /typedef\s+(?:struct|union)\s+\w*\s*\{/g;
  let match;
  while ((match = re.exec(source))) {
    let depth = 1;
    let i = match.index + match[0].length;
    const start = i;
    for (; i < source.length && depth > 0; i++) {
      if (source[i] === '{') depth++;
      else if (source[i] === '}') depth--;
    }
    const tail = /^\s*(\w+)\s*;/.exec(source.slice(i));
    if (tail) bodies.set(tail[1], source.slice(start, i - 1));
    re.lastIndex = i;
  }
}

function bodyOf(name) {
  const body = bodies.get(name);
  if (body === undefined) throw new Error(`struct ${name} not found in ${headerPath}`);
  return body;
}

const lines = [];
for (const name of structs) {
  const body = bodyOf(name);
  if (/[{}]/.test(body)) throw new Error(`struct ${name}: nested definitions are not supported by this parser`);
  lines.push(`ABI_STRUCT(${name})`);
  let count = 0;
  for (const raw of body.split(';')) {
    const decl = raw.replace(/\s+/g, ' ').trim();
    if (!decl) continue;
    const bit = /^[\w\s\*]+?\s\*?(\w+)\s*:\s*\d+$/.exec(decl);
    if (bit) { lines.push(`ABI_BITS(${name}, ${bit[1]})`); count++; continue; }
    const field = /^[\w\s\*]+?[\s\*](\w+)\s*(?:\[[^\]]*\])*$/.exec(decl);
    if (!field) throw new Error(`struct ${name}: cannot parse declaration "${decl}"`);
    lines.push(`ABI_FIELD(${name}, ${field[1]})`);
    count++;
  }
  if (count === 0) throw new Error(`struct ${name}: no members parsed`);
}
fs.writeFileSync(outPath, lines.join('\n') + '\n');
console.log(`wrote ${lines.length} records for ${structs.length} structs`);
