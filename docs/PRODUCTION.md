# Production readiness — honest status

**Verdict: feature-complete implementation of the whole loop**
(setup → hear → transcribe → plan → act), **pending real-hardware
verification and code signing**. Every milestone that can be built
and tested in this sandbox is done and verified; the remaining gaps
are things no sandbox can fabricate: a physical Windows/macOS
machine with a microphone, and signing certificates. Unfinished
edges still **fail loudly with actionable messages** instead of
pretending to work.

| Area | Windows | macOS | Linux (dev) |
|---|---|---|---|
| 3-step setup wizard | ✅ `GalileoX1.exe` (embedded web UI, one source) | ✅ same source, CI-built artifact | ✅ same source |
| Model discovery / adopt / download | ✅ WinHTTP transport | ✅ libcurl builds; local adopt always works | ✅ local adopt; curl with dev libs |
| Groq key store + live test | ✅ WinHTTP `GET /models` | ✅ libcurl path | ✅ libcurl path |
| Brain → Groq planning calls | ✅ WinHTTP POST transport (compile-verified¹) | ✅ libcurl path | ✅ libcurl path |
| Agent core: rules, planner ladder, rate limits, verify-after-act | ✅ shared C++ core | ✅ shared | ✅ shared (169 checks; 171 with ONNX graph test) |
| Desktop driving (click/type/scroll/shortcut) | ✅ real UIA + SendInput agent (`windows_os.cpp`, compile+PE verified¹) | ✅ real Accessibility/CGEvent agent (`macos_os.cpp`, CI-compile pending²) | in-memory test double only |
| Microphone capture (16 kHz) | ✅ WASAPI via miniaudio (compile-verified¹) | ✅ CoreAudio via miniaudio (CI²) | ✅ ALSA — loud no-device/silence failure verified |
| Speech-to-text (Cohere Nano ONNX) | ✅ runtime-loaded ONNX Runtime; genuine `onnxruntime.dll` **embedded in the single exe**, extracted on first use (mechanism runtime-verified on Linux¹) | ✅ runtime-loaded; CI embeds `libonnxruntime.dylib`² | ✅ runtime-verified incl. overlay extraction |
| Voice loop in app (`Listen & act`) | ✅ capture→VAD→STT→orchestrate→act wiring (E2E-tested headless) | ✅ same source | ✅ same source |
| Signing / installer / updates | ❌ unsigned — SmartScreen warning | ❌ unnotarized — Gatekeeper warning; Accessibility permission prompt | n/a |

¹ **Compile-verified, runtime-unverified:** the sandbox has no
Windows host (and no Wine), no macOS SDK, no microphone, and
egress only to package registries — so the Windows exe is verified
by cross-compilation + PE inspection (GUI subsystem, imports only
system DLLs, embedded-runtime footer checked), and the
load/extract/infer mechanism is runtime-verified on Linux with the
identical code path. First run on a real Windows PC is the runtime
test; failures there surface as specific error text in the wizard's
status area, not silent wrongdoing.

² **CI-defined, first-run pending:** the macOS build (including the
AX agent and dylib embedding) is produced by GitHub Actions
(`GalileoX1-macos` artifact) and has not yet had its first green run
observed from this sandbox.

## What remains for true production, in order

1. **Real-hardware soak:** run the Windows exe on a real PC and the
   macOS build on a real Mac; fix whatever UIA/AX/mic behaviour
   surfaces; measure end-to-end latency with a real microphone.
2. **M6 — shipping:** code signing (Windows) + notarization (macOS)
   with the owner's certificates, installer, auto-update. (Needs
   the project owner's certs/accounts — cannot be fabricated.)
3. **Silero VAD:** swap the energy VAD for the Silero ONNX VAD
   behind the same `pushFrame` surface (M4 follow-up; energy VAD
   ships and works today).
4. **App polish:** persistent orchestrator instance in the
   app (rate-limit buckets currently reset per command), per-app
   learned-rule scoping already supported by the core.
