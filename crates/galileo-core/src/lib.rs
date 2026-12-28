//! GalileoX1 core: shared types, platform/brain/STT traits, the two-tier
//! orchestrator, UI-tree compression and latency reporting.
//!
//! Everything platform-specific lives behind [`OsAgent`]; everything
//! model-specific behind [`Brain`] / [`Transcriber`]. See `docs/PLAN.md`.

pub mod orchestrator;

use async_trait::async_trait;
use serde::{Deserialize, Serialize};

// ---------------------------------------------------------------------------
// UI snapshot (serialisable view of a UIA / AX tree)
// ---------------------------------------------------------------------------

/// One interactive element from the foreground window's UIA (Windows) or
/// AX (macOS) tree. IDs are opaque, snapshot-scoped, and only meaningful
/// against the [`UiSnapshot`] that produced them.
#[derive(Debug, Clone, Serialize, Deserialize, PartialEq)]
pub struct UiNode {
    pub id: u32,
    /// Platform role/control-type, normalised: "button", "textbox", "link", …
    pub role: String,
    pub name: String,
    #[serde(default, skip_serializing_if = "Option::is_none")]
    pub value: Option<String>,
    #[serde(default = "default_true")]
    pub enabled: bool,
    #[serde(default)]
    pub offscreen: bool,
    /// Hint for the prompt/audit log: roles like Delete/Send/Pay.
    #[serde(default)]
    pub destructive: bool,
}

fn default_true() -> bool {
    true
}

impl UiNode {
    pub fn new(id: u32, role: impl Into<String>, name: impl Into<String>) -> Self {
        Self {
            id,
            role: role.into(),
            name: name.into(),
            value: None,
            enabled: true,
            offscreen: false,
            destructive: false,
        }
    }
}

#[derive(Debug, Clone, Serialize, Deserialize, PartialEq, Default)]
pub struct UiSnapshot {
    pub app: String,
    pub window_title: String,
    pub nodes: Vec<UiNode>,
}

/// Rough token estimate (chars / 4) — deliberately conservative; the guard
/// in the orchestrator exists to keep us under Groq free-tier TPM limits,
/// not to be linguistically exact.
pub fn estimate_tokens(text: &str) -> usize {
    text.chars().count().div_ceil(4)
}

impl UiSnapshot {
    /// Compress to the step-0 prompt budget: interactive, enabled,
    /// on-screen nodes only, labels truncated, list capped. This is the
    /// "Trick B" defence from the plan — never ship a raw 3 000-token tree.
    pub fn compress(&self, token_budget: usize, max_nodes: usize) -> String {
        let mut lines: Vec<String> = self
            .nodes
            .iter()
            .filter(|n| n.enabled && !n.offscreen)
            .take(max_nodes)
            .map(|n| {
                let mut line = format!("#{} [{}] {}", n.id, n.role, truncate(&n.name, 40));
                if let Some(v) = &n.value {
                    if !v.is_empty() {
                        line.push_str(&format!(" = {:?}", truncate(v, 30)));
                    }
                }
                if n.destructive {
                    line.push_str(" (destructive)");
                }
                line
            })
            .collect();

        // Shed lowest-priority tail lines until under budget.
        while lines.len() > 1 && estimate_tokens(&lines.join("\n")) > token_budget {
            lines.pop();
        }
        let mut out = format!(
            "app={} window={:?}\n{}",
            self.app,
            self.window_title,
            lines.join("\n")
        );
        if estimate_tokens(&out) > token_budget {
            out = truncate(&out, token_budget.saturating_mul(4));
        }
        out
    }
}

fn truncate(s: &str, max_chars: usize) -> String {
    if s.chars().count() <= max_chars {
        return s.to_string();
    }
    let cut: String = s.chars().take(max_chars.saturating_sub(1)).collect();
    format!("{cut}…")
}

// ---------------------------------------------------------------------------
// Actions (the model's JSON vocabulary — mirrors the Python blueprint)
// ---------------------------------------------------------------------------

#[derive(Debug, Clone, Copy, Serialize, Deserialize, PartialEq, Eq)]
#[serde(rename_all = "lowercase")]
pub enum ScrollDir {
    Up,
    Down,
}

/// One tool call from the brain. Serialised exactly as in the blueprint,
/// e.g. `{"tool":"click","id":3}`.
#[derive(Debug, Clone, Serialize, Deserialize, PartialEq)]
#[serde(tag = "tool", rename_all = "snake_case")]
pub enum Action {
    Click {
        id: u32,
    },
    Type {
        id: u32,
        text: String,
    },
    Scroll {
        dir: ScrollDir,
        amount: i32,
    },
    Shortcut {
        keys: Vec<String>,
    },
    OpenUrl {
        url: String,
    },
    /// Gated by `Config::enable_shell` (off by default).
    Shell {
        cmd: String,
    },
    /// Fast-router escape hatch: hand off to the planner model.
    Delegate {
        #[serde(default)]
        reason: Option<String>,
    },
    Done {
        reply: String,
    },
}

// ---------------------------------------------------------------------------
// Config
// ---------------------------------------------------------------------------

