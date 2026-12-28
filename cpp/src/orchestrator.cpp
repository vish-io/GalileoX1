#include "galileo/orchestrator.hpp"
#include "galileo/json.hpp"
#include "galileo/rule_engine.hpp"
#include "galileo/token_bucket.hpp"
#include <chrono>
#include <cstdio>
#include <set>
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

}  // namespace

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
    // Scroll/shortcut/open/shell: the OS call succeeding is the observable
    // contract at this layer (content verification is the planner's next
    // observation).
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

std::string Orchestrator::decisionKey(const std::string& transcript,
                                      const std::string& screen,
                                      const std::vector<Action>& history) const {
    uint64_t h = 1469598103934665603ull;
    auto mix = [&](unsigned char c) { h ^= c; h *= 1099511628211ull; };
    for (unsigned char c : toLowerCopy(transcript)) mix(c);
    mix(0xff);
    for (unsigned char c : screen) mix(c);
    mix(0xfe);
    for (const Action& a : history)
        for (unsigned char c : actionToJson(a)) mix(c);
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

    UiSnapshot snap = os.snapshot();  // background cache in production

    // ---- Stage 0: local rule fast-path (zero LLM latency) ----
    if (cfg_.useRuleEngine) {
        auto t = Clock::now();
        RuleEngine engine;
        auto rr = engine.tryRule(transcript, snap);
        rep.timings.push_back({"rules", msSince(t)});
        if (rr.matched) {
            const Action& a = rr.action;
            if (a.type == ActionType::Shell && !cfg_.enableShell) {
                rep.notes.push_back("rule produced shell but enableShell=false; falling through");
            } else if (blocked(a, snap)) {
                rep.declined = true;
                rep.notes.push_back("rule action declined by confirmation policy: " + rr.why);
                rep.timings.push_back({"total", msSince(tStart)});
                return rep;
            } else {
                auto te = Clock::now();
                ExecResult er = execute(os, a);
                rep.timings.push_back({"os_execute", msSince(te)});
                if (er.ok && verifyEffect(os, a, snap)) {
                    rep.completed = true;
                    rep.steps = 1;
                    rep.actions.push_back(a);
                    rep.notes.push_back("local rule: " + rr.why);
                    rep.timings.push_back({"total", msSince(tStart)});
                    return rep;
                }
                rep.notes.push_back(std::string("rule path failed (") +
                                    (er.ok ? "verify" : er.error) +
                                    "); falling through to brain");
            }
        }
    }

    // ---- Stages 1..N: fast brain -> (delegate) -> planner loop ----
    if (!bucketsInit_) {
        fastTpm_ = TokenBucket(cfg_.fastTpmPerMinute, cfg_.fastTpmPerMinute, nowMs());
        plannerTpm_ =
            TokenBucket(cfg_.plannerTpmPerMinute, cfg_.plannerTpmPerMinute, nowMs());
        fastRpm_ = TokenBucket(cfg_.fastRequestsPerMinute,
                               cfg_.fastRequestsPerMinute, nowMs());
        plannerRpm_ = TokenBucket(cfg_.plannerRequestsPerMinute,
                                  cfg_.plannerRequestsPerMinute, nowMs());
        bucketsInit_ = true;
    }
    auto sleepFor = [&](uint64_t ms) {
        if (sleeper_) sleeper_(ms);
        else std::this_thread::sleep_for(std::chrono::milliseconds(ms));
    };
    std::vector<Action> history;
    bool planner = false;
    std::unordered_set<std::string> seen;
    std::unordered_set<std::string> ruleFired;  // mid-plan rules fire once per run
    int repeatSightings = 0;

    for (int step = 0; step < cfg_.maxSteps; step++) {
        if (cfg_.deadlineMs && step > 0 && msSince(tStart) > (double)cfg_.deadlineMs) {
            rep.notes.push_back("deadline exceeded; aborting between steps");
            break;
        }
        if (step > 0) snap = os.snapshot();
        rep.steps = step + 1;

        // Rules re-check on the fresh observation (steps > 0): after a
        // navigation/macro step, the next UI action is often locally
        // decidable — one less brain call, same conservative matching.
        if (step > 0 && cfg_.useRuleEngine) {
            auto tr = Clock::now();
            RuleEngine engine2;
            auto rr2 = engine2.tryRule(transcript, snap);
            rep.timings.push_back({"rules_step", msSince(tr)});
            if (rr2.matched && ruleFired.count(actionToJson(rr2.action))) {
                rep.notes.push_back(
                    "mid-plan rule already fired this run; using brain");
                rr2.matched = false;
            }
            if (rr2.matched && rr2.action.type != ActionType::Shell &&
                !blocked(rr2.action, snap)) {
                ruleFired.insert(actionToJson(rr2.action));
                auto te = Clock::now();
                ExecResult er = execute(os, rr2.action);
                rep.timings.push_back({"os_execute", msSince(te)});
                if (er.ok && verifyEffect(os, rr2.action, snap)) {
                    history.push_back(rr2.action);
                    rep.actions.push_back(rr2.action);
                    rep.notes.push_back("mid-plan local rule: " + rr2.why);
                    continue;
                }
                rep.notes.push_back(
                    "mid-plan rule failed verify/execute; using brain");
            }
        }

        auto tc = Clock::now();
        auto screen = compressor_.compress(snap, transcript, cfg_.treeTokenBudget,
                                           cfg_.maxNodes);
        rep.timings.push_back({screen.cacheHit ? "screen_cached" : "screen_compress",
                               msSince(tc)});

        Action action;
        bool got = false;
        bool fromCache = false;
        std::string cacheKey;
        if (cfg_.useDecisionCache) {
            cacheKey = decisionKey(transcript, screen.prompt, history);
            auto it = decisionCache_.find(cacheKey);
            if (it != decisionCache_.end()) {
                action = it->second;
                got = true;
                fromCache = true;
                rep.timings.push_back({"decision_cache", 0.0});
                rep.notes.push_back(
                    "decision cache hit (exact command+screen+history); "
                    "no brain call, no quota spent");
            }
        }

        if (!got) {
            // Per-tier rate guards: planner bursts cannot starve the fast
            // tier and vice versa (Groq limits are per-model).
            TokenBucket* tpmB = planner ? &plannerTpm_ : &fastTpm_;
            TokenBucket* rpmB = planner ? &plannerRpm_ : &fastRpm_;
            if (rpmB->available(nowMs()) < 1) {
                rep.notes.push_back(
                    "RPM bucket exhausted; aborting before a doomed request");
                break;
            }
            double estTokens =
                (double)(estimateTokens(transcript) + screen.tokens + 200);
            if (!tpmB->tryAcquire(estTokens, nowMs())) {
                // Shed context once before giving up — cheaper than a 429.
                auto smaller = compressor_.compress(snap, transcript,
                                                    cfg_.treeTokenBudget / 2,
                                                    cfg_.maxNodes / 2);
                estTokens =
                    (double)(estimateTokens(transcript) + smaller.tokens + 200);
                if (!tpmB->tryAcquire(estTokens, nowMs())) {
                    rep.notes.push_back(
                        "token bucket exhausted; aborting before burning TPM budget");
                    break;
                }
                screen = smaller;
                rep.notes.push_back(
                    "context compressed harder to fit token bucket");
            }
            if (!rpmB->tryAcquire(1, nowMs())) {
                rep.notes.push_back(
                    "RPM bucket exhausted; aborting before a doomed request");
                break;
            }

            BrainRequest req;
            req.command = transcript;
            req.screen = screen.prompt;
            req.history = history;
            req.usePlanner = planner;
            req.maxTokens = planner ? cfg_.maxTokensPlanner : cfg_.maxTokensFast;

            for (int attempt = 0; attempt <= cfg_.maxRepairs; attempt++) {
                if (!consumeDailyBudget(rep)) break;  // RPD cap: abort run
                auto tb = Clock::now();
                rep.brainCalls++;
                try {
                    action = brain.nextAction(req);
                    got = true;
                } catch (const std::exception& e) {
                    req.repairNote = e.what();
                    rep.notes.push_back(
                        std::string("brain attempt failed: ") + e.what() +
                        (attempt < cfg_.maxRepairs ? " (repairing)" : ""));
                    // Rate-limit aware wait: honour Retry-After, else
                    // capped backoff. Longer than the configured max wait
                    // -> abort cleanly instead of hanging the user.
                    if (attempt < cfg_.maxRepairs &&
                        looksLikeRateLimit(e.what())) {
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
        }
        if (!got) break;
        (void)fromCache;  // confirmation/verify gates below still apply

        if (action.type == ActionType::Delegate) {
            planner = true;
            rep.plannerUsed = true;
            history.push_back(action);
            continue;
        }

        // Loop detection: same call again and again = stuck planner.
        {
            std::string sig = actionToJson(action);
            if (seen.count(sig)) {
                if (++repeatSightings >= 2) {
                    rep.notes.push_back("loop detected (repeated action); aborting");
                    history.push_back(action);
                    rep.actions.push_back(action);
                    break;
                }
            } else {
                seen.insert(sig);
                repeatSightings = 0;
            }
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
            break;
        }

        // Stale-id re-resolution: if the tree moved since the screen was
        // built, resolve the intended element by fingerprint in the fresh
        // tree instead of clicking a dead/recycled id.
        if (action.type == ActionType::Click || action.type == ActionType::Type) {
            const UiNode* intended = snap.findById(action.id);
            UiSnapshot latest = os.snapshot();
            if (intended && latest.generation != snap.generation) {
                const UiNode* match = latest.findByFingerprint(intended->fingerprint());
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
                    continue;
                }
            }
        }

        auto te = Clock::now();
        ExecResult er = execute(os, action);
        rep.timings.push_back({"os_execute", msSince(te)});
        history.push_back(action);
        rep.actions.push_back(action);

        if (action.type == ActionType::Done) {
            rep.completed = true;
            break;
        }
        if (!er.ok) {
            rep.notes.push_back("execute failed: " + er.error + " -> replanning");
            continue;
        }
        if (!verifyEffect(os, action, snap)) {
            rep.notes.push_back(
                "verify failed after action; replanning on fresh tree");
            continue;
        }

        // Memoize verified decisions for exact-state repeats. Shell is
        // never cached (always fresh + confirmed); Done is terminal.
        if (cfg_.useDecisionCache && !fromCache && !cacheKey.empty()) {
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
    }

    rep.plannerUsed = planner;
    rep.timings.push_back({"total", msSince(tStart)});
    return rep;
}

}  // namespace galileo
