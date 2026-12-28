//! GalileoX1 binary.
//!
//! Today: `--demo` runs the full two-tier loop end-to-end with a stub
//! transcriber, scripted brain and in-memory OS agent — no microphone,
//! API key or desktop required. Milestones M2–M6 (PLAN §11) swap each stub
//! for the real UIA/AX, cpal+Silero+Cohere and Groq implementations behind
//! the same traits, and add the tray/Tauri shell.

use galileo_brain::MockBrain;
use galileo_core::orchestrator::run_command;
use galileo_core::{Action, Config, ScrollDir, UiNode, UiSnapshot};
use galileo_os::MemoryOsAgent;
use galileo_stt::StubTranscriber;
use galileo_core::Transcriber;

const HELP: &str = "\
GalileoX1 — Rust voice OS agent (Windows + macOS) · see docs/PLAN.md

Usage:
  galileo --demo               run the two-tier loop with stub brain/OS (no mic/key needed)
  galileo --demo delegate      same, but the fast router delegates to the planner first
  galileo --help               this text

Env:
  GROQ_API_KEY                 Groq key for the live brain (M5)
  GROQ_BASE_URL                override API base (default https://api.groq.com/openai/v1)
";

fn demo_snapshot() -> UiSnapshot {
    UiSnapshot {
        app: "Demo Browser".into(),
        window_title: "Example — Sign in".into(),
        nodes: vec![
            UiNode::new(1, "textbox", "Email"),
            UiNode {
                value: Some("rahul@example.com".into()),
                ..UiNode::new(2, "textbox", "Password")
            },
            UiNode::new(3, "button", "Submit"),
            UiNode::new(4, "link", "Forgot password?"),
            UiNode {
                enabled: false,
                ..UiNode::new(5, "button", "Sign in with SSO (disabled demo) ")
            },
        ],
    }
}

#[tokio::main]
async fn main() -> anyhow::Result<()> {
    let args: Vec<String> = std::env::args().skip(1).collect();
    if args.iter().any(|a| a == "--help" || a == "-h") || args.is_empty() {
        print!("{HELP}");
        return Ok(());
    }
    if !args.iter().any(|a| a == "--demo") {
        eprint!("unknown arguments; try --demo or --help\n\n{HELP}");
        std::process::exit(2);
    }

    let delegate_mode = args.iter().any(|a| a == "delegate");
    let cfg = Config::default();
    let snapshot = demo_snapshot();
    let os = MemoryOsAgent::new(snapshot.clone());

    // STT stage (stub today — Cohere ONNX in M4): 420 ms of pretend speech.
    let stt = StubTranscriber::new(if delegate_mode {
        "find my invoice total and open the billing page"
    } else {
        "click submit"
    });
    let t = std::time::Instant::now();
    let transcript = stt.transcribe(&vec![0.0f32; 16_000 * 420 / 1000], 16_000).await?;
    let stt_ms = t.elapsed().as_millis();
    println!("transcript: {transcript:?} (STT stage, stub: {stt_ms} ms)");

    let brain = MockBrain::new(if delegate_mode {
        vec![
            Action::Delegate {
                reason: Some("multi-step task".into()),
            },
            Action::Scroll {
                dir: ScrollDir::Down,
                amount: 3,
            },
            Action::Click { id: 3 },
            Action::Done {
                reply: "Opened billing and clicked through (demo).".into(),
            },
        ]
    } else {
        vec![
            Action::Click { id: 3 },
            Action::Done {
                reply: "Clicked Submit (demo).".into(),
            },
        ]
    });

    let report = run_command(&transcript, &snapshot, &brain, &os, &cfg).await?;

    println!("completed: {} · steps: {} · planner_used: {}", report.completed, report.steps, report.planner_used);
    println!("actions:   {:?}", report.actions);
    println!("os calls:  {:?}", os.calls());
    println!("latency stages (ms):");
    for s in &report.timings {
        println!("  {:<16} {}", s.stage, s.elapsed_ms);
    }
    println!("  {:<16} {} (stub STT)", "stt_stub", stt_ms);
    println!("\nNote: brain/OS stages are stubs here; budget targets (PLAN §3) apply once Groq + real UIA/AX are wired in M2/M3/M5.");
    Ok(())
}
