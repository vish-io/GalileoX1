//! Speech-to-text implementations behind `galileo_core::Transcriber`.
//!
//! Now: [`StubTranscriber`] (returns a fixed string; drives tests/demos).
//! M4: [`CohereOnnxTranscriber`] — Cohere Transcribe 2 Nano, INT8 ONNX via
//! `ort`, streamed in ~250 ms chunks while speaking so speech-end only
//! pays for the final chunk. Fallback if no ONNX export is available:
//! `whisper-rs` (whisper.cpp) behind the same trait (PLAN §6).

use async_trait::async_trait;
use galileo_core::Transcriber;
use std::path::PathBuf;

/// Returns a canned transcript. For tests, `--demo`, and pipeline bring-up
/// before any model is vendored.
pub struct StubTranscriber {
    pub text: String,
}

impl StubTranscriber {
    pub fn new(text: impl Into<String>) -> Self {
        Self { text: text.into() }
    }
}

#[async_trait]
impl Transcriber for StubTranscriber {
    async fn transcribe(&self, _samples: &[f32], _sample_rate: u32) -> anyhow::Result<String> {
        Ok(self.text.clone())
    }
}

/// Cohere Transcribe 2 Nano (ONNX) — M4. Holds the model path only; the
/// `ort` session, streaming chunker and DirectML/CoreML providers land
/// with the model-downloader milestone. Fails loudly rather than faking a
/// transcript.
pub struct CohereOnnxTranscriber {
    pub model_path: PathBuf,
    pub language: Option<String>,
}

impl CohereOnnxTranscriber {
    pub fn new(model_path: impl Into<PathBuf>) -> Self {
        Self {
            model_path: model_path.into(),
            language: None,
        }
    }
}

#[async_trait]
impl Transcriber for CohereOnnxTranscriber {
    async fn transcribe(&self, _samples: &[f32], _sample_rate: u32) -> anyhow::Result<String> {
        anyhow::bail!(
            "CohereOnnxTranscriber not implemented yet (model: {}); see docs/PLAN.md M4 — use StubTranscriber for now",
            self.model_path.display()
        )
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[tokio::test]
    async fn stub_returns_canned_text() {
        let stt = StubTranscriber::new("click submit");
        assert_eq!(stt.transcribe(&[0.0; 160], 16_000).await.unwrap(), "click submit");
    }
}
