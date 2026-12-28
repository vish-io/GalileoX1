#pragma once
// The two-tier loop (PLAN §2/§4) with flawless-handling guards:
//   rule fast-path -> fast brain -> delegate -> planner (Observe-Act-Verify)
// Guards: confirmation for destructive/shell, fingerprint re-resolution of
// stale ids, verify-after-act with replan, loop detection, deadline,
// token-bucket pre-check, one malformed-JSON repair retry. Every run
// returns per-stage timings (local costs; network time shows up in the
// brain stage when a real GroqBrain is used).
#include "galileo/brain.hpp"
#include <algorithm>
#include "galileo/compressor.hpp"
#include "galileo/learned_rules.hpp"
#include "galileo/os_agent.hpp"
#include "galileo/token_bucket.hpp"
#include "galileo/types.hpp"
#include <functional>
#include <unordered_map>
#include <unordered_set>

namespace galileo {

struct StageTiming {
    std::string stage;
    double ms = 0;
};

struct RunReport {
    bool completed = false;
    bool plannerUsed = false;
    bool declined = false;   // destructive/shell confirmation refused
    std::string transcript;
    std::vector<Action> actions;
    int steps = 0;
    int brainCalls = 0;
    std::vector<StageTiming> timings;
    std::vector<std::string> notes;
    double totalMs() const {
        double s = 0;
        for (auto& t : timings) s += t.ms;
        return s;
    }
};

// Return true to allow a destructive or shell action.
using ConfirmFn = std::function<bool(const Action&)>;

class Orchestrator {
public:
    explicit Orchestrator(Config cfg = {});

    // Speculative prompt pre-build while the user is still speaking
    // (call with the streaming partial transcript). The final run()
    // reuses it when generation+keywords still match.
    void prewarm(const UiSnapshot& snap, const std::string& partialTranscript) {
        size_t budget = cfg_.useAdaptiveCompression
                            ? std::min(cfg_.treeTokenBudget, cfg_.adaptiveFirstBudget)
                            : cfg_.treeTokenBudget;
        compressor_.prewarm(snap, partialTranscript, budget, cfg_.maxNodes);
    }

    RunReport run(const std::string& transcript, IBrain& brain, IOsAgent& os,
                  const ConfirmFn& confirm = nullptr);

    // Injectable sleep used for rate-limit waits (tests record instead of
    // sleeping). Default (unset) = real sleep.
    void setSleeper(std::function<void(uint64_t)> fn) { sleeper_ = std::move(fn); }
    void clearDecisionCache() { decisionCache_.clear(); }
    LearnedRules& learnedRules() { return learned_; }
    const LearnedRules& learnedRules() const { return learned_; }

private:
    ExecResult execute(IOsAgent& os, const Action& a);
    bool verifyEffect(IOsAgent& os, const Action& a, const UiSnapshot& before);
    bool consumeDailyBudget(RunReport& rep);  // false -> daily cap reached
    // Tolerant cache key: transcript + interactive-element fingerprints
    // (role|name|value, order-free) + history. Non-interactive churn
    // (clocks, badges) doesn't bust the cache; relevant state changes do.
    std::string decisionKey(const std::string& transcript, const UiSnapshot& snap,
                            const std::vector<Action>& history) const;
    // History-free state identity for delegate/negative memos:
    // normalised transcript + interactive-element state hash.
    std::string stateKey(const std::string& transcript,
                         const UiSnapshot& snap) const;
    std::string screenStateHash(const UiSnapshot& snap) const;

    Config cfg_;
    Compressor compressor_;
    std::function<void(uint64_t)> sleeper_;

    // Persistent rate-limit state across run() calls (buckets refill by
    // wall clock; daily counter resets on UTC day rollover).
    bool bucketsInit_ = false;
    TokenBucket fastTpm_, plannerTpm_, fastRpm_, plannerRpm_;
    int64_t dailyDay_ = -1;
    long dailyUsed_ = 0;

    // Exact-match decision memo: (command, tolerant screen key, history) ->
    // verified action. Consulted only after rules; the destructive/shell
    // confirmation gate still applies to cached actions.
    std::unordered_map<std::string, Action> decisionCache_;
    LearnedRules learned_;
    // Routing memo: stateKey -> delegated before (skip the fast tier).
    std::unordered_set<std::string> delegateMemo_;
    // Negative memo: stateKey -> action JSON known to fail in that state.
    std::unordered_map<std::string, std::string> negativeMemo_;
};

}  // namespace galileo
