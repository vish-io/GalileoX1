#include "galileo/model_manager.hpp"
#include "galileo/app_paths.hpp"
#include <algorithm>
#include <cctype>
#include <cstdio>
#include <fstream>
#if defined(__linux__)
#include <limits.h>
#include <unistd.h>
#elif defined(__APPLE__)
#include <mach-o/dyld.h>
#endif

#ifdef GALILEO_HAVE_CURL
#include <curl/curl.h>
namespace {
size_t writeFileCb(char* data, size_t size, size_t nmemb, void* userdata) {
    FILE* f = static_cast<FILE*>(userdata);
    return std::fwrite(data, size, nmemb, f);
}
struct ProgressProxy {
    galileo::ModelManager::ProgressFn* fn;
    uint64_t base = 0;  // resumed offset
};
int xferCb(void* userdata, curl_off_t dltotal, curl_off_t dlnow,
           curl_off_t /*ultotal*/, curl_off_t /*ulnow*/) {
    auto* p = static_cast<ProgressProxy*>(userdata);
    if (p->fn && *p->fn) {
        double frac = dltotal > 0 ? (double)dlnow / (double)dltotal : -1.0;
        (*p->fn)(frac, p->base + (uint64_t)dlnow,
                 dltotal > 0 ? p->base + (uint64_t)dltotal : 0);
    }
    return 0;
}
}  // namespace
#endif

// Windows fallback transport: WinHTTP (built into Windows) used when the
// build has no libcurl, so galileo-setup.exe can download the model and
// resume .part files exactly like the curl path.
#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#if !defined(GALILEO_HAVE_CURL)
#include <winhttp.h>
#ifdef _MSC_VER
#pragma comment(lib, "winhttp.lib")
#endif
#endif
#endif

namespace galileo {

const std::string& ModelManager::defaultFileName() {
    static const std::string kName = app_paths::defaultModelFileName();
    return kName;
}
const std::string& ModelManager::defaultUrl() {
    static const std::string kUrl =
        "https://huggingface.co/gn64/cohere-transcribe-2-nano-onnx-int8/"
        "resolve/main/cohere-transcribe-2-nano.int8.onnx";
    return kUrl;
}
const std::string& ModelManager::defaultSha256() {
    // Pinned from the model card of gn64/cohere-transcribe-2-nano-onnx-int8.
    static const std::string kSha =
        "74a9968c0c22901cf722f6ed9db641baa3e9023f4b00e04a88fee9fb99823524";
    return kSha;
}

ModelManager::ModelManager(std::filesystem::path modelsDir, std::string fileName)
    : dir_(std::move(modelsDir)), fileName_(std::move(fileName)) {}

bool ModelManager::isInstalled() const {
    std::error_code ec;
    return std::filesystem::exists(modelPath(), ec);
}
uint64_t ModelManager::installedSize() const {
    std::error_code ec;
    auto n = std::filesystem::file_size(modelPath(), ec);
    return ec ? 0 : (uint64_t)n;
}
bool ModelManager::isVerified(const std::string& expectedSha256) const {
    if (!isInstalled()) return false;
    if (expectedSha256.empty()) return true;
    std::string hex, err;
    if (!sha256FileHex(modelPath().string(), hex, err)) return false;
    std::string want = expectedSha256;
    for (auto& c : want) c = (char)std::tolower((unsigned char)c);
    return hex == want;
}

namespace {
std::string toLowerStr(std::string s) {
    for (auto& c : s) c = (char)std::tolower((unsigned char)c);
    return s;
}
}  // namespace


#if defined(_WIN32) && !defined(GALILEO_HAVE_CURL)
namespace {
std::wstring widenUtf8(const std::string& s) {
    if (s.empty()) return {};
    int n = ::MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), nullptr, 0);
    UINT cp = CP_UTF8;
    if (n <= 0) {
        cp = CP_ACP;
        n = ::MultiByteToWideChar(cp, 0, s.data(), (int)s.size(), nullptr, 0);
    }
    if (n <= 0) return {};
    std::wstring w((size_t)n, L'\0');
    ::MultiByteToWideChar(cp, 0, s.data(), (int)s.size(), &w[0], n);
    return w;
}

