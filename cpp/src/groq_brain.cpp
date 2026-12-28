#include "galileo/groq_brain.hpp"
#include "galileo/json.hpp"
#include <sstream>

#ifdef GALILEO_HAVE_CURL
#include <curl/curl.h>
namespace {
size_t writeCb(char* data, size_t size, size_t nmemb, void* userdata) {
    auto* out = static_cast<std::string*>(userdata);
    out->append(data, size * nmemb);
    return size * nmemb;
}
}  // namespace
#endif

namespace galileo {

GroqBrain::GroqBrain(std::string apiKey, Config cfg, std::string baseUrl)
    : apiKey_(std::move(apiKey)), baseUrl_(std::move(baseUrl)),
      fastModel_(cfg.fastModel), plannerModel_(cfg.plannerModel) {
#ifdef GALILEO_HAVE_CURL
    curl_ = curl_easy_init();
#endif
}

GroqBrain::~GroqBrain() {
#ifdef GALILEO_HAVE_CURL
    if (curl_) curl_easy_cleanup(static_cast<CURL*>(curl_));
#endif
}

Action GroqBrain::nextAction(const BrainRequest& req) {
    ++calls_;
#ifndef GALILEO_HAVE_CURL
    (void)req;
    throw std::runtime_error(
        "GroqBrain compiled without libcurl: build with -DGALILEO_HAVE_CURL "
        "(curl headers + -lcurl), or run with MockBrain");
#else
    if (!curl_) throw std::runtime_error("curl_easy_init failed");
    CURL* curl = static_cast<CURL*>(curl_);
    const std::string& model = req.usePlanner ? plannerModel_ : fastModel_;

    std::ostringstream hist;
    hist << "[";
    for (size_t i = 0; i < req.history.size(); i++) {
        if (i) hist << ",";
        hist << actionToJson(req.history[i]);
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
    std::string payload = body.str();
    curl_easy_reset(curl);
    curl_easy_setopt(curl, CURLOPT_URL, url.c_str());
    curl_easy_setopt(curl, CURLOPT_HTTPHEADER, headers);
    curl_easy_setopt(curl, CURLOPT_POSTFIELDS, payload.c_str());
    curl_easy_setopt(curl, CURLOPT_POSTFIELDSIZE, (long)payload.size());
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, writeCb);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, &response);
    curl_easy_setopt(curl, CURLOPT_TIMEOUT, 10L);
    CURLcode rc = curl_easy_perform(curl);
    long code = 0;
    if (rc == CURLE_OK) curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &code);
    curl_slist_free_all(headers);
    if (rc != CURLE_OK)
        throw std::runtime_error(std::string("groq transport error: ") +
                                 curl_easy_strerror(rc));
    if (code < 200 || code >= 300)
        throw std::runtime_error("groq HTTP " + std::to_string(code) + ": " +
                                 response.substr(0, 400));
    JsonValue v = parseJson(response);
    const JsonValue* choices = v.find("choices");
    if (!choices || choices->type != JsonValue::Type::Arr || choices->arr.empty())
        throw std::runtime_error("groq reply missing choices");
    const JsonValue* msg = choices->arr[0].find("message");
    const JsonValue* content = msg ? msg->find("content") : nullptr;
    if (!content || content->type != JsonValue::Type::Str)
        throw std::runtime_error("groq reply missing message.content");
    return parseAction(content->str);
#endif
}

}  // namespace galileo
