//! `OsAgent` implementations per platform (PLAN §5).
//!
//! - `MemoryOsAgent` — in-memory fixture; the Linux/dev/demo agent and the
//!   terminal node of the cfg tree. Records every call so tests/demos can
//!   show exactly what *would* have been driven.
//! - `windows_impl` (M2) — UIA tree walk + Invoke/Value patterns + SendInput.
//! - `macos_impl` (M3) — AXUIElement walk + Press/value + CGEvent.
//!
//! The Windows/macOS modules are cfg-gated stubs that fail loudly until
//! their milestone: they document the exact API sequence to implement and
//! keep the workspace compiling (and CI-verifiable) on every OS today.

pub mod memory;
pub mod windows_impl;
pub mod macos_impl;

pub use galileo_core::{OsAgent, ScrollDir, UiNode, UiSnapshot};
pub use memory::MemoryOsAgent;

#[cfg(windows)]
pub type PlatformAgent = windows_impl::WindowsOsAgent;
#[cfg(target_os = "macos")]
pub type PlatformAgent = macos_impl::MacOsAgent;
#[cfg(not(any(windows, target_os = "macos")))]
pub type PlatformAgent = MemoryOsAgent;

/// Construct the agent for the host OS.
pub fn platform_agent() -> PlatformAgent {
    #[cfg(windows)]
    return PlatformAgent::new();
    #[cfg(target_os = "macos")]
    return PlatformAgent::new();
    #[cfg(not(any(windows, target_os = "macos")))]
    return PlatformAgent::empty();
    #[cfg(any(windows, target_os = "macos"))]
    unreachable!("cfg'd returns above cover windows/macos")
}