std::string narrowUtf8(const wchar_t* w) {
    if (!w || !*w) return {};
    const int len = (int)::lstrlenW(w);
    int n = ::WideCharToMultiByte(CP_UTF8, 0, w, len, nullptr, 0, nullptr, nullptr);
    if (n <= 0) return {};
    std::string s((size_t)n, '\0');
    ::WideCharToMultiByte(CP_UTF8, 0, w, len, &s[0], n, nullptr, nullptr);
    return s;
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


bool downloadViaWinHttp(const std::string& urlIn,
                        const std::filesystem::path& partPath,
                        uint64_t resumeOffset, long timeoutSec,
                        const ModelManager::ProgressFn& progress,
                        std::string& error) {
    HINTERNET session = ::WinHttpOpen(L"GalileoX1-Setup/1.0",
                                      WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY,
                                      WINHTTP_NO_PROXY_NAME,
                                      WINHTTP_NO_PROXY_BYPASS, 0);
    if (!session) {
        error = "WinHttpOpen failed (error " +
                std::to_string(::GetLastError()) + ")";
        return false;
    }
#ifdef WINHTTP_REDIRECT_POLICY_NEVER
    // Redirects handled manually (Hugging Face 302s to its CDN).
    const DWORD neverPolicy = WINHTTP_REDIRECT_POLICY_NEVER;
    ::WinHttpSetOption(session, WINHTTP_OPTION_REDIRECT_POLICY,
                       (LPVOID)&neverPolicy, sizeof(neverPolicy));
#elif defined(WINHTTP_OPTION_REDIRECT_POLICY_NEVER)
    const DWORD neverPolicy = WINHTTP_OPTION_REDIRECT_POLICY_NEVER;
    ::WinHttpSetOption(session, WINHTTP_OPTION_REDIRECT_POLICY,
                       (LPVOID)&neverPolicy, sizeof(neverPolicy));
#endif
    const int tmo = timeoutSec > 0 ? (int)(timeoutSec * 1000) : 30000;
    ::WinHttpSetTimeouts(session, tmo, tmo, tmo, tmo);

    ParsedHttpUrl cur;
    if (!parseHttpUrl(urlIn, cur)) {
        error = "cannot parse download URL: " + urlIn;
        ::WinHttpCloseHandle(session);
        return false;
    }
    bool ok = false;
    for (int hop = 0; hop <= 10 && !ok; ++hop) {
        error.clear();
        HINTERNET conn = ::WinHttpConnect(session, widenUtf8(cur.host).c_str(),
                                          (INTERNET_PORT)cur.port, 0);
        if (!conn) {
            error = "cannot connect to model server (WinHTTP error " +
                    std::to_string(::GetLastError()) + ")";
            break;
        }
        HINTERNET req = ::WinHttpOpenRequest(
            conn, L"GET", widenUtf8(cur.path).c_str(), nullptr,
            WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES,
            cur.secure ? WINHTTP_FLAG_SECURE : 0);
        if (!req) {
            ::WinHttpCloseHandle(conn);
            error = "cannot open download request (WinHTTP error " +
                    std::to_string(::GetLastError()) + ")";
            break;
        }
        if (resumeOffset > 0) {
            std::wstring range = L"Range: bytes=" +
                                 std::to_wstring(resumeOffset) + L"-\r\n";
            ::WinHttpAddRequestHeaders(req, range.c_str(), (DWORD)-1,
                                       WINHTTP_ADDREQ_FLAG_ADD);
        }
        if (!::WinHttpSendRequest(req, WINHTTP_NO_ADDITIONAL_HEADERS, 0,
                                  WINHTTP_NO_REQUEST_DATA, 0, 0, 0) ||
            !::WinHttpReceiveResponse(req, nullptr)) {
            error = "download request failed (WinHTTP error " +
                    std::to_string(::GetLastError()) + ")";
            ::WinHttpCloseHandle(req);
            ::WinHttpCloseHandle(conn);
            break;
        }
        DWORD status = 0, sz = sizeof(status);
        ::WinHttpQueryHeaders(req,
                              WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
                              WINHTTP_HEADER_NAME_BY_INDEX, &status, &sz, 0);
        if (status >= 300 && status < 400) {
            wchar_t locBuf[4096]{};
            DWORD locLen = sizeof(locBuf);
            const bool hasLoc = ::WinHttpQueryHeaders(
                req, WINHTTP_QUERY_LOCATION, WINHTTP_HEADER_NAME_BY_INDEX,
                locBuf, &locLen, 0) != 0;
            ::WinHttpCloseHandle(req);
            ::WinHttpCloseHandle(conn);
            if (!hasLoc) {
                error = "model server redirected without a Location header";
                break;
            }
            const std::string loc = narrowUtf8(locBuf);
            ParsedHttpUrl next;
            if (parseHttpUrl(loc, next)) {
                cur = next;
            } else if (loc.rfind("//", 0) == 0 &&
                       parseHttpUrl(std::string(cur.secure ? "https:" : "http:") +
                                        loc,
                                    next)) {
                cur = next;
            } else if (!loc.empty() && loc[0] == '/') {
                cur.path = loc;  // same host, new path
            } else {
                error = "unsupported redirect from model server";
                break;
            }
            continue;
        }
        if (status != 200 && status != 206) {
            error = "HTTP " + std::to_string(status) + " from model server";
            ::WinHttpCloseHandle(req);
            ::WinHttpCloseHandle(conn);
            break;
        }
        const bool append = (status == 206 && resumeOffset > 0);
        ULONGLONG contentLen = 0;
        DWORD clLen = sizeof(contentLen);
        ::WinHttpQueryHeaders(req,
                              WINHTTP_QUERY_CONTENT_LENGTH | WINHTTP_QUERY_FLAG_NUMBER,
                              WINHTTP_HEADER_NAME_BY_INDEX, &contentLen, &clLen, 0);
        const uint64_t total =
            append ? resumeOffset + (uint64_t)contentLen : (uint64_t)contentLen;

        HANDLE file = ::CreateFileW(partPath.wstring().c_str(), GENERIC_WRITE,
                                    0, nullptr,
                                    append ? OPEN_ALWAYS : CREATE_ALWAYS,
                                    FILE_ATTRIBUTE_NORMAL, nullptr);
        if (file == INVALID_HANDLE_VALUE) {
            error = "cannot write " + partPath.string();
            ::WinHttpCloseHandle(req);
            ::WinHttpCloseHandle(conn);
            break;
        }
        if (append) {
            LARGE_INTEGER li{};
            li.QuadPart = (LONGLONG)resumeOffset;
            ::SetFilePointerEx(file, li, nullptr, FILE_BEGIN);
        }
        uint64_t downloaded = append ? resumeOffset : 0;
        bool writeOk = true;
        char buf[256 * 1024];
        for (;;) {
            DWORD avail = 0;
            if (!::WinHttpQueryDataAvailable(req, &avail)) { writeOk = false; break; }
            if (avail == 0) break;
            DWORD toRead = avail < sizeof(buf) ? avail : (DWORD)sizeof(buf);
            DWORD read = 0;
            if (!::WinHttpReadData(req, buf, toRead, &read)) { writeOk = false; break; }
            if (read == 0) break;
            DWORD written = 0;
            if (!::WriteFile(file, buf, read, &written, nullptr) ||
                written != read) { writeOk = false; break; }
            downloaded += read;
            if (progress)
                progress(total ? (double)downloaded / (double)total : -1.0,
                         downloaded, total);
        }
        ::CloseHandle(file);
        ::WinHttpCloseHandle(req);
        ::WinHttpCloseHandle(conn);
        if (!writeOk) {
            error = "download interrupted (WinHTTP error " +
                    std::to_string(::GetLastError()) +
                    ") — run download-model again to resume";
            break;
        }
        ok = true;
    }
    if (!ok && error.empty()) error = "download failed (too many redirects)";
    ::WinHttpCloseHandle(session);
    return ok;
}
}  // namespace
#endif

