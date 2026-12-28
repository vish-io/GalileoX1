#pragma once
// Local TPM/RPM guard mirroring Groq free-tier limits: acquire() before
// every brain call so we shed/compress *before* Groq 429s us. Time is
// injected (ms) for deterministic tests. Single-threaded use from the
// orchestrator loop.
#include <algorithm>
#include <cctype>
#include <cstdint>
#include <string>

namespace galileo {

class TokenBucket {
public:
    TokenBucket() = default;
    TokenBucket(double capacityTokens, double refillPerMinute, int64_t nowMs)
        : capacity_(capacityTokens), refillPerMs_(refillPerMinute / 60000.0),
          tokens_(capacityTokens), lastMs_(nowMs) {}

    bool tryAcquire(double estTokens, int64_t nowMs) {
        refill(nowMs);
        if (tokens_ >= estTokens) { tokens_ -= estTokens; return true; }
        return false;
    }
    // Provider telemetry sync: trust the stricter of local estimate and
    // provider-reported remaining quota (header x-ratelimit-remaining-*).
    void syncFromProvider(double remaining, int64_t nowMs) {
        refill(nowMs);
        if (remaining >= 0) tokens_ = std::min({capacity_, tokens_, remaining});
    }
    double available(int64_t nowMs) { refill(nowMs); return tokens_; }

    // Milliseconds until `est` tokens would be available (0 if already).
    // Used to decide wait-vs-abort under rate pressure.
    int64_t msUntilAvailable(double est, int64_t nowMs) {
        if (est > capacity_) return -1;  // refill never exceeds capacity
        refill(nowMs);
        if (tokens_ >= est || refillPerMs_ <= 0) return tokens_ >= est ? 0 : -1;
        double need = est - tokens_;
        return (int64_t)(need / refillPerMs_ + 0.5);
    }

private:
    void refill(int64_t nowMs) {
        if (nowMs > lastMs_) {
            tokens_ = std::min(capacity_, tokens_ + (nowMs - lastMs_) * refillPerMs_);
            lastMs_ = nowMs;
        }
    }
    double capacity_ = 0, refillPerMs_ = 0, tokens_ = 0;
    int64_t lastMs_ = 0;
};

// --- 429 handling helpers (shared by GroqBrain and the orchestrator) ---

// Extract "retry-after: <seconds>" (case-insensitive) from an error/header
// string; -1 if absent.
inline long parseRetryAfterSec(const std::string& msg) {
    std::string low;
    low.reserve(msg.size());
    for (char c : msg) low.push_back((char)std::tolower((unsigned char)c));
    const std::string key = "retry-after:";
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

inline bool looksLikeRateLimit(const std::string& msg) {
    return msg.find("429") != std::string::npos ||
           msg.find("rate") != std::string::npos;
}

// Wait before retrying a rate-limited call: honour Retry-After when the
// provider sends it, else capped exponential backoff with deterministic
// jitter (attempt 0:~250-500ms, 1:~500-750ms, 2:~1000-1500ms, cap 2000ms).
inline uint64_t rateLimitBackoffMs(int attempt, long retryAfterSec) {
    if (retryAfterSec >= 0) return (uint64_t)retryAfterSec * 1000ull;
    int shift = attempt < 3 ? attempt : 3;
    uint64_t base = 250ull << shift;
    uint64_t jitter = (uint64_t)((attempt + 1) * 137) % 250ull;
    uint64_t total = base + jitter;
    return total > 2000ull ? 2000ull : total;
}

}  // namespace galileo
