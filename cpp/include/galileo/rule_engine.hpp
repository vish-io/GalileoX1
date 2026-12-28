#pragma once
// Zero-LLM fast path: trivial, unambiguous commands execute locally with
// no Groq round-trip at all (the single biggest latency win available —
// ~180 ms saved per command). Conservative by design: any ambiguity
// (tie between elements, no match) returns no-match and the caller falls
// through to the brain. Destructive matches still pass through the
// orchestrator's confirmation policy.
//
// Coverage: click-by-name (verb or noun-only, typo-tolerant), scroll,
// type/write/put-into, open-URL, common shortcuts, and "X and then Y"
// clause composition (each clause re-matched against the fresh snapshot
// by the orchestrator between steps).
#include "galileo/types.hpp"
#include <string>
#include <vector>

namespace galileo {

class RuleEngine {
public:
    struct Result {
        bool matched = false;
        Action action;                 // first/only action (compat)
        std::vector<Action> sequence;  // all actions when composed
        std::string why;
    };
    // Full-transcript rule (composes clauses against one snapshot).
    Result tryRule(const std::string& transcript, const UiSnapshot& snap) const;
    // Single-clause rule (used per-clause by the orchestrator).
    Result trySingle(const std::string& clause, const UiSnapshot& snap) const;
    // Split "open X and then click Y" into clauses (lowercase-aware).
    static std::vector<std::string> splitClauses(const std::string& transcript);
};

}  // namespace galileo
