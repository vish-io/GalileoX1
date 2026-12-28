#pragma once
// Live Groq brain (PLAN §7): JSON mode, temperature 0, small max_tokens,
// one long-lived libcurl handle reused across calls (TLS/TCP kept warm —
// worth ~50-100 ms/call). Compiled only when GALILEO_HAVE_CURL is defined
// (libcurl headers present); otherwise nextAction() throws a clear error
// and MockBrain covers development. Windows (WinHTTP) / macOS (URLSession)
// native transports slot in behind the same class in M5.
#include "galileo/brain.hpp"
#include <string>

namespace galileo {

class GroqBrain : public IBrain {
public:
    GroqBrain(std::string apiKey, Config cfg,
              std::string baseUrl = "https://api.groq.com/openai/v1");
    ~GroqBrain() override;
    Action nextAction(const BrainRequest& req) override;

private:
    std::string apiKey_, baseUrl_, fastModel_, plannerModel_;
    void* curl_ = nullptr;  // CURL* held opaque to keep the header light
    int calls_ = 0;
};

}  // namespace galileo
