//! Audio capture + voice-activity detection.
//!
//! Now: [`EnergyVad`] (RMS threshold — good enough to develop the whole
//! pipeline against) and a silence source for demos/tests.
//! M4: `cpal` capture thread → ring buffer → Silero VAD via `ort`
//! (`SileroVad` below is the seam, configured with the same
//! `min_silence_duration_ms = 120` the blueprint calls for).

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum VadEvent {
    /// Keep feeding frames.
    Continue,
    /// Speech ended after having started: finalise STT now.
    SpeechEnded,
}

pub trait Vad {
    fn push_frame(&mut self, frame: &[f32]) -> VadEvent;
}

/// RMS-energy VAD. Frame = one push (e.g. 10 ms at 16 kHz = 160 samples).
pub struct EnergyVad {
    pub threshold: f32,
    pub silence_frames_to_end: usize,
    started: bool,
    silent_run: usize,
}

impl EnergyVad {
    pub fn new(threshold: f32, silence_ms: u64, frame_ms: u64) -> Self {
        Self {
            threshold,
            silence_frames_to_end: (silence_ms / frame_ms.max(1)).max(1) as usize,
            started: false,
            silent_run: 0,
        }
    }

    /// PLAN defaults: 120 ms of silence ends speech.
    pub fn with_plan_defaults() -> Self {
        Self::new(0.02, 120, 10)
    }
}

impl Default for EnergyVad {
    fn default() -> Self {
        Self::with_plan_defaults()
    }
}

impl Vad for EnergyVad {
    fn push_frame(&mut self, frame: &[f32]) -> VadEvent {
        let rms = if frame.is_empty() {
            0.0
        } else {
            (frame.iter().map(|s| s * s).sum::<f32>() / frame.len() as f32).sqrt()
        };
        if rms > self.threshold {
            self.started = true;
            self.silent_run = 0;
            VadEvent::Continue
        } else if self.started {
            self.silent_run += 1;
            if self.silent_run >= self.silence_frames_to_end {
                self.started = false;
                self.silent_run = 0;
                VadEvent::SpeechEnded
            } else {
                VadEvent::Continue
            }
        } else {
            VadEvent::Continue
        }
    }
}

/// Silero VAD seam (M4): ONNX session via `ort`, same config surface.
/// Intentionally inert until the model is vendored — `EnergyVad` covers
/// development in the meantime. Speech-pad / threshold live here so the
/// swap is config-only.
pub struct SileroVad {
    pub threshold: f32,
    pub min_silence_ms: u64,
    pub speech_pad_ms: u64,
}

impl Default for SileroVad {
    fn default() -> Self {
        Self {
            threshold: 0.5,
            min_silence_ms: 120,
            speech_pad_ms: 30,
        }
    }
}

impl Vad for SileroVad {
    fn push_frame(&mut self, _frame: &[f32]) -> VadEvent {
        // TODO(M4): run the Silero ONNX graph (ort session kept here).
        VadEvent::Continue
    }
}

/// Frame source seam. M4 impl: `cpal` stream drained into a ring buffer.
pub trait AudioSource {
    fn next_frame(&mut self) -> Option<Vec<f32>>;
}

/// Emits `frames` silent frames then `None` — demo/test source.
pub struct SilenceSource {
    remaining: usize,
    frame_len: usize,
}

impl SilenceSource {
    pub fn new(frames: usize, frame_len: usize) -> Self {
        Self {
            remaining: frames,
            frame_len,
        }
    }
}

impl AudioSource for SilenceSource {
    fn next_frame(&mut self) -> Option<Vec<f32>> {
        if self.remaining == 0 {
            return None;
        }
        self.remaining -= 1;
        Some(vec![0.0; self.frame_len])
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn energy_vad_detects_speech_end() {
        let mut vad = EnergyVad::with_plan_defaults(); // 120ms / 10ms = 12 frames
        let loud = vec![0.5f32; 160];
        let quiet = vec![0.0f32; 160];
        for _ in 0..5 {
            assert_eq!(vad.push_frame(&loud), VadEvent::Continue);
        }
        let mut ended = false;
        for _ in 0..20 {
            if vad.push_frame(&quiet) == VadEvent::SpeechEnded {
                ended = true;
                break;
            }
        }
        assert!(ended, "expected SpeechEnded after ~120ms silence");
        // Silence before any speech must never fire.
        let mut vad2 = EnergyVad::with_plan_defaults();
        for _ in 0..30 {
            assert_eq!(vad2.push_frame(&quiet), VadEvent::Continue);
        }
    }
}
