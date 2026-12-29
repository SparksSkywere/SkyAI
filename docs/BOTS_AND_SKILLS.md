# SkyAI — Bots, Skills, Memory & Saved Conversations

SkyAI is a 100% offline, native **Bot Studio**. Every bot, reusable Markdown skill, durable memory file, and conversation lives as plain, human-readable JSON and Markdown directly under your workspace root (`S:\_AI\SkyAI\`).

No database, no cloud sync, no hidden telemetry — you can inspect, back up, version-control, or edit any file with a plain text editor.

---

## 1. On-Disk Layout

```text
S:\_AI\SkyAI\
├── state.json                         # Remembers last active bot & chat across restarts
├── bots\
│   └── <bot_id>\
│       ├── bot.json                   # Bot identity, instructions, model/LoRA, settings, enabled skills
│       ├── memory.md                  # Durable per-bot Markdown notes & facts
│       └── chats\
│           └── <chat_id>.json         # Auto-saved conversation history (newest-first in UI)
└── skills\
    └── <skill_slug>\
        └── SKILL.md                   # Reusable Markdown skill with YAML frontmatter
```

### `bots/<bot_id>/bot.json`
```json
{
  "id": "local-assistant",
  "name": "Local Assistant",
  "title": "Everyday Local Specialist",
  "accent_color": [0.28, 0.64, 0.96],
  "instructions": "You are Local Assistant, a private, offline general-purpose specialist...",
  "model_file": "Qwen3-1.7B-Q8_0.gguf",
  "lora_file": "",
  "lora_scale": 1.0,
  "template_preset": "ChatML_Qwen",
  "memory_mode": "auto_spillover",
  "n_gpu_layers": 99,
  "temperature": 0.7,
  "max_tokens": 1024,
  "ctx_size": 4096,
  "enabled_skills": ["concise-tech"],
  "created_at": "2026-12-28T14:30:00Z",
  "updated_at": "2026-12-28T14:30:00Z"
}
```

- `model_file` resolves relative to `models\base\`.
- `lora_file` resolves relative to `models\loras\`.
- `template_preset` selects one of SkyAI's audited built-in templates (`ChatML_Qwen`, `Phi4`, `Gemma`, `SmolLM3`, `Raw`). Embedded GGUF chat templates remain ignored by default.
- `memory_mode` accepts `auto_spillover` (default: VRAM with 1024 MiB headroom -> System RAM spillover), `ram_only`, or `manual`.

### `bots/<bot_id>/memory.md`
Plain Markdown file storing durable facts for that specific bot (e.g. hardware specs, naming conventions, project paths). Whenever `memory.md` is non-empty, SkyAI automatically injects it into that bot's system prompt.

### `bots/<bot_id>/chats/<chat_id>.json`
```json
{
  "id": "chat_20261228_143510_a1b2",
  "bot_id": "local-assistant",
  "title": "Explain KV cache quantisation on Turing",
  "created_at": "2026-12-28T14:35:10Z",
  "updated_at": "2026-12-28T14:35:22Z",
  "messages": [
    {
      "role": "user",
      "content": "Explain KV cache quantisation on Turing",
      "timestamp": "2026-12-28T14:35:10Z",
      "model_used": "",
      "tok_per_sec": 0.0
    },
    {
      "role": "assistant",
      "content": "Q8_0 KV cache halves KV VRAM...",
      "timestamp": "2026-12-28T14:35:22Z",
      "model_used": "Qwen3-1.7B-Q8_0.gguf",
      "tok_per_sec": 42.6
    }
  ]
}
```

- **Auto-Save Guarantee:** Every user message is written atomically (`.tmp` + rename) the moment you press Send, and every assistant reply is written atomically when generation completes or is stopped. Closing `SkyAI.exe` never loses a message.
- **Auto-Titling:** New chats are automatically titled from the first user message and can be renamed or deleted at any time from the left sidebar.

### `skills/<skill_slug>/SKILL.md`
```markdown
---
name: Concise Tech
description: Practical, straight-talking IT answers without fluff.
---

# Concise Tech
- Give direct, practical, technically accurate answers.
...
```

Skills are shared across the entire workspace. Edit any skill live in **Studio -> Skills**, and toggle any combination of skills on or off per bot in **Bot Settings**.

---

## 2. Effective System Prompt Composition Order

At inference time, SkyAI compiles the active bot's effective system prompt in a fixed, deterministic order before formatting with the bot's audited built-in template:

1. **Bot Instructions** (`bot.json -> instructions`)
2. **Durable Memory** (`bots/<bot_id>/memory.md`, omitted if empty):
   `## Durable Memory\n<memory.md>`
3. **Enabled Skills** (in the order listed in `bot.json -> enabled_skills`, each from `skills/<slug>/SKILL.md`):
   `## Skill: <skill.name>\n<skill.body>`

---

## 3. Shared-Base LoRA Hot-Swapping Between Bots

To keep VRAM usage minimal on 8 GB GPUs (like the RTX 2060 SUPER), multiple bots can share the exact same `model_file` while each pointing to a different lightweight role `lora_file` (15–80 MB):

- **Switching to a bot on the same loaded base model:** SkyAI keeps the base model resident in VRAM/RAM and **automatically hot-swaps** the new bot's LoRA adapter (or clears the LoRA if the bot has none) in milliseconds.
- **Switching to a bot on a different base model:** SkyAI displays a one-click **Load <model>** button in the Chat header so you stay in control of VRAM swaps; clicking it loads the bot's base model using its configured `memory_mode` and `ctx_size`, then automatically applies its LoRA as soon as the base finishes loading.

---

## 4. First-Run Starter Seeding

On first launch — **only if both `bots\` and `skills\` are empty** — SkyAI seeds two starter bots and two starter skills without touching any existing user data:

- **Starter Bots:** `Quick Router` (`Qwen3-0.6B-Q8_0.gguf`) and `Local Assistant` (`Qwen3-1.7B-Q8_0.gguf`)
- **Starter Skills:** `concise-tech` and `code-review`

---

## 5. Conversation Lifecycle, Immediate Save & Archiving (v0.4.0)

- **Workspace Root Resolution:** SkyAI resolves its workspace root directly from the running executable's OS path (`GetModuleFileNameW` on Windows, `/proc/self/exe` on Linux). When launched from `<workspace>\bin\SkyAI.exe` (including double-clicking in Explorer or via a shortcut), the parent directory (`<workspace>`, e.g. `S:\_AI\SkyAI`) is always used regardless of the process working directory.
- **Immediate Atomic Save:** Clicking the `+` button beside **CONVERSATIONS** immediately allocates a unique `chat_id`, writes `bots\<bot_id>\chats\<chat_id>.json`, and updates `state.json` on disk — without waiting for the first message. Every user message, assistant completion/stop, rename, archive/unarchive, and clean shutdown persists atomically via `MoveFileExW(..., MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)` on Windows (and atomic `rename` on Linux).
- **Conversation Actions (`...` menu & right-click context menu):**
  - **Rename:** Updates `title` and saves immediately.
  - **Archive / Unarchive:** Persists `"archived": true | false` in the chat JSON (backward-compatible default `false` for older chat files). Archived conversations move into a collapsible **Archived (N)** section at the bottom of the sidebar so they stay safely on disk and can be reopened or restored anytime.
  - **Delete:** Prompts with a **Delete Conversation?** confirmation modal before permanently removing the JSON file from disk.
