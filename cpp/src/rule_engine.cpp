#include "galileo/rule_engine.hpp"
#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <set>

namespace galileo {
namespace {

#if defined(__APPLE__)
constexpr const char* kMod = "cmd";
#else
constexpr const char* kMod = "ctrl";
#endif

std::set<std::string> wordSet(const std::string& lower) {
    std::set<std::string> out;
    for (auto& w : tokenizeWords(lower)) out.insert(w);
    // tokenizeWords drops <3 chars and stopwords; also add raw short words
    // for shortcut verbs ("go", "up") detection.
    std::string cur;
    auto flush = [&]() { if (!cur.empty()) out.insert(cur); cur.clear(); };
    for (char c : lower) {
        if (std::isalnum((unsigned char)c)) cur.push_back(c);
        else flush();
    }
    flush();
    return out;
}

bool parseIntToken(const std::string& lower, int& out) {
    std::string cur;
    for (size_t i = 0; i <= lower.size(); i++) {
        char c = i < lower.size() ? lower[i] : ' ';
        if (std::isdigit((unsigned char)c)) cur.push_back(c);
        else if (!cur.empty()) { out = std::atoi(cur.c_str()); return true; }
    }
    return false;
}

int numberWord(const std::string& w) {
    if (w == "one") return 1;
    if (w == "two") return 2;
    if (w == "three") return 3;
    if (w == "four") return 4;
    if (w == "five") return 5;
    if (w == "ten") return 10;
    return 0;
}

// Best interactive node whose name contains the most query words.
// Returns node only if it strictly beats the runner-up (no ties).
const UiNode* bestMatch(const UiSnapshot& snap, const std::vector<std::string>& words,
                        bool textOnly, int& bestScore) {
    const UiNode* best = nullptr;
    bestScore = 0;
    int second = 0;
    for (auto& n : snap.nodes) {
        if (!n.enabled || n.offscreen || !isInteractiveRole(n.role)) continue;
        if (textOnly && n.role != "textbox" && n.role != "combobox") continue;
        int score = 0;
        for (auto& w : words) if (containsCi(n.name, w)) score++;
        if (score > bestScore) { second = bestScore; bestScore = score; best = &n; }
        else if (score > second) { second = score; }
    }
    if (!best || bestScore == 0 || second == bestScore) return nullptr;
    return best;
}

std::string trim(const std::string& s) {
    size_t a = 0, b = s.size();
    while (a < b && std::isspace((unsigned char)s[a])) a++;
    while (b > a && std::isspace((unsigned char)s[b - 1])) b--;
    return s.substr(a, b - a);
}

}  // namespace

RuleEngine::Result RuleEngine::tryRule(const std::string& transcript,
                                       const UiSnapshot& snap) const {
    Result r;
    std::string lower = toLowerCopy(transcript);
    auto words = wordSet(lower);

    // --- open URL: explicit http(s)/www token ---
    {
        std::string cur;
        for (size_t i = 0; i <= lower.size(); i++) {
            char c = i < lower.size() ? lower[i] : ' ';
            if (!std::isspace((unsigned char)c) && c != '"' && c != '\'') cur.push_back(c);
            else {
                if (cur.rfind("http://", 0) == 0 || cur.rfind("https://", 0) == 0 ||
                    cur.rfind("www.", 0) == 0) {
                    r.matched = true;
                    r.why = "url token";
                    r.action = Action::openUrl(
                        cur.rfind("http", 0) == 0 ? cur : "https://" + cur);
                    return r;
                }
                cur.clear();
            }
        }
    }

    // --- scroll (but "reload/refresh the page" is a reload, handled below) ---
    if ((words.count("scroll") || words.count("page")) &&
        !words.count("reload") && !words.count("refresh")) {
        int amount = 3;
        int parsed;
        if (parseIntToken(lower, parsed)) amount = parsed;
        else {
            for (auto& w : words) if (int nw = numberWord(w)) { amount = nw; break; }
        }
        if (words.count("page")) amount = 10;
        ScrollDir dir = (words.count("up") && !words.count("down")) ? ScrollDir::Up
                                                                     : ScrollDir::Down;
        r.matched = true;
        r.why = "scroll phrase";
        r.action = Action::scroll(dir, amount);
        return r;
    }

    // --- type X into Y / fill Y with X ---
    {
        size_t intoPos = lower.find(" into ");
        size_t withPos = lower.find(" with ");
        if (lower.rfind("type ", 0) == 0 && intoPos != std::string::npos) {
            std::string text = trim(transcript.substr(5, intoPos - 5));
            std::string field = lower.substr(intoPos + 6);
            int score;
            if (const UiNode* n = bestMatch(snap, tokenizeWords(field), true, score)) {
                r.matched = true;
                r.why = "type-into unique textbox";
                r.action = Action::typeText(n->id, text);
                return r;
            }
        } else if (lower.rfind("fill ", 0) == 0 && withPos != std::string::npos) {
            std::string field = lower.substr(5, withPos - 5);
            std::string text = trim(transcript.substr(withPos + 6));
            int score;
            if (const UiNode* n = bestMatch(snap, tokenizeWords(field), true, score)) {
                r.matched = true;
                r.why = "fill unique textbox";
                r.action = Action::typeText(n->id, text);
                return r;
            }
        }
    }

    // --- press enter (before generic click) ---
    if (words.count("enter")) {
        r.matched = true;
        r.why = "press enter";
        r.action = Action::shortcut({"enter"});
        return r;
    }

    // --- navigation / window shortcuts ---
    if (words.count("back")) {
        r.matched = true; r.why = "go back";
        r.action = Action::shortcut({"alt", "left"});
        return r;
    }
    if (words.count("reload") || words.count("refresh")) {
        r.matched = true; r.why = "reload/refresh";
        r.action = Action::shortcut({"f5"});
        return r;
    }
    if (words.count("new") && words.count("tab")) {
        r.matched = true; r.why = "new tab";
        r.action = Action::shortcut({kMod, "t"});
        return r;
    }
    if (words.count("undo")) {
        r.matched = true; r.why = "undo";
        r.action = Action::shortcut({kMod, "z"});
        return r;
    }
    if (words.count("redo")) {
        r.matched = true; r.why = "redo";
        r.action = Action::shortcut({kMod, "shift", "z"});
        return r;
    }

    // --- common shortcuts ---
    auto shortcutRule = [&](const std::string& verb, std::vector<std::string> keys,
                            const char* why) -> bool {
        if (!words.count(verb)) return false;
        r.matched = true;
        r.why = why;
        r.action = Action::shortcut(std::move(keys));
        return true;
    };
    if (shortcutRule("copy", {kMod, "c"}, "copy")) return r;
    if (shortcutRule("paste", {kMod, "v"}, "paste")) return r;
    if (shortcutRule("cut", {kMod, "x"}, "cut")) return r;
    if (words.count("select") && words.count("all")) {
        r.matched = true; r.why = "select all";
        r.action = Action::shortcut({kMod, "a"});
        return r;
    }
    if (words.count("close") && (words.count("window") || words.count("tab"))) {
        r.matched = true; r.why = "close window/tab";
        r.action = Action::shortcut({kMod, "w"});
        return r;
    }

    // --- click / press / tap / select <what> ---
    for (const char* verb : {"click ", "press ", "tap ", "select "}) {
        size_t pos = lower.find(verb);
        if (pos == std::string::npos) continue;
        std::string rest = lower.substr(pos + std::string(verb).size());
        // strip trailing punctuation/words like "button"
        auto q = tokenizeWords(rest);
        int score;
        const UiNode* n = bestMatch(snap, q, false, score);
        if (n) {
            r.matched = true;
            r.why = std::string("unique element match for '") + verb + "...'";
            r.action = Action::click(n->id);
            return r;
        }
        return r;  // verb present but ambiguous/no match -> defer to brain
    }

    return r;
}

}  // namespace galileo
