# Never hitting Groq rate limits (and staying fast + accurate)

Companion: `docs/PLAN.md`, `docs/BENCHMARKS.md`, `docs/ULTRAFAST.md`.
Implemented mechanisms live in `cpp/` and are covered by the test suite
(`make -C cpp test`, 90 checks). Items marked *(roadmap)* are designed
but not yet in code.

## 0. The honest guarantee

No client can promise a provider will *never* return 429 (limits and
quotas change without notice). What this design does is make 429s a
non-event by construction: most commands never call Groq at all, the
calls that remain are tiny and paced to a fraction of known limits, and
if a 429 ever does arrive it's absorbed (Retry-After wait or same-tier
model fallback) without the user noticing. Target operating point:
**≤70% of documented per-model limits**, so provider-side drift has
headroom before it can bite.

Groq free-tier limits to design around (verify-current-values at deploy
time; they're per-model): ~30 requests/min, ~6k–15k tokens/min
depending on model, plus daily request caps on some tiers. The enemy is
*bursts* and *fat requests*, not steady use.

## A. Eliminate calls entirely (RPM → 0 for these)

1. **Local rule engine** *(implemented)* — click-by-name (unique match
   only), scroll, type-into, open-URL, copy/paste/cut, select-all, close,
   back, reload, new-tab, undo/redo, press-enter. Zero network, ~0.03 ms.
2. **Rules re-checked every planner step** *(implemented)* — after a
   navigation/macro step, the next action often becomes locally decidable
   (`rules_step` stage). Fired-once guard prevents re-click loops.
3. **Exact decision cache** *(implemented)* — memo of *verified* actions
   keyed by (lowercased command + compressed screen + action history).
   Identical state ⇒ temp-0 model would answer identically anyway, so
   the cache is accuracy-neutral; identical state+command repeats
   (PTT re-presses, retries) cost **0 calls**. Never caches `shell`,
   never skips confirmation or verify-after-act.
4. **Learned rules** *(implemented)* — a brain decision that executes
   and verifies is compiled into a rule keyed by (normalised command,
   app, target-element fingerprint). Replay requires a unique
   fingerprint match in the current snapshot, re-resolves the fresh id,
   and still passes confirmation + verify-after-act. Only task-first
   actions are learned (whole-command semantics); mid-task actions are
   not replayed standalone. Optional JSON persistence across restarts
   (`learnedRulesPath`); FIFO cap `maxLearnedRules`.
5. **On-device intent classifier** *(roadmap)* — a tiny ONNX embedding/
   keyword classifier as tier-0.5 between rules and cloud: handles
   phrasing variants ("hit the blue button") locally. Only *classifies*;
   element resolution stays exact-match based.
6. **User macros/shortcuts** *(roadmap)* — recorded application macros
   invoked by voice phrase, no model involved.

## B. Shrink every remaining call (TPM ↓ 5–10×)

Per-call anatomy, naive vs this design:

| Part | Naive | Here |
|---|---|---|
| UI tree | raw 2,000-node dump ~3,000 tok | ranked top-40, ≤400 tok token budget |
| History | full prior trees/transcripts | action list only (~10–30 tok/action) |
| Output cap | unbounded prose | `max_tokens: 80` fast / 512 planner, JSON mode only |
| System prompt | grows with examples | one static block, always first (prefix-stable) |

7. **Relevance-ranked compression** *(implemented)* — command keywords
   boost matching elements into the visible top-40; labels truncated
   (24 chars), values truncated (20), disabled/offscreen/non-interactive
   dropped, tail-shedding to fit the token budget. Tight-first adaptive
   mode starts at `adaptiveFirstBudget` (220) and escalates to the full
   budget permanently for the run on any execute/verify failure — cheap
   first, full context on demand, accuracy held by verification.
8. **Harder compression under pressure** *(implemented)* — when the TPM
   bucket is tight, re-compress at half budget before even considering a
   call at full size.
9. **Delta screens** *(implemented, accuracy-guarded)* — Groq calls are
   stateless, so eliding the screen entirely would be unsafe (the model
   never saw the ids). Implemented variant: full screen on step 0; later
   steps send changed/new nodes (by fingerprint vs previous snapshot,
   value changes included) + a compact index of *all* interactive
   id/role pairs, so every addressable element stays named. Delta is
   disabled for the rest of the run after any failure (full refresh +
   planner escalation) — the failure path always gets complete context.
10. **Stable prompt prefix** *(implemented by construction)* — identical
    system prompt + format every call maximises any provider-side prefix
    caching and keeps outputs deterministic at temperature 0.

## C. Fewer calls per task (RPM ↓)

11. **Macro tools** *(implemented)* — `open_url`, `shell`, `shortcut`
    replace ~5 micro-clicks (open browser → focus bar → type → Enter)
    with 1 call, ~80% fewer steps and tokens.
12. **Delegate gating + escalate-on-fail** *(implemented)* — fast model
    first; the planner tier is entered on an explicit `delegate`, when
    the delegate memo says this state delegated before (skipping the
    fast call entirely), or automatically after any execute/verify
    failure. Cheap-tier attempts are safe because verification gates
    them; failures escalate instead of being trusted.
13. **Batched independent actions** *(implemented)* — one reply may carry
    an action array (`{"tool":"batch","actions":[...]}` via
    `IBrain::nextActions`); the orchestrator executes them in order with
    per-action confirmation, fingerprint resolution and verification,
    aborting the batch (and replanning) on first failure. Dependent
    steps still belong in the planner loop.
14. **Speculative pre-calls** *(roadmap, default OFF)* — fire only when
    (a) bucket is near-full, (b) screen generation is stable, (c) partial
    transcript is stable; discard if the final transcript differs. Burns
    quota to buy ~180 ms — only worth it when quota is provably idle,
    which is exactly when you don't need it. Listed for completeness.
15. **No polling, no heartbeats** *(implemented)* — one call per decision
    point; the background snapshot refresher is local OS API work, never
    model calls.

## D. Pace traffic so bursts can't form (TPM/RPM/RPD shaping)

16. **Per-tier token buckets** *(implemented, persistent across runs)* —
    separate TPM+RPM buckets for fast vs planner tiers: planner bursts
    cannot starve simple commands, and vice versa. Buckets refill
    smoothly; with capacity set near the per-minute limit a full minute's
    quota can still burst in 1 s, so size capacity to ~10 s of quota
    (config example below) for smoother pacing.
17. **Daily request cap** *(implemented, `requestsPerDay`, UTC rollover)* —
    hard stop before the provider's daily ceiling; 0 = disabled until set
    from your plan's documented RPD.
18. **Safety headroom** *(operational)* — configure buckets at ~70% of
    documented limits; provider drift then shows up as telemetry
    (`lastRemainingTokens()`), not failures.
19. **Priority shedding** *(partially implemented: tier separation)* —
    when budgets tighten, shed in order: speculative/prefetch → planner
    continuations → fast calls (never shed local rules). Degrade to
    rules-only + ask-the-user rather than guessing an action.
20. **Wait-vs-abort policy** *(implemented)* — on 429, honour
    `Retry-After` (parsed from headers *and* error text) or capped
    exponential backoff with jitter (250 ms→2 s); if the required wait
    exceeds `maxRateLimitWaitMs` (default 3 s), abort the run cleanly
    with an explained note instead of hanging the user speech-to-action.
21. **Circuit breaker** *(roadmap)* — after N consecutive 429s, open the
    circuit for ~30 s (rules-only mode), then half-open probe. Prevents
    retry storms turning a blip into a lockout.
22. **Provider telemetry feedback** *(implemented)* — `GroqBrain` parses
    `x-ratelimit-remaining-tokens/requests` per response; the
    orchestrator syncs its buckets to the stricter of (local estimate,
    provider remaining) after every successful call
    (`TokenBucket::syncFromProvider`), so local pacing tracks provider
    state exactly at up to `bucketUtilization` (default 90%) of
    documented limits.

## E. Spread across capacity — legitimately

23. **Per-model ladder** *(implemented)* — quotas are per-model, so
    `LadderBrain` chains same-tier models (e.g. fast:
    `gpt-oss-20b` → `llama-3.1-8b-instant`; planner: `llama-3.3-70b` →
    `gpt-oss-120b`): a 429 on A fails over to B instantly, no wait, same
    speed/quality class. Planner never silently downgrades to fast.
    **Sticky fallback:** the ladder remembers the last model that
    succeeded and tries it first next time — an exhausted model is not
    re-hit (and re-429'd) on every planner step. Fallbacks are metered
    (`fallbackCount()`, `lastFastIndex()`). Build the production chain
    with the factory from `Config` chains (one pinned `GroqBrain` per
    model, each holding its own warm connection):
    ```cpp
    Config cfg;  // fastModelChain / plannerModelChain have sane defaults
    auto brain = makeGroqLadder(apiKey, cfg);   // owning LadderBrain
    auto rep = orch.run(transcript, *brain, os);
    ```
24. **Your own keys/workspaces** *(operational, with a bright line)* —
    if you legitimately hold keys in multiple of *your own* workspaces,
    rotating them multiplies quota. Use only keys you own, respect the
    provider's terms — key rotation must never become impersonation or
    quota evasion against other people's accounts, and each key needs
    its own budget accounting (complexity cost usually isn't worth it
    once A–D are in place).
25. **Local model as relief valve** *(roadmap)* — a small on-device LLM
    (llama.cpp-class) used *only* when cloud buckets are empty and only
    for classification/simple routing, where its accuracy is adequate.
    Complex planning still waits for cloud quota rather than being
    done badly locally.

## F. Cache & reuse everything safe

26. **Screen prompt cache by generation** *(implemented)* — unchanged
    tree ⇒ identical prompt bytes, built once (`prewarm` during speech).
27. **Decision cache** — see A3. TTL/eviction when UI generations churn;
    verification still runs on every execution.
28. **Connection reuse** *(implemented)* — one libcurl handle, TLS kept
    warm; DNS prewarm optional. Saves ~50–100 ms *and* avoids connection
    churn that can look like burst abuse.
29. **Loop/stuck detection** *(implemented)* — a repeating planner action
    aborts instead of burning a call per iteration re-asking the same
    doomed question.

## G. Accuracy guardrails (so frugality never costs correctness)

| Technique | Accuracy risk | Guard |
|---|---|---|
| Rules | wrong element | unique-match only; ties defer to brain |
| Decision cache | stale context | key includes screen+history; confirm+verify still run |
| Compression | needed element cut | keyword ranking; full-budget refresh on verify-fail |
| Ladder fallback | weaker model | same-tier only; planner never falls to fast |
| Budget pressure | rushed guess | degrade to wait/rules/ask — never lower the bar |
| `shell` | destructive | off by default + confirmation, never cached |
| Temp/decoding | nondeterminism | temperature 0, strict JSON schema, 1 repair retry |

Verify-after-act (type read-back, click change-detection, fingerprint
re-resolution) is the backstop for *every* technique above: if a cheap
path produces a wrong action, verification catches it and the run
replans with full context.

## H. Worked example (heavy user, free tier)

200 voice commands/day; 60% rule/cache hits (120 exec, 0 calls);
60 fast-router tasks (60 calls, ~600 tok in / ≤80 out each); 20 complex
tasks × 4 planner steps (80 calls). Total: **140 calls/day** vs ~600
calls and ~3M tokens/day if every step naively shipped full trees — and per-minute, token-bucket
pacing at 70% of limits means peak usage sits far under 6k TPM / 30 RPM
even if all 200 commands arrive in one hour. The implemented bundle
for doubling commands/day from here — learned rules + phrase expansion
(paid share down), batched actions + delegate memo (calls/task down),
tight-first/delta screens (tokens/call down), telemetry-synced buckets
at 90% utilisation (usable quota up) — reaches that 2× in this profile
with every cheap path verify-gated. Note there is deliberately no
background/non-interactive Groq traffic to shift off-peak: every call
is user-driven and interactive-priority, and speculative pre-calls
remain off (see C14). In practice the binding
constraint becomes the daily cap long before per-minute limits — which
is why RPD pacing (D17) matters more than TPM heroics.

## I. Config cheat sheet (`Config` in `types.hpp`)

| Field | Default | Set it to |
|---|---|---|
| `fastTpmPerMinute` / `plannerTpmPerMinute` | 6000 | ~70% of your model's documented TPM |
| `fastRequestsPerMinute` / `plannerRequestsPerMinute` | 30 | ~70% of documented RPM |
| `requestsPerDay` | 0 (off) | your plan's RPD × 0.9 |
| `maxRateLimitWaitMs` | 3000 | longest acceptable stall before aborting |
| `treeTokenBudget` / `maxNodes` | 400 / 40 | smaller (250/25) on tight tiers |
| `maxTokensFast` / `maxTokensPlanner` | 48 / 512 | keep tiny; JSON actions need little |
| `adaptiveFirstBudget` | 220 | tight-first screen budget; escalates to `treeTokenBudget` on failure |
| `bucketUtilization` / `bucketSmoothWindowSec` | 0.9 / 60 | fraction of documented limits to self-impose; smoothing window |
| `learnedRulesPath` / `maxLearnedRules` | "" (RAM) / 512 | persist learned rules as JSON; FIFO cap |
| `useDecisionCache` / `useRuleEngine` | true | leave on |
| `fastModelChain` | gpt-oss-20b → llama-3.1-8b-instant | ordered same-tier fallbacks (per-model quotas) |
| `plannerModelChain` | llama-3.3-70b → gpt-oss-120b | ordered planner fallbacks; never mixes tiers |

## J. Deliberately not doing

- Retry storms / hammering through 429s (worsens lockouts; also rude)
- Shipping giant context "just in case" (the original TPM killer)
- Downgrading complex tasks to the fast model under budget pressure
- Caching shell or unconfirmed destructive actions
- Speculative calls by default (quota burn for marginal latency)
- Anything resembling quota evasion across accounts that aren't yours
