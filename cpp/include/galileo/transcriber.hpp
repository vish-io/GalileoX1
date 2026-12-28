#pragma once
// STT seam (PLAN §6). StubTranscriber drives tests/demo today.
// Cohere Transcribe 2 Nano via ONNX Runtime (streamed chunks, DirectML /
// CoreML providers) implements this interface in M4; whisper.cpp is the
// documented fallback behind the same surface. Interrupt/none of the
// orchestrator depends on which model is behind it.
#include <cstdint>
#include <string>

namespace galileo {

class ITranscriber {
public:
    virtual ~ITranscriber() = default;
    virtual std::string transcribe(const float* samples, size_t n, uint32_t sampleRate) = 0;
};

class StubTranscriber : public ITranscriber {
public:
    explicit StubTranscriber(std::string text) : text_(std::move(text)) {}
    std::string transcribe(const float* /*s*/, size_t /*n*/, uint32_t /*r*/) override {
        ++calls_;
        return text_;
    }
    int calls() const { return calls_; }
private:
    std::string text_;
    int calls_ = 0;
};

}  // namespace galileo
