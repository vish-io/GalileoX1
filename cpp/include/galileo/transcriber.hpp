#pragma once
// STT seam (PLAN §6). StubTranscriber drives tests/demo today.
// CohereNanoTranscriber loads the downloaded INT8 ONNX model via ONNX
// Runtime when built with GALILEO_HAVE_ONNX (see src/cohere_transcriber.cpp
// — graph inputs/outputs are introspected at runtime, decoded via a
// `<model>.vocab.txt` sidecar when the graph emits token ids, or used
// directly when it emits text). Without ONNX it fails loudly with
// actionable messages instead of pretending to transcribe.
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <memory>
#include <stdexcept>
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

// Cohere Transcribe 2 Nano (ONNX) transcriber. Model resolution:
// GALILEO_MODEL_PATH (if it points at an existing file) wins over the
// constructor path — this is how a model found elsewhere on the PC by
// setup discovery gets used without copying. Missing model -> error
// points at setup. No-ONNX build -> error says how to enable it.
class CohereNanoTranscriber : public ITranscriber {
public:
    explicit CohereNanoTranscriber(std::filesystem::path modelPath);
    ~CohereNanoTranscriber();
    CohereNanoTranscriber(const CohereNanoTranscriber&) = delete;
    CohereNanoTranscriber& operator=(const CohereNanoTranscriber&) = delete;

    std::string transcribe(const float* samples, size_t n, uint32_t sampleRate) override;
    const std::filesystem::path& modelPath() const { return modelPath_; }
    int calls() const { return calls_; }
private:
    struct Impl;
    void ensureSession(const std::filesystem::path& path);
    std::unique_ptr<Impl> impl_;
    std::filesystem::path modelPath_;
    int calls_ = 0;
};

}  // namespace galileo
