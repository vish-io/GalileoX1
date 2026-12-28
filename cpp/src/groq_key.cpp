#include "galileo/groq_key.hpp"
#include <cctype>
#include <cstdlib>
#include <fstream>
#include <sstream>

#ifdef GALILEO_HAVE_CURL
#include <curl/curl.h>
namespace {
size_t sinkCb(char*, size_t size, size_t nmemb, void*) { return size * nmemb; }
}  // namespace
#endif

#if defined(_WIN32) && !defined(GALILEO_HAVE_CURL)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <winhttp.h>
#ifdef _MSC_VER
#pragma comment(lib, "winhttp.lib")
#endif
#endif

namespace galileo {
namespace {
std::string trim(const std::string& s) {
    size_t a = 0, b = s.size();
    while (a < b && std::isspace((unsigned char)s[a])) a++;
    while (b > a && std::isspace((unsigned char)s[b - 1])) b--;
    return s.substr(a, b - a);
}
}  // namespace

#if defined(_WIN32) && !defined(GALILEO_HAVE_CURL)
namespace {
std::wstring widenAscii(const std::string& s) {
    if (s.empty()) return {};
    int n = ::MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), nullptr, 0);
    if (n <= 0) return {};
    std::wstring w((size_t)n, L'\0');
    ::MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), &w[0], n);
    return w;
}

struct ParsedHttpUrl {
    bool secure = false;
    std::string host;
    int port = 0;
    std::string path = "/";  // includes ?query when present
};

