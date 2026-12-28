#include "galileo/orchestrator.hpp"
#include "galileo/json.hpp"
#include "galileo/rule_engine.hpp"
#include "galileo/token_bucket.hpp"
#include <chrono>
#include <set>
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
    TokenBucket bucket(cfg_.tokensPerMinute, cfg_.tokensPerMinute, nowMs());
    std::vector<Action> history;
    bool planner = false;
    std::unordered_set<std::string> seen;
    int repeatSightings = 0;

    for (int step = 0; step < cfg_.maxSteps; step++) {
        if (cfg_.deadlineMs && step > 0 && msSince(tStart) > (double)cfg_.deadlineMs) {
            rep.notes.push_back("deadline exceeded; aborting between steps");
            break;
        }
        if (step > 0) snap = os.snapshot();
        rep.steps = step + 1;

        auto tc = Clock::now();
        auto screen = compressor_.compress(snap, transcript, cfg_.treeTokenBudget,
                                           cfg_.maxNodes);
        rep.timings.push_back({screen.cacheHit ? "screen_cached" : "screen_compress",
                               msSince(tc)});

        double estTokens = (double)(estimateTokens(transcript) + screen.tokens + 200);
        if (!bucket.tryAcquire(estTokens, nowMs())) {
            // Shed context once before giving up — cheaper than a 429.
            auto smaller = compressor_.compress(snap, transcript,
                                                cfg_.treeTokenBudget / 2,
                                                cfg_.maxNodes / 2);
            estTokens = (double)(estimateTokens(transcript) + smaller.tokens + 200);
            if (!bucket.tryAcquire(estTokens, nowMs())) {
                rep.notes.push_back(
                    "token bucket exhausted; aborting before burning TPM budget");
                break;
            }
            screen = smaller;
            rep.notes.push_back("context compressed harder to fit token bucket");
        }

        BrainRequest req;
        req.command = transcript;
        req.screen = screen.prompt;
        req.history = history;
        req.usePlanner = planner;
        req.maxTokens = planner ? cfg_.maxTokensPlanner : cfg_.maxTokensFast;

        Action action;
        bool got = false;
        for (int attempt = 0; attempt <= cfg_.maxRepairs; attempt++) {
            auto tb = Clock::now();
            rep.brainCalls++;
            try {
                action = brain.nextAction(req);
                got = true;
            } catch (const std::exception& e) {
                req.repairNote = e.what();
                rep.notes.push_back(std::string("brain attempt failed: ") + e.what() +
                                    (attempt < cfg_.maxRepairs ? " (repairing)" : ""));
            }
            rep.timings.push_back({planner ? "brain_planner" : "brain_fast",
                                   msSince(tb)});
            if (got) break;
        }
        if (!got) break;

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
    }

    rep.plannerUsed = planner;
    rep.timings.push_back({"total", msSince(tStart)});
    return rep;
}

}  // namespace galileo
