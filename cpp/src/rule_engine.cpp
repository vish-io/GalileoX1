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
    if (w == "one" || w == "a" || w == "an") return 1;
    if (w == "two" || w == "couple") return 2;
    if (w == "three" || w == "few") return 3;
    if (w == "four") return 4;
    if (w == "five") return 5;
    if (w == "six") return 6;
    if (w == "seven") return 7;
    if (w == "eight") return 8;
    if (w == "nine") return 9;
    if (w == "ten") return 10;
    if (w == "eleven") return 11;
    if (w == "twelve") return 12;
    return 0;
}

// Edit distance <= 1 (one typo) between query token and a name word.
bool withinOneEdit(const std::string& a, const std::string& b) {
    if (a == b) return true;
    size_t la = a.size(), lb = b.size();
    if (la > lb + 1 || lb > la + 1) return false;
    size_t i = 0, j = 0;
    int edits = 0;
    while (i < la && j < lb) {
        if (a[i] == b[j]) { i++; j++; }
        else if (la == lb) { if (++edits > 1) return false; i++; j++; }
        else if (la < lb) { if (++edits > 1) return false; j++; }
        else { if (++edits > 1) return false; i++; }
    }
    edits += (int)((la - i) + (lb - j));
    return edits <= 1;
}

// Does query word match this node name? Exact substring, or (for longer
// words) a one-typo match against any word of the name — speech-recognition
// errors like "submitt"/"passwrod" still resolve, uniquely or not at all.
bool nameMatchesWord(const std::string& name, const std::string& wordLower) {
    if (containsCi(name, wordLower)) return true;
    if (wordLower.size() < 5) return false;
    std::string cur;
    auto flush = [&]() {
        bool hit = !cur.empty() && withinOneEdit(cur, wordLower);
        cur.clear();
        return hit;
    };
    for (char ch : name) {
        unsigned char c = (unsigned char)ch;
        if (std::isalnum(c)) cur.push_back((char)std::tolower(c));
        else if (flush()) return true;
    }
    return flush();
}

