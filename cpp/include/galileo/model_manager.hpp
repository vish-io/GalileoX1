#pragma once
// Cohere Transcribe 2 Nano model download/install (user-facing Setup 1).
//
// Default artifact: single-file INT8 ONNX export of CohereLabs'
// cohere-transcribe-2.0-nano (450M, Apache-2.0) — community conversion
// gn64/cohere-transcribe-2-nano-onnx-int8 on Hugging Face, weights and
// tokenizer in one graph, SHA-256 pinned from its model card. Override
// with DownloadOptions / env GALILEO_MODEL_URL + GALILEO_MODEL_SHA256 to
// use another mirror or the official checkpoint converted locally.
//
// Install is atomic: download to "<file>.part" (resumable), verify
// SHA-256, then rename into place. file:// URLs are supported (local
// mirrors/tests) without any HTTP client; http(s) needs libcurl
// (GALILEO_HAVE_CURL).
#include "galileo/sha256.hpp"
#include <cstdint>
#include <filesystem>
#include <functional>
#include <string>

namespace galileo {

class ModelManager {
public:
    using ProgressFn =
        std::function<void(double fraction01, uint64_t downloaded, uint64_t total)>;

    struct DownloadOptions {
        std::string url;          // empty -> defaultUrl()
        std::string sha256Hex;    // empty -> defaultSha256(); "" explicit = skip verify only if url overridden & sha empty
        bool force = false;       // re-download even if installed+verified
        bool resume = true;
        long timeoutSec = 600;
    };
    struct DownloadResult {
        bool ok = false;
        bool alreadyInstalled = false;
        bool verified = false;
        uint64_t bytes = 0;
        std::string path;
        std::string error;
    };

    explicit ModelManager(std::filesystem::path modelsDir,
                          std::string fileName = defaultFileName());

    const std::filesystem::path& dir() const { return dir_; }
    std::filesystem::path modelPath() const { return dir_ / fileName_; }
    bool isInstalled() const;
    uint64_t installedSize() const;
    // Installed AND (when expectedSha non-empty) checksum matches.
    bool isVerified(const std::string& expectedSha256) const;

    DownloadResult download(const DownloadOptions& opts,
                            ProgressFn progress = nullptr);

    static const std::string& defaultFileName();
    static const std::string& defaultUrl();
    static const std::string& defaultSha256();

private:
    std::filesystem::path dir_;
    std::string fileName_;
};

}  // namespace galileo
