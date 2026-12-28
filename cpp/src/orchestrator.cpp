#include "galileo/orchestrator.hpp"
#include "galileo/json.hpp"
#include "galileo/rule_engine.hpp"
#include "galileo/token_bucket.hpp"
#include <algorithm>
#include <chrono>
#include <cstdio>
#include <thread>
#include <unordered_set>

namespace galileo {
namespace {

using Clock = std::chrono::steady_clock;

double msSince(Clock::time_point t) {
    return std::chrono::duration<double, std::milli>(Clock::now() - t).count();
}
int64_t nowMs() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               Clock::now().time_since_epoch())
        .count();
}

uint64_t fnvMix(uint64_t h, unsigned char c) {
    h ^= c;
    h *= 1099511628211ull;
    return h;
}

}  // namespace

Orchestrator::Orchestrator(Config cfg) : cfg_(std::move(cfg)) {
    learned_.setMaxEntries(cfg_.maxLearnedRules);
    if (!cfg_.learnedRulesPath.empty()) {
        learned_.setPath(cfg_.learnedRulesPath);
        learned_.load(cfg_.learnedRulesPath);  // missing/corrupt -> start empty
    }
}

ExecResult Orchestrator::execute(IOsAgent& os, const Action& a) {
    switch (a.type) {
        case ActionType::Click: return os.click(a.id);
        case ActionType::Type: return os.typeInto(a.id, a.text);
        case ActionType::Scroll: return os.scroll(a.dir, a.amount);
        case ActionType::Shortcut: return os.shortcut(a.keys);
        case ActionType::OpenUrl: return os.openUrl(a.url);
        case ActionType::Shell: return os.shell(a.cmd);
        case ActionType::Delegate:
        case ActionType::Done: return ExecResult::success();
    }
    return ExecResult::fail("unhandled action type");
}

bool Orchestrator::verifyEffect(IOsAgent& os, const Action& a,
                                const UiSnapshot& before) {
    // Type: read the value back by fingerprint — catches wrong-field fills.
    if (a.type == ActionType::Type) {
        const UiNode* target = before.findById(a.id);
        if (!target) return false;
        uint64_t fp = target->fingerprint();
        UiSnapshot after = os.snapshot();
        const UiNode* now = after.findByFingerprint(fp);
        return now && now->value == a.text;
    }
    // Click: something must have changed (tree, app, window, or the element
    // itself is gone — e.g. navigation). No-change suspicious -> replan.
    if (a.type == ActionType::Click) {
        const UiNode* target = before.findById(a.id);
        UiSnapshot after = os.snapshot();
        if (after.generation != before.generation) return true;
        if (after.app != before.app || after.windowTitle != before.windowTitle)
            return true;
        return target && !after.findByFingerprint(target->fingerprint());
    }
    // Scroll/shortcut/open/shell/done: OS success is the contract here
    // (content verification is the planner's next observation).
    return true;
}

bool Orchestrator::consumeDailyBudget(RunReport& rep) {
    if (cfg_.requestsPerDay <= 0) return true;
    int64_t day = nowMs() / 86400000LL;  // UTC day index
    if (day != dailyDay_) {
        dailyDay_ = day;
        dailyUsed_ = 0;
    }
    if (dailyUsed_ >= cfg_.requestsPerDay) {
        rep.notes.push_back(
            "daily request budget exhausted (RPD); aborting before brain call");
        return false;
    }
    dailyUsed_++;
    return true;
}

std::string Orchestrator::screenStateHash(const UiSnapshot& snap) const {
    // Order-free hash over interactive elements (role|name|value|fp).
    // Non-interactive churn (clocks, badges, caret text) doesn't bust
    // caches/memos; relevant state changes do.
    std::vector<const UiNode*> inter;
    for (auto& n : snap.nodes)
        if (n.enabled && !n.offscreen && isInteractiveRole(n.role))
            inter.push_back(&n);
    std::sort(inter.begin(), inter.end(),
              [](const UiNode* a, const UiNode* b) {
                  return a->fingerprint() < b->fingerprint();
              });
    uint64_t h = 1469598103934665603ull;
    for (const UiNode* n : inter) {
        for (unsigned char c : n->role) h = fnvMix(h, c);
        h = fnvMix(h, 0xfe);
        for (unsigned char c : toLowerCopy(n->name)) h = fnvMix(h, c);
        h = fnvMix(h, 0xfd);
        for (unsigned char c : n->value) h = fnvMix(h, c);
        uint64_t fp = n->fingerprint();
        for (int s = 0; s < 64; s += 8) h = fnvMix(h, (unsigned char)(fp >> s));
        h = fnvMix(h, 0xfc);
    }
    char buf[32];
    std::snprintf(buf, sizeof(buf), "%016llx", (unsigned long long)h);
    return buf;
}

