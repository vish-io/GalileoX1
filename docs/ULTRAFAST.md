# Ultra-fast + flawless: how the C++ agent achieves it

Implementation: `cpp/` (C++17, builds with `make -C cpp test && make -C cpp demo`,
59 tests, zero warnings under `-Wall -Wextra`). Companion: `docs/PLAN.md`
(architecture), `docs/BENCHMARKS.md` (language measurements).

The honest framing first: **speed** is an engineering property we can
measure locally today. **"Flawless"** for complex tasks is an asymptote —
what engineering can do is make every failure mode *detected, contained
and recoverable* instead of silent. Both are built in below, with the
remaining platform milestones (real UIA/AX, ONNX STT, live Groq) clearly
marked — nothing in the sandbox numbers pretends the network or a real
desktop was involved.

## Speed: where the milliseconds actually go

After you stop speaking, measured locally (mock brain/OS, sandbox):

| Path | Local cost | Production adds |
|---|---|---|
| Rule fast-path (`click submit`, `scroll down 5`, `type X into email`, `open <url>`, copy/paste…) | **~0.03 ms total, 0 brain calls** | STT final chunk only |
| Brain fast-path (1 LLM call) | ~0.01–0.08 ms local stages | Groq ~150–220 ms |
| Planner step (each) | ~0.01 ms local stages | Groq ~150–250 ms/step |

Techniques, each mapped to code:

1. **Zero-LLM rule engine first** (`rule_engine.cpp`). Trivial unambiguous
   commands never touch the network. Conservative matching: unique best
   element only; any tie/no-match defers to the brain. This is the
   biggest single win — it deletes the largest latency term entirely
   for the most common commands.
2. **Prewarm while you speak** (`Compressor::prewarm`). Streaming partial
   transcripts build the ranked/compressed screen prompt *during* speech;
   cache key = (snapshot generation, keyword set, budget) with stopword
   filtering, so the final transcript usually hits it (`screen_cached`
   stage, ~0.001 ms vs a rebuild).
3. **Background snapshot cache** (`IOsAgent` + `MemoryOsAgent::setSnapshot`
   stands in for the refresher thread). The UIA/AX walk — the expensive
   part (30–250 ms) — happens off the hot path; speech-end finds the tree
   already in RAM. Generation counter makes change checks O(1).
4. **Token-budgeted compression with caching** (`compressor.cpp`):
   interactive-only, keyword-ranked (command words boost relevant
   elements into the top-40), truncated labels, hard token cap with
   tail-shedding. Reused scratch buffers; no per-step realloc churn.
5. **Persistent everything**: one daemon process, one reused libcurl
   handle for Groq (`groq_brain.cpp`, TLS kept warm, ~50–100 ms saved per
   call vs fresh connections), lock-free SPSC ring buffer for audio
   (`audio.hpp`) so capture never blocks the pipeline.
6. **Deadline-aware planning**: optional `deadlineMs` checked between
   steps — a runaway planner aborts cleanly instead of spinning.

## Flawless complex handling: the guard ladder

Every planner step passes these gates in `orchestrator.cpp` order:

1. **Schema validation** — replies parse into a strict `Action` enum;
   malformed JSON gets exactly one repair retry with the error fed back,
   then aborts loudly. Unknown tools never execute.
2. **Token-bucket pre-check** — estimated request tokens must fit the
   local TPM budget; if not, context is compressed harder once, then the
   run aborts *before* burning quota on a doomed request.
3. **Confirmation policy** — destructive elements (Delete/Pay/…) and all
   shell commands require explicit `confirm` approval; shell is off by
   default regardless (`enableShell=false`).
4. **Stale-id fingerprint re-resolution** — elements are referenced by
   (role, name, geometry) fingerprint. If the tree changed between
   screen-build and execution, the id is re-resolved in the fresh tree;
   if the element is gone or ambiguous, the step replans instead of
   clicking blind. (Demo scenario 4: id renumbered 5→9 mid-task, clicked
   correctly.)
5. **Verify-after-act** — `type` reads the field value back by
   fingerprint; `click` requires an observable change (generation, app,
   window, or element gone). Verification failure replans on a fresh
   tree rather than reporting false success. (Tested with an OS stub
   that lies about writing.)
6. **Loop detection** — repeated identical actions abort the run;
   `maxSteps` caps total planner iterations; deadline caps wall time.
7. **Graceful degradation ladder** — rules → fast model → planner model →
   confirmation → abort with notes. Every run returns an audit trail:
   actions, per-stage timings, and human-readable notes for each guard
   decision. Failures are explained, never silent.

## What "superspeed complex tasks" really means (no marketing)

A complex task ("find the invoice PDF, extract the total, email Rahul")
is N planner steps; each step's floor is one Groq round-trip
(~150–250 ms) — **no language or trick removes that**. What this design
does is ensure the local cost per step is ~0.1% of the step time, macro
tools (`open_url`, `shell`) collapse 5 micro-clicks into 1 step, and
prewarming overlaps all local work with speech and network waits. Inside
600 ms end-to-end you get: rule actions instantly, or one fast-model
action, or fast+first planner step. Multi-step tasks complete in
~200 ms × steps, reliably, instead of fast-and-wrong.

## Verified vs pending

- **Verified here (59 tests + demo):** JSON/action parsing, compression
  budgets & caching, rule engine incl. ambiguity deferral, delegate →
  planner flow, stale-id recovery, destructive/shell confirmation,
  malformed-JSON repair, loop detection, token-bucket and deadline
  aborts, verify-after-act failure, VAD, ring buffer, prewarm hits.
- **Pending milestones (PLAN §11):** M2 Windows UIA/SendInput, M3 macOS
  AX/CGEvent (stubs in `cpp/src/windows_os.cpp` / `macos_os.cpp` fail
  loudly until then), M4 cpal + Silero/Cohere ONNX, M5 live Groq on
  machines with libcurl (code complete behind `GALILEO_HAVE_CURL`), M6
  tray/Tauri shell + signing/notarisation.
- **Found by testing, worth knowing:** an early fingerprint hash named
  its accumulator `h`, shadowing the node-height member and XOR-cancelling
  the hash to a constant — every element "matched" every other. Caught by
  the stale-id test. This is exactly the class of bug the guard ladder
  exists to survive in production too.
