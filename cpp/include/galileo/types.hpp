#pragma once
// GalileoX1 C++ core types. Mirrors docs/PLAN.md §5/§9 vocabulary so the
// Rust skeleton and this implementation stay conceptually interchangeable.
#include <algorithm>
#include <cctype>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace galileo {

enum class ScrollDir { Up, Down };

struct UiNode {
    uint32_t id = 0;
    std::string role;   // normalised lowercase: "button", "textbox", ...
    std::string name;
    std::string value;
    bool enabled = true;
    bool offscreen = false;
    bool destructive = false;  // Delete/Send/Pay style hint for confirm policy
    int x = 0, y = 0, w = 0, h = 0;

    // Identity that survives id renumbering between snapshots: role + name +
    // geometry. Used to re-resolve stale ids before executing (PLAN §5).
    uint64_t fingerprint() const {
        uint64_t acc = 1469598103934665603ull;
        auto mix = [&](uint64_t v) { acc ^= v; acc *= 1099511628211ull; };
        for (unsigned char c : role) mix(c);
        mix(0x9e37);
        for (unsigned char c : name) mix((uint64_t)std::tolower(c));
        // NOTE: accumulator must not be named `h` — it would shadow the
        // height member and XOR the hash with itself (all fps collide).
        mix((uint64_t)(uint32_t)this->x);
        mix((uint64_t)(uint32_t)this->y);
        mix((uint64_t)(uint32_t)this->w);
        mix((uint64_t)(uint32_t)this->h);
        return acc;
    }
};

struct UiSnapshot {
    std::string app;
    std::string windowTitle;
    std::vector<UiNode> nodes;
    uint64_t generation = 0;  // bumped by the OS layer on any tree change

    const UiNode* findById(uint32_t id) const {
        for (auto& n : nodes) if (n.id == id) return &n;
        return nullptr;
    }
    // Unique fingerprint match only; ambiguous or missing -> nullptr (replan).
    const UiNode* findByFingerprint(uint64_t fp) const {
        const UiNode* hit = nullptr;
        for (auto& n : nodes) {
            if (n.fingerprint() == fp) {
                if (hit) return nullptr;
                hit = &n;
            }
        }
        return hit;
    }
};

enum class ActionType { Click, Type, Scroll, Shortcut, OpenUrl, Shell, Delegate, Done };

struct Action {
    ActionType type = ActionType::Done;
    uint32_t id = 0;
    std::string text;
    ScrollDir dir = ScrollDir::Down;
    int amount = 0;
    std::vector<std::string> keys;
    std::string url;
    std::string cmd;
    std::string reply;
    std::string reason;

    static Action click(uint32_t i) { Action a; a.type = ActionType::Click; a.id = i; return a; }
    static Action typeText(uint32_t i, std::string t) {
        Action a; a.type = ActionType::Type; a.id = i; a.text = std::move(t); return a;
    }
    static Action scroll(ScrollDir d, int n) {
        Action a; a.type = ActionType::Scroll; a.dir = d; a.amount = n; return a;
    }
    static Action shortcut(std::vector<std::string> k) {
        Action a; a.type = ActionType::Shortcut; a.keys = std::move(k); return a;
    }
    static Action openUrl(std::string u) {
        Action a; a.type = ActionType::OpenUrl; a.url = std::move(u); return a;
    }
    static Action shell(std::string c) {
        Action a; a.type = ActionType::Shell; a.cmd = std::move(c); return a;
    }
    static Action delegate(std::string r = "") {
        Action a; a.type = ActionType::Delegate; a.reason = std::move(r); return a;
    }
    static Action done(std::string r) {
        Action a; a.type = ActionType::Done; a.reply = std::move(r); return a;
    }
};

