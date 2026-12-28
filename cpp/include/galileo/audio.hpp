#pragma once
// Audio-side primitives (PLAN §6): lock-free SPSC ring buffer between the
// capture thread and the VAD/STT consumer, plus an energy VAD that works
// today. Silero ONNX VAD slots in behind the same pushFrame() surface in
// M4 (ort session member); the energy VAD keeps the pipeline testable.
#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstdint>

namespace galileo {

enum class VadEvent { Continue, SpeechEnded };

// Single-producer/single-consumer ring buffer, power-of-two capacity.
// Producer thread writes head_; consumer reads tail_; cache-line padded
// indices avoid false sharing. Wraparound via mask.
template <typename T, size_t Cap>
class SpscRingBuffer {
    static_assert(Cap >= 2 && (Cap & (Cap - 1)) == 0, "Cap must be power of two");
public:
    bool push(const T& v) {
        size_t h = head_.load(std::memory_order_relaxed);
        size_t next = (h + 1) & kMask;
        if (next == tail_.load(std::memory_order_acquire)) return false;  // full
        buf_[h] = v;
        head_.store(next, std::memory_order_release);
        return true;
    }
    bool pop(T& out) {
        size_t t = tail_.load(std::memory_order_relaxed);
        if (t == head_.load(std::memory_order_acquire)) return false;  // empty
        out = buf_[t];
        tail_.store((t + 1) & kMask, std::memory_order_release);
        return true;
    }
    size_t size() const {
        return (head_.load(std::memory_order_acquire) -
                tail_.load(std::memory_order_acquire)) & kMask;
    }
private:
    static constexpr size_t kMask = Cap - 1;
    T buf_[Cap];
    alignas(64) std::atomic<size_t> head_{0};
    alignas(64) std::atomic<size_t> tail_{0};
};

class EnergyVad {
public:
    EnergyVad(float threshold = 0.02f, uint64_t silenceMs = 120, uint64_t frameMs = 10)
        : threshold_(threshold) {
        // NOTE: no GNU `?:` omitted-middle-operand here — MSVC rejects it
        // (likely cause of the long-standing Windows CI C++ failure).
        const uint64_t frames = silenceMs / (frameMs ? frameMs : 1);
        silenceFramesToEnd_ = (int)(frames ? frames : 1);
    }
    VadEvent pushFrame(const float* frame, size_t n);
private:
    float threshold_;
    int silenceFramesToEnd_;
    bool started_ = false;
    int silentRun_ = 0;
};

}  // namespace galileo
