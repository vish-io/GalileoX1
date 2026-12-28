use galileo_core::{OsAgent, ScrollDir, UiSnapshot};
use std::sync::Mutex;

/// In-memory `OsAgent`: serves a fixed snapshot and records calls.
/// Used on unsupported platforms, in `--demo`, and as the test fixture the
/// golden-snapshot contract tests (PLAN §13) will pin Win/Mac output against.
pub struct MemoryOsAgent {
    snapshot: std::sync::RwLock<UiSnapshot>,
    calls: Mutex<Vec<String>>,
}

impl MemoryOsAgent {
    pub fn new(snapshot: UiSnapshot) -> Self {
        Self {
            snapshot: std::sync::RwLock::new(snapshot),
            calls: Mutex::new(Vec::new()),
        }
    }

    pub fn empty() -> Self {
        Self::new(UiSnapshot::default())
    }

    /// Replace the served snapshot (simulates the background cache thread
    /// refreshing the foreground tree, PLAN §5 "Trick B").
    pub fn set_snapshot(&self, snapshot: UiSnapshot) {
        *self.snapshot.write().unwrap() = snapshot;
    }

    pub fn calls(&self) -> Vec<String> {
        self.calls.lock().unwrap().clone()
    }

    fn record(&self, s: String) {
        self.calls.lock().unwrap().push(s);
    }

    fn require_node(&self, id: u32) -> anyhow::Result<()> {
        if self.snapshot.read().unwrap().nodes.iter().any(|n| n.id == id) {
            Ok(())
        } else {
            anyhow::bail!("no node #{id} in snapshot (stale?)");
        }
    }
}

impl OsAgent for MemoryOsAgent {
    fn snapshot(&self) -> anyhow::Result<UiSnapshot> {
        Ok(self.snapshot.read().unwrap().clone())
    }
    fn foreground_app(&self) -> anyhow::Result<String> {
        Ok(self.snapshot.read().unwrap().app.clone())
    }
    fn click(&self, id: u32) -> anyhow::Result<()> {
        self.require_node(id)?;
        self.record(format!("click#{id}"));
        Ok(())
    }
    fn type_into(&self, id: u32, text: &str) -> anyhow::Result<()> {
        self.require_node(id)?;
        self.record(format!("type#{id}:{text}"));
        Ok(())
    }
    fn scroll(&self, dir: ScrollDir, amount: i32) -> anyhow::Result<()> {
        self.record(format!("scroll:{dir:?}:{amount}"));
        Ok(())
    }
    fn shortcut(&self, keys: &[String]) -> anyhow::Result<()> {
        self.record(format!("shortcut:{}", keys.join("+")));
        Ok(())
    }
    fn open_url(&self, url: &str) -> anyhow::Result<()> {
        self.record(format!("open_url:{url}"));
        Ok(())
    }
    fn shell(&self, cmd: &str) -> anyhow::Result<()> {
        self.record(format!("shell:{cmd}"));
        Ok(())
    }
}