ModelManager::DownloadResult ModelManager::download(const DownloadOptions& opts,
                                                    ProgressFn progress) {
    DownloadResult res;
    res.path = modelPath().string();
    const std::string url = opts.url.empty() ? defaultUrl() : opts.url;
    // Explicit sha in opts wins; empty opts.sha with a custom URL means
    // "no pin supplied" — only fall back to the default pin when the
    // default URL is in use (pinning a different file to this hash would
    // always fail).
    std::string expected = opts.sha256Hex;
    if (expected.empty() && url == defaultUrl()) expected = defaultSha256();

    if (isInstalled() && !opts.force) {
        if (expected.empty() || isVerified(expected)) {
            res.ok = true;
            res.alreadyInstalled = true;
            res.verified = !expected.empty();
            res.bytes = installedSize();
            return res;
        }
        // Installed but checksum mismatch: corrupt/partial — re-download.
    }

    std::error_code ec;
    std::filesystem::create_directories(dir_, ec);
    if (ec) {
        res.error = "cannot create model directory " + dir_.string();
        return res;
    }
    const std::filesystem::path partPath =
        std::filesystem::path(modelPath().string() + ".part");
    uint64_t resumeOffset = 0;
    std::ios::openmode mode = std::ios::binary | std::ios::trunc;
    if (opts.resume && std::filesystem::exists(partPath, ec)) {
        resumeOffset = (uint64_t)std::filesystem::file_size(partPath, ec);
        if (!ec && resumeOffset > 0) mode = std::ios::binary | std::ios::app;
        else resumeOffset = 0;
    }

    bool transferred = false;
    std::string transferError;

    if (url.rfind("file://", 0) == 0) {
        // Local mirror / tests: plain copy with optional resume offset.
        std::string srcPath = url.substr(7);
        std::ifstream in(srcPath, std::ios::binary);
        if (!in) {
            transferError = "local model file not found: " + srcPath;
        } else {
            uint64_t total = 0;
            {
                std::ifstream probe(srcPath, std::ios::binary | std::ios::ate);
                if (probe) total = (uint64_t)probe.tellg();
            }
            if (resumeOffset > 0) in.seekg((std::streamoff)resumeOffset);
            std::ofstream out(partPath.string(), mode);
            if (!out) {
                transferError = "cannot write " + partPath.string();
            } else {
                char buf[256 * 1024];
                uint64_t downloaded = resumeOffset;
                while (in) {
                    in.read(buf, sizeof(buf));
                    std::streamsize n = in.gcount();
                    if (n <= 0) break;
                    out.write(buf, n);
                    downloaded += (uint64_t)n;
                    if (progress)
                        progress(total ? (double)downloaded / (double)total : -1.0,
                                 downloaded, total);
                }
                out.flush();
                transferred = (bool)out;
                if (!transferred) transferError = "write failed on " + partPath.string();
            }
        }
    } else {
#ifdef GALILEO_HAVE_CURL
        FILE* f = std::fopen(partPath.string().c_str(),
                             resumeOffset > 0 ? "ab" : "wb");
        if (!f) {
            transferError = "cannot open " + partPath.string() + " for writing";
        } else {
            CURL* curl = curl_easy_init();
            if (!curl) {
                transferError = "curl_easy_init failed";
            } else {
                ProgressProxy proxy{&progress, resumeOffset};
                curl_easy_setopt(curl, CURLOPT_URL, url.c_str());
                curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, 1L);
                curl_easy_setopt(curl, CURLOPT_FAILONERROR, 1L);
                curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);
                curl_easy_setopt(curl, CURLOPT_TIMEOUT, opts.timeoutSec);
                curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, writeFileCb);
                curl_easy_setopt(curl, CURLOPT_WRITEDATA, f);
                curl_easy_setopt(curl, CURLOPT_XFERINFOFUNCTION, xferCb);
                curl_easy_setopt(curl, CURLOPT_XFERINFODATA, &proxy);
                if (resumeOffset > 0)
                    curl_easy_setopt(curl, CURLOPT_RESUME_FROM_LARGE,
                                     (curl_off_t)resumeOffset);
                CURLcode rc = curl_easy_perform(curl);
                curl_easy_cleanup(curl);
                if (rc != CURLE_OK)
                    transferError = std::string("download failed: ") +
                                    curl_easy_strerror(rc);
                else
                    transferred = true;
            }
            std::fclose(f);
        }
