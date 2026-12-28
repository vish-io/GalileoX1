//! The two-tier event loop from the blueprint, ported 1:1:
//! fast router first (one round-trip for simple commands), planner loop
//! only after an explicit `delegate` (or implicitly from step 2 on).

use crate::{Action, Brain, BrainRequest, Config, OsAgent, RunReport, ScrollDir, StageTiming};
use anyhow::{bail, Context};
use std::time::Instant;

/// Run one transcribed command to completion (or `max_steps`).
///
/// `cached_snapshot` is the background thread's pre-fetched tree: step 0
/// uses it as-is (that is the whole "Trick B" — screen context costs ~0 ms
/// on the hot path); later steps re-snapshot, matching the blueprint.
pub async fn run_command(
    transcript: &str,
    cached_snapshot: &crate::UiSnapshot,
    brain: &dyn Brain,
    os: &dyn OsAgent,
    cfg: &Config,
) -> anyhow::Result<RunReport> {
    let mut report = RunReport {
        transcript: transcript.to_string(),
        actions: Vec::new(),
        steps: 0,
        planner_used: false,
        completed: false,
        timings: Vec::new(),
    };
    let mut snapshot = cached_snapshot.clone();
    let mut use_planner = false;

    for step in 0..cfg.max_steps {
        // Refresh before every step except the cached step 0.
        let t = Instant::now();
        if step > 0 {
            snapshot = os.snapshot().context("refreshing UI snapshot")?;
        }
        report.timings.push(StageTiming {
            stage: if step == 0 { "snapshot_cached" } else { "snapshot" },
            elapsed_ms: t.elapsed().as_millis() as u64,
        });

        let screen = snapshot.compress(cfg.tree_token_budget, cfg.max_nodes);
        let req = BrainRequest {
            command: transcript.to_string(),
            screen,
            history: report.actions.clone(),
            use_planner,
            max_tokens: if use_planner {
                cfg.max_tokens_planner
            } else {
                cfg.max_tokens_fast
            },
        };

        let t = Instant::now();
        let action = brain.next_action(&req).await.context("brain request")?;
        report.timings.push(StageTiming {
            stage: if use_planner { "brain_planner" } else { "brain_fast" },
            elapsed_ms: t.elapsed().as_millis() as u64,
        });
        report.steps += 1;

        let t = Instant::now();
        match &action {
            Action::Delegate { .. } => {
                use_planner = true;
                report.planner_used = true;
            }
            Action::Click { id } => os.click(*id).context("click")?,
            Action::Type { id, text } => os.type_into(*id, text).context("type")?,
            Action::Scroll { dir, amount } => {
                scroll(os, *dir, *amount)?;
            }
            Action::Shortcut { keys } => os.shortcut(keys).context("shortcut")?,
            Action::OpenUrl { url } => os.open_url(url).context("open_url")?,
            Action::Shell { cmd } => {
                if !cfg.enable_shell {
                    bail!("shell tool disabled by config (enable_shell=false); refused: {cmd}");
                }
                os.shell(cmd).context("shell")?;
            }
            Action::Done { .. } => {
                report.actions.push(action);
                report.completed = true;
                report.timings.push(StageTiming {
                    stage: "os_execute",
                    elapsed_ms: t.elapsed().as_millis() as u64,
                });
                report.planner_used = use_planner;
                return Ok(report);
            }
        }
        report.timings.push(StageTiming {
            stage: "os_execute",
            elapsed_ms: t.elapsed().as_millis() as u64,
        });
        report.actions.push(action);
    }

    report.planner_used = use_planner;
    Ok(report)
}

fn scroll(os: &dyn OsAgent, dir: ScrollDir, amount: i32) -> anyhow::Result<()> {
    os.scroll(dir, amount).context("scroll")
}

#[cfg(test)]
mod tests {
    use super::*;
    use crate::{UiNode, UiSnapshot};
    use async_trait::async_trait;
    use std::collections::VecDeque;
    use std::sync::Mutex;

    struct FakeBrain {
        script: Mutex<VecDeque<Action>>,
        planner_flags: Mutex<Vec<bool>>,
    }
    impl FakeBrain {
        fn new(actions: Vec<Action>) -> Self {
            Self {
                script: Mutex::new(actions.into_iter().collect()),
                planner_flags: Mutex::new(Vec::new()),
            }
        }
    }
    #[async_trait]
    impl Brain for FakeBrain {
        async fn next_action(&self, req: &BrainRequest) -> anyhow::Result<Action> {
            self.planner_flags.lock().unwrap().push(req.use_planner);
            Ok(self.script.lock().unwrap().pop_front().expect("script exhausted"))
        }
    }

