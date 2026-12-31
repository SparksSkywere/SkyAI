# SkyAI Architecture

Status: original design notes. Most of this is implemented in v0.8.0; the flow editor is a custom Dear ImGui canvas rather than imgui-node-editor.

## 1. Goals that drive the design

- **Native and fast.** One executable, instant startup, low idle RAM, smooth UI. No embedded browser.
- **Private.** The inference path has no network code. See [PRIVACY_AND_SECURITY.md](PRIVACY_AND_SECURITY.md).
- **Many roles, little VRAM.** Shared base model + role LoRAs, with a budget manager for extra small models. See [VRAM_BUDGET.md](VRAM_BUDGET.md).
- **Portable.** Same source builds on Windows 11 (MSVC) and Linux (GCC/Clang). Platform differences are confined to the renderer backend and a thin OS layer.
- **Simple by default, deep when wanted.** Daily Driver for everyday use, Studio for building.

## 2. Stack

| Layer | Choice | Why |
| --- | --- | --- |
| Language | C++20 | Native, fast, direct access to the llama.cpp C/C++ API, no runtime |
| UI toolkit | Dear ImGui (docking branch) | Immediate-mode, tiny, GPU-rendered, no retained widget tree, easy custom panels and graphs |
| Window/input | SDL3 | Cross-platform window, input, DPI, drag-and-drop, clipboard; permissive zlib licence |
| Renderer | DirectX 11 on Windows, Vulkan on Linux | DX11 is mature and light on Windows; Vulkan is the portable Linux choice. Both are supported by the ImGui backends |
| Inference | `libllama` + `libggml` (llama.cpp core), built from source | MIT licence, in-process, GGUF, LoRA adapters, KV cache quantisation, Flash Attention, GBNF grammars |
| GPU backend | CUDA, `CMAKE_CUDA_ARCHITECTURES=75` | Matches the RTX 2060 SUPER (Turing SM 7.5). CPU backend kept as fallback |
| Node graph | `imgui-node-editor` | Native node canvas for the Flow Canvas |
| JSON | `nlohmann/json` | Flows, settings, model registry |
| Hashing | Small SHA-256 implementation (vendored, e.g. from a public-domain source) or Windows CNG / a tiny portable SHA-256 | Model integrity checks without extra dependencies |
| Build | CMake + Ninja | Same generator on both platforms |
| Training | Python venv sidecar (PyTorch, PEFT, bitsandbytes, Transformers) | Best-supported QLoRA stack on 8 GB; kept out of the main binary |

**What is deliberately not used:** Electron or any web UI, Ollama, the `llama-server` HTTP server and its bundled web UI, Python in the runtime path, cloud APIs.

### Why `libllama` and not a server

Linking `libllama` in-process means:
- No HTTP, no JSON serialisation, no localhost sockets between UI and model.
- Direct control of contexts, samplers, grammars, LoRA adapters and KV cache.
- The core library contains no networking. Networking in the llama.cpp project lives in the server/tools, which SkyAI does not build.
- We pin a known llama.cpp commit and build it ourselves, so we know exactly what is in the binary.

## 3. Process and module layout

```
SkyAI.exe
├── app/            Application shell: window, main loop, tabs, settings, theme
├── ui/
│   ├── daily/      Daily Driver / Chat view
│   ├── studio/     Studio view: Flow Canvas, Model Manager, Training Area
│   ├── telemetry/  VRAM / RAM / tok/s status bar
│   └── widgets/    Shared ImGui widgets
├── engine/
│   ├── runtime/    libllama wrapper: model load, context, sampling, grammars
│   ├── adapters/   LoRA adapter registry, apply/swap, scale
│   ├── templates/  Audited built-in chat templates (never the GGUF's own by default)
│   ├── kvcache/    Prefix cache for system prompts, KV quant settings
│   └── budget/     VRAM/RAM budget manager, warm pool, LRU eviction
├── flow/
│   ├── graph/      Flow model, validation, JSON load/save
│   ├── nodes/      Node implementations (Input, Router, Specialist, RAG, Guardrail, Tool, Output)
│   └── exec/       Flow executor, context handoff, token caps
├── garden/
│   ├── policy/     Offline policy, network gate, path confinement
│   ├── inspect/    GGUF metadata inspector (read-only), template hashing, trailing-data check
│   ├── verify/     SHA-256 verification, model registry
│   └── tools/      Allowlisted local tools
├── hub/            Model Hub: the ONLY module allowed to open outbound connections, gated by toggle
├── memory/         Local RAG: embeddings, local vector index on disk
├── training/       Training sidecar launcher, stdout JSON-lines reader, export and registration
└── platform/       OS layer: paths, process spawn, GPU memory query (NVML / DXGI), file dialogs
```

### Module boundary rules

