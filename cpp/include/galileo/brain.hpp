#pragma once
// Brain seam (PLAN §7): GroqBrain (libcurl, see groq_brain.hpp) and the
// scripted MockBrain used by tests/demo so the whole loop is verifiable
// with no API key and no network.
#include "galileo/types.hpp"
#include <deque>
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
    virtual int callCount() const { return 0; }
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

// Model ladder: tries an ordered chain of brains per tier. Groq quotas
// are per-model, so fast model A returning 429 can fall through to fast
// model B (separate bucket) instead of waiting — same tier, same speed
// class, so accuracy expectations are unchanged. Planner falls back only
// within planner-tier brains; if the planner chain is empty, the fast
// chain is used. Non-owning pointers: caller keeps brains alive.
class LadderBrain : public IBrain {
public:
    LadderBrain(std::vector<IBrain*> fastChain,
                std::vector<IBrain*> plannerChain = {})
        : fast_(std::move(fastChain)), planner_(std::move(plannerChain)) {}

    Action nextAction(const BrainRequest& req) override {
        const std::vector<IBrain*>& chain =
            (req.usePlanner && !planner_.empty()) ? planner_ : fast_;
        if (chain.empty()) throw std::runtime_error("LadderBrain: empty chain");
        std::exception_ptr last;
        for (IBrain* b : chain) {
            ++attempts_;
            try {
                return b->nextAction(req);
            } catch (...) {
                last = std::current_exception();
            }
        }
        std::rethrow_exception(last);
    }
    int callCount() const override { return attempts_; }
private:
    std::vector<IBrain*> fast_, planner_;
    int attempts_ = 0;
};

}  // namespace galileo
