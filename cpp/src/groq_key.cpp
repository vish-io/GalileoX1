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

namespace galileo {
namespace {
std::string trim(const std::string& s) {
    size_t a = 0, b = s.size();
    while (a < b && std::isspace((unsigned char)s[a])) a++;
    while (b > a && std::isspace((unsigned char)s[b - 1])) b--;
    return s.substr(a, b - a);
}
}  // namespace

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
#else
    (void)baseUrl;
    v.message += " (live check unavailable in this build — built without libcurl)";
#endif
    return v;
}

}  // namespace galileo
