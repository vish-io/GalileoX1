# GalileoX1 — Rust Plan: Windows + macOS Voice Agent (~500 ms)

> Ports the Python blueprint (local Cohere Transcribe 2 Nano + Silero VAD +
> Groq two-tier brain + Windows UIA) to **Rust**, and generalises it from
> Windows-only to **Windows + macOS** behind one platform trait.
> Status: architecture + workspace skeleton. Real UIA / Accessibility code
> lands per the milestones in §11; nothing platform-specific is faked.

---

## 1. Goal & non-goals

**Goal:** after the user stops speaking, a simple voice command
("click submit", "scroll down", "reply yes") is executed in **~360–560 ms**,
and a complex multi-step task ("find the invoice PDF in Downloads, extract
the total, email it to Rahul") completes via a planner loop **without**
burning the free Groq tier in seconds.

**Non-goals (v1):** Linux support (the `OsAgent` trait leaves the door open),
fully offline LLM reasoning, mouse-path animation, training/fine-tuning any
model.

## 2. Architecture at a glance

```
 mic → cpal ─→ ring buffer ─→ Silero VAD (ONNX, ort) ──speech end──┐
                                                                   ▼
                              Cohere Transcribe 2 Nano (ONNX/ort, streaming chunks)
                                                                   │ transcript
 background thread ─→ OsAgent::snapshot() ─→ cache ───────────────┤
 (foreground app / focus change, ~300 ms poll)                    ▼
                              ┌──────────────── Orchestrator (galileo-core) ────────────────┐
                              │  step 0: FAST router  ──direct action──→ OsAgent::execute   │
                              │          └─ {"delegate"}─→ PLANNER loop (Observe→Act→Verify)│
                              └──────────────────────────────────────────────────────────────┘
                                                                   │
                              Groq REST (reqwest, JSON mode, temp 0, max_tokens≈80) ─ brain crate
```

One event loop, three platform seams (`OsAgent`, `Transcriber`, `Vad`),
everything else shared. Rust buys us: no GIL, cheap threads for the UIA/AX
polling cache, and native `SendInput`/`CGEvent` latency (~1–5 ms vs
Python-JIT/COM overhead).

## 3. Latency budget (Rust targets)

| # | Stage | Target | Rust mechanism |
|---|-------|--------|----------------|
| 1 | Speech-end detect | 80–120 ms | Silero VAD (ONNX via `ort`), `min_silence_duration_ms = 120` |
| 2 | Local STT | 90–140 ms | Cohere Transcribe 2 Nano, INT8/Q4 ONNX Runtime; chunks streamed *while speaking*, finalised on VAD-end |
| 3 | Screen context | 0 ms (pre-paid) | Background thread caches foreground snapshot; stale-while-revalidate |
| 4 | Cloud brain | 150–220 ms | Groq JSON mode, `max_tokens: 80`, temp 0, persistent TLS connection (`reqwest` pool) |
| 5 | OS execution | 5–20 ms | Direct `SendInput` (Win) / `CGEvent` (Mac), UIA `Invoke` / AX `Press` — no mouse animation |
|   | **Total** | **~360–560 ms** | Simple commands = 1 brain round-trip. Complex = planner loop, latency budget applies *per step* |

Every run emits a `LatencyReport` (stage timings) so budget regressions are
visible in logs/tests instead of folklore.

## 4. Two-tier brain + Groq free-tier survival

Free tier realities to design around (verify-current-limits at impl time;
make them config, not constants):

- ~30 RPM, ~6k–15k TPM depending on model → a naive 3 000-token UI tree per
  step dies immediately. Three defences, all in `galileo-core`/`galileo-brain`:

**A. Fast router → planner split.** Step 0 goes to the fast model
(`llama-3.1-8b-instant` / `openai/gpt-oss-20b`, config `fast_model`).
Direct action executes in one round-trip; anything complex returns
`{"tool":"delegate"}` and the orchestrator hands off to the planner model
(`llama-3.3-70b-versatile` / `openai/gpt-oss-120b`, config `planner_model`)
running Observe→Act→Verify until `done` or `max_steps`.

**B. Token-budgeted context.** `compress_snapshot()` keeps only interactive,
visible, named nodes of the *foreground* window, truncates labels, caps the
list (~40 nodes), and estimates tokens (chars/4) against a hard budget
(default <400 tokens for step 0). History is the *action list*, not raw
trees. If still over budget: raise an error instead of silently sending a
request that will 429.

**C. Macro tools, not micro-clicks.** The model gets high-level tools
(`open_url`, `shell`, `ui_click`, `ui_type`, `shortcut`, `scroll`) — one
call replaces ~5 UI steps, cutting both latency and tokens ~80%.

Plus operational hygiene: persistent HTTPS connection reuse, `Retry-After`
respecting backoff with jitter, a small in-process token-bucket mirroring
RPM/TPM so we queue/shed *before* Groq does, and `max_tokens: 80` JSON-mode
replies (the model emits the tool call, never prose).

## 5. Platform abstraction — Windows ⇄ macOS

Single trait in `galileo-core`; one impl crate-module per OS in
`galileo-os`. IDs are opaque `u32`s assigned per snapshot and resolved
against the cached snapshot (the model's `id` → cached node → live element
via its platform handle stored *outside* the serialised copy).

| Capability | Windows | macOS |
|---|---|---|
| Foreground app/window | `GetForegroundWindow` + `GetWindowText` (`windows` crate, Win32_UI) | `NSWorkspace.sharedWorkspace.frontmostApplication` (objc2 AppKit) |
| UI tree walk | UIA: `IUIAutomation::ElementFromHandle`, `FindAll(BuildTreeWalker)` filter `IsControlElement` + `IsEnabled` | AX: `AXUIElementCreateApplication(pid)`, `AXUIElementCopyAttributeValues(kAXChildrenAttribute)` (`ApplicationServices`) |
| Click / invoke | UIA `InvokePattern::Invoke()` / `SelectionItemPattern`; fallback `SendInput` at bounding rect centre | AX `kAXPressAction` on element; fallback `CGEvent` mouse at `kAXPosition/kAXSize` centre |
| Type into field | UIA `ValuePattern::SetValue` / `SendInput` KEYEVENT | AX `kAXValue` set on `kAXTextField`; fallback `CGEvent` keyboard (key codes via `enigo` mapping) |
| Scroll | `SendInput` `MOUSEEVENTF_WHEEL`, or UIA `ScrollPattern` | `CGEvent` scroll-wheel event at cursor |
| Shortcut | `SendInput` key chord | `CGEvent` key chord (Cmd↔Ctrl mapping table in config) |
| Open URL / app | `ShellExecuteW` / `CreateProcess` | `NSWorkspace.open` / `openURL` |
| Shell (gated) | `powershell -NoProfile -Command` | `/bin/zsh -lc` |
| Permissions | Runs as user; integrity level note: cannot drive elevated windows from medium IL — document, don't fight UAC | **Hard requirement:** Accessibility (AX + synthetic events) *and* Input Monitoring for `CGEvent`; detect via `AXIsProcessTrusted()` and deep-link to Settings panes. Mic permission prompt via AVFoundation |

**Caching (both OSes):** a background thread refreshes the snapshot on
foreground-app/focus change (poll ~300 ms, cheap: only the element subtree of
the focused window, depth-capped, interactive nodes only). STT finishing
then finds the tree already in RAM — stage 3 costs ~0 ms on the hot path.

**Node identity risk:** element handles can stale between snapshot and click.
Mitigation: re-resolve by (role, name, rect) fingerprint at execute time; if
missing, refresh snapshot and return the fresh tree to the planner as an
observation rather than clicking blind.

## 6. Audio + VAD + STT pipeline

- Capture: `cpal` on a dedicated thread → lock-free ring buffer
  (`rtrb`/`ringbuf`), 16 kHz mono f32 frames.
- VAD: Silero VAD as a small ONNX graph through `ort` (same runtime session
  pool as STT). Config: `min_silence_duration_ms = 120` (not the 500 ms
  default — that's the single biggest latency item in the Python version),
  `threshold ≈ 0.5`, speech-pad 30 ms. Ships an RMS-energy fallback VAD
  (implemented now, `galileo-audio::EnergyVad`) so the pipeline runs before
  the ONNX model is vendored.
- STT: Cohere Transcribe 2 Nano via `ort`, INT8-quantised, streamed in
  ~250 ms chunks while speaking so VAD-end only pays the final-chunk cost.
  `Transcriber` trait = the seam; **flags/risks:** confirm the Nano ONNX
  export + licence at implementation time; if unavailable, fall back to
  `whisper-rs` (whisper.cpp, `small.en` Q5) behind the same trait — the
  orchestrator must not care. GPU/NPU execution providers (`ort` features:
  `directml` on Windows, `coreml` on macOS) with CPU fallback.
- Models are **not** committed to git: first-run downloader fetches pinned
  artefacts (SHA-256 checked) into the app-data dir.

## 7. Brain crate (`galileo-brain`)

- `reqwest` + JSON mode (`response_format: {"type":"json_object"}`),
  `temperature: 0.0`, `max_tokens: 80` (step 0) / higher cap for planner.
- Strict parse: reply → `Action` enum (serde `tag = "tool"`); parse failure
  → one repair re-prompt with the error, then give up loudly (no blind
  retries that burn TPM).
- `MockBrain` (scripted replies) ships in-crate for tests/dev without a key.
- API key: env `GROQ_API_KEY` / OS keyring (`keyring` crate) — never in
  config files or git.

## 8. Safety model

- `shell` tool is **off by default**; enabling requires explicit config +
  a confirmation policy (allowlist of command prefixes, or per-run confirm
  in the UI). Every action is audit-logged (transcript, action, result).
- Destructive UI actions (delete/send/submit-ish roles) flagged in the tree
  compression (`destructive: bool` hint) so the prompt can demand care.
- Mic indicator + push-to-talk mode option; a visible "listening" state.
- macOS: fail closed if Accessibility trust is missing (explain + button to
  Settings), never partially drive the UI.
- Windows: document the UAC integrity caveat; do not request elevation.

## 9. Workspace layout (this repo)

```
Cargo.toml                     # workspace, shared deps, release profile (lto, codegen-units=1)
crates/
  galileo-core/                # types: UiNode/Action/Config, traits (Brain/OsAgent/Transcriber/Vad),
                               #        orchestrator loop, snapshot compression, latency report
  galileo-brain/               # GroqBrain (reqwest) + MockBrain
  galileo-audio/               # EnergyVad (now), SileroVad + cpal behind features
  galileo-stt/                 # StubTranscriber (now), CohereOnnxTranscriber behind `ort-stt`
  galileo-os/                  # OsAgent impls: windows_impl.rs / macos_impl.rs / linux stub (cfg)
  galileo-app/                 # binary: wires traits, CLI (`--demo`), later tray/Tauri shell
docs/PLAN.md                   # this file
.github/workflows/ci.yml       # Linux test + Windows/macOS build matrices
```

App shell decision (Phase 4): **Tauri 2** (Rust backend reuses these crates
verbatim; tiny webview frontend for transcript/confirm UI) vs pure-Rust
`egui` tray app. Default plan: Tauri 2, because the confirm/listening UI is
trivial in web tech and Tauri's bundler handles signing/notarisation hooks.
The daemon core stays UI-agnostic either way.

### Key dependencies

| Crate | Use | Notes |
|---|---|---|
| `tokio`, `async-trait` | async orchestrator + traits | multi-thread runtime, but audio thread is native |
| `serde`, `serde_json` | Action/UI serialisation | `tag="tool"` mirrors the Python JSON exactly |
| `reqwest` (rustls) | Groq REST | connection pooling = saved TLS handshake (~50–100 ms) |
| `cpal` | mic capture | feature-gated; not needed for CI skeleton |
| `ort` | Silero VAD + Cohere ONNX | features: `directml` (Win), `coreml` (Mac) |
| `windows` | Win32 + UIA + SendInput | `cfg(windows)` only |
| `objc2`, `objc2-app-kit`, `core-graphics` / `accessibility-sys` | AX + CGEvent + NSWorkspace | `cfg(macos)` only; choose `accessibility-sys` for raw AX FFI ergonomics |
| `enigo` | portable synthetic input fallback | mapping layer for key codes |
| `keyring`, `tracing` | secret storage, structured logs | latency reports via `tracing` spans |

## 10. Configuration

Env-first, file-second (`config.toml` in app-data):

```toml
fast_model    = "openai/gpt-oss-20b"      # or "llama-3.1-8b-instant"
planner_model = "llama-3.3-70b-versatile" # or "openai/gpt-oss-120b"
vad_silence_ms = 120
max_tokens_fast = 80
max_steps = 5            # planner loop cap
tree_token_budget = 400 # step-0 compressed context cap
enable_shell = false
```

## 11. Milestones

1. **M1 — Core loop (done in skeleton):** traits, orchestrator, compression,
   latency report, `MockBrain`/`StubTranscriber`/in-memory `OsAgent`,
   unit tests. `cargo test` green on Linux.
2. **M2 — Windows:** real UIA snapshot + Invoke/Value/wheel via `windows`
   crate; background cache thread; CI on `windows-latest`. Prove
   click/scroll/type on Notepad/Calculator/Chrome foreground window.
3. **M3 — macOS:** AX snapshot + Press/value/CGEvent; permission detection;
   CI on `macos-latest`. Same acceptance apps.
4. **M4 — Audio:** `cpal` capture → Silero ONNX VAD → Cohere Nano ONNX
   streaming (whisper-rs fallback if export unavailable); model downloader.
5. **M5 — Brain hardening:** live Groq client, token-bucket rate guard,
   backoff, repair re-prompt. Measure against the §3 budget on real hardware.
6. **M6 — Shell app:** Tauri 2 UI (listening state, confirm dialogs, audit
   log), tray icon, push-to-talk hotkey (platform: `RegisterHotKey` /
   Carbon `RegisterEventHotKey`). Code-sign Windows (EV/OV cert) +
   notarise macOS (Developer ID + `notarytool`), auto-update.
7. **M7 — Polish:** latency dashboard from `LatencyReport`, per-app tree
   compression profiles, Linux `OsAgent` (AT-SPI) if demand appears.

## 12. Risks & open questions

- **Cohere Nano ONNX availability/licence** — biggest unknown; trait +
  whisper fallback contain it (§6).
- **Groq model availability/quotas drift** — models are config; pin nothing.
- **UIA/AX tree variance** across apps (Electron, browsers) — compression
  must degrade gracefully; test matrix per popular app.
- **macOS permission friction** — AX trust is per-binary; signed/notarised
  builds behave differently from `cargo run`. Plan onboarding UX early.
- **Element staleness** between cache and click — fingerprint re-resolution (§5).
- Decisions needed from owner: Tauri vs egui shell; push-to-talk vs always-on
  VAD; default `enable_shell`; whether planner confirmations are per-step
  or per-task.

## 13. Testing strategy

- Unit: compression/token budget, action parsing, orchestrator with
  `MockBrain` + fake `OsAgent` (fast path = exactly 1 brain call; delegate
  path switches model; `max_steps` respected; shell gated).
- Contract: `OsAgent` snapshot shape identical on Win/Mac (golden JSON).
- CI: Linux (logic), `windows-latest` + `macos-latest` (compile + smoke).
  UI-driving tests are manual/hardware until a GUI test rig exists — say so
  in the release notes rather than pretending otherwise.

---

## Addendum (2026-12-28): language feasibility, measured

Rust/Go toolchains cannot be installed in the authoring sandbox (egress
allow-list blocks `static.rust-lang.org` / `go.dev`; neither publishes
binaries on the reachable GitHub). The fastest language that can be
compiled, run and tested *there* is **C++ (`g++ -O3`)**, ~19x faster
than Python 3.11 and ~1.9x faster than Node 22 on this pipeline's local
workload (VAD scan + UI-tree rank/compress + JSON parse + diff; medians
0.21 ms / 0.40 ms / 4.07 ms per step). Crucially, local compute is not
the 600 ms bottleneck in any of them — Groq round-trips are — so the
Rust architecture above is unaffected; C++ is the fallback if
development must happen inside that sandbox. Full numbers:
`docs/BENCHMARKS.md`, sources in `bench/`.

---

## Addendum 2 (2026-12-28): C++ chosen as the implementation language

Decision: **C++17** (`cpp/`, Makefile + CMake). Rationale and measurements
in `docs/BENCHMARKS.md`; the architecture above (two-tier brain, UIA/AX
seam, token budgeting, latency budget) is unchanged — only the language
changed, because C++ is the fastest language that compiles and is fully
testable in the authoring sandbox, with identical native FFI surface to
the Rust design. `docs/ULTRAFAST.md` describes the speed/flawlessness
techniques now implemented in the C++ core (rule fast-path, prewarming,
fingerprint re-resolution, verify-after-act, guard ladder) with 59
passing tests. The Rust workspace remains in-tree as the original
skeleton; C++ is the path forward.

---

## Addendum 3 (2026-12-28): rate-limit-proofing

Full catalogue in `docs/RATE_LIMITS.md`. Implemented in the C++ core:
per-tier TPM+RPM token buckets (persistent across runs), daily request
cap, exact-match decision cache (verified actions only), mid-plan rule
re-checks with fired-once guard, per-model ladder fallback
(`LadderBrain` + `GroqBrain` model pinning — quotas are per-model),
Retry-After parsing with capped backoff and wait-vs-abort policy.
Roadmap: learned rules, on-device classifier, delta screens with
id-index, batched actions, circuit breaker, telemetry-fed buckets.
Governing principle: under budget pressure we wait, shed, or ask —
we never lower accuracy to stay fast.

---

## Addendum 4 (2026-12-28): fallback model chains

Implemented: `Config::fastModelChain` / `plannerModelChain` (defaults
`gpt-oss-20b → llama-3.1-8b-instant`, `llama-3.3-70b-versatile →
openai/gpt-oss-120b`), `makeGroqLadder()` factory building one pinned
`GroqBrain` per model, and a sticky `LadderBrain` (last successful model
tried first; `fallbackCount()`/`lastFastIndex()` telemetry). Groq quotas
are per-model, so same-tier fallback multiplies effective quota with no
accuracy change and no waiting. See `docs/RATE_LIMITS.md` §E23.

---

## Addendum 5 (2026-12-28): 2x commands/day bundle

Implemented (135 tests): learned rules with JSON persistence and
fingerprint replay; rule expansion (hit/choose/pick/write verbs, fuzzy
one-typo matching, noun-only clicks, number words, clause composition
re-matched per step); delegate memo; negative-action memo; adaptive
tight-first compression with full-budget escalation on failure; delta
screens (changed nodes + full id index, disabled after any failure);
batched multi-action replies with per-action verification;
escalate-to-planner on failure; tolerant (interactive-fingerprint)
decision-cache keys; telemetry-synced smoothed buckets at 90%
utilisation. See `docs/RATE_LIMITS.md` for the full taxonomy.
