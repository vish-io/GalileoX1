"""GalileoX1 local-workload benchmark — CPython 3.11 (pure stdlib, no numpy).
Identical spec to bench/cpp/main.cpp and bench/node/bench.mjs."""
import json
import math
import sys
import time

ITERS = int(sys.argv[1]) if len(sys.argv) > 1 else 300
N_NODES, N_SAMPLES, FRAME_LEN = 2000, 80000, 160
ROLES = ["button", "textbox", "link", "text", "image",
         "checkbox", "combobox", "menuitem", "pane", "group"]
INTERACTIVE = [1, 1, 1, 0, 0, 1, 1, 1, 0, 0]
WORDS = ["invoice", "total", "pay", "submit", "email", "download", "settings",
         "profile", "search", "home", "billing", "report", "export", "delete",
         "cancel", "save", "user", "password", "file", "folder"]
KEYWORDS = ["invoice", "total", "pay", "submit", "email", "download"]
ACTION_JSON = '{"tool":"click","id":17,"text":"Invoice total $4,200 pay now"}'


class Lcg:
    def __init__(self, seed):
        self.s = seed

    def next(self):
        self.s = (self.s * 1103515245 + 12345) & 0x7FFFFFFF
        return self.s


rng = Lcg(12345)
nodes = []  # (id, role, name, enabled, offscreen)
for i in range(N_NODES):
    role = rng.next() % 10
    name = f"{WORDS[rng.next() % 20]} {WORDS[rng.next() % 20]} {i % 97}"
    enabled = (rng.next() % 7) != 0
    offscreen = (rng.next() % 11) == 0
    nodes.append((i + 1, role, name, enabled, offscreen))
mutated = [n[2] for n in nodes]
mutated[1777] = "changed1777"

audio = []
arng = Lcg(999)
for i in range(N_SAMPLES):
    v = (arng.next() % 1000) / 1000
    audio.append(0.4 * v if ((i // FRAME_LEN) % 50) < 25 else 0.002 * v)

sink = 0
t0 = time.perf_counter()
for _ in range(ITERS):
    # 1. VAD scan
    last_speech = -1
    for f in range(N_SAMPLES // FRAME_LEN):
        frame = audio[f * FRAME_LEN:(f + 1) * FRAME_LEN]
        if math.sqrt(sum(x * x for x in frame) / FRAME_LEN) > 0.02:
            last_speech = f

    # 2. Rank + compress
    scored = []
    for idx, (nid, role, name, enabled, offscreen) in enumerate(nodes):
        if not enabled or offscreen or not INTERACTIVE[role]:
            continue
        score = sum(1 for kw in KEYWORDS if kw in name)
        scored.append((score, idx))
    scored.sort(key=lambda t: (-t[0], nodes[t[1]][0]))
    lines = []
    for _, idx in scored[:40]:
        nid, role, name, _, _ = nodes[idx]
        lines.append(f"#{nid} [{ROLES[role]}] {name[:40]}")
    prompt = "\n".join(lines)
    tokens = -(-len(prompt) // 4)

    # 3. Fuzzy match
    fuzzy = 0
    for kw in KEYWORDS:
        for nid, _, name, _, _ in nodes:
            if kw in name:
                fuzzy += nid
                break

    # 4. Parse action JSON + macro expand
    act = json.loads(ACTION_JSON)
    steps = 3 if act["tool"] == "click" else 4 if act["tool"] == "open_url" else 1

    # 5. Verification diff
    diff = sum(1 for i in range(N_NODES) if nodes[i][2] != mutated[i])

    sink += last_speech + tokens + fuzzy + act["id"] + len(act["text"]) \
        + steps + diff * 1000 + len(prompt)

ms = (time.perf_counter() - t0) * 1000
print(f"python iters={ITERS} total={ms:.2f}ms per_iter={ms/ITERS:.3f}ms/{ms*1000/ITERS:.1f}us sink={sink}")
