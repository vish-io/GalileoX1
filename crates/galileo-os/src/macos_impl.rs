//! macOS `OsAgent` — M3 (see PLAN §5). AX via `accessibility-sys`/`objc2`:
//! `AXUIElementCreateApplication(frontmost pid)` from `NSWorkspace`,
//! attribute walk (`kAXChildren`, `kAXRole`, `kAXTitle`/`kAXValue`),
//! `kAXPressAction` for click, `kAXValue` set for typing, `CGEvent` for
//! scroll/keys. Gate everything on `AXIsProcessTrusted()` — fail closed
//! with a Settings deep-link if untrusted. Compiled only on macOS; until
//! M3 it fails loudly instead of pretending to drive the desktop.

use galileo_core::{OsAgent, ScrollDir, UiSnapshot};

pub struct MacOsAgent;

impl MacOsAgent {
    pub fn new() -> Self {
        Self
    }
}

impl Default for MacOsAgent {
    fn default() -> Self {
        Self::new()
    }
}

const TODO: &str = "MacOsAgent not implemented yet — M3 in docs/PLAN.md (AXUIElement + CGEvent, Accessibility-gated)";

impl OsAgent for MacOsAgent {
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
