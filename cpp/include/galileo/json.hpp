#pragma once
// Minimal JSON parser/serializer sufficient for LLM action payloads and
// Groq responses (objects, arrays, strings, numbers, bools, null).
// Deliberately dependency-free so the core builds with stock g++/MSVC/clang.
// For production HTTP payloads nlohmann/json is a drop-in upgrade path.
#include "galileo/types.hpp"
#include <stdexcept>
#include <utility>
#include <vector>

namespace galileo {

struct JsonValue {
    enum class Type { Null, Bool, Num, Str, Arr, Obj } type = Type::Null;
    bool boolean = false;
    double number = 0;
    std::string str;
    std::vector<JsonValue> arr;
    std::vector<std::pair<std::string, JsonValue>> obj;

    const JsonValue* find(const std::string& key) const {
        if (type != Type::Obj) return nullptr;
        for (auto& kv : obj) if (kv.first == key) return &kv.second;
        return nullptr;
    }
    std::string asString(const std::string& dflt = "") const {
        return type == Type::Str ? str : dflt;
    }
    long asInt(long dflt = 0) const {
        return type == Type::Num ? (long)number : dflt;
    }
};

JsonValue parseJson(const std::string& text);  // throws std::runtime_error
std::string jsonEscape(const std::string& s);
std::string actionToJson(const Action& a);
Action parseAction(const std::string& json);   // throws on malformed/unknown
// Parse a reply that may be a single action or a batch:
// {"tool":"batch","actions":[{...},{...}]}. Throws on malformed/unknown.
std::vector<Action> parseActions(const std::string& json);
Action actionFromValue(const JsonValue& v);    // throws on malformed/unknown

}  // namespace galileo
