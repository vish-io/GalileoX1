#pragma once
// UI-tree compression with caching (the "Trick B" defence, PLAN §4):
// interactive/enabled/on-screen nodes only, relevance-ranked against the
// command's keywords, truncated labels, hard token budget. Results are
// cached by (snapshot generation, keyword set, budget) — prewarm() runs
// this *while the user is still speaking* (partial transcript), so the
// first brain call finds the prompt already built. Reused scratch buffers
// keep the hot path allocation-light.
#include "galileo/types.hpp"
#include <string>
#include <utility>
#include <vector>

namespace galileo {

class Compressor {
public:
    struct Result {
        std::string prompt;
        size_t tokens = 0;
        bool cacheHit = false;
    };

    Result compress(const UiSnapshot& snap, const std::string& transcript,
                    size_t tokenBudget, size_t maxNodes);

    // Delta screen for planner steps > 0: header + changed/new interactive
    // nodes (by fingerprint vs prev) + compact id/role index of everything
    // interactive. Stateless-safe: every currently-addressable id is still
    // named; only unchanged details are elided. Full refresh is forced by
    // the caller after any failure (see Orchestrator).
    Result compressDelta(const UiSnapshot& snap, const UiSnapshot& prev,
                         const std::string& transcript, size_t tokenBudget,
                         size_t maxNodes);

    // Speculative pre-build during speech (streaming partial transcript).
    void prewarm(const UiSnapshot& snap, const std::string& partialTranscript,
                 size_t tokenBudget, size_t maxNodes) {
        (void)compress(snap, partialTranscript, tokenBudget, maxNodes);
    }

private:
    // cache
    uint64_t cachedGen_ = 0;
    uint64_t cachedKey_ = 0;
    size_t cachedBudget_ = 0;
    size_t cachedMaxNodes_ = 0;
    std::string cachedPrompt_;
    size_t cachedTokens_ = 0;
    // scratch (reused across calls, cleared not freed)
    std::vector<std::pair<int, size_t>> scored_;
    std::vector<std::string> lines_;
};

}  // namespace galileo