// Best interactive node by matched-word count. Returns node only if it
// strictly beats the runner-up (no ties -> defer to brain).
const UiNode* bestMatch(const UiSnapshot& snap, const std::vector<std::string>& words,
                        bool textOnly, int& bestScore) {
    const UiNode* best = nullptr;
    bestScore = 0;
    int second = 0;
    for (auto& n : snap.nodes) {
        if (!n.enabled || n.offscreen || !isInteractiveRole(n.role)) continue;
        if (textOnly && n.role != "textbox" && n.role != "combobox") continue;
        int score = 0;
        for (auto& w : words) if (nameMatchesWord(n.name, w)) score++;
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

std::vector<std::string> RuleEngine::splitClauses(const std::string& transcript) {
    std::vector<std::string> out;
    std::string lower = toLowerCopy(transcript);
    size_t pos = 0;
    while (true) {
        size_t andPos = lower.find(" and then ", pos);
        size_t sepLen = 10;
        if (andPos == std::string::npos) {
            andPos = lower.find(" then ", pos);
            sepLen = 6;
        }
        if (andPos == std::string::npos) {
            andPos = lower.find(" and ", pos);
            sepLen = 5;
        }
        if (andPos == std::string::npos) {
            std::string last = trim(transcript.substr(pos));
            if (!last.empty()) out.push_back(last);
            break;
        }
        std::string clause = trim(transcript.substr(pos, andPos - pos));
        if (!clause.empty()) out.push_back(clause);
        pos = andPos + sepLen;
    }
    if (out.empty()) out.push_back(transcript);
    return out;
}

RuleEngine::Result RuleEngine::tryRule(const std::string& transcript,
                                       const UiSnapshot& snap) const {
    std::vector<std::string> clauses = splitClauses(transcript);
    if (clauses.size() <= 1) return trySingle(transcript, snap);
    Result r;
    for (auto& clause : clauses) {
        Result one = trySingle(clause, snap);
        if (!one.matched) return Result{};  // partial composition -> no claim
        r.sequence.push_back(one.action);
    }
    r.matched = true;
    r.action = r.sequence.front();
    r.why = "composed clauses";
    return r;
}

RuleEngine::Result RuleEngine::trySingle(const std::string& transcript,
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
                    r.sequence = {r.action};
                    return r;
                }
                cur.clear();
            }
        }
    }

    // --- scroll (but "reload/refresh the page" is a reload, below) ---
    if ((words.count("scroll") || words.count("page")) &&
        !words.count("reload") && !words.count("refresh")) {
        int amount = 3;
        int parsed;
        if (parseIntToken(lower, parsed)) amount = parsed;
        else if (words.count("page")) amount = 10;  // "page down/up"
        else {
            for (auto& w : words) if (int nw = numberWord(w)) { amount = nw; break; }
        }
        ScrollDir dir = (words.count("up") && !words.count("down")) ? ScrollDir::Up
                                                                     : ScrollDir::Down;
        r.matched = true;
        r.why = "scroll phrase";
        r.action = Action::scroll(dir, amount);
        r.sequence = {r.action};
        return r;
    }

    // --- type/write/put X into Y, fill Y with X ---
    {
        static const char* kTypeVerbs[] = {"type ", "write ", "put "};
        bool handled = false;
        for (const char* verb : kTypeVerbs) {
            size_t vlen = std::string(verb).size();
            if (lower.rfind(verb, 0) != 0) continue;
            size_t intoPos = lower.find(" into ");
            if (intoPos == std::string::npos) continue;
            std::string text = trim(transcript.substr(vlen, intoPos - vlen));
            std::string field = lower.substr(intoPos + 6);
            int score;
            if (const UiNode* n = bestMatch(snap, tokenizeWords(field), true, score)) {
                r.matched = true;
                r.why = "type-into unique textbox";
                r.action = Action::typeText(n->id, text);
                r.sequence = {r.action};
                return r;
            }
            handled = true;
            break;
        }
        if (!handled && lower.rfind("fill ", 0) == 0) {
            size_t withPos = lower.find(" with ");
            if (withPos != std::string::npos) {
                std::string field = lower.substr(5, withPos - 5);
                std::string text = trim(transcript.substr(withPos + 6));
                int score;
                if (const UiNode* n = bestMatch(snap, tokenizeWords(field), true, score)) {
                    r.matched = true;
                    r.why = "fill unique textbox";
                    r.action = Action::typeText(n->id, text);
                    r.sequence = {r.action};
                    return r;
                }
            }
        }
    }

    // --- press enter (before generic click) ---
    if (words.count("enter")) {
        r.matched = true;
        r.why = "press enter";
        r.action = Action::shortcut({"enter"});
        r.sequence = {r.action};
        return r;
    }

    // --- navigation / window shortcuts ---
    auto setShortcut = [&](std::vector<std::string> keys, const char* why) {
        r.matched = true;
        r.why = why;
        r.action = Action::shortcut(std::move(keys));
        r.sequence = {r.action};
        return r;
    };
    if (words.count("back")) return setShortcut({"alt", "left"}, "go back");
    if (words.count("reload") || words.count("refresh"))
        return setShortcut({"f5"}, "reload/refresh");
    if (words.count("new") && words.count("tab"))
        return setShortcut({kMod, "t"}, "new tab");
    if (words.count("undo")) return setShortcut({kMod, "z"}, "undo");
    if (words.count("redo")) return setShortcut({kMod, "shift", "z"}, "redo");
    if (words.count("copy")) return setShortcut({kMod, "c"}, "copy");
    if (words.count("paste")) return setShortcut({kMod, "v"}, "paste");
    if (words.count("cut")) return setShortcut({kMod, "x"}, "cut");
    if (words.count("select") && words.count("all"))
        return setShortcut({kMod, "a"}, "select all");
    if (words.count("close") && (words.count("window") || words.count("tab")))
        return setShortcut({kMod, "w"}, "close window/tab");
    if (words.count("save") && words.size() <= 3)
        return setShortcut({kMod, "s"}, "save");

    // --- click / press / tap / hit / choose / pick / select <what> ---
    for (const char* verb : {"click ", "press ", "tap ", "hit ", "choose ",
                             "pick ", "select "}) {
        size_t pos = lower.find(verb);
        if (pos == std::string::npos) continue;
        std::string rest = lower.substr(pos + std::string(verb).size());
        auto q = tokenizeWords(rest);
        int score;
        const UiNode* n = bestMatch(snap, q, false, score);
        if (n) {
            r.matched = true;
            r.why = std::string("unique element match for '") + verb + "...'";
            r.action = Action::click(n->id);
            r.sequence = {r.action};
            return r;
        }
        return r;  // verb present but ambiguous/no match -> defer to brain
    }

    // --- noun-only click: the whole utterance names one element ---
    // ("the submit button": tokens match name and/or role; textboxes are
    // excluded — naming a field usually means typing intent)
    {
        auto q = tokenizeWords(transcript);
        if (!q.empty() && q.size() <= 4) {
            const UiNode* best = nullptr;
            int bestScore = 0, second = 0;
            for (auto& n : snap.nodes) {
                if (!n.enabled || n.offscreen || !isInteractiveRole(n.role)) continue;
                if (n.role == "textbox" || n.role == "combobox") continue;
                int score = 0;
                for (auto& w : q)
                    if (w == n.role || nameMatchesWord(n.name, w)) score++;
                if (score > bestScore) { second = bestScore; bestScore = score; best = &n; }
                else if (score > second) { second = score; }
            }
            if (best && bestScore == (int)q.size() && second < bestScore) {
                r.matched = true;
                r.why = "noun-only unique element match";
                r.action = Action::click(best->id);
                r.sequence = {r.action};
                return r;
            }
        }
    }

    return r;
}

}  // namespace galileo