#elif defined(_WIN32)
        {
            std::string err;
            transferred = downloadViaWinHttp(url, partPath, resumeOffset,
                                              opts.timeoutSec, progress, err);
            if (!transferred) transferError = err;
        }
#else
        transferError =
            "this build has no HTTP client (libcurl). Rebuild with "
            "-DGALILEO_HAVE_CURL, or download manually from:\n  " +
            url + "\nand place it at:\n  " + modelPath().string();
#endif
    }

    if (!transferred) {
        res.error = transferError.empty() ? "download failed" : transferError;
        return res;  // .part kept for resume
    }

    res.bytes = (uint64_t)std::filesystem::file_size(partPath, ec);
    if (progress) progress(1.0, res.bytes, res.bytes);

    if (!expected.empty()) {
        std::string hex, err;
        if (!sha256FileHex(partPath.string(), hex, err) ||
            toLowerStr(hex) != toLowerStr(expected)) {
            std::filesystem::remove(partPath, ec);
            res.error = "checksum mismatch: expected " + expected + ", got " +
                        (hex.empty() ? std::string("(unreadable)") : hex) +
                        " — incomplete download deleted; run download again";
            res.bytes = 0;
            return res;
        }
        res.verified = true;
    }

    std::filesystem::rename(partPath, modelPath(), ec);
    if (ec) {  // dest may exist on some platforms; replace atomically-ish
        std::filesystem::remove(modelPath(), ec);
        ec.clear();
        std::filesystem::rename(partPath, modelPath(), ec);
        if (ec) {
            res.error = "cannot install model to " + modelPath().string();
            return res;
        }
    }
    res.ok = true;
    return res;
}

