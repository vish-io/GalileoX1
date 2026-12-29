// GroqBrain transports:
//   - libcurl when GALILEO_HAVE_CURL (Linux/macOS dev builds), one
//     long-lived easy handle reused across calls (TLS/TCP kept warm).
//   - WinHTTP on Windows (no curl dependency for the shipped exe):
//     same agent string/timeouts/manual URL parse as groq_key.cpp's
//     proven WinHTTP transport. Response headers are read back raw so
//     rate-limit telemetry works identically on both transports.
#include "galileo/groq_brain.hpp"
#include "galileo/json.hpp"
#include "galileo/token_bucket.hpp"
#include <cctype>
#include <sstream>

namespace {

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
}  // namespace
#elif defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <winhttp.h>
namespace {

// UTF-8 -> UTF-16 (empty on conversion failure).
std::wstring widenUtf8(const std::string& s) {
    if (s.empty()) return {};
    int n = ::MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), nullptr, 0);
    if (n <= 0) return {};
    std::wstring w((size_t)n, L'\0');
    if (::MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), &w[0], n) != n)
        return {};
    return w;
}

std::string narrowUtf8(const wchar_t* data, size_t len) {
    if (!len) return {};
    int n = ::WideCharToMultiByte(CP_UTF8, 0, data, (int)len, nullptr, 0, nullptr, nullptr);
    if (n <= 0) return {};
    std::string s((size_t)n, '\0');
    if (::WideCharToMultiByte(CP_UTF8, 0, data, (int)len, &s[0], n, nullptr, nullptr) != n)
        return {};
    return s;
}

struct ParsedUrl {
    bool secure = false;
    std::string host;
    int port = 0;
    std::string path = "/";
};

// Minimal scheme://host[:port]/path parser (same approach as
// groq_key.cpp: avoids WinHttpCrackUrl / URL_COMPONENTS, which some
// WinHTTP headers — e.g. Wine's — do not provide).
bool parseUrl(const std::string& url, ParsedUrl& out) {
    const size_t sp = url.find("://");
    if (sp == std::string::npos) return false;
    std::string scheme = url.substr(0, sp);
    for (auto& c : scheme) c = (char)std::tolower((unsigned char)c);
    if (scheme != "http" && scheme != "https") return false;
    out.secure = scheme == "https";
    out.port = out.secure ? 443 : 80;
    const std::string rest = url.substr(sp + 3);
    const size_t slash = rest.find('/');
    std::string authority = slash == std::string::npos ? rest : rest.substr(0, slash);
    out.path = slash == std::string::npos ? "/" : rest.substr(slash);
    const size_t at = authority.rfind('@');
    if (at != std::string::npos) authority = authority.substr(at + 1);
    auto parsePort = [](const std::string& digits, int fallback) {
        int p = 0;
        for (char c : digits)
            if (c >= '0' && c <= '9') p = p * 10 + (c - '0');
        return p > 0 ? p : fallback;
    };
    if (!authority.empty() && authority[0] == '[') {
        const size_t rb = authority.find(']');
        if (rb == std::string::npos) return false;
        out.host = authority.substr(0, rb + 1);
        if (rb + 1 < authority.size() && authority[rb + 1] == ':')
            out.port = parsePort(authority.substr(rb + 2), out.port);
    } else {
        const size_t colon = authority.rfind(':');
        if (colon != std::string::npos) {
            out.host = authority.substr(0, colon);
            out.port = parsePort(authority.substr(colon + 1), out.port);
        } else {
            out.host = authority;
        }
    }
    return !out.host.empty() && out.port > 0;
}

