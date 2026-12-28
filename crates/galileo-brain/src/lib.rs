//! Brain implementations: live Groq client + scripted mock.
//!
//! Groq specifics honoured here (PLAN §4/§7): JSON mode, temperature 0,
//! small `max_tokens`, connection pooling via one long-lived `reqwest`
//! client, fast/planner model chosen by the orchestrator's `use_planner`.

use async_trait::async_trait;
use galileo_core::{Action, Brain, BrainRequest, Config};
use std::collections::VecDeque;
use std::sync::Mutex;

pub const SYSTEM_PROMPT: &str = "You are a fast desktop OS agent. Given the user voice command and the visible UI elements, output ONLY valid JSON for the next action. Tools:\n\
- {\"tool\":\"click\",\"id\":int}\n\
- {\"tool\":\"type\",\"id\":int,\"text\":str}\n\
- {\"tool\":\"scroll\",\"dir\":\"up\"|\"down\",\"amount\":int}\n\
- {\"tool\":\"shortcut\",\"keys\":[\"ctrl\",\"c\"]}\n\
- {\"tool\":\"open_url\",\"url\":str}\n\
- {\"tool\":\"shell\",\"cmd\":str}\n\
- {\"tool\":\"delegate\",\"reason\":str}\n\
- {\"tool\":\"done\",\"reply\":str}\n\
If the command needs multiple steps (find/extract/send, cross-app work), output {\"tool\":\"delegate\"} instead of guessing.";

const DEFAULT_BASE_URL: &str = "https://api.groq.com/openai/v1";

/// Live Groq-backed brain. Models come from [`Config`] so quota/availability
/// drift is a config change, not a rebuild.
pub struct GroqBrain {
    api_key: String,
    base_url: String,
    fast_model: String,
    planner_model: String,
    client: reqwest::Client,
}

impl GroqBrain {
    pub fn from_env(cfg: &Config) -> anyhow::Result<Self> {
        Self::new(std::env::var("GROQ_API_KEY")?, cfg)
    }

    pub fn new(api_key: impl Into<String>, cfg: &Config) -> anyhow::Result<Self> {
        Ok(Self {
            api_key: api_key.into(),
            base_url: std::env::var("GROQ_BASE_URL").unwrap_or_else(|_| DEFAULT_BASE_URL.into()),
            fast_model: cfg.fast_model.clone(),
            planner_model: cfg.planner_model.clone(),
            // One pooled client for the process lifetime: reusing the TLS
            // connection is worth ~50-100 ms per call on the hot path.
            client: reqwest::Client::builder().build()?,
        })
    }
}

#[async_trait]
impl Brain for GroqBrain {
    async fn next_action(&self, req: &BrainRequest) -> anyhow::Result<Action> {
        let model = if req.use_planner {
            &self.planner_model
        } else {
            &self.fast_model
        };
        let history = serde_json::to_string(&req.history).unwrap_or_else(|_| "[]".into());
        let body = serde_json::json!({
            "model": model,
            "messages": [
                {"role": "system", "content": SYSTEM_PROMPT},
                {"role": "user", "content": format!(
                    "Command: {}\nScreen:\n{}\nHistory: {}",
                    req.command, req.screen, history
                )},
            ],
            "response_format": {"type": "json_object"},
            "temperature": 0.0,
            "max_tokens": req.max_tokens,
        });

        let resp = self
            .client
            .post(format!("{}/chat/completions", self.base_url.trim_end_matches('/')))
            .bearer_auth(&self.api_key)
            .json(&body)
            .send()
            .await?;
        let status = resp.status();
        let text = resp.text().await.unwrap_or_default();
        if !status.is_success() {
            // Surface 429 body verbatim: Retry-After handling / token-bucket
            // shedding (M5) needs the reason, and silently retrying burns TPM.
            anyhow::bail!("groq {status}: {}", truncate(&text, 400));
        }
        let parsed: serde_json::Value = serde_json::from_str(&text)?;
        let content = parsed["choices"][0]["message"]["content"]
            .as_str()
            .ok_or_else(|| anyhow::anyhow!("groq reply missing choices[0].message.content: {text}"))?;
        let action: Action = serde_json::from_str(content)
            .map_err(|e| anyhow::anyhow!("unparseable action JSON {content:?}: {e}"))?;
        Ok(action)
    }
}

fn truncate(s: &str, n: usize) -> String {
    s.chars().take(n).collect()
}

/// Scripted brain for tests/demo without an API key. Pops one action per
/// call; panics when the script runs out (a test bug, not a runtime case).
pub struct MockBrain {
    script: Mutex<VecDeque<Action>>,
}

impl MockBrain {
    pub fn new(actions: Vec<Action>) -> Self {
        Self {
            script: Mutex::new(actions.into()),
        }
    }
}

#[async_trait]
impl Brain for MockBrain {
    async fn next_action(&self, _req: &BrainRequest) -> anyhow::Result<Action> {
        Ok(self
            .script
            .lock()
            .unwrap()
            .pop_front()
            .expect("MockBrain script exhausted"))
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use galileo_core::{BrainRequest, Config};

    #[tokio::test]
    async fn mock_brain_pops_in_order() {
        let brain = MockBrain::new(vec![
            Action::Click { id: 1 },
            Action::Done {
                reply: "ok".into(),
            },
        ]);
        let req = BrainRequest {
            command: "click".into(),
            screen: String::new(),
            history: vec![],
            use_planner: false,
            max_tokens: Config::default().max_tokens_fast,
        };
        assert_eq!(brain.next_action(&req).await.unwrap(), Action::Click { id: 1 });
        assert!(matches!(
            brain.next_action(&req).await.unwrap(),
            Action::Done { .. }
        ));
    }
}
