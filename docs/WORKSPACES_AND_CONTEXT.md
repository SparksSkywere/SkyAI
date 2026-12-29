# SkyAI Workspaces, Projects & Context Management (v0.6.0)

SkyAI v0.6.0 adds **Projects & Native Workspace Learning**, **Memory Checkpoints**, and **Automatic Token-Budgeted Context Compaction** — all engineered specifically for small local models running on 8 GB VRAM or System RAM.

## 1. Projects & Native Codebase Learner

Instead of burning thousands of LLM tokens asking a local model to read every directory before making edits, SkyAI includes a fast **native C++20 codebase scanner** (`src/workspace/project_store.cpp`) that runs on a background thread at **0 LLM tokens**.

### On-Disk Layout (`projects/<project_id>/`)
- `project.json` — project name, `root_path`, description, `last_learned_at`, and scanned `file_count`.
- `knowledge.md` — structured, token-efficient living knowledge map:
  - `## Overview` — root folder, file counts by language/extension, and detected manifests/build files (`CMakeLists.txt`, `package.json`, `Cargo.toml`, `pyproject.toml`, `Makefile`, `README.md`, `.sln`/`.csproj`).
  - `## Directory Map` — compact indented tree (depth <= 3, skipping `.git`, `build`, `out`, `dist`, `node_modules`, `.venv`, `bin`, `obj`, `__pycache__`, `_deps`, etc.).
  - `## Key Files & Symbols` — fast line scan extracting `namespace`, `class`, `struct`, `def`, `fn`, `export function`, and `interface` declarations from key source files, capped for small-model token budgets.
  - `## Learned Notes` — durable notes written by you or bots via `save_project_note`. **Preserved verbatim across every re-learn!**
- `checkpoints/<cp_id>.json` — project-mirrored memory checkpoints.

### Using Projects in Chat & Studio
- Manage projects in **Studio -> Projects**: create/edit/delete projects, click **Learn Workspace**, edit `knowledge.md` directly, and view saved checkpoints.
- Attach a project from the **Chat** header dropdown (or click **Attach to Chat** in Studio). Once attached:
  - A token-budgeted excerpt of `knowledge.md` (up to ~2,400 chars, always preserving `## Learned Notes`) is injected into the bot's system prompt.
  - PC Control tools (`list_dir`, `read_file`, `write_file`, `run_command`) automatically default their working directory to the project's `root_path`.
  - Bots can call `learn_workspace` and `save_project_note` before editing code.

## 2. Memory Checkpoints

- Click **Checkpoint** in the Chat header (or ask a bot to call `save_checkpoint`) to snapshot the current conversation (`messages_snapshot`, `compacted_summary`, `compacted_up_to`, timestamp, and summary).
- Checkpoints are saved inside `bots/<bot_id>/chats/<chat_id>.json` and mirrored to `projects/<project_id>/checkpoints/<cp_id>.json` when a project is attached.
- Click **Restore** on any saved checkpoint in the **Memory Checkpoints** modal to jump right back to that point.

## 3. Automatic Context Cleanup (`ContextManager`)

Small local models slow down and lose coherence when long chats or 16 KB shell dumps fill their context window.

- **Live `Ctx: X.Xk/Y.Yk` pill** in the Chat header estimates active prompt tokens in real time (green < 65%, amber 65–85%, red > 85%).
- **Auto-compaction (> 70% budget)** or manual **Compact** folds older turns (`compacted_up_to`) into crisp 1-line bullets in `chat.compacted_summary`, stripping huge raw tool stdout dumps down to compact `[Tool <name>: summary]` lines while keeping recent turns verbatim.
- **Zero data loss:** the full raw `messages` array is **never deleted** from `chats/<chat_id>.json`.