1. **Only `hub/` may contain network code.** It is compiled in, but every request goes through the network gate in `garden/policy`, which refuses unless the user has switched the Model Hub online toggle on for this session (or persistently, if they choose).
2. **`engine/` never touches the network, the shell, or files outside `models/`.**
3. **GGUF metadata is data, not instructions.** `engine/templates` picks a built-in template from the model registry entry. The embedded `tokenizer.chat_template` is only read by `garden/inspect` for display and hashing.
4. **Model output is never executed.** Tool nodes only run allowlisted, in-process or explicitly registered tools with validated arguments.
5. **UI never blocks on inference or training.** All heavy work happens off the UI thread.

## 4. Threading model

| Thread | Owns | Notes |
| --- | --- | --- |
| **UI thread** | SDL event loop, ImGui frame, all widget state | Never calls `llama_decode` directly. Sends commands to workers through queues; reads snapshots of results |
| **Inference worker** | Loaded models, contexts, LoRA adapters, KV caches, budget manager | Single worker thread that serialises GPU work. One GPU, so parallel decode on several contexts mostly just fights over VRAM and SMs. Runs the flow executor |
| **Loader / IO thread** | Disk reads, mmap warm-up, SHA-256 verification | Prepares models so the inference worker can adopt them quickly |
| **Training supervisor** | Child process handle, stdout/stderr pipes | Reads JSON-lines telemetry from the training sidecar and posts updates to the UI |
| **Hub download thread** | Opt-in downloads | Only runs while the Model Hub is unlocked and a download is requested |

Communication is message-based: UI -> worker command queue (generate, cancel, load, swap adapter, run flow), worker -> UI event queue (token streamed, done, error, telemetry). Streaming tokens are batched per frame so the UI stays smooth.

Cancellation: every generation carries a request id and an atomic cancel flag checked between tokens.

### Training subprocess

Training runs as a separate process (`training/.venv` Python), not in-process:
- Keeps Python, PyTorch and CUDA training libraries out of the native binary.
- A crash or OOM in training cannot take down SkyAI.
- Before training starts, the budget manager unloads or parks GPU-resident inference models so the trainer gets the full 8 GB. Inference is paused until training ends or is cancelled.
- The supervisor can terminate the child cleanly on Cancel.

## 5. Two-mode UX

### Daily Driver / Chat (default tab)

- A plain chat window. Type, get an answer.
- Behind the scenes: the router (a small model or the shared base with a router LoRA, GBNF-constrained) picks a specialist; the specialist's LoRA is applied; the answer streams back.
- A small, unobtrusive label shows which specialist answered. Clicking it shows the route taken.
- Sensible defaults: 8 GB preset, offline, built-in templates.
- Conversation history stored locally under the SkyAI folder (or a user-chosen folder under `S:\_AI`), never uploaded.

### Studio

- **Flow Canvas:** node graph editor for building and testing pipelines. Save/load `flows/*.json`.
- **Model Manager:** local model and LoRA library, registry, hashes, template inspector, VRAM estimates. Model Hub downloads live here behind the online toggle.
- **Training Area:** dataset editor, training configs, run monitor with live loss/VRAM charts, export to `models/loras/`.

### Always visible

- **Telemetry bar:** GPU VRAM used/total, system RAM, tokens/sec, currently loaded models and active adapters, offline/online indicator.

## 6. Data flow for one Daily Driver message

```
User message
  -> Input node
  -> Router (small model, GBNF grammar forces {"route": "<role>"})
  -> Budget manager ensures base + chosen role LoRA are resident
  -> Specialist node (shared base + role LoRA, role system prompt, token cap)
  -> Guardrail/Filter node (format checks, length limits)
  -> Output node -> streamed to Chat view
```

Optional RAG node injects retrieved local snippets before the specialist.

## 7. Storage and configuration

- All SkyAI data lives under the install root (`S:\_AI\SkyAI`), resolved relative to the executable or an explicit root setting. No writes to user profile folders unless the user chooses.
- `settings.json` at the root (app settings are saved in `state.json`): UI preferences, default flow, budget preset, offline policy.
- `models/registry.json` (design sketch, not implemented): known models, hashes, template choice, licence, source.
- Flows: `flows/*.json`, schema in [FLOW_SPEC.md](FLOW_SPEC.md).

## 8. Why native beats web / Electron

| | Native (C++/ImGui) | Web UI / Electron |
| --- | --- | --- |
| Idle RAM | Tens of MB | Hundreds of MB (Chromium) |
| Startup | Near-instant | Seconds, browser process spawn |
| Inference link | Direct function calls into `libllama` | HTTP/WebSocket + JSON round trips to a local server |
| Network surface | None in the app core | Local HTTP server listening on a port; browser engine with its own update/network behaviour |
| GPU | Direct DX11/Vulkan | Composited through Chromium |
| Distribution | One exe plus runtime DLLs | Bundled browser runtime, large install |
| Attack surface | Small | Local server ports, web content, many dependencies |

A local web server is also exactly the kind of component that has produced security issues in local-AI tooling (exposed ports, request handling bugs). SkyAI avoids it entirely.
