#pragma once
// Live Groq brain (PLAN §7): JSON mode, temperature 0, small max_tokens,
// one long-lived libcurl handle reused across calls (TLS/TCP kept warm —
// worth ~50-100 ms/call). Compiled only when GALILEO_HAVE_CURL is defined
// (libcurl headers present); otherwise nextAction() throws a clear error
// and MockBrain covers development. Windows (WinHTTP) / macOS (URLSession)
// native transports slot in behind the same class in M5.
#include "galileo/brain.hpp"
#include <memory>
#include <string>

namespace galileo {

class GroqBrain : public IBrain {
public:
    // modelOverride pins this instance to one model (for LadderBrain
    // chains: one GroqBrain per model, each with its own per-model quota).
    GroqBrain(std::string apiKey, Config cfg,
              std::string baseUrl = "https://api.groq.com/openai/v1",
              std::string modelOverride = "");
    ~GroqBrain() override;
    Action nextAction(const BrainRequest& req) override;
    std::vector<Action> nextActions(const BrainRequest& req) override;
    int callCount() const override { return calls_; }

    // Rate-limit telemetry from the last response headers (-1 = unknown).
    long lastRetryAfterSec() const { return lastRetryAfterSec_; }
    long lastRemainingTokens() const { return lastRemainingTokens_; }
    long lastRemainingRequests() const { return lastRemainingRequests_; }

private:
    std::string apiKey_, baseUrl_, fastModel_, plannerModel_, modelOverride_;
    [[maybe_unused]] void* curl_ = nullptr;  // CURL* opaque (unused w/o libcurl)
    int calls_ = 0;
    long lastRetryAfterSec_ = -1;
    long lastRemainingTokens_ = -1;
    long lastRemainingRequests_ = -1;
};

// Build the fallback ladder from Config chains: one pinned GroqBrain per
// model (each with its own connection + per-model quota), fast chain and
// planner chain wired into a single owning LadderBrain. Chains fall back
// to cfg.fastModel / cfg.plannerModel when empty. Wire into the
// orchestrator as: auto brain = makeGroqLadder(key, cfg); orch.run(..., *brain, ...)
std::unique_ptr<LadderBrain> makeGroqLadder(
    const std::string& apiKey, const Config& cfg,
    const std::string& baseUrl = "https://api.groq.com/openai/v1");

}  // namespace galileo
