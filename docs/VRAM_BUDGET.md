# SkyAI VRAM Budget

Status: design, Phase 1. All figures below are **planning estimates** unless marked as measured file sizes. Phase 2 measures real usage on SP-MAIN with `nvidia-smi` and the in-app telemetry, and the tables get updated with measured numbers.

## 1. Hardware facts

| Item | Value |
| --- | --- |
| GPU | NVIDIA GeForce RTX 2060 SUPER |
| VRAM | 8 GB GDDR6 (8192 MiB) |
| Architecture | Turing, compute capability 7.5 (SM 7.5) |
| Tensor cores | 2nd gen: FP16, INT8, INT4. **No native BF16, no FP8** |
| System RAM | 64 GB (plenty for a memory-mapped warm pool) |
| CPU | i7-12700K |

### FP16 vs BF16 on Turing

- Turing tensor cores accelerate **FP16**. BF16 has no hardware support on SM 7.5 and falls back to slower paths.
- **Inference:** llama.cpp CUDA uses FP16 for compute by default on supported GPUs, which suits Turing. Keep weights quantised (Q4/Q5/Q8) and compute in FP16.
- **Training:** use `fp16` mixed precision, **not** `bf16`. In Transformers/PEFT configs set `fp16=True`, `bf16=False`. FP16 needs gradient scaling (the Trainer enables it with `fp16`), which is normal.
- CUDA toolkit and driver must support SM 7.5. Current CUDA 12.x still supports Turing; check before upgrading to a future toolkit that drops it.

## 2. Budget envelope

| Slice | MiB | Notes |
| --- | --- | --- |
| Total VRAM | 8192 | |
| Reserved for Windows DWM, other desktop apps, driver overhead, Dear ImGui/DX11 swapchain | 1024–1536 | Windows desktop composition uses GPU memory; browsers and other apps add more. Plan for the high end when the desktop is busy |
| **Available to SkyAI models** | **~6656–7168** | Target ceiling for weights + KV cache + compute buffers + adapters |

Rule: SkyAI never plans to use more than about **6.5–7.0 GiB**, and the budget manager refuses loads that would cross the ceiling rather than letting the driver spill into shared system memory (which tanks speed).

## 3. Strategy: shared base + hot-swappable role LoRAs

Instead of loading one full model per role:

- Load **one shared base model** (e.g. Qwen3-1.7B Q4_K_M, ~1.11 GB file, or a 3–4B base if quality needs it).
- Each role is a **LoRA adapter**, typically **15–80 MB** depending on base size, rank and target modules.
- Switching role = switching the active adapter on the same loaded base. The base weights stay in VRAM; only the small adapter is applied. If adapters are kept resident, a swap is a matter of changing which adapter the context uses, which is milliseconds rather than a full model reload.
- llama.cpp supports applying LoRA adapters to a context and changing them at runtime (`llama_adapter_lora` and the adapter-setting API). Exact API names get confirmed against the pinned commit in Phase 2.

Cost comparison (estimates):

| Approach | VRAM for 5 roles |
| --- | --- |
| Five separate 3B Q4_K_M models (~1.9 GB each) | ~9.5 GB weights alone: does not fit |
| One 1.7B base (~1.1 GB) + five role LoRAs (~30 MB each) | ~1.3 GB weights |
| One 4B base (~2.5–2.7 GB) + five role LoRAs (~60 MB each) | ~2.8–3.0 GB weights |

Separate micro-models are still supported where a role really needs a different base (e.g. a tiny router or an embedding model), managed by the budget manager.

## 4. KV cache

KV cache size grows linearly with context length:

```
KV bytes = 2 (K and V) × n_layers × n_kv_heads × head_dim × n_tokens × bytes_per_element
```

Example, Qwen3-0.6B / Qwen3-1.7B (28 layers, 8 KV heads, head_dim 128):

- FP16: 2 × 28 × 8 × 128 × 2 bytes = **114,688 bytes ≈ 112 KiB per token**
- 4096 tokens ≈ 448 MiB, 8192 tokens ≈ 896 MiB

KV cache quantisation (needs Flash Attention enabled in llama.cpp):

| KV type | Bytes per element (approx.) | Relative size | Notes |
| --- | --- | --- | --- |
| F16 | 2 | 100% | Default, safest quality |
| Q8_0 | ~1.06 | ~53% | Default choice for SkyAI: negligible quality loss, halves KV memory |
| Q4_0 | ~0.56 | ~28% | Use when context is long or VRAM is tight; small quality cost, test per role |

So for the Qwen3-1.7B example at 8192 tokens: ~896 MiB (F16) -> ~475 MiB (Q8_0) -> ~250 MiB (Q4_0).

SkyAI defaults: **Q8_0 KV cache**, per-node context caps (see [FLOW_SPEC.md](FLOW_SPEC.md)), and Q4_0 only as an explicit option.

## 5. Flash Attention

