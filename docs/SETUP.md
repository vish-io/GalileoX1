# Setup — speech model + Groq key (about 2 minutes)

GalileoX1 needs exactly two things before it can hear and think:

1. **Cohere Transcribe 2 Nano** — the on-device speech model (runs locally, nothing is uploaded)
2. **A Groq API key** — for the cloud brain (free tier is enough)

Everything is driven by one small tool: `galileo-setup`
(also built as `galileo`; same commands).

## Graphical setup (Windows + macOS) — 3 steps, no commands

Download the single app file — `GalileoX1.exe` (Windows) or `GalileoX1`
(macOS, from the `GalileoX1-macos` CI artifact) — and double-click it.
No zip, no installation. The app opens its setup wizard in your
browser (served locally by the app itself on 127.0.0.1 with a per-run
token; close the tab anytime and reopen the app to resume):

1. **Speech model** — checks this PC automatically (GalileoX1 folder,
   Hugging Face cache, Downloads, `GALILEO_MODEL_PATH`). Found →
   **Use found model** (checksum-verified local copy, no download).
   Not found → **Download model** (progress bar; SHA-256 verified
   before installing).
2. **Groq API key** — **Get a free key** opens console.groq.com;
   paste, **Test & save key** (live-verified, owner-only storage).
3. **Done** — plain-language summary, built-in demo button,
   **Finish & close**.

After setup, the wizard's final step has **🎙 Listen & act**: click it,
speak a command ("click Submit"), and GalileoX1 listens on this PC's
microphone, transcribes locally, plans (local rules first, Groq when
needed), and acts on the real desktop. Destructive or shell actions
are declined in this flow — nothing dangerous executes without an
explicit confirmation path. A typed-command box sits beside it for
accessibility/testing. Platform permissions: allow microphone access
when prompted; on macOS also grant **Accessibility** (System
Settings → Privacy & Security → Accessibility → GalileoX1) so the
agent can see and drive windows.

First-launch warnings (expected for unsigned builds): Windows
SmartScreen → **More info → Run anyway**; macOS Gatekeeper →
right-click the file → **Open** → **Open**.

Power users: the console `galileo-setup` and the native Win32 wizard
(`GalileoX1-SetupWin32`, Windows dev builds only) perform the same
steps. Everything below applies to `galileo-setup`.

## Setup 1 — download the speech model (command line)

This downloads the INT8 ONNX export of CohereLabs' **Cohere Transcribe 2
Nano** (450M parameters, Apache-2.0; community conversion
`gn64/cohere-transcribe-2-nano-onnx-int8`, tokenizer included in the
single file) with a progress bar, verifies its SHA-256 against the
pinned hash, and only then installs it. Interrupted downloads resume
(`.part` file) — just run the command again. Re-running when it's
already installed is a no-op; `--force` downloads again.

Useful options:

```bash
galileo-setup download-model --url <mirror-url> --sha256 <hex>  # custom source
GALILEO_MODEL_URL=... GALILEO_MODEL_SHA256=... galileo-setup download-model
```

Depending on your connection this is a few hundred MB, one time only.

## Setup 2 — add your Groq API key

1. Create a free key at <https://console.groq.com/keys> (sign up → API Keys → Create)
2. Save it:

```bash
galileo-setup add-key          # prompts (input hidden), or:
galileo-setup add-key gsk_...  # pass directly (shell history will remember it — prefer the prompt)
```

3. Verify it live (recommended):

```bash
galileo-setup add-key --test   # saves, then asks Groq "is this key valid?"
```

The key is validated before saving (must start with `gsk_`, no
whitespace, plausible length) and stored owner-only (`0600` on
macOS/Linux) at:

| OS | Location |
|---|---|
| Windows | `%APPDATA%\GalileoX1\groq.key` |
| macOS | `~/Library/Application Support/GalileoX1/groq.key` |
| Linux | `$XDG_CONFIG_HOME/galileox1/groq.key` or `~/.config/galileox1/groq.key` |

Set `GALILEO_HOME` to relocate everything (model + key + learned rules).
Alternatively skip the file and use an environment variable —
`GROQ_API_KEY` always wins over the stored key when set:

```bash
export GROQ_API_KEY=gsk_...
```

To remove the stored key: `galileo-setup remove-key`.

## Check everything

```bash
galileo-setup status
```

```
GalileoX1 setup status
  home directory : ~/.config/galileox1
  Speech model:      installed (checksum OK)
                       ~/.config/galileox1/models/cohere-transcribe-2-nano.int8.onnx (…)
  Groq API key:      gsk_••••••wxyz
                       source: stored in ~/.config/galileox1/groq.key

Ready: model + key present.
```

The key preview only ever shows the last 4 characters.

## Troubleshooting

| Symptom | Fix |
|---|---|
| `checksum mismatch … deleted` | Corrupted/interrupted download — just run `download-model` again (it resumes, then re-verifies) |
| `installed (custom download)` in status | You installed from `--url`; expected — status only calls it “checksum OK” for the pinned default artifact |
| Live check says HTTP 401 | Key was copied incompletely or revoked — regenerate at console.groq.com/keys and `add-key` again |
| "this build has no HTTP client (libcurl)" | Only possible on non-Windows builds without libcurl — the Windows build uses the built-in WinHTTP transport instead (no extra DLLs). Rebuild with `-DGALILEO_HAVE_CURL` or place the file manually at the shown `to:` path |
| Model present but transcription says "compiled without ONNX Runtime" | Expected until milestone M4 lands the ONNX runtime build flag; the download itself is complete and verified |
| Key works in shell but app says missing | The env var must be set where the app runs; or use `add-key` to store it |

## Privacy

- The speech model runs **on your device**; audio never leaves the machine for transcription.
- Your Groq key lives in one local file with owner-only permissions. It is sent only to `api.groq.com` as a Bearer token for brain requests — never to us (there is no Galileo server), never logged unmasked.
- `remove-key` deletes the file immediately.
