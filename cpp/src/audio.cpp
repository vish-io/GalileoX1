#include "galileo/audio.hpp"
#include <cmath>

namespace galileo {

VadEvent EnergyVad::pushFrame(const float* frame, size_t n) {
    double sum = 0;
    for (size_t i = 0; i < n; i++) sum += (double)frame[i] * frame[i];
    float rms = n ? (float)std::sqrt(sum / (double)n) : 0.0f;
    if (rms > threshold_) {
        started_ = true;
        silentRun_ = 0;
        return VadEvent::Continue;
    }
    if (started_) {
        if (++silentRun_ >= silenceFramesToEnd_) {
            started_ = false;
            silentRun_ = 0;
            return VadEvent::SpeechEnded;
        }
    }
    return VadEvent::Continue;
}

}  // namespace galileo
