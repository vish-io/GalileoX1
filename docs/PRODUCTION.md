# Production readiness — honest status

**Verdict: not production-ready as an end-to-end voice agent yet.**
The setup experience and the agent core are production-grade and
tested; the platform edges (actually driving Windows/macOS, capturing
the microphone, running speech-to-text) are milestone work still
ahead. Consistent with the project principle, unfinished platform
pieces **fail loudly with actionable messages instead of pretending
to work**.

| Area | Windows | macOS | Linux (dev) |
|---|---|---|---|
| 3-step setup wizard | ✅ `GalileoX1.exe` (embedded web UI, one source) | ✅ `GalileoX1` — same source, CI-built artifact | ✅ same source |
| Model discovery / adopt / download | ✅ WinHTTP transport | ✅ libcurl builds; local adopt always works | ✅ local adopt; curl with dev libs |
| Groq key store + live test | ✅ WinHTTP `GET /models` | ✅ libcurl path | ✅ libcurl path |
| Agent core: rules, planner ladder, rate-limit architecture, verify-after-act | ✅ shared C++ core | ✅ shared | ✅ shared (168 tests) |
| Desktop driving (click/type/scroll) | ❌ stub throws — M2 (UIA) pending | ❌ stub throws — M3 (Accessibility API) pending | in-memory test double only |
| Microphone capture | ❌ EnergyVad exists; WASAPI capture pending (M4) | ❌ CoreAudio pending (M4) | — |
| Speech-to-text inference | ❌ model downloads + verifies; ONNX inference not wired (M4) | ❌ same | ❌ same |
| Signing / installer / updates | ❌ unsigned — SmartScreen warning | ❌ unnotarized — Gatekeeper warning | n/a |

## What "complete" means next, in order

1. **M4 — ears:** WASAPI/CoreAudio capture at 16 kHz mono → Silero VAD
   → Cohere Transcribe 2 Nano via ONNX Runtime (the download/discovery
   plumbing in setup already delivers and verifies this exact model).
2. **M2 — Windows hands:** UIA tree walk + Invoke/SetValue/SendInput
   behind the existing `IOsAgent` interface (the Linux `MemoryOsAgent`
   proves the contract today).
3. **M3 — macOS hands:** Accessibility API element tree + actions
   behind the same interface; microphone/speech permissions flows.
4. **M6 — shipping:** code signing (Windows) + notarization (macOS),
   installer, auto-update; then real-device latency/accuracy soak.

Until M2–M4 land, GalileoX1 is a rigorously tested agent *core* with a
polished cross-platform setup — not yet an app that can hear you or
click your real desktop. The demo (`Run built-in demo` in the wizard,
or `galileo-demo`) exercises the core against an in-memory desktop.
