#include "galileo/learned_rules.hpp"
#include "galileo/json.hpp"
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <sstream>

namespace galileo {

std::string LearnedRules::normalizeCommand(const std::string& s) {
    std::string out;
    bool lastSpace = true;  // also trims leading space
    for (char ch : s) {
        unsigned char c = (unsigned char)ch;
        if (std::isalnum(c)) {
            out.push_back((char)std::tolower(c));
            lastSpace = false;
        } else if (!lastSpace) {
            out.push_back(' ');
            lastSpace = true;
        }
    }
    while (!out.empty() && out.back() == ' ') out.pop_back();
    return out;
}

void LearnedRules::remember(const std::string& transcript,
                            const UiSnapshot& snapBefore, const Action& action) {
    if (action.type == ActionType::Shell || action.type == ActionType::Delegate ||
        action.type == ActionType::Done)
        return;  // shell always fresh+confirmed; delegate/done are routing
    Entry e;
    e.command = normalizeCommand(transcript);
    e.app = snapBefore.app;
    e.action = action;
    if (action.type == ActionType::Click || action.type == ActionType::Type) {
        const UiNode* n = snapBefore.findById(action.id);
        if (!n) return;
        e.hasFingerprint = true;
        e.fingerprint = n->fingerprint();
    }
    // Refresh-in-place: newest wins for identical (command, fingerprint).
    for (size_t i = 0; i < entries_.size(); i++) {
        if (entries_[i].command == e.command &&
            entries_[i].hasFingerprint == e.hasFingerprint &&
            entries_[i].fingerprint == e.fingerprint &&
            entries_[i].app == e.app) {
            entries_.erase(entries_.begin() + (long)i);
            break;
        }
    }
    entries_.push_back(std::move(e));
    while (entries_.size() > maxEntries_) entries_.erase(entries_.begin());
    if (!path_.empty()) save(path_);  // best-effort persistence
}

std::optional<Action> LearnedRules::tryMatch(const std::string& transcript,
                                             const UiSnapshot& snap) const {
    std::string sig = normalizeCommand(transcript);
    for (auto it = entries_.rbegin(); it != entries_.rend(); ++it) {
        if (it->command != sig) continue;
        if (!it->app.empty() && it->app != snap.app) continue;
        if (it->hasFingerprint) {
            const UiNode* n = snap.findByFingerprint(it->fingerprint);
            if (!n) continue;  // element changed/gone -> don't guess
            Action a = it->action;
            a.id = n->id;  // fresh id for the current tree
            return a;
        }
        return it->action;
    }
    return std::nullopt;
}

bool LearnedRules::load(const std::string& path) {
    std::ifstream in(path);
    if (!in) return false;
    std::ostringstream ss;
    ss << in.rdbuf();
    try {
        JsonValue v = parseJson(ss.str());
        if (v.type != JsonValue::Type::Arr) return false;
        entries_.clear();
        for (auto& el : v.arr) {
            const JsonValue* cmd = el.find("cmd");
            const JsonValue* act = el.find("action");
            if (!cmd || !act) continue;
            Entry e;
            e.command = cmd->asString();
            const JsonValue* app = el.find("app");
            e.app = app ? app->asString() : "";
            const JsonValue* fp = el.find("fp");
            if (fp && fp->type == JsonValue::Type::Str && !fp->str.empty()) {
                e.hasFingerprint = true;
                e.fingerprint = std::strtoull(fp->str.c_str(), nullptr, 16);
            }
            e.action = parseAction(act->asString());
            entries_.push_back(std::move(e));
        }
        while (entries_.size() > maxEntries_) entries_.erase(entries_.begin());
        path_ = path;
        return true;
    } catch (...) {
        entries_.clear();
        return false;
    }
}

bool LearnedRules::save(const std::string& path) const {
    std::ostringstream o;
    o << "[";
    for (size_t i = 0; i < entries_.size(); i++) {
        const Entry& e = entries_[i];
        if (i) o << ",";
        char fpbuf[24];
        std::snprintf(fpbuf, sizeof(fpbuf), "%016llx",
                      (unsigned long long)e.fingerprint);
        o << "{\"cmd\":\"" << jsonEscape(e.command) << "\","
          << "\"app\":\"" << jsonEscape(e.app) << "\","
          << "\"fp\":\"" << (e.hasFingerprint ? fpbuf : "") << "\","
          << "\"action\":\"" << jsonEscape(actionToJson(e.action)) << "\"}";
    }
    o << "]";
    std::ofstream out(path, std::ios::trunc);
    if (!out) return false;
    out << o.str();
    return (bool)out;
}

}  // namespace galileo
