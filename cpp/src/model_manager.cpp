#include "galileo/model_manager.hpp"
#include <algorithm>
#include <cctype>
#include <cstdio>
#include <fstream>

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

namespace galileo {

const std::string& ModelManager::defaultFileName() {
    static const std::string kName = "cohere-transcribe-2-nano.int8.onnx";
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

}  // namespace galileo
