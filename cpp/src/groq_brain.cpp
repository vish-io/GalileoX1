#include "galileo/groq_brain.hpp"
#include "galileo/json.hpp"
#include "galileo/token_bucket.hpp"
#include <cctype>
#include <sstream>

#ifdef GALILEO_HAVE_CURL
#include <curl/curl.h>
namespace {
size_t writeCb(char* data, size_t size, size_t nmemb, void* userdata) {
    auto* out = static_cast<std::string*>(userdata);
    out->append(data, size * nmemb);
    return size * nmemb;
}
size_t headerCb(char* data, size_t size, size_t nmemb, void* userdata) {
    auto* out = static_cast<std::string*>(userdata);
    out->append(data, size * nmemb);
    return size * nmemb;
}
// Parse an integer-valued header ("name: 123") case-insensitively; -1 absent.
long headerInt(const std::string& headers, const char* name) {
    std::string low;
    low.reserve(headers.size());
    for (char c : headers) low.push_back((char)std::tolower((unsigned char)c));
    std::string key = std::string(name) + ":";
    size_t pos = low.find(key);
    if (pos == std::string::npos) return -1;
    pos += key.size();
    while (pos < low.size() && std::isspace((unsigned char)low[pos])) pos++;
    long v = 0;
    bool any = false;
    while (pos < low.size() && std::isdigit((unsigned char)low[pos])) {
        v = v * 10 + (low[pos] - '0');
        pos++;
        any = true;
    }
    return any ? v : -1;
}
std::string historyDigest(const galileo::Action& a) {
    using galileo::ActionType;
    switch (a.type) {
        case ActionType::Click: return "click#" + std::to_string(a.id);
        case ActionType::Type:
            return "type#" + std::to_string(a.id) + ":\"" + a.text.substr(0, 30) + "\"";
        case ActionType::Scroll:
            return std::string("scroll:") + (a.dir == galileo::ScrollDir::Up ? "up" : "down") +
                   ":" + std::to_string(a.amount);
        case ActionType::Shortcut: {
            std::string out = "shortcut:";
            for (size_t i = 0; i < a.keys.size(); i++) { if (i) out += "+"; out += a.keys[i]; }
            return out;
        }
        case ActionType::OpenUrl: return "open_url:" + a.url;
        case ActionType::Shell: return "shell:" + a.cmd;
        case ActionType::Delegate: return "delegate";
        case ActionType::Done: return "done:\"" + a.reply.substr(0, 40) + "\"";
    }
    return "?";
}
}  // namespace
#endif

