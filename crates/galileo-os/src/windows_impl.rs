//! Windows `OsAgent` — M2 (see PLAN §5). UIA via the `windows` crate:
//! `IUIAutomationElementFromHandle(GetForegroundWindow())`, tree-walk with
//! a `TreeScope_Subtree` walker keeping `IsControlElement && IsEnabled`,
//! `InvokePattern`/`ValuePattern` for click/type, `SendInput` for
//! wheel/keys. Compiled only on Windows; until M2 it fails loudly instead
//! of pretending to drive the desktop.

use galileo_core::{OsAgent, ScrollDir, UiSnapshot};

pub struct WindowsOsAgent;

impl WindowsOsAgent {
    pub fn new() -> Self {
        Self
    }
}

impl Default for WindowsOsAgent {
    fn default() -> Self {
        Self::new()
    }
}

const TODO: &str = "WindowsOsAgent not implemented yet — M2 in docs/PLAN.md (UIA + SendInput via windows crate)";

impl OsAgent for WindowsOsAgent {
    fn snapshot(&self) -> anyhow::Result<UiSnapshot> {
        anyhow::bail!("{TODO}")
    }
    fn foreground_app(&self) -> anyhow::Result<String> {
        anyhow::bail!("{TODO}")
    }
    fn click(&self, _id: u32) -> anyhow::Result<()> {
        anyhow::bail!("{TODO}")
    }
    fn type_into(&self, _id: u32, _text: &str) -> anyhow::Result<()> {
        anyhow::bail!("{TODO}")
    }
    fn scroll(&self, _dir: ScrollDir, _amount: i32) -> anyhow::Result<()> {
        anyhow::bail!("{TODO}")
    }
    fn shortcut(&self, _keys: &[String]) -> anyhow::Result<()> {
        anyhow::bail!("{TODO}")
    }
    fn open_url(&self, _url: &str) -> anyhow::Result<()> {
        anyhow::bail!("{TODO}")
    }
    fn shell(&self, _cmd: &str) -> anyhow::Result<()> {
        anyhow::bail!("{TODO}")
    }
}
