#pragma once
// Local TPM/RPM guard mirroring Groq free-tier limits: acquire() before
// every brain call so we shed/compress *before* Groq 429s us. Time is
// injected (ms) for deterministic tests. Single-threaded use from the
// orchestrator loop.
#include <algorithm>
#include <cstdint>

namespace galileo {

class TokenBucket {
public:
    TokenBucket(double capacityTokens, double refillPerMinute, int64_t nowMs)
        : capacity_(capacityTokens), refillPerMs_(refillPerMinute / 60000.0),
          tokens_(capacityTokens), lastMs_(nowMs) {}

    bool tryAcquire(double estTokens, int64_t nowMs) {
        refill(nowMs);
        if (tokens_ >= estTokens) { tokens_ -= estTokens; return true; }
        return false;
    }
    double available(int64_t nowMs) { refill(nowMs); return tokens_; }

private:
    void refill(int64_t nowMs) {
        if (nowMs > lastMs_) {
            tokens_ = std::min(capacity_, tokens_ + (nowMs - lastMs_) * refillPerMs_);
            lastMs_ = nowMs;
        }
    }
    double capacity_, refillPerMs_, tokens_;
    int64_t lastMs_;
};

}  // namespace galileo