struct Config {
    std::string fastModel = "openai/gpt-oss-20b";
    std::string plannerModel = "llama-3.3-70b-versatile";
    // Fallback chains (ordered; quotas are per-model so each entry is a
    // fresh bucket). Empty chain -> falls back to the single model above.
    std::vector<std::string> fastModelChain = {"openai/gpt-oss-20b",
                                               "llama-3.1-8b-instant"};
    std::vector<std::string> plannerModelChain = {"llama-3.3-70b-versatile",
                                                  "openai/gpt-oss-120b"};
    uint64_t vadSilenceMs = 120;       // Silero min_silence_duration_ms (not 500)
    int maxTokensFast = 48;  // simple actions need ~15 tokens; planner gets more
    int maxTokensPlanner = 512;
    int maxSteps = 8;                  // planner loop cap
    int maxRepairs = 1;                // malformed-JSON repair attempts
    size_t treeTokenBudget = 400;      // step-0 compressed context cap
    size_t maxNodes = 40;
    bool enableShell = false;          // shell tool opt-in (confirm still applies)
    bool useRuleEngine = true;         // zero-LLM fast path for trivial commands
    uint64_t deadlineMs = 0;           // 0 = no deadline; else abort between steps
    // Rate-limit guards (Groq free tier is per-model; fast and planner
    // tiers get separate buckets so planner bursts never starve simple
    // commands). See docs/RATE_LIMITS.md.
    double fastTpmPerMinute = 6000;    // TPM bucket for the fast tier
    double plannerTpmPerMinute = 6000; // TPM bucket for the planner tier
    double fastRequestsPerMinute = 30;
    double plannerRequestsPerMinute = 30;
    long requestsPerDay = 0;           // 0 = unlimited (set to your plan's RPD)
    uint64_t maxRateLimitWaitMs = 3000;  // abort instead of waiting longer
    bool useDecisionCache = true;      // exact (command, screen, history) memo
    // Bucket shaping: run at a utilisation fraction of documented limits,
    // smoothed over a short window so a full minute of quota cannot burst
    // in one second (smoother pacing -> fewer provider 429s -> less waste).
    double bucketUtilization = 0.9;
    double bucketSmoothWindowSec = 60;
    // Compression adaptation: try the tight budget first; escalate to the
    // full budget (and full screens) permanently for the run on any
    // execute/verify failure. Cheap path is safe because it is verified.
    bool useAdaptiveCompression = true;
    size_t adaptiveFirstBudget = 220;
    bool useDeltaScreens = true;       // step>0: changed nodes + id index
    // Learned rules: verified brain decisions compiled to local rules.
    bool useLearnedRules = true;
    std::string learnedRulesPath;      // empty = in-memory only
    size_t maxLearnedRules = 512;
    bool useDelegateMemo = true;       // skip fast tier when routing is known
    bool useNegativeMemo = true;       // don't re-execute known-failed actions
};

// ---- small fast string helpers (hot path: no allocation where avoidable) ----

inline std::string toLowerCopy(std::string_view s) {
    std::string out(s);
    for (auto& c : out) c = (char)std::tolower((unsigned char)c);
    return out;
}

// Case-insensitive substring test; `needleLower` must already be lowercase.
inline bool containsCi(std::string_view hay, std::string_view needleLower) {
    if (needleLower.empty()) return true;
    if (needleLower.size() > hay.size()) return false;
    for (size_t i = 0; i + needleLower.size() <= hay.size(); i++) {
        size_t j = 0;
        while (j < needleLower.size() &&
               std::tolower((unsigned char)hay[i + j]) == needleLower[j]) j++;
        if (j == needleLower.size()) return true;
    }
    return false;
}

inline size_t estimateTokens(std::string_view s) { return (s.size() + 3) / 4; }

inline std::string truncateStr(std::string_view s, size_t maxChars) {
    if (s.size() <= maxChars) return std::string(s);
    return std::string(s.substr(0, maxChars)) + "...";
}

// Lowercase alphanumeric words of length >= 3, minus stopwords. Used for
// tree ranking and rule matching.
inline std::vector<std::string> tokenizeWords(std::string_view s) {
    static const char* kStop[] = {"the","and","then","please","click","press","tap",
                                  "select","open","find","into","with","this","that"};
    std::vector<std::string> out;
    std::string cur;
    auto flush = [&]() {
        if (cur.size() >= 3) {
            for (auto w : kStop) if (cur == w) { cur.clear(); return; }
            out.push_back(cur);
        }
        cur.clear();
    };
    for (char ch : s) {
        unsigned char c = (unsigned char)ch;
        if (std::isalnum(c)) cur.push_back((char)std::tolower(c));
        else flush();
    }
    flush();
    return out;
}

inline bool isInteractiveRole(const std::string& role) {
    return role == "button" || role == "textbox" || role == "link" ||
           role == "checkbox" || role == "combobox" || role == "menuitem" ||
           role == "radio" || role == "tab" || role == "slider";
}

}  // namespace galileo
