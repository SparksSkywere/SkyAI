# SkyAI Tools & Local PC Control

SkyAI v0.5.0 adds a **100% offline local Tool Engine** (`src/tools/tool_engine.hpp` & `.cpp`) so local bots can configure themselves when asked and assist with coding and tests on your PC — while keeping zero networking DLLs compiled into `SkyAI.exe`.

## Per-Bot Permissions

Every bot stores four tool settings in `bots/<id>/bot.json` (all backward-compatible with earlier profiles):

| Field | Default | Purpose |
| --- | --- | --- |
| `allow_self_config` | `true` | Lets the bot create/update skills, toggle its own skills, save memory notes, and update its instructions when asked. |
| `allow_pc_control` | `false` | Off by default. Enables local filesystem and shell tools for coding and running tests. |
| `auto_approve_tools` | `false` | When `false`, mutating and shell tools pause for an **Approve / Deny** card in chat. When `true`, allowed tools run automatically. |
| `pc_workspace_dir` | `""` | Optional default working directory for `run_command` and relative file paths (blank defaults to the SkyAI workspace root). |

All four controls live under **Tools & PC Control** inside **Bot Settings**.

## Tool Protocol

When `allow_self_config` or `allow_pc_control` is enabled, `BotStore::compose_effective_system_prompt()` appends a compact `## Tools` section listing only the bot's enabled tools and the exact call format:

```xml
<tool_call>{"tool": "tool_name", "args": {...}}</tool_call>
```

`ToolEngine::parse_tool_calls()` extracts all valid `<tool_call>` blocks from the assistant's finished message (tolerating whitespace or Markdown code fences inside the tags).

## Built-In Tools

### Self-Configuration (`allow_self_config`)
- `save_skill`: `{"slug", "name", "description", "body", "enable_for_bot": true}` — writes `skills/<slug>/SKILL.md` and optionally enables it on the active bot immediately.
- `toggle_skill`: `{"slug", "enabled": true|false}` — enables or disables an existing skill in `bots/<id>/bot.json`.
- `save_memory`: `{"fact", "mode": "append"|"replace"}` — appends or replaces notes in `bots/<id>/memory.md`.
- `update_instructions`: `{"instructions"}` — updates the bot's system prompt in `bots/<id>/bot.json`.

### Local PC Coding & Testing (`allow_pc_control`)
- `list_dir`: `{"path"}` — lists files and folders (sorted, bounded to 200 entries). *Read-only.*
- `read_file`: `{"path", "start_line": 1, "max_lines": 200}` — reads a text file with line numbers (capped at 400 lines / 32 KB). *Read-only.*
- `write_file`: `{"path", "content"}` — creates parent directories if needed and writes atomically (`MoveFileExW` on Windows, `rename` on Linux).
- `run_command`: `{"command", "working_dir": "", "timeout_sec": 30}` — runs a local shell command (`powershell.exe -NoProfile -NonInteractive -ExecutionPolicy Bypass -Command ...` via Win32 `CreateProcessW` + anonymous pipes on Windows; `/bin/sh -c ...` on Linux), enforces timeout termination (1–120 s), and captures exit code + bounded stdout/stderr (16 KB max). **Uses only OS process APIs — zero networking DLLs.**

## Execution & Approval Model

1. **Read-only PC tools** (`list_dir`, `read_file`) run immediately when `allow_pc_control` is enabled.
2. **Mutating & shell tools** (`run_command`, `write_file`, `save_skill`, `toggle_skill`, `save_memory`, `update_instructions`) either run immediately if `auto_approve_tools` is checked, or render an in-chat **Tool Approval Card** displaying the tool name and arguments/command with **Approve** and **Deny** buttons.
3. Approved tools execute on a **background worker thread** so the UI never freezes.
4. Results are saved to the conversation (`role: "tool"` in `bots/<id>/chats/<chat_id>.json`), rendered as compact tinted cards (auto-collapsible for long outputs), and automatically fed back to the bot for its follow-up response (capped at 6 consecutive tool steps per user turn).
5. If a self-config tool modifies skills, memory, or instructions, the UI refreshes its in-memory store immediately.

## Verification

`SkyAI.exe --self-test` runs `ToolEngine::run_self_test()`, verifying:
- `<tool_call>` JSON parsing (plain and fenced).
- Self-config execution (`save_skill` + `save_memory`) and disk persistence in an isolated temp workspace.
- PC tools (`write_file`, `read_file`, `list_dir`, and `run_command` verifying exit code `0` and captured stdout).
- Complete cleanup of the temporary test directory.

## v0.6.0 Workspace, Checkpoint & Isolated Web Tools

### Workspace & Checkpoint Tools
- `learn_workspace`: `{}` — runs the native C++20 codebase scanner on the attached Project and refreshes `projects/<id>/knowledge.md` (0 LLM tokens). *Read-only.*
- `save_project_note`: `{"note"}` — appends a persistent architectural finding or decision under `## Learned Notes` in `projects/<id>/knowledge.md`.
- `save_checkpoint`: `{"name", "summary"}` — saves a named Memory Checkpoint of the active chat (and mirrors it to the attached Project's `checkpoints/` folder).

### Isolated Web Tools (Double-Locked: Top-Bar `Web Armed` + Bot `Allow Web`)
- `web_search`: `{"query", "max_results": 5}` — searches DuckDuckGo HTML via `scripts/web_helper.py` (stdlib-only, SSRF-protected).
- `web_fetch`: `{"url", "max_chars": 6000}` — fetches readable text from a public `http://` or `https://` URL via `scripts/web_helper.py`.
- Every web call **always** requires an in-chat **Approve / Deny** card, logs to `logs/web_audit.jsonl`, wraps output as `[UNTRUSTED WEB CONTENT]`, and taints the turn so follow-up PC/self-config tools force manual approval.
