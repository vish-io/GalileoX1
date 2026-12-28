#include "galileo/json.hpp"
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <sstream>

namespace galileo {
namespace {

struct Parser {
    const char* p;
    const char* end;
    const char* base;
    explicit Parser(const std::string& s)
        : p(s.data()), end(s.data() + s.size()), base(s.data()) {}

    [[noreturn]] void err(const std::string& m) {
        throw std::runtime_error("JSON parse error at offset " +
                                 std::to_string((long)(p - base)) + ": " + m);
    }
    void ws() { while (p < end && (*p == ' ' || *p == '\n' || *p == '\r' || *p == '\t')) p++; }
    char peek() { ws(); return p < end ? *p : '\0'; }
    void expect(char c) {
        ws();
        if (p >= end || *p != c) err(std::string("expected '") + c + "'");
        p++;
    }
    bool consume(const char* lit) {
        ws();
        size_t n = 0;
        while (lit[n]) n++;
        if ((size_t)(end - p) >= n && std::string(p, p + n) == lit) { p += n; return true; }
        return false;
    }
    std::string parseStringRaw() {
        expect('"');
        std::string out;
        while (p < end && *p != '"') {
            char c = *p++;
            if (c != '\\') { out.push_back(c); continue; }
            if (p >= end) err("unterminated escape");
            char e = *p++;
            switch (e) {
                case 'n': out.push_back('\n'); break;
                case 't': out.push_back('\t'); break;
                case 'r': out.push_back('\r'); break;
                case 'b': out.push_back('\b'); break;
                case 'f': out.push_back('\f'); break;
                case 'u': {
                    if (end - p < 4) err("bad \\u escape");
                    unsigned cp = 0;
                    for (int i = 0; i < 4; i++) {
                        char h = *p++;
                        cp <<= 4;
                        if (h >= '0' && h <= '9') cp += (unsigned)(h - '0');
                        else if (h >= 'a' && h <= 'f') cp += (unsigned)(h - 'a' + 10);
                        else if (h >= 'A' && h <= 'F') cp += (unsigned)(h - 'A' + 10);
                        else err("bad hex in \\u escape");
                    }
                    if (cp < 0x80) out.push_back((char)cp);
                    else if (cp < 0x800) {
                        out.push_back((char)(0xC0 | (cp >> 6)));
                        out.push_back((char)(0x80 | (cp & 0x3F)));
                    } else {
                        out.push_back((char)(0xE0 | (cp >> 12)));
                        out.push_back((char)(0x80 | ((cp >> 6) & 0x3F)));
                        out.push_back((char)(0x80 | (cp & 0x3F)));
                    }
                    break;
                }
                default: out.push_back(e); break;  // \" \\ \/ etc.
            }
        }
        if (p >= end) err("unterminated string");
        p++;  // closing quote
        return out;
    }
    JsonValue parseValue() {
        char c = peek();
        JsonValue v;
        if (c == '{') {
            p++; v.type = JsonValue::Type::Obj;
            if (peek() == '}') { p++; return v; }
            while (true) {
                std::string key = parseStringRaw();
                expect(':');
                v.obj.emplace_back(std::move(key), parseValue());
                if (peek() == ',') { p++; continue; }
                expect('}');
                break;
            }
            return v;
        }
        if (c == '[') {
            p++; v.type = JsonValue::Type::Arr;
            if (peek() == ']') { p++; return v; }
            while (true) {
                v.arr.push_back(parseValue());
                if (peek() == ',') { p++; continue; }
                expect(']');
                break;
            }
            return v;
        }
        if (c == '"') { v.type = JsonValue::Type::Str; v.str = parseStringRaw(); return v; }
        if (consume("true")) { v.type = JsonValue::Type::Bool; v.boolean = true; return v; }
        if (consume("false")) { v.type = JsonValue::Type::Bool; v.boolean = false; return v; }
        if (consume("null")) { return v; }
        // number
        ws();
        char* stop = nullptr;
        double d = std::strtod(p, &stop);
        if (stop == p) err("unexpected character");
        p = stop;
        v.type = JsonValue::Type::Num; v.number = d;
        return v;
    }
};

std::string scrollDirName(ScrollDir d) { return d == ScrollDir::Up ? "up" : "down"; }

}  // namespace

JsonValue parseJson(const std::string& text) {
    Parser ps(text);
    JsonValue v = ps.parseValue();
    ps.ws();
    if (ps.p != ps.end) throw std::runtime_error("JSON parse error: trailing characters");
    return v;
}

std::string jsonEscape(const std::string& s) {
    std::string out;
    out.reserve(s.size() + 2);
    for (char c : s) {
        switch (c) {
            case '"': out += "\\\""; break;
            case '\\': out += "\\\\"; break;
            case '\n': out += "\\n"; break;
            case '\r': out += "\\r"; break;
            case '\t': out += "\\t"; break;
            default:
                if ((unsigned char)c < 0x20) {
                    char buf[8];
                    std::snprintf(buf, sizeof(buf), "\\u%04x", (unsigned char)c);
                    out += buf;
                } else out.push_back(c);
        }
    }
    return out;
}

std::string actionToJson(const Action& a) {
    std::ostringstream o;
    auto qs = [](const std::string& s) { return "\"" + jsonEscape(s) + "\""; };
    switch (a.type) {
        case ActionType::Click: o << "{\"tool\":\"click\",\"id\":" << a.id << "}"; break;
        case ActionType::Type:
            o << "{\"tool\":\"type\",\"id\":" << a.id << ",\"text\":" << qs(a.text) << "}"; break;
        case ActionType::Scroll:
            o << "{\"tool\":\"scroll\",\"dir\":\"" << scrollDirName(a.dir)
              << "\",\"amount\":" << a.amount << "}"; break;
        case ActionType::Shortcut: {
            o << "{\"tool\":\"shortcut\",\"keys\":[";
            for (size_t i = 0; i < a.keys.size(); i++) { if (i) o << ","; o << qs(a.keys[i]); }
            o << "]}"; break;
        }
        case ActionType::OpenUrl: o << "{\"tool\":\"open_url\",\"url\":" << qs(a.url) << "}"; break;
        case ActionType::Shell: o << "{\"tool\":\"shell\",\"cmd\":" << qs(a.cmd) << "}"; break;
        case ActionType::Delegate:
            o << "{\"tool\":\"delegate\",\"reason\":" << qs(a.reason) << "}"; break;
        case ActionType::Done: o << "{\"tool\":\"done\",\"reply\":" << qs(a.reply) << "}"; break;
    }
    return o.str();
}

Action actionFromValue(const JsonValue& v) {
    if (v.type != JsonValue::Type::Obj) throw std::runtime_error("action must be a JSON object");
    const JsonValue* tool = v.find("tool");
    if (!tool || tool->type != JsonValue::Type::Str)
        throw std::runtime_error("action missing string field \"tool\"");
    const std::string& t = tool->str;
    auto getId = [&]() -> uint32_t {
        const JsonValue* id = v.find("id");
        if (!id || id->type != JsonValue::Type::Num)
            throw std::runtime_error("action \"" + t + "\" missing numeric \"id\"");
        return (uint32_t)id->number;
    };
    auto getStr = [&](const char* key) -> std::string {
        const JsonValue* x = v.find(key);
        if (!x || x->type != JsonValue::Type::Str)
            throw std::runtime_error("action \"" + t + "\" missing string \"" + key + "\"");
        return x->str;
    };
    Action a;
    if (t == "click") { a.type = ActionType::Click; a.id = getId(); }
    else if (t == "type") { a.type = ActionType::Type; a.id = getId(); a.text = getStr("text"); }
    else if (t == "scroll") {
        a.type = ActionType::Scroll;
        std::string d = getStr("dir");
        a.dir = (d == "up") ? ScrollDir::Up : ScrollDir::Down;
        const JsonValue* amt = v.find("amount");
        a.amount = amt ? (int)amt->number : 3;
    } else if (t == "shortcut") {
        a.type = ActionType::Shortcut;
        const JsonValue* ks = v.find("keys");
        if (!ks || ks->type != JsonValue::Type::Arr)
            throw std::runtime_error("shortcut missing array \"keys\"");
        for (auto& k : ks->arr) a.keys.push_back(k.asString());
    } else if (t == "open_url") { a.type = ActionType::OpenUrl; a.url = getStr("url"); }
    else if (t == "shell") { a.type = ActionType::Shell; a.cmd = getStr("cmd"); }
    else if (t == "delegate") {
        a.type = ActionType::Delegate;
        const JsonValue* r = v.find("reason");
        a.reason = r ? r->asString() : "";
    } else if (t == "done") { a.type = ActionType::Done; a.reply = getStr("reply"); }
    else throw std::runtime_error("unknown tool \"" + t + "\"");
    return a;
}

Action parseAction(const std::string& json) {
    return actionFromValue(parseJson(json));
}

std::vector<Action> parseActions(const std::string& json) {
    JsonValue v = parseJson(json);
    if (v.type == JsonValue::Type::Obj) {
        const JsonValue* tool = v.find("tool");
        if (tool && tool->type == JsonValue::Type::Str && tool->str == "batch") {
            const JsonValue* acts = v.find("actions");
            if (!acts || acts->type != JsonValue::Type::Arr)
                throw std::runtime_error("batch reply missing array \"actions\"");
            std::vector<Action> out;
            for (auto& el : acts->arr) out.push_back(actionFromValue(el));
            return out;
        }
    }
    return {actionFromValue(v)};
}

}  // namespace galileo
