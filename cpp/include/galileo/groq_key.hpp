#pragma once
// Groq API key management (user-facing Setup 2).
//
// Resolution order: $GROQ_API_KEY environment variable wins (read-only,
// never overwritten by the file store); otherwise the key file written
// by `galileo-setup add-key` (owner-only permissions on POSIX). The key
// is only ever sent to api.groq.com as a Bearer token — masked previews
// show at most the last 4 characters.
#include <filesystem>
#include <optional>
#include <string>

namespace galileo {

struct KeyValidation {
    bool formatOk = false;
    bool tested = false;     // true when a live API check was performed
    bool accepted = false;   // true when the API accepted the key (HTTP 200)
    long httpCode = 0;
    std::string message;
};

class GroqKeyStore {
public:
    explicit GroqKeyStore(std::filesystem::path file) : file_(std::move(file)) {}

    // Validates format, creates parent dirs, writes owner-only (0600 POSIX).
    bool save(const std::string& key, std::string& error);
    std::optional<std::string> load() const;
    bool remove();
    bool exists() const;
    const std::filesystem::path& filePath() const { return file_; }

    static bool formatValid(const std::string& key, std::string& why);
    static std::string mask(const std::string& key);  // e.g. gsk_••••••wxyz

private:
    std::filesystem::path file_;
};

// $GROQ_API_KEY if set and non-empty, else the stored key (if any).
std::optional<std::string> resolveGroqApiKey(const GroqKeyStore& store);

// Format check always; live check (GET /models) when built with libcurl.
KeyValidation validateGroqKey(
    const std::string& key,
    const std::string& baseUrl = "https://api.groq.com/openai/v1");

}  // namespace galileo
