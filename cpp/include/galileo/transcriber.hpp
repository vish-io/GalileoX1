#pragma once
// STT seam (PLAN §6). StubTranscriber drives tests/demo today.
// Cohere Transcribe 2 Nano via ONNX Runtime (streamed chunks, DirectML /
// CoreML providers) implements this interface in M4; whisper.cpp is the
// documented fallback behind the same surface. Interrupt/none of the
// orchestrator depends on which model is behind it.
#include <cstdint>
#include <cstdlib>
#include <filesystem>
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

// Cohere Transcribe 2 Nano (ONNX) transcriber — M4 seam. Until the ONNX
// Runtime build lands it fails with actionable messages instead of
// pretending to transcribe: missing model -> point at the setup command;
// present model -> this build needs GALILEO_HAVE_ONNX.
class CohereNanoTranscriber : public ITranscriber {
public:
    explicit CohereNanoTranscriber(std::filesystem::path modelPath)
        : modelPath_(std::move(modelPath)) {}
    std::string transcribe(const float* /*s*/, size_t /*n*/,
                           uint32_t /*r*/) override {
        ++calls_;
        std::error_code ec;
        // GALILEO_MODEL_PATH may point at a model already on this PC.
        std::filesystem::path effective = modelPath_;
        if (!std::filesystem::exists(effective, ec)) {
            if (const char* env = std::getenv("GALILEO_MODEL_PATH");
                env && *env && std::filesystem::exists(env, ec))
                effective = env;
        }
        if (!std::filesystem::exists(effective, ec)) {
            throw std::runtime_error(
                "Cohere Transcribe 2 Nano model not found at " +
                modelPath_.string() +
                ". Download it with: galileo-setup download-model");
        }
#ifdef GALILEO_HAVE_ONNX
        throw std::runtime_error(
            "ONNX inference for Cohere Transcribe 2 Nano is not wired yet (M4)");
#else
        throw std::runtime_error(
            "model found at " + effective.string() +
            ", but this build was compiled without ONNX Runtime "
            "(GALILEO_HAVE_ONNX). Rebuild with ONNX Runtime, or use "
            "StubTranscriber for development.");
#endif
    }
    const std::filesystem::path& modelPath() const { return modelPath_; }
    int calls() const { return calls_; }
private:
    std::filesystem::path modelPath_;
    int calls_ = 0;
};

}  // namespace galileo