    #[derive(Default)]
    struct FakeOs {
        calls: Mutex<Vec<String>>,
    }
    impl OsAgent for FakeOs {
        fn snapshot(&self) -> anyhow::Result<UiSnapshot> {
            Ok(UiSnapshot {
                app: "Fake".into(),
                window_title: "W".into(),
                nodes: vec![UiNode::new(1, "button", "Submit")],
            })
        }
        fn foreground_app(&self) -> anyhow::Result<String> {
            Ok("Fake".into())
        }
        fn click(&self, id: u32) -> anyhow::Result<()> {
            self.calls.lock().unwrap().push(format!("click#{id}"));
            Ok(())
        }
        fn type_into(&self, id: u32, text: &str) -> anyhow::Result<()> {
            self.calls.lock().unwrap().push(format!("type#{id}:{text}"));
            Ok(())
        }
        fn scroll(&self, _dir: ScrollDir, amount: i32) -> anyhow::Result<()> {
            self.calls.lock().unwrap().push(format!("scroll:{amount}"));
            Ok(())
        }
        fn shortcut(&self, keys: &[String]) -> anyhow::Result<()> {
            self.calls.lock().unwrap().push(format!("shortcut:{}", keys.join("+")));
            Ok(())
        }
        fn open_url(&self, url: &str) -> anyhow::Result<()> {
            self.calls.lock().unwrap().push(format!("open:{url}"));
            Ok(())
        }
        fn shell(&self, cmd: &str) -> anyhow::Result<()> {
            self.calls.lock().unwrap().push(format!("shell:{cmd}"));
            Ok(())
        }
    }

    fn cached() -> UiSnapshot {
        UiSnapshot {
            app: "Fake".into(),
            window_title: "W".into(),
            nodes: vec![UiNode::new(1, "button", "Submit")],
        }
    }

    #[tokio::test]
    async fn simple_command_is_one_brain_call() {
        let brain = FakeBrain::new(vec![
            Action::Click { id: 1 },
            Action::Done {
                reply: "clicked".into(),
            },
        ]);
        let os = FakeOs::default();
        let report = run_command("click submit", &cached(), &brain, &os, &Config::default())
            .await
            .unwrap();
        assert!(report.completed);
        assert!(!report.planner_used);
        assert_eq!(*brain.planner_flags.lock().unwrap(), vec![false, false]);
        assert_eq!(*os.calls.lock().unwrap(), vec!["click#1".to_string()]);
    }

    #[tokio::test]
    async fn delegate_switches_to_planner() {
        let brain = FakeBrain::new(vec![
            Action::Delegate {
                reason: Some("multi-step".into()),
            },
            Action::OpenUrl {
                url: "https://example.com".into(),
            },
            Action::Done {
                reply: "opened".into(),
            },
        ]);
        let os = FakeOs::default();
        let report = run_command("open example", &cached(), &brain, &os, &Config::default())
            .await
            .unwrap();
        assert!(report.completed);
        assert!(report.planner_used);
        assert_eq!(*brain.planner_flags.lock().unwrap(), vec![false, true, true]);
        assert_eq!(
            *os.calls.lock().unwrap(),
            vec!["open:https://example.com".to_string()]
        );
    }

    #[tokio::test]
    async fn shell_is_refused_when_disabled() {
        let brain = FakeBrain::new(vec![Action::Shell {
            cmd: "rm -rf /".into(),
        }]);
        let os = FakeOs::default();
        let err = run_command("run rm", &cached(), &brain, &os, &Config::default())
            .await
            .unwrap_err();
        assert!(err.to_string().contains("shell tool disabled"), "{err}");
        assert!(os.calls.lock().unwrap().is_empty());
    }

    #[tokio::test]
    async fn max_steps_without_done_reports_incomplete() {
        let brain = FakeBrain::new(vec![Action::Scroll {
            dir: ScrollDir::Down,
            amount: 3,
        }; 5]);
        let os = FakeOs::default();
        let report = run_command("scroll", &cached(), &brain, &os, &Config::default())
            .await
            .unwrap();
        assert!(!report.completed);
        assert_eq!(report.steps, 5);
        assert_eq!(os.calls.lock().unwrap().len(), 5);
    }
}