- Enable Flash Attention in llama.cpp. It reduces attention memory overhead and is required for quantised V cache.
- Turing support for the CUDA Flash Attention kernels must be confirmed on the pinned llama.cpp commit in Phase 2; if a kernel path is slow or unsupported on SM 7.5, fall back and record it.

## 6. Cached system-prompt KV prefixes

Each specialist has a fixed system prompt. Re-evaluating it on every request wastes time, especially when the router hops between roles.

- For each (base, adapter, system prompt) combination, evaluate the prompt prefix once and keep its KV state.
- On the next request for that role, restore the cached prefix (sequence copy/restore within the context) and only evaluate the new user tokens.
- Prefix caches are small relative to full contexts but still count against the KV budget; the budget manager caps how many are kept and evicts least-recently-used prefixes.
- Cached prefixes are invalidated when the adapter, system prompt, template or context settings change.

Result: role handoffs skip the system-prompt prefill, so switching specialists is close to instant.

## 7. Memory-mapped warm pool and eviction

With 64 GB system RAM, models that are not currently on the GPU can stay cheap to bring back.

| State | Where | Load cost to use |
| --- | --- | --- |
| **Hot** | Weights in VRAM | None |
| **Warm** | GGUF memory-mapped, pages resident in system RAM (OS page cache) | PCIe upload only, fast |
| **Cold** | On disk (`S:\_AI`) | Disk read + upload |

Policy:

1. **Pinned:** the shared base and the router stay hot while SkyAI is running.
2. **Adapters:** keep all role adapters for the active base resident if they fit (they are small); otherwise keep them warm.
3. **LRU eviction:** when a load would exceed the VRAM ceiling, evict the least-recently-used non-pinned model or context first. Evicted models drop to warm (mmap) rather than being fully discarded where possible.
4. **Embedding model:** loaded on demand for RAG nodes, evicted when idle if VRAM is needed.
5. **Training:** before a training run, unload GPU-resident inference models so the trainer gets the full budget; reload the pinned set afterwards.
6. **Headroom guard:** keep the 1.0–1.5 GiB desktop reserve; re-check free VRAM before each load.

mmap note: memory mapping lets the OS page cache hold model data in RAM and share it; it does not by itself put weights in VRAM. Optionally "warm" a file by reading it once after startup.

## 8. Compute buffers

Besides weights and KV cache, llama.cpp allocates compute buffers (batch activations, graph scratch). Size depends on batch size (`n_batch`, `n_ubatch`) and model. For small models with moderate batch sizes this is typically a few hundred MiB. Budget **~300–600 MiB** until measured. Lowering `n_ubatch` reduces it at some prefill speed cost.

## 9. Allocation tables (estimates)

File sizes are measured download sizes of common GGUF builds (decimal GB as published; converted approximately to MiB where useful). Everything else is an estimate to be measured.

### Table A: Daily Driver, light (Qwen3-1.7B shared base)

| Item | MiB (est.) |
| --- | --- |
| Desktop / DWM / ImGui reserve | 1280 |
| Qwen3-1.7B Q4_K_M weights (1.11 GB file) | ~1060 |
| Qwen3-0.6B Q4_K_M router (0.40 GB file), optional separate router | ~380 |
| KV cache, base, 8192 ctx, Q8_0 | ~475 |
| KV cache, router, 2048 ctx, Q8_0 | ~120 |
| Compute buffers | ~400 |
| 5 role LoRAs resident (~30 MB each) | ~150 |
| Prefix caches | ~100 |
| **SkyAI subtotal** | **~2685** |
| **Free headroom beyond reserve** | **~4200** |

Plenty of room; good default for responsiveness.

### Table B: Daily Driver, stronger base (Qwen3.5-4B or Phi-4-mini) + embeddings

| Item | MiB (est.) |
| --- | --- |
| Desktop / DWM / ImGui reserve | 1280 |
| Shared base Q4_K_M (Qwen3.5-4B 2.74 GB file, or Phi-4-mini 2.49 GB) | ~2400–2620 |
| Router: shared base + router LoRA (no separate model) | ~60 |
| KV cache, 8192 ctx, Q8_0 | ~500–700 (architecture dependent) |
| Compute buffers | ~500 |
| 5 role LoRAs (~60 MB each) | ~300 |
| Qwen3-Embedding-0.6B Q8_0 (0.64 GB file) for RAG | ~610 |
| Prefix caches | ~150 |
| **SkyAI subtotal** | **~4520–4940** |
| **Free headroom beyond reserve** | **~1970–2390** |

Comfortable, with room for longer contexts.

### Table C: Heavy single specialist (Gemma 4 E4B) — not recommended for multi-role

| Item | MiB (est.) |
| --- | --- |
| Desktop / DWM / ImGui reserve | 1280 |
| Gemma 4 E4B Q4_K_M weights (5.03 GB file) | ~4800 |
| KV cache, 8192 ctx, Q8_0 | ~600–1000 |
| Compute buffers | ~500 |
| LoRAs | ~100 |
| **SkyAI subtotal** | **~6000–6400** |
| **Free headroom beyond reserve** | **~500–900** |

