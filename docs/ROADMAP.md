# SkyAI Roadmap

Status: v0.8.0. The phases below are the original plan. See **v0.8.0 status** at the end for what is implemented.

## Phase 1: Documentation and scaffold

**Deliverables**

- Folder scaffold in `S:\_AI\SkyAI`: `docs/`, `src/`, `scripts/`, `bin/`, `models/{base,loras,embeddings}/`, `flows/`, `training/{datasets,configs,output}/`.
- `README.md` and the full `docs/` set: architecture, privacy and security, VRAM budget, flow spec, models and LoRA, training, build, roadmap.

**Exit criteria**

- All documents written and reviewed.
- Open decisions listed (specialist roles, default shared base).
- Go-ahead given to start building.

## Phase 2: Core engine and native shell

**Deliverables**

- Toolchain check on SP-MAIN (see [BUILD.md](BUILD.md) checklist).
- CMake project, pinned dependencies, `scripts/build_windows.ps1` and `scripts/build_linux.sh`.
- `libllama` built from source with CUDA SM 7.5, linked in-process, no server.
- Dear ImGui + SDL3 shell with DX11 (Windows) and Vulkan (Linux).
- Daily Driver chat with a single loaded model, streaming tokens, cancel.
- LoRA loading and hot-swapping on the loaded base.
- Built-in chat templates; embedded GGUF templates ignored by default.
- Telemetry bar: VRAM, RAM, tokens/sec, loaded model and adapter.
- Measured VRAM numbers fed back into [VRAM_BUDGET.md](VRAM_BUDGET.md).

**Exit criteria**

- Builds cleanly on Windows; Linux build verified or scheduled.
- Chat works with a local GGUF, adapters swap correctly, swap latency measured.
- Zero network connections observed during use.
- Idle RAM and UI responsiveness acceptable.

## Phase 3: Flow graph and walled garden

**Deliverables**

- Flow Canvas with `imgui-node-editor`: create, connect, edit, save and load `flows/*.json` per [FLOW_SPEC.md](FLOW_SPEC.md).
- Node types: Input, Router, Specialist, RAG, Guardrail, Tool, Output.
- GBNF grammar-constrained router with fallback route.
- Flow executor with handoff envelopes, token caps, limits and cancellation.
- VRAM budget manager: pinned models, warm mmap pool, LRU eviction, prefix caches.
- Walled garden: network gate, GGUF inspector, trailing-data check, SHA-256 verification on load, tool allowlist, path confinement.
- Daily Driver runs the default flow and shows which specialist answered.

**Exit criteria**

- A multi-role flow routes correctly and deterministically across repeated runs.
- Router never produces an invalid route.
- Tampered test files (hash mismatch, trailing data, altered template) are detected and handled as specified.
- Tool nodes refuse non-allowlisted tools and invalid arguments.
- VRAM stays within budget while switching roles.

## Phase 4: Model Hub and starter pack

**Deliverables**

- Model Manager: local library, registry, hashes, template inspector, licence info, VRAM estimates.
- Model Hub with explicit online toggle, host allowlist, source allowlist, HTTPS, SHA-256 verification, local audit log.
- Starter pack downloaded into `S:\_AI\SkyAI\models\` (never `D:\`): router model, shared base candidates, embedding model.
- Benchmarks of candidate bases on SP-MAIN; default base chosen.

**Exit criteria**

- Hub refuses downloads while offline.
- Every downloaded file passes the verification checklist in [MODELS_AND_LORA.md](MODELS_AND_LORA.md).
- Starter pack runs the Daily Driver flow within the VRAM budget.
- Default models and roles recorded.

## Phase 5: Training Area

**Deliverables**

- `scripts/setup_training_env.ps1` / `.sh` and pinned requirements for `training/.venv`.
- Dataset editor for per-role JSONL datasets.
- Training configs with the 8 GB Turing-safe QLoRA recipe.
- Sidecar launcher and JSON-lines telemetry, live loss/VRAM charts, cancel.
- Automatic export to GGUF LoRA, validation, registration into `models/loras/`.
- Role evaluation view comparing base vs LoRA.

**Exit criteria**

- A role LoRA trains on SP-MAIN within 8 GB without OOM using the default recipe.
- Exported adapter loads and hot-swaps in SkyAI and improves the role eval.
- Training runs fully offline.
- Documentation updated with measured results.

## Later ideas (not scheduled)

- Optional vision support using multimodal projector files.
- Multiple adapters combined per node (role + style).
- Linux packaging.
- Separate hub helper executable so the main binary has no network imports.


## v0.8.0 status

- Phase 3: the flow editor and runner are implemented for Input, Router, Model/bot, Guardrail and Output nodes, with Chat use and an example flow. RAG and tool nodes are not implemented.
- Phase 5: the dataset editor, environment setup, weights download, QLoRA/FP16 training, live loss/progress/VRAM and GGUF LoRA export are implemented. Evaluation is not implemented.