namespace galileo {

GroqBrain::GroqBrain(std::string apiKey, Config cfg, std::string baseUrl,
                     std::string modelOverride)
    : apiKey_(std::move(apiKey)), baseUrl_(std::move(baseUrl)),
      fastModel_(cfg.fastModel), plannerModel_(cfg.plannerModel),
      modelOverride_(std::move(modelOverride)) {
#ifdef GALILEO_HAVE_CURL
    curl_ = curl_easy_init();
#endif
}

GroqBrain::~GroqBrain() {
#ifdef GALILEO_HAVE_CURL
    if (curl_) curl_easy_cleanup(static_cast<CURL*>(curl_));
#endif
}

std::vector<Action> GroqBrain::nextActions(const BrainRequest& req) {
    ++calls_;
#ifndef GALILEO_HAVE_CURL
    (void)req;
    throw std::runtime_error(
        "GroqBrain compiled without libcurl: build with -DGALILEO_HAVE_CURL "
        "(curl headers + -lcurl), or run with MockBrain");
#else
    if (!curl_) throw std::runtime_error("curl_easy_init failed");
    CURL* curl = static_cast<CURL*>(curl_);
    const std::string& model = !modelOverride_.empty()
                                   ? modelOverride_
                                   : (req.usePlanner ? plannerModel_ : fastModel_);

    std::ostringstream hist;
    hist << "[";
    for (size_t i = 0; i < req.history.size(); i++) {
        if (i) hist << ",";
        hist << historyDigest(req.history[i]);  // compact: actions, not payloads
    }
    hist << "]";

    std::string user = "Command: " + req.command + "\nScreen:\n" + req.screen +
                       "\nHistory: " + hist.str();
    if (!req.repairNote.empty())
        user += "\nPrevious reply was invalid (" + req.repairNote +
                "). Output ONLY corrected JSON.";

    std::ostringstream body;
    body << "{\"model\":\"" << jsonEscape(model) << "\","
         << "\"messages\":["
         << "{\"role\":\"system\",\"content\":\""
         << "You are a fast desktop OS agent. Given the user voice command and "
           "the visible UI elements, output ONLY valid JSON for the next action. "
           "Tools: click{id}, type{id,text}, scroll{dir,amount}, "
           "shortcut{keys}, open_url{url}, shell{cmd}, delegate{reason} for "
           "multi-step tasks, done{reply}.\""
         << "},"
         << "{\"role\":\"user\",\"content\":\"" << jsonEscape(user) << "\"}],"
         << "\"response_format\":{\"type\":\"json_object\"},"
         << "\"temperature\":0.0,\"max_tokens\":" << req.maxTokens << "}";

    std::string url = baseUrl_;
    while (!url.empty() && url.back() == '/') url.pop_back();
    url += "/chat/completions";
    std::string auth = "Authorization: Bearer " + apiKey_;
    struct curl_slist* headers = nullptr;
    headers = curl_slist_append(headers, "Content-Type: application/json");
    headers = curl_slist_append(headers, auth.c_str());

    std::string response;
    std::string responseHeaders;
    std::string payload = body.str();
    curl_easy_reset(curl);
    curl_easy_setopt(curl, CURLOPT_URL, url.c_str());
    curl_easy_setopt(curl, CURLOPT_HTTPHEADER, headers);
    curl_easy_setopt(curl, CURLOPT_POSTFIELDS, payload.c_str());
    curl_easy_setopt(curl, CURLOPT_POSTFIELDSIZE, (long)payload.size());
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, writeCb);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, &response);
    curl_easy_setopt(curl, CURLOPT_HEADERFUNCTION, headerCb);
    curl_easy_setopt(curl, CURLOPT_HEADERDATA, &responseHeaders);
    curl_easy_setopt(curl, CURLOPT_TIMEOUT, 10L);
    CURLcode rc = curl_easy_perform(curl);
    long code = 0;
    if (rc == CURLE_OK) curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &code);
    curl_slist_free_all(headers);
    // Rate-limit telemetry: the orchestrator's retry logic parses
    // "retry-after:" out of error text, ladder fallbacks key off 429.
    lastRetryAfterSec_ = parseRetryAfterSec(responseHeaders);
    lastRemainingTokens_ = headerInt(responseHeaders, "x-ratelimit-remaining-tokens");
    lastRemainingRequests_ =
        headerInt(responseHeaders, "x-ratelimit-remaining-requests");
    if (rc != CURLE_OK)
        throw std::runtime_error(std::string("groq transport error: ") +
                                 curl_easy_strerror(rc));
    if (code < 200 || code >= 300) {
        std::string extra;
        if (lastRetryAfterSec_ >= 0)
            extra += " retry-after: " + std::to_string(lastRetryAfterSec_) + "s";
        if (lastRemainingTokens_ >= 0)
            extra += " remaining-tokens: " + std::to_string(lastRemainingTokens_);
        throw std::runtime_error("groq HTTP " + std::to_string(code) + extra +
                                 ": " + response.substr(0, 400));
    }
    JsonValue v = parseJson(response);
    const JsonValue* choices = v.find("choices");
    if (!choices || choices->type != JsonValue::Type::Arr || choices->arr.empty())
        throw std::runtime_error("groq reply missing choices");
    const JsonValue* msg = choices->arr[0].find("message");
    const JsonValue* content = msg ? msg->find("content") : nullptr;
    if (!content || content->type != JsonValue::Type::Str)
        throw std::runtime_error("groq reply missing message.content");
    return parseActions(content->str);  // single action or {"tool":"batch",...}
#endif
}

std::unique_ptr<LadderBrain> makeGroqLadder(const std::string& apiKey,
                                            const Config& cfg,
                                            const std::string& baseUrl) {
    auto ladder = std::make_unique<LadderBrain>();
    const std::vector<std::string> fast =
        cfg.fastModelChain.empty() ? std::vector<std::string>{cfg.fastModel}
                                   : cfg.fastModelChain;
    const std::vector<std::string> planner =
        cfg.plannerModelChain.empty()
            ? std::vector<std::string>{cfg.plannerModel}
            : cfg.plannerModelChain;
    for (const std::string& m : fast)
        ladder->addFast(std::make_unique<GroqBrain>(apiKey, cfg, baseUrl, m));
    for (const std::string& m : planner)
        ladder->addPlanner(
            std::make_unique<GroqBrain>(apiKey, cfg, baseUrl, m));
    return ladder;
}


Action GroqBrain::nextAction(const BrainRequest& req) {
    std::vector<Action> v = nextActions(req);
    if (v.empty()) throw std::runtime_error("groq reply contained no actions");
    return v[0];
}

}  // namespace galileo