std::string Orchestrator::decisionKey(const std::string& transcript,
                                      const UiSnapshot& snap,
                                      const std::vector<Action>& history) const {
    uint64_t h = 1469598103934665603ull;
    for (unsigned char c : toLowerCopy(transcript)) h = fnvMix(h, c);
    h = fnvMix(h, 0xff);
    for (unsigned char c : screenStateHash(snap)) h = fnvMix(h, c);
    h = fnvMix(h, 0xfe);
    for (const Action& a : history)
        for (unsigned char c : actionToJson(a)) h = fnvMix(h, c);
    char buf[32];
    std::snprintf(buf, sizeof(buf), "%016llx", (unsigned long long)h);
    return buf;
}

std::string Orchestrator::stateKey(const std::string& transcript,
                                   const UiSnapshot& snap) const {
    uint64_t h = 1469598103934665603ull;
    for (unsigned char c : toLowerCopy(transcript)) h = fnvMix(h, c);
    h = fnvMix(h, 0xff);
    for (unsigned char c : screenStateHash(snap)) h = fnvMix(h, c);
    char buf[32];
    std::snprintf(buf, sizeof(buf), "%016llx", (unsigned long long)h);
    return buf;
}

RunReport Orchestrator::run(const std::string& transcript, IBrain& brain,
                            IOsAgent& os, const ConfirmFn& confirm) {
    RunReport rep;
    rep.transcript = transcript;
    auto tStart = Clock::now();

    auto needsConfirm = [](const Action& a, const UiSnapshot& snap) {
        if (a.type == ActionType::Shell) return true;
        if (a.type == ActionType::Click || a.type == ActionType::Type) {
            const UiNode* n = snap.findById(a.id);
            return n && n->destructive;
        }
        return false;
    };
    auto blocked = [&](const Action& a, const UiSnapshot& snap) {
        return needsConfirm(a, snap) && !(confirm && confirm(a));
    };
    auto sleepFor = [&](uint64_t ms) {
        if (sleeper_) sleeper_(ms);
        else std::this_thread::sleep_for(std::chrono::milliseconds(ms));
    };
    // Execute with timing; verify separately so callers can distinguish
    // transport failure from verification failure in their notes.
    auto execTimed = [&](IOsAgent& os_, const Action& a) {
        auto te = Clock::now();
        ExecResult er = execute(os_, a);
        rep.timings.push_back({"os_execute", msSince(te)});
        return er;
    };
    // Returns true on executed+verified; failWhy = OS error or "verify".
    auto tryExecute = [&](IOsAgent& os_, const Action& a,
                          const UiSnapshot& before, std::string& failWhy) {
        ExecResult er = execTimed(os_, a);
        if (!er.ok) { failWhy = er.error; return false; }
        if (!verifyEffect(os_, a, before)) { failWhy = "verify"; return false; }
        return true;
    };

    RuleEngine engine;
    UiSnapshot snap = os.snapshot();  // background cache in production
    std::vector<Action> history;      // actions already applied this run

    // ---- Stage 0a: local rules (single statement or clause composition) ----
    if (cfg_.useRuleEngine) {
        auto tRules = Clock::now();
        std::vector<std::string> clauses = RuleEngine::splitClauses(transcript);
        if (clauses.size() > 1) {
            bool all = true;
            for (auto& clause : clauses) {
                UiSnapshot cur = os.snapshot();
                // learn+verify per clause against the fresh snapshot
                auto rr = engine.trySingle(clause, cur);
                if (!rr.matched) { all = false; break; }
                if (blocked(rr.action, cur)) {
                    rep.timings.push_back({"rules", msSince(tRules)});
                    rep.declined = true;
                    rep.actions = history;
                    rep.actions.push_back(rr.action);
                    rep.notes.push_back("clause rule declined by confirmation");
                    rep.timings.push_back({"total", msSince(tStart)});
                    return rep;
                }
                std::string why;
                if (!tryExecute(os, rr.action, cur, why)) { all = false; break; }
                history.push_back(rr.action);
            }
            rep.timings.push_back({"rules", msSince(tRules)});
            if (all) {
                rep.completed = true;
                rep.steps = 1;
                rep.actions = history;
                rep.notes.push_back("local rule composition (clauses)");
                rep.timings.push_back({"total", msSince(tStart)});
                return rep;
            }
            rep.notes.push_back("clause composition incomplete; falling through to brain");
            snap = os.snapshot();
        } else {
            auto rr = engine.trySingle(transcript, snap);
            rep.timings.push_back({"rules", msSince(tRules)});
            if (rr.matched) {
                const Action& a = rr.action;
                if (a.type == ActionType::Shell && !cfg_.enableShell) {
                    rep.notes.push_back("rule produced shell but enableShell=false; falling through");
                } else if (blocked(a, snap)) {
                    rep.declined = true;
                    rep.actions = history;
                    rep.actions.push_back(a);
                    rep.notes.push_back("rule action declined by confirmation policy: " + rr.why);
                    rep.timings.push_back({"total", msSince(tStart)});
                    return rep;
                } else {
                    std::string why;
                    if (tryExecute(os, a, snap, why)) {
                        rep.completed = true;
                        rep.steps = 1;
                        rep.actions = history;
                        rep.actions.push_back(a);
                        rep.notes.push_back("local rule: " + rr.why);
                        rep.timings.push_back({"total", msSince(tStart)});
                        return rep;
                    }
                    rep.notes.push_back(std::string("rule path failed (") + why +
                                        "); falling through to brain");
                }
            }
        }
    }

    // ---- Stage 0b: learned rules (verified brain decisions, replayed) ----
    if (cfg_.useLearnedRules) {
        auto tLearn = Clock::now();
        UiSnapshot cur = os.snapshot();
        if (auto la = learned_.tryMatch(transcript, cur)) {
            rep.timings.push_back({"learned_rules", msSince(tLearn)});
            if (blocked(*la, cur)) {
                rep.declined = true;
                rep.actions = history;
                rep.actions.push_back(*la);
                rep.notes.push_back("learned rule declined by confirmation policy");
                rep.timings.push_back({"total", msSince(tStart)});
                return rep;
            }
            std::string why;
            if (tryExecute(os, *la, cur, why)) {
                rep.completed = true;
                rep.steps = 1;
                rep.actions = history;
                rep.actions.push_back(*la);
                rep.notes.push_back("learned rule replay (verified previously)");
                rep.timings.push_back({"total", msSince(tStart)});
                return rep;
            }
            rep.notes.push_back(std::string("learned rule failed (") + why +
                                "); falling through to brain");
            snap = cur;
        }
    }

    // ---- Rate-limit buckets (persistent, smoothed, per-tier) ----
    if (!bucketsInit_) {
        auto mk = [&](double perMin) {
            if (perMin <= 0) return TokenBucket(1e12, 1e9, nowMs());  // unlimited
            double eff = perMin * cfg_.bucketUtilization;
            double cap = eff * (cfg_.bucketSmoothWindowSec / 60.0);
            if (cap < 1 && eff >= 1) cap = 1;
            return TokenBucket(cap, eff, nowMs());
        };
        fastTpm_ = mk(cfg_.fastTpmPerMinute);
        plannerTpm_ = mk(cfg_.plannerTpmPerMinute);
        fastRpm_ = mk(cfg_.fastRequestsPerMinute);
        plannerRpm_ = mk(cfg_.plannerRequestsPerMinute);
        bucketsInit_ = true;
    }

    // ---- Stages 1..N: fast brain -> (delegate) -> planner loop ----
    bool planner = false;
    std::unordered_set<std::string> seen;
    std::unordered_set<std::string> ruleFired, learnedFired;
    int repeatSightings = 0;
    size_t curBudget = cfg_.useAdaptiveCompression
                           ? std::min(cfg_.treeTokenBudget, cfg_.adaptiveFirstBudget)
                           : cfg_.treeTokenBudget;
    bool escalatedFull = !cfg_.useAdaptiveCompression;
    std::optional<UiSnapshot> prevSnap;

    for (int step = 0; step < cfg_.maxSteps; step++) {
        if (cfg_.deadlineMs && step > 0 && msSince(tStart) > (double)cfg_.deadlineMs) {
            rep.notes.push_back("deadline exceeded; aborting between steps");
            break;
        }
        if (step > 0) snap = os.snapshot();
        rep.steps = step + 1;

        // Mid-plan local decisions on the fresh observation: hand rules,
        // then learned rules. Each fires at most once per run, and never
        // re-executes an action already done this run.
        auto alreadyExecuted = [&](const Action& a) {
            std::string sig = actionToJson(a);
            for (auto& h : history) if (actionToJson(h) == sig) return true;
            return false;
        };
        if (step > 0) {
            bool didLocal = false;
            if (cfg_.useRuleEngine) {
                auto tr = Clock::now();
                auto rr = engine.trySingle(transcript, snap);
                rep.timings.push_back({"rules_step", msSince(tr)});
                if (rr.matched && alreadyExecuted(rr.action)) {
                    rep.notes.push_back("mid-plan rule already executed this run; using brain");
                } else if (rr.matched &&
                    ruleFired.count(actionToJson(rr.action))) {
                    rep.notes.push_back("mid-plan rule already fired this run; using brain");
                } else if (rr.matched && rr.action.type != ActionType::Shell &&
                           !blocked(rr.action, snap)) {
                    ruleFired.insert(actionToJson(rr.action));
                    std::string why;
                    if (tryExecute(os, rr.action, snap, why)) {
                        history.push_back(rr.action);
                        rep.actions.push_back(rr.action);
                        rep.notes.push_back("mid-plan local rule: " + rr.why);
                        didLocal = true;
                    } else {
                        rep.notes.push_back("mid-plan rule failed (" + why + "); using brain");
                    }
                }
            }
            if (!didLocal && cfg_.useLearnedRules) {
                auto tl = Clock::now();
                if (auto la = learned_.tryMatch(transcript, snap)) {
                    rep.timings.push_back({"learned_rules", msSince(tl)});
                    std::string sig = actionToJson(*la);
                    if (alreadyExecuted(*la)) {
                        rep.notes.push_back("mid-plan learned rule already executed this run; using brain");
                    } else if (learnedFired.count(sig)) {
                        rep.notes.push_back("mid-plan learned rule already fired; using brain");
                    } else if (!blocked(*la, snap)) {
                        learnedFired.insert(sig);
                        std::string why;
                        if (tryExecute(os, *la, snap, why)) {
                            history.push_back(*la);
                            rep.actions.push_back(*la);
                            rep.notes.push_back("mid-plan learned rule replay");
                            didLocal = true;
                        } else {
                            rep.notes.push_back("mid-plan learned rule failed (" + why + "); using brain");
                        }
                    }
                }
            }
            if (didLocal) {
                prevSnap = snap;
                continue;
            }
        }

        // Screen context: delta after step 0 (unless escalated to full),
        // else compressed full screen at the current adaptive budget.
        auto tc = Clock::now();
        Compressor::Result screen;
        bool usedDelta = false;
        if (step > 0 && cfg_.useDeltaScreens && !escalatedFull && prevSnap) {
            screen = compressor_.compressDelta(snap, *prevSnap, transcript,
                                                curBudget, cfg_.maxNodes);
            usedDelta = true;
            rep.timings.push_back({"screen_delta", msSince(tc)});
        } else {
            screen = compressor_.compress(snap, transcript, curBudget, cfg_.maxNodes);
            rep.timings.push_back(
                {screen.cacheHit ? "screen_cached" : "screen_compress", msSince(tc)});
        }
        const std::string sKey = stateKey(transcript, snap);

        // Decision cache (exact command + tolerant screen + history).
        Action cachedAction;
        bool fromCache = false;
        std::string cacheKey;
        std::vector<Action> batch;
        if (cfg_.useDecisionCache) {
            cacheKey = decisionKey(transcript, snap, history);
            auto it = decisionCache_.find(cacheKey);
            if (it != decisionCache_.end()) {
                cachedAction = it->second;
                batch = {cachedAction};
                fromCache = true;
                rep.timings.push_back({"decision_cache", 0.0});
                rep.notes.push_back(
                    "decision cache hit (exact command+screen+history); "
                    "no brain call, no quota spent");
            }
        }

        // Delegate memo: this state routed to the planner before -> skip
        // paying for a fast-tier call that will only say "delegate".
        if (!fromCache && cfg_.useDelegateMemo && !planner && history.empty() &&
            delegateMemo_.count(sKey)) {
            planner = true;
            rep.notes.push_back("delegate memo hit; skipping fast tier");
        }

        bool stopRun = false;
        TokenBucket* tpmB = planner ? &plannerTpm_ : &fastTpm_;
        TokenBucket* rpmB = planner ? &plannerRpm_ : &fastRpm_;
        if (!fromCache) {
            if (rpmB->available(nowMs()) < 1) {
                rep.notes.push_back("RPM bucket exhausted; aborting before a doomed request");
                stopRun = true;
            } else {
                double estTokens =
                    (double)(estimateTokens(transcript) + screen.tokens + 200);
                if (!tpmB->tryAcquire(estTokens, nowMs())) {
                    // Shed context once before giving up — cheaper than a 429.
                    auto smaller = compressor_.compress(
                        snap, transcript, curBudget / 2, cfg_.maxNodes / 2);
                    estTokens =
                        (double)(estimateTokens(transcript) + smaller.tokens + 200);
                    if (!tpmB->tryAcquire(estTokens, nowMs())) {
                        rep.notes.push_back(
                            "token bucket exhausted; aborting before burning TPM budget");
                        stopRun = true;
                    } else {
                        screen = smaller;
                        usedDelta = false;
                        rep.notes.push_back("context compressed harder to fit token bucket");
                    }
                }
                if (!stopRun && !rpmB->tryAcquire(1, nowMs())) {
                    rep.notes.push_back("RPM bucket exhausted; aborting before a doomed request");
                    stopRun = true;
                }
            }
        }

        if (!fromCache && !stopRun) {
            BrainRequest req;
            req.command = transcript;
            req.screen = screen.prompt;
            req.history = history;
            req.usePlanner = planner;
            req.maxTokens = planner ? cfg_.maxTokensPlanner : cfg_.maxTokensFast;

            bool got = false;
            for (int attempt = 0; attempt <= cfg_.maxRepairs; attempt++) {
                if (!consumeDailyBudget(rep)) { stopRun = true; break; }
                auto tb = Clock::now();
                rep.brainCalls++;
                try {
                    batch = brain.nextActions(req);
                    got = true;
                } catch (const std::exception& e) {
                    req.repairNote = e.what();
                    rep.notes.push_back(std::string("brain attempt failed: ") + e.what() +
                                        (attempt < cfg_.maxRepairs ? " (repairing)" : ""));
                    // Rate-limit aware wait: honour Retry-After, else capped
                    // backoff. Longer than the configured max wait -> abort
                    // cleanly instead of hanging the user.
                    if (attempt < cfg_.maxRepairs && looksLikeRateLimit(e.what())) {
                        long ra = parseRetryAfterSec(e.what());
                        uint64_t wait = rateLimitBackoffMs(attempt, ra);
                        if (wait > cfg_.maxRateLimitWaitMs) {
                            rep.notes.push_back(
                                "rate limited; required wait exceeds "
                                "maxRateLimitWaitMs; aborting");
                        } else {
                            rep.notes.push_back("rate limited; waiting " +
                                                std::to_string(wait) + "ms");
                            sleepFor(wait);
                        }
                    }
                }
                rep.timings.push_back({planner ? "brain_planner" : "brain_fast",
                                       msSince(tb)});
                if (got) break;
            }
            if (!got) stopRun = true;
            if (got) {
                // Provider-accurate pacing: sync buckets to reported quota.
                long remT = brain.telemetryRemainingTokens();
                if (remT >= 0) tpmB->syncFromProvider((double)remT, nowMs());
                long remR = brain.telemetryRemainingRequests();
                if (remR >= 0) rpmB->syncFromProvider((double)remR, nowMs());
                if (batch.empty()) {
                    rep.notes.push_back("brain returned no actions; aborting run");
                    stopRun = true;
                }
            }
        }
        if (stopRun) break;
        (void)usedDelta;

        // ---- execute the batch (usually 1 action; chatty-independent
        // ---- actions ride together, verified one by one) ----
        bool abortAll = false;
        for (size_t bi = 0; bi < batch.size() && !abortAll; bi++) {
            Action action = batch[bi];
            const std::string aJson = actionToJson(action);

            if (action.type == ActionType::Delegate) {
                if (cfg_.useDelegateMemo) delegateMemo_.insert(sKey);
                planner = true;
                rep.plannerUsed = true;
                history.push_back(action);
                break;  // rest of batch superseded by planner replan
            }

            // Negative memo: this exact action already failed in this
            // exact state — don't pay to execute (or replan) it again.
            if (cfg_.useNegativeMemo && !fromCache) {
                auto nit = negativeMemo_.find(sKey);
                if (nit != negativeMemo_.end() && nit->second == aJson) {
                    rep.notes.push_back(
                        "negative memo: same action failed in identical state; skipping");
                    history.push_back(action);
                    rep.actions.push_back(action);
                    if (!planner) {
                        planner = true;
                        rep.notes.push_back("escalating to planner after failure");
                    }
                    break;
                }
            }

            // Loop detection: same call again and again = stuck planner.
            if (seen.count(aJson)) {
                if (++repeatSightings >= 2) {
                    rep.notes.push_back("loop detected (repeated action); aborting");
                    history.push_back(action);
                    rep.actions.push_back(action);
                    abortAll = true;
                    break;
                }
            } else {
                seen.insert(aJson);
                repeatSightings = 0;
            }

            // Shell gate + destructive confirmation.
            if (action.type == ActionType::Shell && !cfg_.enableShell) {
                rep.notes.push_back("shell refused: enableShell=false");
                history.push_back(action);
                rep.actions.push_back(action);
                continue;
            }
            if (blocked(action, snap)) {
                rep.declined = true;
                rep.notes.push_back("action declined by confirmation policy");
                rep.actions.push_back(action);
                abortAll = true;
                break;
            }

            // Stale-id re-resolution by fingerprint in the freshest tree.
            if (action.type == ActionType::Click || action.type == ActionType::Type) {
                const UiNode* intended = snap.findById(action.id);
                UiSnapshot latest = os.snapshot();
                if (intended && latest.generation != snap.generation) {
                    const UiNode* match =
                        latest.findByFingerprint(intended->fingerprint());
                    if (match) {
                        if (match->id != action.id)
                            rep.notes.push_back("re-resolved stale id " +
                                                std::to_string(action.id) + " -> " +
                                                std::to_string(match->id));
                        action.id = match->id;
                        snap = latest;
                    } else {
                        rep.notes.push_back(
                            "intended element gone after refresh; replanning");
                        history.push_back(action);
                        rep.actions.push_back(action);
                        snap = latest;
                        break;  // replan with fresh screen next step
                    }
                }
            }

            history.push_back(action);
            rep.actions.push_back(action);

            if (action.type == ActionType::Done) {
                ExecResult er = execTimed(os, action);  // no-op, timed for symmetry
                (void)er;
                rep.completed = true;
                abortAll = true;
                break;
            }

            std::string why;
            ExecResult er = execTimed(os, action);
            bool ok = er.ok && verifyEffect(os, action, snap);
            if (!er.ok) why = er.error;
            else if (!ok) why = "verify";

            if (!ok) {
                if (why == "verify") {
                    rep.notes.push_back(
                        "verify failed after action; replanning on fresh tree");
                } else {
                    rep.notes.push_back("execute failed: " + why + " -> replanning");
                }
                if (cfg_.useNegativeMemo)
                    negativeMemo_[sKey] = actionToJson(action);
                // Escalate permanently for this run: full context, no
                // delta, planner tier. Cheap paths are only trusted while
                // they keep verifying.
                curBudget = cfg_.treeTokenBudget;
                escalatedFull = true;
                if (!planner) {
                    planner = true;
                    rep.notes.push_back("escalating to planner after failure");
                }
                break;  // discard rest of batch, replan next step
            }

            // Verified success: memoize for exact-state repeats + learn.
            if (!fromCache) {
                if (cfg_.useDecisionCache) {
                    switch (action.type) {
                        case ActionType::Click:
                        case ActionType::Type:
                        case ActionType::Scroll:
                        case ActionType::Shortcut:
                        case ActionType::OpenUrl:
                            decisionCache_[cacheKey] = action;
                            break;
                        default:
                            break;
                    }
                }
                // Learn only task-first actions: their semantics are the
                // whole command; mid-task actions replayed standalone
                // would be wrong.
                if (cfg_.useLearnedRules && history.size() == 1)
                    learned_.remember(transcript, snap, action);
            }
        }

        prevSnap = snap;
        if (abortAll) break;
    }

    rep.plannerUsed = planner;
    rep.timings.push_back({"total", msSince(tStart)});
    return rep;
}

}  // namespace galileo
