// Microphone capture via miniaudio (vendored single header).
// MINIAUDIO_IMPLEMENTATION lives in this translation unit only.
#define MINIAUDIO_IMPLEMENTATION
#if defined(__GNUC__) && !defined(__clang__)
// GCC 12+ false-positive -Wstringop-overflow inside miniaudio's atomic
// macros; silence it for this vendored header only.
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wstringop-overflow"
#endif
#include "../third_party/miniaudio.h"
#if defined(__GNUC__) && !defined(__clang__)
#pragma GCC diagnostic pop
#endif

#include "galileo/audio_capture.hpp"

#include <atomic>
#include <chrono>
#include <thread>

namespace galileo {

struct AudioCapture::Impl {
    ma_context context{};
    ma_device device{};
    bool ctxInit = false;
    bool devInit = false;
    SpscRingBuffer<float, 32768> ring;  // ~2 s at 16 kHz
    std::thread consumer;
    std::atomic<bool> streaming{false};
};

namespace {



std::string maErr(const char* what, ma_result r) {
    return std::string(what) + ": " + ma_result_description(r) + " (" +
           std::to_string((int)r) + ")";
}

}  // namespace

// miniaudio device callback: (device, output, input, frameCount); the
// Impl pointer travels via device->pUserData.
void AudioCapture::onAudioFrame(void* device, void* /*output*/,
                                const void* input, uint32_t frameCount) {
    if (!device || !input) return;
    auto* dev = static_cast<ma_device*>(device);
    auto* im = static_cast<Impl*>(dev->pUserData);
    if (!im) return;
    const float* in = static_cast<const float*>(input);
    for (uint32_t i = 0; i < frameCount; ++i) im->ring.push(in[i]);
}

AudioCapture::AudioCapture() : impl_(std::make_unique<Impl>()) {}

AudioCapture::~AudioCapture() { stop(); }

bool AudioCapture::running() const { return impl_->streaming.load(); }

std::vector<std::string> AudioCapture::listInputDevices() {
    std::vector<std::string> names;
    ma_context ctx{};
    if (ma_context_init(nullptr, 0, nullptr, &ctx) != MA_SUCCESS) return names;
    ma_device_info* infos = nullptr;
    ma_uint32 count = 0;
    if (ma_context_get_devices(&ctx, &infos, &count, nullptr, nullptr) ==
            MA_SUCCESS &&
        infos) {
        for (ma_uint32 i = 0; i < count; ++i)
            if (infos[i].name[0]) names.emplace_back(infos[i].name);
    }
    ma_context_uninit(&ctx);
    return names;
}

bool AudioCapture::start(FrameFn fn, std::string& error) {
    if (impl_->streaming) return true;
    Impl& im = *impl_;
    if (!im.ctxInit) {
        ma_result r = ma_context_init(nullptr, 0, nullptr, &im.context);
        if (r != MA_SUCCESS) {
            error = maErr("audio context init failed", r) +
                    " — check that a microphone/audio device exists";
            return false;
        }
        im.ctxInit = true;
    }
    if (!im.devInit) {
        ma_device_config cfg = ma_device_config_init(ma_device_type_capture);
        cfg.capture.format = ma_format_f32;
        cfg.capture.channels = 1;
        cfg.sampleRate = 16000;
        cfg.dataCallback =
            reinterpret_cast<ma_device_data_proc>(&AudioCapture::onAudioFrame);
        cfg.pUserData = &im;
        ma_result r = ma_device_init(&im.context, &cfg, &im.device);
        if (r != MA_SUCCESS) {
            error = maErr("microphone open failed", r) +
                    " — plug in / enable a microphone and grant microphone "
                    "permission to GalileoX1";
            return false;
        }
        im.devInit = true;
    }
    ma_result r = ma_device_start(&im.device);
    if (r != MA_SUCCESS) {
        error = maErr("microphone start failed", r);
        return false;
    }
    im.streaming = true;
    im.consumer = std::thread([this, fn]() {
        Impl& im2 = *impl_;
        float frame[160];
        while (im2.streaming.load()) {
            size_t got = 0;
            while (got < 160 && im2.ring.size() > 0) {
                float v;
                if (im2.ring.pop(v)) frame[got++] = v;
                else break;
            }
            if (got == 160) {
                fn(frame, got);
            } else {
                std::this_thread::sleep_for(std::chrono::milliseconds(2));
            }
        }
    });
    return true;
}

void AudioCapture::stop() {
    Impl& im = *impl_;
    im.streaming = false;
    if (im.consumer.joinable()) im.consumer.join();
    if (im.devInit) {
        ma_device_stop(&im.device);
        ma_device_uninit(&im.device);
        im.devInit = false;
    }
    if (im.ctxInit) {
        ma_context_uninit(&im.context);
        im.ctxInit = false;
    }
}

CaptureResult AudioCapture::captureUntilSilence(EnergyVad& vad,
                                                int timeoutSec) {
    CaptureResult res;
    std::string error;
    std::atomic<bool> ended{false};
    auto collect = [&](const float* s, size_t n) {
        res.samples.insert(res.samples.end(), s, s + n);
        if (vad.pushFrame(s, n) == VadEvent::SpeechEnded) ended = true;
    };
    if (!start(collect, error)) {
        res.error = error;
        return res;
    }
    const auto deadline = std::chrono::steady_clock::now() +
                          std::chrono::seconds(timeoutSec > 0 ? timeoutSec : 15);
    while (!ended.load() && std::chrono::steady_clock::now() < deadline)
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    stop();
    if (!ended.load()) {
        res.error = "no speech detected before timeout (silence, or the "
                    "microphone is not picking up — speak closer and retry)";
        res.samples.clear();
        return res;
    }
    res.ok = true;
    return res;
}

}  // namespace galileo
