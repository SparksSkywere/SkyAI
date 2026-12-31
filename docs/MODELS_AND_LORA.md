# SkyAI Models and LoRAs

Status: v0.8.0. Models are added with **Studio > Models > Download URL**, from the recommended starter list, or by copying GGUF files into the model folders by hand. All models live under `S:\_AI\SkyAI\models\`. Never use `D:\`.

## Installed on SP-MAIN

| File | Folder | Use |
| --- | --- | --- |
| `Qwen3-0.6B-Q8_0.gguf` | `models/base/` | Router, quick replies |
| `Qwen3-1.7B-Q8_0.gguf` | `models/base/` | General assistant |
| `Qwen3-4B-Q4_K_M.gguf` | `models/base/` | Stronger general chat |
| `Qwen3-Embedding-0.6B-Q8_0.gguf` | `models/embeddings/` | Embeddings (listed, but cannot be loaded yet) |

Models are not part of the Git repository.

## Download from URL

Open **Studio > Models** and click **Download URL**. Paste a link, choose **Base**, **LoRA** or **Embeddings**, then click **Download**.

- Accepted: Hugging Face page links (`https://huggingface.co/<org>/<repo>/blob/<rev>/<file>.gguf`, converted to `/resolve/`), direct `/resolve/` links, `hf.co` links, and other direct HTTPS `.gguf` links.
- The download runs in the background with a progress bar and **Cancel**. Your click is the consent for that one download, so Web Armed is not needed. Bots cannot start downloads.
- The filename is taken from the URL (or the host's `Content-Disposition`) and sanitised. If that file already exists, the download is refused rather than overwritten.
- The file is written to `<name>.gguf.skyai.part` and must pass the GGUF inspector. When the host publishes a SHA-256 it is checked too. Only then is the file moved into `models/base`, `models/loras` or `models/embeddings` and the model list refreshed.
- Gated or private models (HTTP 401/403) must be downloaded manually and copied into the right folder.
- Requires Python 3 on PATH (same as the web helper). Security details are in [PRIVACY_AND_SECURITY.md](PRIVACY_AND_SECURITY.md).

## Recommended starter models

`models/recommended.json` ships a list of 10 starter models from official or well-known Hugging Face repos (Apache-2.0 or MIT): Qwen3 0.6B, 1.7B, 4B and 8B, Qwen2.5 Coder 1.5B, SmolLM3 3B, Phi-4 mini, Granite 4.0 H 1B, Granite 4.0 Micro, and Qwen3 Embedding 0.6B. Sizes were checked against the Hugging Face API on 2026-12-30. No benchmark scores are included.

The Download URL panel shows each model's size, parameters, quant, context length, licence, suggested use and an estimated fit for your VRAM and RAM. Installed models are marked. One click downloads through the same checked downloader.

The sections below are the original model selection notes.

## 1. Selection criteria

- **Permissive licence:** Apache 2.0 or MIT. No Meta Llama weights required.
- **Small:** fits an 8 GB RTX 2060 SUPER alongside KV cache, adapters and desktop headroom (see [VRAM_BUDGET.md](VRAM_BUDGET.md)).
- **Good instruction following at small size**, including structured output for routing.
- **Supported by the pinned llama.cpp version** (architecture must be implemented in `libllama`).
- **Trustworthy source:** official publisher or well-known quantiser.

## 2. Candidate base models

GGUF sizes are published download sizes of the listed builds, checked December 2026. Sizes vary slightly between quantisers.

| Model | Publisher | Licence | Params | Q4_K_M | IQ4_XS | Q5_K_M | Q8_0 | Role in SkyAI |
| --- | --- | --- | --- | --- | --- | --- | --- | --- |
| Qwen3-0.6B | Qwen | Apache 2.0 | 0.6B | 0.40 GB | 0.37 GB | 0.44 GB | 0.64 GB | Router, tiny specialist |
| Qwen3-1.7B | Qwen | Apache 2.0 | 1.7B | 1.11 GB | 1.01 GB | 1.26 GB | 1.83 GB | Light shared base |
| SmolLM3-3B | Hugging Face | Apache 2.0 | 3B | 1.92 GB | 1.72 GB | 2.21 GB | 3.28 GB | Mid-size shared base |
| Phi-4-mini-instruct | Microsoft | MIT | 3.8B | 2.49 GB | – | 2.85 GB | 4.08 GB | Code/logic specialist or base |
| Qwen3.5-4B | Qwen | Apache 2.0 | 4.7B | 2.74 GB | 2.48 GB | 3.14 GB | 4.48 GB | Stronger shared base |
| Gemma 4 E2B IT | Google | Apache 2.0 | 5.1B total / 2.3B effective | ~3.1 GB | ~3.0 GB | ~3.4 GB | ~5.05 GB | Alternative base; budget by file size |
| Gemma 4 E4B IT | Google | Apache 2.0 | 8B total / 4.5B effective | 5.03 GB | 4.76 GB | 5.42 GB | 7.48 GB | Single heavy model only; tight on 8 GB with multi-role |

Notes:

- **Gemma 4** moved to Apache 2.0 (April 2026). The "E" models use Per-Layer Embeddings, so total parameters (and file size) are much larger than the "effective" count. Plan VRAM from the file size.
- **Qwen3.5-4B** and **Gemma 4** are multimodal at the source. SkyAI uses them text-only; vision projector files (`mmproj`) are not needed and should not be downloaded unless vision is added later.
- **Newer architectures** (Qwen3.5, Gemma 4) need a llama.cpp version that supports them. Confirm support in the pinned commit before downloading.
- Qwen3 models can emit `<think>` reasoning blocks. For routing and short specialist replies, disable thinking (e.g. the non-thinking prompt format) and strip any leftover think blocks in a guardrail.

### Suggested starting lineup (to confirm by benchmark)

| Slot | Pick | Why |
| --- | --- | --- |
| Router | Qwen3-0.6B Q4_K_M, or the shared base with a router LoRA | Tiny, fast, grammar-constrained so it doesn't need to be smart |
| Shared base (default) | Qwen3-1.7B Q4_K_M | ~1.1 GB leaves lots of room for adapters, KV and extras |
| Shared base (quality) | SmolLM3-3B or Qwen3.5-4B Q4_K_M | Better answers if benchmarks justify the extra VRAM |
| Code/logic | Phi-4-mini-instruct, or a code LoRA on the shared base | MIT, strong for its size |

## 3. Embedding models (local RAG)

| Model | Licence | Size | Notes |
| --- | --- | --- | --- |
| Qwen3-Embedding-0.6B | Apache 2.0 | Q8_0 0.64 GB | Preferred: permissive, good quality, runs via llama.cpp embedding mode |
| EmbeddingGemma 300M | **Gemma Terms of Use** (not Apache), gated download | Q8_0 0.33 GB | Smaller, but licence is not permissive and the repo is gated. Not a default |

Store embeddings in `models/embeddings/`. The vector index lives locally under the SkyAI root.

## 4. Quantisation guide

| Quant | Bits/weight (approx.) | Use |
| --- | --- | --- |
| `Q8_0` | 8.5 | Near-lossless. Fine for tiny models (0.6B) where the size difference is small |
| `Q5_K_M` | ~5.7 | Higher quality if VRAM allows |
| `Q4_K_M` | ~4.8 | **Default.** Best balance of size and quality for 8 GB |
| `IQ4_XS` | ~4.3 | Slightly smaller than Q4_K_M; importance-matrix quant, check quality per model |
| `Q3_*` / `IQ3_*` | ~3.5 | Noticeable quality loss; avoid unless necessary |

KV cache quantisation (`Q8_0`, `Q4_0`) is separate and covered in [VRAM_BUDGET.md](VRAM_BUDGET.md).

Turing note: quantised kernels run with FP16 compute, which Turing handles well.

## 5. LoRA adapter conventions

### Files and names

```
models/loras/<base>-<role>-r<rank>-<yyyymmdd>.gguf
e.g. models/loras/qwen3-1.7b-code-r16-20270115.gguf
```

Each adapter has a sidecar metadata file with the same stem:

```json
{
  "name": "code",
  "role": "code",
  "base_model": "models/base/qwen3-1.7b-q4_k_m.gguf",
  "base_id": "Qwen/Qwen3-1.7B",
  "rank": 16,
  "alpha": 32,
  "target_modules": ["q_proj", "k_proj", "v_proj", "o_proj", "gate_proj", "up_proj", "down_proj"],
  "trained_on": "training/datasets/code.jsonl",
  "created": "2027-01-15",
  "sha256": "<hex>",
  "format": "gguf-lora",
  "default_scale": 1.0
}
```

### Rules

- **An adapter only works on the base it was trained for.** The registry records the base; loading an adapter onto a different base is refused (architecture/shape mismatch would fail anyway, but fail early with a clear message).
- Adapters are stored in **GGUF LoRA format** so `libllama` can load them directly.
- Default rank 16, alpha 32 (see [TRAINING.md](TRAINING.md)). Higher ranks cost more VRAM and disk but are still small.
- Scale (`lora_scale`) is per node, default 1.0.
- Multiple adapters at once (e.g. role + style) is possible in llama.cpp but is not implemented.
- Adapters go through the same SHA-256 and metadata checks as base models.

## 6. Model registry

`models/registry.json` is not implemented; SkyAI lists models by scanning `models/base`, `models/loras` and `models/embeddings`, and checks each file with the GGUF inspector when it is loaded or downloaded. The original design sketch:

```json
{
  "schema_version": 1,
  "models": [
    {
      "path": "models/base/qwen3-1.7b-q4_k_m.gguf",
      "kind": "base",
      "family": "qwen3",
      "template": "chatml",
      "use_embedded_template": false,
      "licence": "Apache-2.0",
      "source": { "repo": "unsloth/Qwen3-1.7B-GGUF", "file": "Qwen3-1.7B-Q4_K_M.gguf" },
      "sha256": "<hex>",
      "embedded_template_sha256": "<hex>",
      "size_bytes": 0,
      "trailing_bytes": 0,
      "verified_at": ""
    }
  ]
}
```

## 7. Trusted source allowlist (initial)

| Publisher / quantiser | Use |
| --- | --- |
| `Qwen/*` (official) | Qwen base models and official GGUFs |
| `microsoft/*` (official) | Phi models |
| `HuggingFaceTB/*` (official) | SmolLM models |
| `google/*` (official) | Gemma 4 models |
| `unsloth/*` GGUF repos | Quantised builds |
| `bartowski/*` GGUF repos | Quantised builds |
| `ggml-org/*` GGUF repos | Quantised builds maintained by the llama.cpp organisation |

Anything else, especially re-uploads by unknown accounts and "uncensored"/"abliterated" variants, is not downloaded by the hub. Local files you add yourself can still be imported, but go through the full verification checklist and are marked "local import".

## 8. Model Hub verification checklist

Before a model or adapter becomes usable:

- [ ] Source repo is on the allowlist, or the file is an explicit local import.
- [ ] Download over HTTPS from an allowlisted host, only while the Model Hub toggle is on.
- [ ] File extension and GGUF magic (`GGUF`) and supported version checked.
- [ ] Header structure validated: tensor counts, offsets and sizes within file bounds.
- [ ] SHA-256 computed and compared with the publisher's hash where available (Hugging Face LFS files expose a SHA-256); stored in the registry either way.
- [ ] **Trailing-data check:** no unexpected bytes after the last tensor.
- [ ] **Embedded chat template** extracted, hashed, shown in the read-only inspector, and scanned for suspicious content. Not used unless explicitly opted in.
- [ ] Architecture supported by the pinned `libllama`.
- [ ] Licence recorded and permissive (Apache 2.0 / MIT), or explicitly accepted otherwise.
- [ ] VRAM estimate shown (weights + KV at configured context + buffers) against the 8 GB budget before loading.
- [ ] Test load and a short generation succeed.

On every later load: re-check SHA-256 against the registry; mismatch blocks loading.
