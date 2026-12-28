# Language benchmarks — what can run (and be tested) in this sandbox, and what fits in 600 ms

Measured 2026-12-28 in the Arena sandbox (2 vCPU, shared host — treat
absolute numbers as ±30%, ratios as robust). Raw sources: `bench/`.

## Why not Rust / Go *here*

Verified from the sandbox: egress is allow-listed to a few hosts.
`static.rust-lang.org` and `go.dev` return nothing (blocked), while
`github.com` works — but neither Rust nor Go publish their official
installer tarballs on GitHub (Go's GitHub repo is source-only and needs a
bootstrap Go to build). So no Rust/Go toolchain can be installed or
compiler-tested in this sandbox today. That is a sandbox restriction,
not a property of Rust: GitHub Actions `windows-latest`/`macos-latest`
runners (already wired in `.github/workflows/ci.yml`) build Rust fine.

**Fastest language runnable *and testable* here: C++** (`g++ 12 -O3`).
Also present: Node 22, Python 3.11. No Go, Rust, Java, .NET, clang.

## Workload ("one complex local step")

Everything Galileo does locally between hearing the command and acting —
identical algorithm in `bench/cpp/main.cpp`, `bench/node/bench.mjs`,
`bench/python/bench.py` (cross-checked: per-iteration checksum 3101 in
C++ and Node, 3100 in Python — the 1-char prompt-join difference):

1. Energy-VAD scan of 5 s @ 16 kHz audio (80 000 samples / 500 frames)
2. Rank + compress a 2 000-node UI tree (filter, keyword-score, sort,
   top-40 prompt build, token estimate)
3. Keyword fuzzy-match: 6 keywords × 2 000 node names
4. Parse a Groq-style action JSON + macro→primitive expansion
5. Snapshot verification diff: 2 000 compares vs mutated copy

Excluded because they're identical in every language: ONNX STT inference
(same `.onnx`, same runtime), Groq network round-trip, the real UIA/AX
tree walk (OS IPC), and OS input injection.

## Results (median of 3 runs)

| Language | Per complex step | vs C++ | Cold start (best of 5) |
|---|---|---|---|
| **C++ (`g++ -O3`)** | **0.21 ms** (203–222 µs) | 1× | ~3 ms |
| Node 22 (V8 JIT) | 0.40 ms (400–428 µs) | ~1.9× slower | ~25 ms |
| Python 3.11 (stdlib) | 4.07 ms (4.04–4.11 ms) | ~19× slower | ~11 ms |

## How much complex work fits in < 600 ms?

First subtract the non-negotiables in the after-you-stop-speaking
envelope (PLAN §3): VAD silence window 120 ms + STT finalisation
~30–140 ms + Groq fast call 150–220 ms + OS execution 10–20 ms
≈ 310–500 ms. **Local-logic headroom to a 600 ms cap: ~100–290 ms;
use 150 ms as the conservative planning number.**

| Language | Complex steps in 150 ms | In 600 ms (if it were all compute) | Nodes ranked in 150 ms |
|---|---|---|---|
| C++ | ~700 | ~2 800 | ~1.4 million |
| Node | ~370 | ~1 500 | ~740 000 |
| Python | ~37 | ~147 | ~74 000 |

So locally, even Python — the slowest — can do **dozens of full pipeline
steps** (each scanning 5 s of audio and ranking 2 000 UI nodes) inside
the headroom. In C++ it's hundreds. **CPU logic is not the bottleneck
in any of these languages.**

## The honest catch for "complex tasks"

Multi-step *progress* is bounded by Groq round-trips, not local compute:
each planner step costs ~150–250 ms of network + model latency. Inside
600 ms you therefore get the fast-path action, or fast-path + roughly
**one** planner step — regardless of language. The hundreds of local
steps above buy preparation and verification (bigger trees searched,
more thorough diffing, speculative pre-compression while waiting on the
network), not extra LLM reasoning.

Where language choice *does* bite in production:

- **Native OS integration.** UIA COM (Windows), AX/CGEvent (macOS) and
  ONNX Runtime are C APIs. C++ and Rust call them directly; Python needs
  comtypes/pyobjc bridges (fragile, per-call overhead, packaging pain);
  Node needs native addons — i.e. C++ anyway.
- **Scaling.** A full-desktop tree (20k nodes, not foreground-only)
  makes a Python step ~40 ms vs ~2 ms in C++ — still survivable once,
  wasteful inside a planner loop.
- **Jitter/startup.** All three are resident daemons in production, so
  cold start (3–25 ms) is a non-issue; GC/interpreter jitter at the
  ~1 ms scale is noise next to ~50 ms of network jitter.

## Recommendation

- **Want to build/test in this sandbox, today:** C++ — measured above,
  compiles with the stock `g++`, and the Win/macOS FFI surface is
  identical to the Rust plan's.
- **Shipping the product on your own machines/CI:** the Rust plan in
  `docs/PLAN.md` stands. Rust sits in C++'s performance class (same
  native-code model) with memory safety around the unsafe FFI — expect
  parity within ~±20% on this workload class, not the 19× Python gap.
- **Python** (the original blueprint) remains fine for prototyping the
  *logic* — 4 ms/step fits the budget — but pays at the OS-integration
  seam, which is exactly where this product lives.