// POST JSON via WinHTTP. On success returns true and fills code/body/
// rawHeaders (CRLF text, for telemetry parsing). On transport failure
// returns false and sets err (Win32 error code as decimal text).
bool winHttpPost(const std::string& url, const std::string& bearerKey,
                 const std::string& body, long& code, std::string& respBody,
                 std::string& respHeaders, std::string& err) {
    code = 0;
    respBody.clear();
    respHeaders.clear();
    ParsedUrl u;
    if (!parseUrl(url, u)) { err = "bad URL: " + url; return false; }
    HINTERNET session = ::WinHttpOpen(L"GalileoX1-Setup/1.0",
                                      WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY,
                                      WINHTTP_NO_PROXY_NAME,
                                      WINHTTP_NO_PROXY_BYPASS, 0);
    if (!session) { err = std::to_string(::GetLastError()); return false; }
    ::WinHttpSetTimeouts(session, 10000, 10000, 10000, 10000);
    HINTERNET conn = ::WinHttpConnect(session, widenUtf8(u.host).c_str(),
                                      (INTERNET_PORT)u.port, 0);
    if (!conn) {
        err = std::to_string(::GetLastError());
        ::WinHttpCloseHandle(session);
        return false;
    }
    HINTERNET req = ::WinHttpOpenRequest(
        conn, L"POST", widenUtf8(u.path).c_str(), nullptr,
        WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES,
        u.secure ? WINHTTP_FLAG_SECURE : 0);
    if (!req) {
        err = std::to_string(::GetLastError());
        ::WinHttpCloseHandle(conn);
        ::WinHttpCloseHandle(session);
        return false;
    }
    std::wstring hdrs = L"Authorization: Bearer " + widenUtf8(bearerKey) +
                        L"Content-Type: application/json\r\n";
    ::WinHttpAddRequestHeaders(req, hdrs.c_str(), (DWORD)-1,
                               WINHTTP_ADDREQ_FLAG_ADD);
#if defined(WINHTTP_OPTION_REDIRECT_POLICY) && \
    defined(WINHTTP_REDIRECT_POLICY_NEVER)
    DWORD policy = WINHTTP_REDIRECT_POLICY_NEVER;
    ::WinHttpSetOption(req, WINHTTP_OPTION_REDIRECT_POLICY, &policy,
                       sizeof(policy));
#endif
    bool ok = ::WinHttpSendRequest(req, WINHTTP_NO_ADDITIONAL_HEADERS, 0,
                                   (LPVOID)body.data(), (DWORD)body.size(),
                                   (DWORD)body.size(), 0) &&
              ::WinHttpReceiveResponse(req, nullptr);
    if (ok) {
        // Status code.
        DWORD codeNum = 0;
        DWORD len = sizeof(codeNum);
        if (::WinHttpQueryHeaders(req, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
                                  WINHTTP_HEADER_NAME_BY_INDEX, &codeNum, &len,
                                  WINHTTP_NO_HEADER_INDEX))
            code = (long)codeNum;
        // Raw headers (status line + all headers as CRLF text).
        DWORD hlen = 0;
        ::WinHttpQueryHeaders(req, WINHTTP_QUERY_RAW_HEADERS_CRLF,
                              WINHTTP_HEADER_NAME_BY_INDEX, nullptr, &hlen,
                              WINHTTP_NO_HEADER_INDEX);
        if (hlen > 0) {
            std::wstring raw(hlen / sizeof(wchar_t), L'\0');
            DWORD want = (DWORD)(raw.size() * sizeof(wchar_t));
            DWORD got = want;
            if (::WinHttpQueryHeaders(req, WINHTTP_QUERY_RAW_HEADERS_CRLF,
                                      WINHTTP_HEADER_NAME_BY_INDEX, &raw[0],
                                      &got, WINHTTP_NO_HEADER_INDEX))
                respHeaders = narrowUtf8(raw.data(), got / sizeof(wchar_t));
        }
        // Body.
        for (;;) {
            DWORD avail = 0;
            if (!::WinHttpQueryDataAvailable(req, &avail)) { ok = false; break; }
            if (avail == 0) break;
            std::string chunk(avail, '\0');
            DWORD read = 0;
            if (!::WinHttpReadData(req, &chunk[0], avail, &read)) { ok = false; break; }
            chunk.resize(read);
            respBody += chunk;
        }
    }
    if (!ok) err = std::to_string(::GetLastError());
    ::WinHttpCloseHandle(req);
    ::WinHttpCloseHandle(conn);
    ::WinHttpCloseHandle(session);
    return ok;
}

}  // namespace
#endif  // GALILEO_HAVE_CURL / _WIN32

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
    const std::string payload = body.str();

    std::string response;
    std::string responseHeaders;
    long code = 0;
#if defined(GALILEO_HAVE_CURL)
    if (!curl_) throw std::runtime_error("curl_easy_init failed");
    {
        CURL* curl = static_cast<CURL*>(curl_);
        std::string auth = "Authorization: Bearer " + apiKey_;
        struct curl_slist* headers = nullptr;
        headers = curl_slist_append(headers, "Content-Type: application/json");
        headers = curl_slist_append(headers, auth.c_str());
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
        if (rc == CURLE_OK) curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &code);
        curl_slist_free_all(headers);
        if (rc != CURLE_OK)
            throw std::runtime_error(std::string("groq transport error: ") +
                                     curl_easy_strerror(rc));
    }
#elif defined(_WIN32)
    {
        std::string err;
        if (!winHttpPost(url, apiKey_, payload, code, response,
                         responseHeaders, err))
            throw std::runtime_error("groq transport error: WinHTTP error " +
                                     err);
    }
#else
    (void)code;
    throw std::runtime_error(
        "GroqBrain has no HTTP transport in this build: build with "
        "-DGALILEO_HAVE_CURL (libcurl) or on Windows (WinHTTP), or run "
        "with MockBrain");
#endif

    // Rate-limit telemetry: the orchestrator's retry logic parses
    // "retry-after:" out of error text, ladder fallbacks key off 429.
    lastRetryAfterSec_ = parseRetryAfterSec(responseHeaders);
    lastRemainingTokens_ = headerInt(responseHeaders, "x-ratelimit-remaining-tokens");
    lastRemainingRequests_ =
        headerInt(responseHeaders, "x-ratelimit-remaining-requests");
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
