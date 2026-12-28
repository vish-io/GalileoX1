#pragma once
// Learned rules: verified brain decisions compiled into local rules.
// When a brain-suggested action executes and verifies, remember
// (normalised command, app, target fingerprint) -> action. Later, the
// same command on a snapshot containing that same element (unique
// fingerprint match) replays locally at zero quota — with the same
// confirmation and verify-after-act gates as any rule. Optional JSON
// persistence across restarts (learnedRulesPath).
#include "galileo/types.hpp"
#include <optional>
#include <string>
#include <vector>

namespace galileo {

class LearnedRules {
public:
    struct Entry {
        std::string command;   // normalised
        std::string app;       // foreground app when learned ("" = any)
        bool hasFingerprint = false;
        uint64_t fingerprint = 0;
        Action action;
    };

    // Record a verified action. snapBefore is the snapshot the action was
    // resolved against (for the target fingerprint).
    void remember(const std::string& transcript, const UiSnapshot& snapBefore,
                  const Action& action);
    // Resolve a learned action against the current snapshot (fresh id).
    std::optional<Action> tryMatch(const std::string& transcript,
                                   const UiSnapshot& snap) const;

    bool load(const std::string& path);   // false if missing/corrupt (ignored)
    bool save(const std::string& path) const;
    void setPath(const std::string& path) { path_ = path; }
    void setMaxEntries(size_t n) { maxEntries_ = n; }
    size_t size() const { return entries_.size(); }

    static std::string normalizeCommand(const std::string& s);

private:
    std::vector<Entry> entries_;  // oldest -> newest (FIFO eviction)
    std::string path_;
    size_t maxEntries_ = 512;
};

}  // namespace galileo
