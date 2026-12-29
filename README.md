# GalileoX1

A fast voice-controlled desktop agent for **Windows and macOS**, written in
Rust on the [two-tier hybrid architecture in `docs/PLAN.md`](docs/PLAN.md):
local Silero VAD + Cohere Transcribe 2 Nano (ONNX) for transcribing, a fast
Groq model for simple commands (~150–220 ms, one round-trip), and a larger
Groq planner model only when a command is genuinely multi-step — all sized
to a **~360–560 ms end-to-end budget** and to Groq's free-tier limits.

> Status: **C++ is the chosen implementation language** (`cpp/`, 169 tests (171 with ONNX Runtime + test graph)
> passing, demo narrates rule/planner/stale-id/confirmation paths with
> timings). The two-tier orchestrator, UI-tree compression, token budgeting
> and latency reporting are implemented and unit-tested; real UIA/AX
> driving, mic capture and the ONNX models land in Milestones 2–4. See
> `docs/ULTRAFAST.md` for the speed/flawlessness design, `docs/RATE_LIMITS.md`
> for how Groq rate limits are avoided entirely, and `docs/PLAN.md`
> for the honest state of every piece.

## Quick start

**C++ (chosen implementation language — see `docs/BENCHMARKS.md`):**

```sh
make -C cpp test   # 169 tests (171 with ONNX Runtime + test graph): rules, planner loop, stale-id recovery, guards…
make -C cpp demo   # narrated scenarios with per-stage timings
```

**First-run setup (Windows):** download the single `GalileoX1.exe` from `downloads/` in this
repo and double-click **`GalileoX1.exe`** — a 3-step wizard
(speech model → Groq key → done) that finds a speech model already on
your PC instead of re-downloading it. Command-line equivalent:
`galileo-setup download-model` + `galileo-setup add-key`.
See [docs/SETUP.md](docs/SETUP.md).

**Rust skeleton (original M1):**

```sh
cargo test --workspace          # logic tests (mock brain/OS, run anywhere)
cargo run -p galileo-app -- --demo           # full loop, stub brain/OS
cargo run -p galileo-app -- --demo delegate  # fast router → planner path
```

No microphone, API key or desktop is needed for the demo: it wires a stub
transcriber, a scripted brain and an in-memory OS agent through the real
orchestrator and prints per-stage timings.

## Layout

| Crate | Role |
|---|---|
| `galileo-core` | Shared types, `Brain`/`OsAgent`/`Transcriber` traits, two-tier orchestrator, tree compression, latency reports |
| `galileo-brain` | Groq REST client (JSON mode, pooled TLS) + `MockBrain` |
| `galileo-audio` | VAD seam — energy VAD now, Silero ONNX in M4; `cpal` capture in M4 |
| `galileo-stt` | STT seam — stub now, Cohere Transcribe 2 Nano ONNX in M4 |
| `galileo-os` | `OsAgent` per OS: Windows UIA/`SendInput` (M2), macOS AX/`CGEvent` (M3), in-memory fixture |
| `galileo-app` | Binary wiring it together; tray/Tauri shell in M6 |

Windows ⇄ macOS API mapping, the 500 ms latency budget, free-tier survival
strategy, safety model and milestone plan: **[`docs/PLAN.md`](docs/PLAN.md)**.
