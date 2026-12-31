# SkyAI Training Area

Status: v0.8.0. Training is implemented in **Studio > Training**. The training environment is created only when you click **Set up env** (see section 9).

## 1. Purpose

Train small **role LoRAs** locally on SP-MAIN so each specialist behaves the way you want, then export them as GGUF adapters that `libllama` can hot-swap. Training is optional: SkyAI runs fine with base models and system prompts alone.

## 2. Design

- The Training Area is a panel in **Studio**.
- Training itself runs in an **isolated Python virtual environment** at `training/.venv`, as a **child process** launched by the native app only when you start a run.
- The native app never links Python. If training crashes or runs out of memory, SkyAI stays up.
- Before a run, the VRAM budget manager unloads GPU-resident inference models; afterwards it reloads the pinned set.
- Training is **offline**: base weights come from local files, and the sidecar is started with offline environment flags.

Folder layout:

```
training/
├── .venv/          Isolated Python environment (created by Set up env)
├── datasets/       Per-role JSONL datasets
├── configs/        Run settings (last_run.json)
├── output/         Run folders: checkpoints, logs, exported adapters
├── weights/        Hugging Face training weights (safetensors)
├── cache/          pip, Hugging Face, torch and temp caches
├── python/         Python 3.12 embeddable package, only if no suitable Python is installed
└── sidecar/        setup_env.py and train_role.py
```

## 3. Dataset editor

- One dataset per role: `training/datasets/<role>.jsonl`.
- Table/list view of examples, with an editor for each message.
- Add, duplicate, delete, search, filter by tag.
- Import/export JSONL; import validates every line and reports bad lines with line numbers.
- Optional: turn a Daily Driver conversation into training examples (you review before saving).
- Train/validation split setting (default 95/5, or a fixed validation file).

### JSONL format

One JSON object per line, chat format:

```json
{"messages": [{"role": "system", "content": "You are SkyAI's code specialist."}, {"role": "user", "content": "Write a PowerShell one-liner to list the 10 largest files in a folder."}, {"role": "assistant", "content": "Get-ChildItem -File -Recurse | Sort-Object Length -Descending | Select-Object -First 10 FullName, Length"}], "tags": ["powershell"]}
```

Rules:

- `messages` is required; roles are `system` (optional), `user`, `assistant`.
- Multi-turn examples are allowed.
- Loss is computed on **assistant tokens only** (prompt masking), so the model learns the role's answers, not to repeat prompts.
- Keep the system prompt in training examples consistent with the role's system prompt in the flow.

Dataset size guidance: a few hundred good, consistent examples per role is a sensible starting point; quality and consistency matter more than volume.

## 4. 8 GB Turing-safe QLoRA recipe

Target: RTX 2060 SUPER 8 GB, Turing SM 7.5, **FP16 not BF16**.

| Setting | Default (1.7B–4B base) | Notes |
| --- | --- | --- |
| Method | QLoRA | Base frozen in 4-bit, train LoRA adapters |
| Base quantisation | 4-bit **NF4**, double quantisation | bitsandbytes |
| Compute dtype | **float16** | Turing has no native BF16 |
| Mixed precision | `fp16=True`, `bf16=False` | Gradient scaling handled by Trainer |
| Gradient checkpointing | On | Saves activation memory |
| Optimiser | `paged_adamw_8bit` | Paged to avoid VRAM spikes |
| LoRA rank `r` | 16 | 8 for tiny roles, 32 if underfitting |
| LoRA alpha | 32 | Typically 2 × r |
| LoRA dropout | 0.05 | |
| Target modules | `q_proj, k_proj, v_proj, o_proj, gate_proj, up_proj, down_proj` | Attention-only for smaller adapters |
| Per-device batch size | 1 (1.7B–4B) | |
| Gradient accumulation | 8–16 | Effective batch 8–16 |
| Max sequence length | 1024 (up to 2048 for 1.7B) | Biggest lever on VRAM |
| Learning rate | 2e-4 | Cosine schedule, warmup ratio 0.03 |
| Epochs | 2–3 | Watch validation loss for overfitting |
| Max grad norm | 1.0 | |
| Seed | fixed, recorded | Reproducibility |