// Minimal scheme://host[:port]/path parser — avoids WinHttpCrackUrl and
// URL_COMPONENTS, which some WinHTTP headers (e.g. Wine's) don't provide.
bool parseHttpUrl(const std::string& url, ParsedHttpUrl& out) {
    const size_t sp = url.find("://");
    if (sp == std::string::npos) return false;
    std::string scheme = url.substr(0, sp);
    for (auto& c : scheme) c = (char)std::tolower((unsigned char)c);
    if (scheme != "http" && scheme != "https") return false;
    out.secure = scheme == "https";
    out.port = out.secure ? 443 : 80;
    const std::string rest = url.substr(sp + 3);
    const size_t slash = rest.find('/');
    std::string authority =
        slash == std::string::npos ? rest : rest.substr(0, slash);
    out.path = slash == std::string::npos ? "/" : rest.substr(slash);
    const size_t at = authority.rfind('@');
    if (at != std::string::npos) authority = authority.substr(at + 1);
    auto parsePort = [](const std::string& digits, int fallback) {
        int p = 0;
        for (char c : digits)
            if (c >= '0' && c <= '9') p = p * 10 + (c - '0');
        return p > 0 ? p : fallback;
    };
    if (!authority.empty() && authority[0] == '[') {  // IPv6 literal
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


// GET url with a Bearer key via WinHTTP; returns false on transport error.
bool winHttpGetStatus(const std::string& url, const std::string& bearerKey,
                      long timeoutSec, long& httpCode, DWORD& winErr) {
    httpCode = 0;
    winErr = 0;
    ParsedHttpUrl cur;
    if (!parseHttpUrl(url, cur)) { winErr = ERROR_INVALID_PARAMETER; return false; }
    HINTERNET session = ::WinHttpOpen(L"GalileoX1-Setup/1.0",
                                      WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY,
                                      WINHTTP_NO_PROXY_NAME,
                                      WINHTTP_NO_PROXY_BYPASS, 0);
    if (!session) { winErr = ::GetLastError(); return false; }
    const int tmo = timeoutSec > 0 ? (int)(timeoutSec * 1000) : 10000;
    ::WinHttpSetTimeouts(session, tmo, tmo, tmo, tmo);

    HINTERNET conn = ::WinHttpConnect(session, widenAscii(cur.host).c_str(),
                                      (INTERNET_PORT)cur.port, 0);
    if (!conn) { winErr = ::GetLastError(); ::WinHttpCloseHandle(session); return false; }
    HINTERNET req = ::WinHttpOpenRequest(
        conn, L"GET", widenAscii(cur.path).c_str(), nullptr,
        WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES,
        cur.secure ? WINHTTP_FLAG_SECURE : 0);
    if (!req) {
        winErr = ::GetLastError();
        ::WinHttpCloseHandle(conn);
        ::WinHttpCloseHandle(session);
        return false;
    }
    std::wstring auth = L"Authorization: Bearer " + widenAscii(bearerKey) + L"\r\n";
    ::WinHttpAddRequestHeaders(req, auth.c_str(), (DWORD)-1,
                               WINHTTP_ADDREQ_FLAG_ADD);
    bool sentOk = ::WinHttpSendRequest(req, WINHTTP_NO_ADDITIONAL_HEADERS, 0,
                                       WINHTTP_NO_REQUEST_DATA, 0, 0, 0) &&
                  ::WinHttpReceiveResponse(req, nullptr);
    if (!sentOk) winErr = ::GetLastError();
    DWORD status = 0, sz = sizeof(status);
    if (sentOk) {
        ::WinHttpQueryHeaders(req,
                              WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
                              WINHTTP_HEADER_NAME_BY_INDEX, &status, &sz, 0);
        httpCode = (long)status;
    }
    ::WinHttpCloseHandle(req);
    ::WinHttpCloseHandle(conn);
    ::WinHttpCloseHandle(session);
    return sentOk;
}
}  // namespace
#endif


bool GroqKeyStore::formatValid(const std::string& key, std::string& why) {
    std::string k = trim(key);
    if (k.empty()) { why = "key is empty"; return false; }
    if (k.rfind("gsk_", 0) != 0) {
        why = "Groq keys start with \"gsk_\" — copy the full key from "
              "https://console.groq.com/keys";
        return false;
    }
    for (char c : k) {
        if (std::isspace((unsigned char)c)) {
            why = "key contains whitespace — paste only the key itself";
            return false;
        }
    }
    if (k.size() < 20) {
        why = "key looks truncated (shorter than any real Groq key) — "
              "copy the full key from https://console.groq.com/keys";
        return false;
    }
    why.clear();
    return true;
}

std::string GroqKeyStore::mask(const std::string& key) {
    std::string k = trim(key);
    if (k.size() <= 8) return "••••";
    return "gsk_••••••" + k.substr(k.size() - 4);
}

bool GroqKeyStore::save(const std::string& key, std::string& error) {
    std::string why;
    if (!formatValid(key, why)) { error = why; return false; }
    std::error_code ec;
    if (file_.has_parent_path())
        std::filesystem::create_directories(file_.parent_path(), ec);
    {
        std::ofstream out(file_, std::ios::trunc);
        if (!out) { error = "cannot write " + file_.string(); return false; }
        out << trim(key) << "\n";
        out.flush();
        if (!out) { error = "write failed for " + file_.string(); return false; }
    }
    // Owner-only permissions (best effort; no-op semantics on Windows ACLs).
    std::filesystem::permissions(
        file_,
        std::filesystem::perms::owner_read | std::filesystem::perms::owner_write,
        std::filesystem::perm_options::replace, ec);
    return true;
}

std::optional<std::string> GroqKeyStore::load() const {
    std::ifstream in(file_);
    if (!in) return std::nullopt;
    std::ostringstream ss;
    ss << in.rdbuf();
    std::string k = trim(ss.str());
    if (k.empty()) return std::nullopt;
    return k;
}

bool GroqKeyStore::remove() {
    std::error_code ec;
    return std::filesystem::remove(file_, ec) && !ec;
}
bool GroqKeyStore::exists() const {
    std::error_code ec;
    return std::filesystem::exists(file_, ec);
}

std::optional<std::string> resolveGroqApiKey(const GroqKeyStore& store) {
    if (const char* env = std::getenv("GROQ_API_KEY"); env && *env)
        return std::string(env);
    return store.load();
}

KeyValidation validateGroqKey(const std::string& key, const std::string& baseUrl) {
    KeyValidation v;
    std::string why;
    v.formatOk = GroqKeyStore::formatValid(key, why);
    if (!v.formatOk) { v.message = why; return v; }
    v.message = "format looks correct";
#ifdef GALILEO_HAVE_CURL
    CURL* curl = curl_easy_init();
    if (!curl) { v.message += " (could not initialise HTTP client)"; return v; }
    std::string url = baseUrl;
    while (!url.empty() && url.back() == '/') url.pop_back();
    url += "/models";
    std::string auth = "Authorization: Bearer " + trim(key);
    struct curl_slist* headers = nullptr;
    headers = curl_slist_append(headers, auth.c_str());
    curl_easy_setopt(curl, CURLOPT_URL, url.c_str());
    curl_easy_setopt(curl, CURLOPT_HTTPHEADER, headers);
    curl_easy_setopt(curl, CURLOPT_HTTPGET, 1L);
    curl_easy_setopt(curl, CURLOPT_TIMEOUT, 10L);
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, sinkCb);
    CURLcode rc = curl_easy_perform(curl);
    long code = 0;
    if (rc == CURLE_OK) curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &code);
    curl_slist_free_all(headers);
    curl_easy_cleanup(curl);
    v.tested = true;
    v.httpCode = code;
    if (rc == CURLE_OK && code == 200) {
        v.accepted = true;
        v.message = "Groq accepted this key (HTTP 200)";
    } else if (rc == CURLE_OK) {
        v.message = "Groq rejected this key (HTTP " + std::to_string(code) +
                    ") — check it is copied completely and still active";
    } else {
        v.message = std::string("could not reach Groq: ") + curl_easy_strerror(rc);
    }
#elif defined(_WIN32)
    {
        std::string url = baseUrl;
        while (!url.empty() && url.back() == '/') url.pop_back();
        url += "/models";
        long code = 0;
        DWORD winErr = 0;
        if (winHttpGetStatus(url, trim(key), 10, code, winErr)) {
            v.tested = true;
            v.httpCode = code;
            if (code == 200) {
                v.accepted = true;
                v.message = "Groq accepted this key (HTTP 200)";
            } else {
                v.message = "Groq rejected this key (HTTP " +
                            std::to_string(code) +
                            ") — check it is copied completely and still active";
            }
        } else {
            v.tested = true;
            v.httpCode = 0;
            v.message = "could not reach Groq (WinHTTP error " +
                        std::to_string(winErr) + ")";
        }
    }
#else
    (void)baseUrl;
    v.message += " (live check unavailable in this build — built without libcurl)";
#endif
    return v;
}

}  // namespace galileo