namespace {
std::filesystem::path exeDirectory() {
#if defined(_WIN32)
    char buf[MAX_PATH];
    DWORD n = ::GetModuleFileNameA(nullptr, buf, (DWORD)sizeof(buf));
    if (n == 0 || n >= sizeof(buf)) return {};
    return std::filesystem::path(buf).parent_path();
#elif defined(__linux__)
    char buf[PATH_MAX];
    ssize_t n = ::readlink("/proc/self/exe", buf, sizeof(buf) - 1);
    if (n <= 0) return {};
    buf[n] = '\0';
    return std::filesystem::path(buf).parent_path();
#elif defined(__APPLE__)
    char buf[PATH_MAX];
    uint32_t size = sizeof(buf);
    if (_NSGetExecutablePath(buf, &size) != 0) return {};
    return std::filesystem::path(buf).parent_path();
#else
    return {};
#endif
}
}  // namespace

std::vector<ModelManager::DiscoveredModel> ModelManager::discover() const {
    namespace fs = std::filesystem;
    std::vector<DiscoveredModel> out;
    std::vector<std::string> seen;
    auto add = [&](const fs::path& p, const char* source, bool standard) {
        std::error_code ec;
        if (p.empty() || !fs::is_regular_file(p, ec)) return;
        fs::path canon = fs::weakly_canonical(p, ec);
        std::string key = ec ? p.string() : canon.string();
        for (const auto& k : seen)
            if (k == key) return;
        seen.push_back(key);
        DiscoveredModel d;
        d.path = p;
        d.source = source;
        d.standardLocation = standard;
        auto sz = fs::file_size(p, ec);
        d.sizeBytes = ec ? 0 : (uint64_t)sz;
        out.push_back(std::move(d));
    };

    if (const char* env = std::getenv("GALILEO_MODEL_PATH"); env && *env)
        add(fs::path(env), "GALILEO_MODEL_PATH", false);
    add(modelPath(), "Installed (GalileoX1 folder)", true);

    // Hugging Face cache: hub/models--<org>--<repo>/snapshots/<rev>/*.onnx
    const fs::path profile = app_paths::userProfileDir();
    const fs::path hub = profile / ".cache" / "huggingface" / "hub";
    // error_code increments only: scanning must never throw (a throw
    // inside the GUI's detect thread would kill the process).
    std::error_code ecHub, ecSnap, ecFile;
    for (auto repo = fs::directory_iterator(hub, ecHub);
         !ecHub && repo != fs::directory_iterator(); repo.increment(ecHub)) {
        const std::string name = repo->path().filename().string();
        if (name.rfind("models--", 0) != 0) continue;
        if (name.find("cohere") == std::string::npos &&
            name.find("Cohere") == std::string::npos)
            continue;
        const fs::path snapshots = repo->path() / "snapshots";
        for (auto snap = fs::directory_iterator(snapshots, ecSnap);
             !ecSnap && snap != fs::directory_iterator();
             snap.increment(ecSnap)) {
            if (!snap->is_directory(ecSnap)) { ecSnap.clear(); continue; }
            for (auto f = fs::directory_iterator(snap->path(), ecFile);
                 !ecFile && f != fs::directory_iterator();
                 f.increment(ecFile)) {
                if (f->path().extension() == ".onnx")
                    add(f->path(), "Hugging Face cache", false);
            }
            ecFile.clear();
        }
        ecSnap.clear();
    }

    add(app_paths::downloadsDir() / fileName_, "Downloads folder", false);
    const fs::path lad = app_paths::localAppDataDir();
    if (!lad.empty())
        add(lad / "GalileoX1" / "models" / fileName_, "AppData model folder",
            false);
    const fs::path exe = exeDirectory();
    if (!exe.empty()) {
        add(exe / fileName_, "Program folder", false);
        add(exe / "models" / fileName_, "Program folder", false);
    }
    return out;
}

}  // namespace galileo