#[derive(Debug, Clone, Serialize, Deserialize, PartialEq)]
pub struct Config {
    /// Step-0 model. One of the fast Groq models; verify availability at
    /// runtime — kept as config, never hard-coded in the loop.
    pub fast_model: String,
    /// Planner model for multi-step tasks.
    pub planner_model: String,
    /// `min_silence_duration_ms` for Silero VAD (120, not the 500 default).
    pub vad_silence_ms: u64,
    pub max_tokens_fast: u32,
    pub max_tokens_planner: u32,
    /// Planner loop cap.
    pub max_steps: usize,
    /// Token budget for the compressed UI tree sent on step 0.
    pub tree_token_budget: usize,
    pub max_nodes: usize,
    /// Shell tool requires explicit opt-in + confirmation policy upstream.
    pub enable_shell: bool,
}

impl Default for Config {
    fn default() -> Self {
        Self {
            fast_model: "openai/gpt-oss-20b".to_string(),
            planner_model: "llama-3.3-70b-versatile".to_string(),
            vad_silence_ms: 120,
            max_tokens_fast: 80,
            max_tokens_planner: 512,
            max_steps: 5,
            tree_token_budget: 400,
            max_nodes: 40,
            enable_shell: false,
        }
    }
}

// ---------------------------------------------------------------------------
// Traits (the three seams)
// ---------------------------------------------------------------------------

#[derive(Debug, Clone, PartialEq)]
pub struct BrainRequest {
    pub command: String,
    /// Already-compressed UI tree text.
    pub screen: String,
    pub history: Vec<Action>,
    /// false = fast router (step 0), true = planner loop.
    pub use_planner: bool,
    pub max_tokens: u32,
}

/// Cloud brain seam. Implementations: `galileo-brain::GroqBrain`, `MockBrain`.
#[async_trait]
pub trait Brain: Send + Sync {
    async fn next_action(&self, req: &BrainRequest) -> anyhow::Result<Action>;
}

/// OS seam. Windows impl drives UIA/SendInput, macOS impl drives AX/CGEvent,
/// both behind this one trait (see PLAN §5). Methods are synchronous like
/// the underlying COM/AX calls; callers run them on a blocking thread if
/// needed.
pub trait OsAgent: Send + Sync {
    fn snapshot(&self) -> anyhow::Result<UiSnapshot>;
    fn foreground_app(&self) -> anyhow::Result<String>;
    fn click(&self, id: u32) -> anyhow::Result<()>;
    fn type_into(&self, id: u32, text: &str) -> anyhow::Result<()>;
    fn scroll(&self, dir: ScrollDir, amount: i32) -> anyhow::Result<()>;
    fn shortcut(&self, keys: &[String]) -> anyhow::Result<()>;
    fn open_url(&self, url: &str) -> anyhow::Result<()>;
    fn shell(&self, cmd: &str) -> anyhow::Result<()>;
}

/// STT seam. Implementations stream internally; this trait is the
/// finalise-on-speech-end surface the orchestrator needs.
#[async_trait]
pub trait Transcriber: Send + Sync {
    async fn transcribe(&self, samples: &[f32], sample_rate: u32) -> anyhow::Result<String>;
}

// ---------------------------------------------------------------------------
// Latency reporting
// ---------------------------------------------------------------------------

#[derive(Debug, Clone, PartialEq)]
pub struct StageTiming {
    pub stage: &'static str,
    pub elapsed_ms: u64,
}

#[derive(Debug, Clone, PartialEq)]
pub struct RunReport {
    pub transcript: String,
    pub actions: Vec<Action>,
    pub steps: usize,
    pub planner_used: bool,
    /// False if `max_steps` was hit without a `done` action.
    pub completed: bool,
    pub timings: Vec<StageTiming>,
}

impl RunReport {
    pub fn total_ms(&self) -> u64 {
        self.timings.iter().map(|t| t.elapsed_ms).sum()
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn action_json_matches_blueprint() {
        let a: Action = serde_json::from_str(r#"{"tool":"click","id":3}"#).unwrap();
        assert_eq!(a, Action::Click { id: 3 });
        let b: Action = serde_json::from_str(r#"{"tool":"done","reply":"hi"}"#).unwrap();
        assert_eq!(
            b,
            Action::Done {
                reply: "hi".to_string()
            }
        );
        let c: Action = serde_json::from_str(r#"{"tool":"delegate"}"#).unwrap();
        assert_eq!(
            c,
            Action::Delegate { reason: None }
        );
        assert_eq!(
            serde_json::to_string(&Action::Click { id: 3 }).unwrap(),
            r#"{"tool":"click","id":3}"#
        );
    }

    #[test]
    fn compression_filters_and_budgets() {
        let mut nodes: Vec<UiNode> = (1..=100)
            .map(|i| UiNode::new(i, "button", format!("Button number {i} with a long label")))
            .collect();
        nodes.push(UiNode {
            id: 101,
            role: "button".into(),
            name: "Disabled".into(),
            value: None,
            enabled: false,
            offscreen: false,
            destructive: false,
        });
        let snap = UiSnapshot {
            app: "Test".into(),
            window_title: "W".into(),
            nodes,
        };
        let text = snap.compress(400, 40);
        assert!(estimate_tokens(&text) <= 400, "over budget: {text}");
        assert!(!text.contains("Disabled"));
        assert!(!text.contains("#41"), "node cap not respected: {text}");
    }
}