Expected fit: 0.6B–1.7B bases train comfortably; 3B–4B bases fit with batch 1, checkpointing and sequence length ≤ 1024. Larger bases (Gemma 4 E4B) are not a training target on 8 GB.

If a run hits CUDA out-of-memory: reduce sequence length, keep batch at 1, increase accumulation, enable/confirm gradient checkpointing, reduce rank, or close other GPU apps.

## 5. Base weights for training

- QLoRA trains on the original **Hugging Face Transformers weights** (safetensors), not on GGUF inference files.
- Those training weights are stored locally under `S:\_AI\SkyAI\training\` (e.g. `training/base_hf/<model>/`) or another folder under `S:\_AI`, never `D:\`.
- Download only via the opt-in Model Hub (or manual local copy), with the same verification as inference models.
- The exported GGUF adapter is then applied to the quantised GGUF base at inference. Training on the full-precision base and applying to a Q4_K_M base is standard practice for LoRA; check quality on the quantised base.

## 6. Sidecar launch and protocol

### Launch

- SkyAI starts `training/.venv/Scripts/python.exe training/sidecar/train_role.py --config training/configs/<role>.json` (Linux: `training/.venv/bin/python`).
- Arguments are passed as an argument list, not through a shell.
- Environment: `HF_HUB_OFFLINE=1`, `TRANSFORMERS_OFFLINE=1`, `HF_DATASETS_OFFLINE=1`, `WANDB_DISABLED=true`, `DO_NOT_TRACK=1`. No experiment tracking services.

### Telemetry: JSON Lines on stdout

The sidecar writes one JSON object per line to stdout. Anything that is not JSON (library warnings) goes to stderr and is shown in a log pane.

```json
{"event": "start", "run_id": "code-20270115-101500", "role": "code", "base": "Qwen/Qwen3-1.7B", "total_steps": 240}
{"event": "step", "step": 10, "epoch": 0.12, "loss": 1.842, "lr": 0.00019, "vram_used_mib": 5120, "vram_total_mib": 8192, "tokens_per_s": 1850}
{"event": "eval", "step": 50, "eval_loss": 1.611}
{"event": "checkpoint", "step": 100, "path": "training/output/code-20270115-101500/checkpoint-100"}
{"event": "export", "status": "ok", "path": "models/loras/qwen3-1.7b-code-r16-20270115.gguf", "sha256": "<hex>"}
{"event": "end", "status": "completed", "steps": 240}
```

Errors:

```json
{"event": "error", "kind": "cuda_oom", "message": "CUDA out of memory", "step": 37}
```

- The supervisor reads stdout line by line, parses JSON, and posts events to the UI.
- Live charts: training loss, validation loss, VRAM used.
- **Cancel** asks the sidecar to stop at the next step (control via stdin command `{"cmd": "cancel"}` or a cancel file), then terminates the process if it doesn't exit within a timeout.
- Every run writes `training/output/<run_id>/run.jsonl` with all events for later review.

## 7. Export to GGUF LoRA

1. Training saves the PEFT adapter (`adapter_model.safetensors` + `adapter_config.json`) in the run folder.
2. Convert with llama.cpp's `convert_lora_to_gguf.py` (from the pinned llama.cpp source), pointing at the local base model for metadata:
   ```
   python convert_lora_to_gguf.py training/output/<run_id>/adapter --base training/base_hf/<model> --outfile training/output/<run_id>/adapter.gguf --outtype f16
   ```
3. Validate the exported adapter: loads in `libllama`, matches the target base.
4. Copy/move into `models/loras/` using the naming convention, write the sidecar metadata and SHA-256, and register it in `models/registry.json`.
5. The new adapter appears in the Model Manager and can be selected on specialist nodes.

## 8. Evaluation

Not implemented in v0.8.0. The original plan:

- Hold-out validation loss per run.
- Fixed per-role prompt set ("role eval") run before and after, side by side in Studio, using the same seeds and sampling.
- Compare against the base model with only the role system prompt, to see whether the LoRA actually adds something.

## 9. Training environment setup

Nothing is installed until you click **Set up env** in **Studio > Training**. That runs `training/sidecar/setup_env.py`, which:

- Looks for an installed Python 3.11 to 3.14. Python 3.15 (the system Python on SP-MAIN) has no PyTorch wheels, so it is skipped.
- If none is found, downloads the Python 3.12 embeddable package into `training/python` and bootstraps pip.
- Creates `training/.venv` and installs CUDA-enabled PyTorch (cu126 index), `transformers`, `peft`, `accelerate`, `bitsandbytes` and `datasets`. Versions are not pinned.
- Keeps pip, Hugging Face, torch and temp caches in `training/cache`, inside the SkyAI folder. Nothing is written to `D:\`.

Setup needs internet access once to download Python packages. It only runs when you click the button. On SP-MAIN it used Python 3.14.11 and torch 2.14.1+cu126, and bitsandbytes 4-bit training worked on the RTX 2060 SUPER.

Training itself runs offline. See section 10.

## 10. Implemented in v0.8.0

Studio > Training has two panes.

**Dataset**: JSONL chat examples in `training/datasets`. Create, load, add, edit and delete examples and messages, with per-example validation (roles, empty messages, needs a user and an assistant message, last message must be assistant, system only first). **From chat** adds each user message and the assistant reply that follows it from the current chat. Save writes the JSONL file.

**Training**:
- Base weights: Browse for a local Hugging Face folder, pick one already in `training/weights`, or type a repo such as `Qwen/Qwen3-0.6B` and press Download. Download uses `scripts/model_download.py weights` (same HTTPS, SSRF and policy checks as the model downloader) and only saves `*.safetensors`, `config.json`, `generation_config.json` and tokenizer files. Pickle weights and `.py` files are never downloaded.
- **Set up env** runs `training/sidecar/setup_env.py` only when clicked. It uses an installed Python 3.11 to 3.14 (Python 3.15 has no PyTorch wheels). If none is found it installs the Python 3.12 embeddable package into `training/python`. The venv is `training/.venv`. On SP-MAIN it used Python 3.14.11 and torch 2.14.1+cu126.
- Caches (pip, Hugging Face, torch, temp) live in `training/cache`, inside the SkyAI folder.
- Presets: **8 GB QLoRA** (4-bit NF4, rank 16, seq 512), **8 GB QLoRA long** (rank 8, seq 1024), **FP16 LoRA (small)** (no quantisation, rank 8). Rank, alpha, epochs, max steps, sequence length, learning rate and LoRA name can be edited. FP16 compute is used throughout, not bf16.
- If models are loaded, Start asks to unload them first so VRAM is free.
- Live loss chart, step progress and VRAM come from the sidecar's JSON lines. Stop writes a cancel file; the trainer stops at the next step. If it does not exit within 90 seconds the process is ended.
- Training runs offline (`HF_HUB_OFFLINE`, `TRANSFORMERS_OFFLINE`, `HF_DATASETS_OFFLINE`), with `WANDB_DISABLED`, `DO_NOT_TRACK` and `USE_HUB_KERNELS=NO` (transformers 5 otherwise tries to fetch hub kernels). `trust_remote_code` is off and only safetensors weights are loaded.
- Export: the PEFT adapter is converted with llama.cpp's `convert_lora_to_gguf.py` (`--outtype f16`) from `build/_deps/llama_cpp-src`, written to `models/loras/<name>.gguf`. The adapter itself stays in `training/output/<name>/adapter`.
- Not implemented: evaluation runs and checkpoint resume.
