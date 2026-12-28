#pragma once
// Brain seam (PLAN §7): GroqBrain (libcurl, see groq_brain.hpp) and the
// scripted MockBrain used by tests/demo so the whole loop is verifiable
// with no API key and no network.
#include "galileo/types.hpp"
#include <deque>
#include <memory>
#include <stdexcept>

namespace galileo {

struct BrainRequest {
    std::string command;
    std::string screen;                 // already-compressed UI tree
    std::vector<Action> history;        // actions taken so far (not raw trees)
    bool usePlanner = false;            // false = fast router, true = planner
    int maxTokens = 80;
    std::string repairNote;             // set on malformed-JSON retry
};

class IBrain {
public:
    virtual ~IBrain() = default;
    virtual Action nextAction(const BrainRequest& req) = 0;  // throws on failure
    // Batched variant: one reply may carry several independent actions
    // (e.g. type email + type password + click). Default wraps singular.
    virtual std::vector<Action> nextActions(const BrainRequest& req) {
        return {nextAction(req)};
    }
    virtual int callCount() const { return 0; }
    // Provider rate-limit telemetry from the last reply (-1 = unknown).
    virtual long telemetryRemainingTokens() const { return -1; }
    virtual long telemetryRemainingRequests() const { return -1; }
};

class MockBrain : public IBrain {
public:
    explicit MockBrain(std::vector<Action> script)
        : script_(script.begin(), script.end()) {}
    Action nextAction(const BrainRequest& /*req*/) override {
        ++calls_;
        if (script_.empty())
            throw std::runtime_error(
                "MockBrain script exhausted (brain called unexpectedly)");
        Action a = script_.front();
        script_.pop_front();
        return a;
    }
    int callCount() const override { return calls_; }
private:
    std::deque<Action> script_;
    int calls_ = 0;
};

// Fallback-model ladder: ordered chain of brains per tier. Groq quotas
// are per-model, so fast model A returning 429 falls through to fast
// model B (separate bucket) instead of waiting — same tier, same speed
// class, so accuracy expectations are unchanged. Planner requests fall
// back only within the planner chain; if it is empty, the fast chain is
// used. Sticky: the last model that succeeded is tried first next time,
// so an exhausted model isn't re-hit (and re-429'd) on every step.
// Brains can be attached raw (caller keeps them alive — tests) or owned
// via unique_ptr (factories, e.g. makeGroqLadder).
class LadderBrain : public IBrain {
public:
    LadderBrain() = default;
    LadderBrain(std::vector<IBrain*> fastChain,
                std::vector<IBrain*> plannerChain = {})
        : fast_(std::move(fastChain)), planner_(std::move(plannerChain)) {}

    void addFastRaw(IBrain* b) { fast_.push_back(b); }
    void addPlannerRaw(IBrain* b) { planner_.push_back(b); }
    void addFast(std::unique_ptr<IBrain> b) {
        fast_.push_back(b.get());
        owned_.push_back(std::move(b));
    }
    void addPlanner(std::unique_ptr<IBrain> b) {
        planner_.push_back(b.get());
        owned_.push_back(std::move(b));
    }

    std::vector<Action> nextActions(const BrainRequest& req) override {
        const bool usePlannerChain = req.usePlanner && !planner_.empty();
        const std::vector<IBrain*>& chain = usePlannerChain ? planner_ : fast_;
        int& preferred = usePlannerChain ? preferredPlanner_ : preferredFast_;
        if (chain.empty()) throw std::runtime_error("LadderBrain: empty chain");
        const int n = (int)chain.size();
        const int first = (preferred >= 0 && preferred < n) ? preferred : 0;
        std::exception_ptr last;
        for (int k = 0; k < n; k++) {
            int idx = (k == 0) ? first : (k - 1 < first ? k - 1 : k);
            if (k > 0 && idx == first) idx = k;
            ++attempts_;
            try {
                std::vector<Action> a = chain[idx]->nextActions(req);
                if (idx != first) ++fallbacks_;
                preferred = idx;
                lastBrain_ = chain[idx];
                return a;
            } catch (...) {
                last = std::current_exception();
            }
        }
        std::rethrow_exception(last);
    }

    Action nextAction(const BrainRequest& req) override {
        const bool usePlannerChain = req.usePlanner && !planner_.empty();
        const std::vector<IBrain*>& chain = usePlannerChain ? planner_ : fast_;
        int& preferred = usePlannerChain ? preferredPlanner_ : preferredFast_;
        if (chain.empty()) throw std::runtime_error("LadderBrain: empty chain");

        // Try order: sticky favourite first, then the rest in chain order.
        const int n = (int)chain.size();
        const int first = (preferred >= 0 && preferred < n) ? preferred : 0;
        std::exception_ptr last;
        for (int k = 0; k < n; k++) {
            int idx = (k == 0) ? first : (k - 1 < first ? k - 1 : k);
            if (k > 0 && idx == first) idx = k;  // shift past the favourite
            ++attempts_;
            try {
                Action a = chain[idx]->nextAction(req);
                if (idx != first) ++fallbacks_;
                preferred = idx;  // stick to what works
                lastBrain_ = chain[idx];
                return a;
            } catch (...) {
                last = std::current_exception();
            }
        }
        std::rethrow_exception(last);
    }

    int callCount() const override { return attempts_; }
    long telemetryRemainingTokens() const override {
        return lastBrain_ ? lastBrain_->telemetryRemainingTokens() : -1;
    }
    long telemetryRemainingRequests() const override {
        return lastBrain_ ? lastBrain_->telemetryRemainingRequests() : -1;
    }
    int fallbackCount() const { return fallbacks_; }
    int lastFastIndex() const { return preferredFast_; }
    int lastPlannerIndex() const { return preferredPlanner_; }
    size_t fastChainSize() const { return fast_.size(); }
    size_t plannerChainSize() const { return planner_.size(); }

private:
    std::vector<IBrain*> fast_, planner_;                    // non-owning views
    std::vector<std::unique_ptr<IBrain>> owned_;             // owned brains
    int preferredFast_ = -1, preferredPlanner_ = -1;         // sticky winners
    IBrain* lastBrain_ = nullptr;                            // telemetry source
    int attempts_ = 0, fallbacks_ = 0;
};

}  // namespace galileo
