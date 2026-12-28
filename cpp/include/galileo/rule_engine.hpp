#pragma once
// Zero-LLM fast path: trivial, unambiguous commands execute locally with
// no Groq round-trip at all (the single biggest latency win available —
// ~180 ms saved per command). Conservative by design: any ambiguity
// (tie between elements, no match) returns no-match and the caller falls
// through to the brain. Destructive matches still pass through the
// orchestrator's confirmation policy.
#include "galileo/types.hpp"
#include <string>

namespace galileo {

class RuleEngine {
public:
    struct Result {
        bool matched = false;
        Action action;
        std::string why;
    };
    Result tryRule(const std::string& transcript, const UiSnapshot& snap) const;
};

}  // namespace galileo
