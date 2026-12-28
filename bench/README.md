# Local-workload benchmarks

Identical "complex local step" (VAD scan + 2 000-node UI-tree
rank/compress + fuzzy match + JSON parse/macro-expand + snapshot diff)
implemented in the three languages runnable in the Arena sandbox.
See `docs/BENCHMARKS.md` for methodology and results.

```sh
g++ -O3 -std=c++17 -o /tmp/bench_cpp bench/cpp/main.cpp && /tmp/bench_cpp 5000
node bench/node/bench.mjs 2000
python3 bench/python/bench.py 300
```

Per-iteration checksum must match across ports (3101; Python 3100 due to
a trailing-newline difference in prompt join) — if it doesn't, the ports
have drifted.
