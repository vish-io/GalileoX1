// GalileoX1 local-workload benchmark — Node 22 (V8 JIT).
// Identical spec to bench/cpp/main.cpp and bench/python/bench.py.
const iters = parseInt(process.argv[2] ?? "2000", 10);
const nNodes = 2000, nSamples = 80000, frameLen = 160;

class Lcg {
  constructor(seed) { this.s = seed; }
  // Math.imul: exact 32-bit multiply (plain * loses precision > 2^53 and
  // would desync the sequence from the C++/Python ports).
  next() { this.s = (Math.imul(this.s, 1103515245) + 12345) & 0x7fffffff; return this.s; }
}
const roles = ["button","textbox","link","text","image","checkbox","combobox","menuitem","pane","group"];
const interactive = [1,1,1,0,0,1,1,1,0,0];
const words = ["invoice","total","pay","submit","email","download","settings","profile","search","home","billing","report","export","delete","cancel","save","user","password","file","folder"];
const keywords = ["invoice","total","pay","submit","email","download"];
const actionJson = '{"tool":"click","id":17,"text":"Invoice total $4,200 pay now"}';

const rng = new Lcg(12345);
const nodes = [];
for (let i = 0; i < nNodes; i++) {
  const role = rng.next() % 10;
  const name = `${words[rng.next() % 20]} ${words[rng.next() % 20]} ${i % 97}`;
  const enabled = (rng.next() % 7) !== 0;
  const offscreen = (rng.next() % 11) === 0;
  nodes.push({ id: i + 1, role, name, enabled, offscreen });
}
const mutated = nodes.map(n => n.name);
mutated[1777] = "changed1777";

const audio = new Float32Array(nSamples);
const arng = new Lcg(999);
for (let i = 0; i < nSamples; i++) {
  const v = (arng.next() % 1000) / 1000;
  audio[i] = ((i / frameLen) % 50) < 25 ? 0.4 * v : 0.002 * v;
}

let sink = 0;
const t0 = performance.now();
for (let it = 0; it < iters; it++) {
  // 1. VAD scan
  let lastSpeech = -1;
  for (let f = 0; f < nSamples / frameLen; f++) {
    let sum = 0;
    const base = f * frameLen;
    for (let j = 0; j < frameLen; j++) { const x = audio[base + j]; sum += x * x; }
    if (Math.sqrt(sum / frameLen) > 0.02) lastSpeech = f;
  }

  // 2. Rank + compress
  const scored = [];
  for (let i = 0; i < nNodes; i++) {
    const n = nodes[i];
    if (!n.enabled || n.offscreen || !interactive[n.role]) continue;
    let score = 0;
    for (const kw of keywords) if (n.name.includes(kw)) score++;
    scored.push({ score, i });
  }
  scored.sort((a, b) => (b.score - a.score) || (nodes[a.i].id - nodes[b.i].id));
  let prompt = "";
  const take = Math.min(40, scored.length);
  for (let k = 0; k < take; k++) {
    const n = nodes[scored[k].i];
    prompt += `#${n.id} [${roles[n.role]}] ${n.name.slice(0, 40)}\n`;
  }
  const tokens = Math.ceil(prompt.length / 4);

  // 3. Fuzzy match
  let fuzzy = 0;
  for (const kw of keywords)
    for (const n of nodes)
      if (n.name.includes(kw)) { fuzzy += n.id; break; }

  // 4. Parse action JSON + macro expand
  const act = JSON.parse(actionJson);
  const steps = act.tool === "click" ? 3 : act.tool === "open_url" ? 4 : 1;

  // 5. Verification diff
  let diff = 0;
  for (let i = 0; i < nNodes; i++) if (nodes[i].name !== mutated[i]) diff++;

  sink += lastSpeech + tokens + fuzzy + act.id + act.text.length + steps + diff * 1000 + prompt.length;
}
const ms = performance.now() - t0;
console.log(`node   iters=${iters} total=${ms.toFixed(2)}ms per_iter=${(ms/iters).toFixed(3)}ms/${(ms*1000/iters).toFixed(1)}us sink=${sink}`);
