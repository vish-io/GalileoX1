#pragma once
// Microphone capture (M4): 16 kHz mono float32 frames from the OS audio
// stack via miniaudio (WASAPI on Windows, CoreAudio on macOS, ALSA/
// PulseAudio on Linux — one vendored header, cpp/third_party/miniaudio.h).
//
// Two consumption styles over the same device stream:
//   - captureUntilSilence(): blocking; records until the EnergyVad
//     reports speech-end (natural utterance endpoint) or timeout.
//   - start()/stop(): streaming; a consumer thread delivers 10 ms
//     frames to a callback (for continuous listening loops).
// Failures are loud and specific (no device, permission, init error) —
// never silent empty audio masquerading as success.
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <vector>

#include "galileo/audio.hpp"

namespace galileo {

struct CaptureResult {
    bool ok = false;
    std::string error;                 // set when !ok
    std::vector<float> samples;        // 16 kHz mono float32 when ok
    uint32_t sampleRate = 16000;
};

class AudioCapture {
public:
    using FrameFn = std::function<void(const float* samples, size_t n)>;

    AudioCapture();
    ~AudioCapture();
    AudioCapture(const AudioCapture&) = delete;
    AudioCapture& operator=(const AudioCapture&) = delete;

    // Blocking: record until `vad` ends the utterance or timeoutSec
    // elapses. On timeout without speech, ok=false with an explanation.
    CaptureResult captureUntilSilence(EnergyVad& vad, int timeoutSec = 15);

    // Streaming mode: callback receives 10 ms frames on a consumer
    // thread until stop(). Returns false + error on device failure.
    bool start(FrameFn fn, std::string& error);
    void stop();
    bool running() const;

    // Best-effort input-device names; empty when none/enumeration fails.
    static std::vector<std::string> listInputDevices();

private:
    struct Impl;
    static void onAudioFrame(void* device, void* output, const void* input,
                             uint32_t frameCount);
    std::unique_ptr<Impl> impl_;
};

}  // namespace galileo
