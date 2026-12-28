#include "galileo/compressor.hpp"
#include <algorithm>
#include <unordered_set>

namespace galileo {
namespace {

uint64_t fnvStr(uint64_t h, const std::string& s) {
    for (unsigned char c : s) { h ^= c; h *= 1099511628211ull; }
    return h;
}

}  // namespace

Compressor::Result Compressor::compress(const UiSnapshot& snap,
                                         const std::string& transcript,
                                         size_t tokenBudget, size_t maxNodes) {
    // Cache key: generation + keyword multiset + budgets. Stopword-filtered
    // tokenization means a growing transcript ("click submit" -> "click
    // submit please") still hits the prewarmed entry.
    std::vector<std::string> words = tokenizeWords(transcript);
    uint64_t key = 1469598103934665603ull;
    for (auto& w : words) key = fnvStr(key, w) ^ 0x9e37ull;

    if (snap.generation == cachedGen_ && key == cachedKey_ &&
        tokenBudget == cachedBudget_ && maxNodes == cachedMaxNodes_) {
        return {cachedPrompt_, cachedTokens_, true};
    }

    scored_.clear();
    scored_.reserve(snap.nodes.size() / 2);
    for (size_t i = 0; i < snap.nodes.size(); i++) {
        const UiNode& n = snap.nodes[i];
        if (!n.enabled || n.offscreen || !isInteractiveRole(n.role)) continue;
        int score = 0;
        for (auto& w : words)
            if (containsCi(n.name, w)) score++;
        scored_.emplace_back(score, i);
    }
    std::sort(scored_.begin(), scored_.end(), [&](const std::pair<int,size_t>& a,
                                                  const std::pair<int,size_t>& b) {
        if (a.first != b.first) return a.first > b.first;
        return snap.nodes[a.second].id < snap.nodes[b.second].id;
    });

    lines_.clear();
    size_t take = std::min(maxNodes, scored_.size());
    lines_.reserve(take);
    for (size_t k = 0; k < take; k++) {
        const UiNode& n = snap.nodes[scored_[k].second];
        std::string line = "#" + std::to_string(n.id) + " [" + n.role + "] " +
                           truncateStr(n.name, 24);
        if (!n.value.empty()) line += " = \"" + truncateStr(n.value, 20) + "\"";
        if (n.destructive) line += " (destructive)";
        lines_.push_back(std::move(line));
    }

    auto buildPrompt = [&]() {
        std::string out = "app=" + snap.app + " window=\"" + snap.windowTitle + "\"\n";
        for (size_t i = 0; i < lines_.size(); i++) {
            if (i) out.push_back('\n');
            out += lines_[i];
        }
        return out;
    };

    std::string prompt = buildPrompt();
    // Shed lowest-ranked tail lines until under budget (never sends a tree
    // that is guaranteed to blow the free-tier TPM limit).
    while (lines_.size() > 1 && estimateTokens(prompt) > tokenBudget) {
        lines_.pop_back();
        prompt = buildPrompt();
    }
    size_t tokens = estimateTokens(prompt);
    if (tokens > tokenBudget) {
        prompt = truncateStr(prompt, tokenBudget * 4);
        tokens = estimateTokens(prompt);
    }

    cachedGen_ = snap.generation;
    cachedKey_ = key;
    cachedBudget_ = tokenBudget;
    cachedMaxNodes_ = maxNodes;
    cachedPrompt_ = prompt;
    cachedTokens_ = tokens;
    return {prompt, tokens, false};
}


Compressor::Result Compressor::compressDelta(const UiSnapshot& snap,
                                             const UiSnapshot& prev,
                                             const std::string& transcript,
                                             size_t tokenBudget, size_t maxNodes) {
    std::vector<std::string> words = tokenizeWords(transcript);
    // Fingerprints present (with fields) in the previous snapshot.
    std::unordered_set<uint64_t> prevFps;
    prevFps.reserve(prev.nodes.size() * 2);
    for (auto& n : prev.nodes) prevFps.insert(n.fingerprint());

    // Changed = interactive now (enabled/on-screen) and either new or
    // fingerprint-absent before (fingerprint covers role+name+geometry;
    // value-only changes are caught by re-checking value by id below).
    std::vector<std::pair<int, size_t>> changed;
    std::vector<std::string> indexParts;
    for (size_t i = 0; i < snap.nodes.size(); i++) {
        const UiNode& n = snap.nodes[i];
        if (!n.enabled || n.offscreen || !isInteractiveRole(n.role)) continue;
        indexParts.push_back("#" + std::to_string(n.id) + " " + n.role);
        bool isNew = prevFps.count(n.fingerprint()) == 0;
        bool valueChanged = false;
        if (!isNew) {
            const UiNode* before = prev.findByFingerprint(n.fingerprint());
            valueChanged = before && before->value != n.value;
        }
        if (isNew || valueChanged) {
            int score = 0;
            for (auto& w : words)
                if (containsCi(n.name, w)) score++;
            changed.emplace_back(score, i);
        }
    }
    std::sort(changed.begin(), changed.end(),
              [&](const std::pair<int,size_t>& a, const std::pair<int,size_t>& b) {
                  if (a.first != b.first) return a.first > b.first;
                  return snap.nodes[a.second].id < snap.nodes[b.second].id;
              });

    std::string out = "app=" + snap.app + " window=\"" + snap.windowTitle +
                      "\"\n[delta vs previous screen; unchanged details elided]\n";
    size_t take = std::min(maxNodes, changed.size());
    for (size_t k = 0; k < take; k++) {
        const UiNode& n = snap.nodes[changed[k].second];
        out += "#" + std::to_string(n.id) + " [" + n.role + "] " +
               truncateStr(n.name, 24);
        if (!n.value.empty()) out += " = \"" + truncateStr(n.value, 20) + "\"";
        if (n.destructive) out += " (destructive)";
        out.push_back('\n');
    }
    out += "[all interactive ids: ";
    for (size_t i = 0; i < indexParts.size(); i++) {
        if (i) out += ", ";
        out += indexParts[i];
        if (estimateTokens(out) > tokenBudget) { out += "..."; break; }
    }
    out += "]";
    size_t tokens = estimateTokens(out);
    if (tokens > tokenBudget) {
        out = truncateStr(out, tokenBudget * 4);
        tokens = estimateTokens(out);
    }
    return {out, tokens, false};
}

}  // namespace galileo