Fits only as a single-model setup with tight headroom. Gemma 4 E2B Q4_K_M is ~3.1 GB because its total parameter count (5.1B) is larger than its "effective" 2.3B; budget by file size, not effective parameters.

## 10. Measurement plan (Phase 2)

- Record `nvidia-smi --query-gpu=memory.used,memory.total --format=csv` at idle desktop, after app start, after each model load, and during generation.
- Record llama.cpp's own buffer-size log lines (model, KV, compute).
- Measure adapter swap latency and prefix-cache hit savings (time to first token per role switch).
- Measure tokens/sec for each candidate base at Q4_K_M with Q8_0 KV and Flash Attention on/off.
- Update the tables above with measured values.

## 11. Implemented Automatic VRAM -> System RAM Spillover & CPU Fallback (`AutoSpillover`)

SkyAI guarantees that **any local GGUF model can always load into memory**, even when VRAM is insufficient or a machine has no compatible GPU:

- **Memory Placement Modes** (Studio -> Models & LoRAs):
  - `Auto: VRAM -> RAM Spillover` (default — `MemoryMode::AutoSpillover`)
  - `System RAM Only (CPU)` (`MemoryMode::RamOnly`)
  - `Manual GPU Layers` (`MemoryMode::GpuPreferred`)
- **Spillover Policy (`AutoSpillover`):**
  1. Queries live GPU telemetry (NVML) and `llama_supports_gpu_offload()`. If no GPU backend is active or no compatible GPU is present, `n_gpu_layers` is set to `0` with `use_mmap = true`, loading cleanly into normal System RAM (`System RAM (CPU)`).
  2. When a GPU backend is active, reserves **1024 MiB** of VRAM headroom for Windows DWM / desktop / Dear ImGui.
  3. Estimates model footprint (`file_size_mb * 1.10 + 128 MiB`) plus KV cache (`n_ctx` and `Q8_0`/`Q4_0`/`F16`).
  4. If the total fits in usable VRAM -> offloads all layers (`VRAM (Full GPU)`).
  5. If it exceeds usable VRAM -> calculates the exact proportion of layers that fit and offloads only those to VRAM while spilling the remaining layers into normal System RAM (`Hybrid VRAM + RAM (X/Y layers)`), or loads 100% into System RAM (`System RAM (Spillover)`) when free VRAM is too low.
  6. **Automatic OOM Safety Retry:** If `llama_model_load_from_file` or `llama_init_from_model` fails with `n_gpu_layers > 0`, SkyAI automatically retries once with `n_gpu_layers = 0` (`use_mmap = true`) in pure System RAM (`System RAM (Fallback)`) so the user never gets stuck on an out-of-VRAM error.
- **UI & CLI Visibility:** The active placement badge (`VRAM (Full GPU)`, `Hybrid VRAM + RAM`, or `System RAM (CPU/Spillover/Fallback)`) and reason are shown in both the top status bar and the Studio -> Models & LoRAs tab, and can be verified headlessly via `SkyAI.exe --test-load <model.gguf>`.

## 12. Multi-Model Resident Pool (v0.4.0)

SkyAI's `LlamaEngine` manages a **Multi-Model Resident Pool** (`std::map<std::string, LoadedModelSlot>` keyed by GGUF filename) instead of a single active model slot:

- **Additive Loading:** Clicking **Load (+Pool)** on a base model adds it to the resident pool **without unloading already-loaded models**, and makes it the active model. Clicking **Load** on an already-resident model switches to it instantaneously (`0 ms` reload).
- **Per-Model Context & LoRA Cache:** Each resident slot owns its own `llama_model*`, `llama_context*`, `PlacementInfo`, and cached `llama_adapter_lora*` map so re-applying a LoRA onto a resident base is sub-millisecond.
- **Cross-Model VRAM -> RAM Spillover:** Before loading a 2nd or 3rd model in `AutoSpillover` mode, `LlamaEngine` polls live NVML telemetry so the free-VRAM calculation automatically accounts for VRAM already occupied by earlier resident models. Overflow layers (or whole additional models) spill cleanly into your 64 GB System RAM without evicting or crashing existing slots.
- **Instant Switching & Unloading:** Switch between any resident models in one click from the Chat header dropdown, the **Studio -> Models & LoRAs** Resident Pool table, or automatically when switching to a Bot whose assigned `model_file` is already loaded. Unload individual models or click **Unload All Models** at any time.
- **Headless Verification:** `SkyAI.exe --test-multi-load <model1.gguf> <model2.gguf>` loads two real GGUF models simultaneously, verifies `loaded_model_count() == 2`, switches between them instantaneously, runs generation on both, and unloads cleanly.
