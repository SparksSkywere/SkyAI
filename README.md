<p align="center"><img src="assets/skyai.png" alt="SkyAI" width="128" /></p>

# SkyAI

**SkyAI** is a native, cross-platform C++20 local AI Bot Studio. It is offline by default, keeps VRAM use low, and can keep several models loaded at once in a multi-model resident pool.

SkyAI runs GGUF models in-process through `libllama` (the core of [llama.cpp](https://github.com/ggml-org/llama.cpp)) behind a Dear ImGui desktop UI. There is no browser UI, no cloud service and no telemetry.

> **Status:** v0.6.0. The desktop UI currently runs on Windows (DirectX 11). The Linux build compiles and passes the headless `--self-test`, but its Vulkan window is not wired up yet.

## Features

- **Zero-network core binary.** `SkyAI.exe` links no networking libraries at all (no Winsock, WinHTTP, WinINet, libcurl or OpenSSL). It is offline by default.
- **Multi-model resident pool.** Load several models at once and switch between them instantly without reloading. Models are placed automatically: GPU VRAM first, spilling over into system RAM when VRAM runs short or no GPU is available.
- **Local bots, skills, memory and chats.** Create bots with their own instructions, assigned model/LoRA and settings. Reusable Markdown skills can be toggled per bot, each bot keeps its own memory notes, and conversations are saved automatically, with rename, archive, unarchive and delete.
- **Projects and codebase learning.** Attach a local folder as a project. A native C++20 scanner maps the codebase (tree, build files, symbols) into a `knowledge.md` file without spending any model tokens, so bots can learn what is there before changing it.
- **Memory checkpoints and automatic context cleanup.** Save named checkpoints and restore them later. When the context fills up, older turns and bulky tool output are compacted into a short summary while the full raw chat stays on disk.
- **Bot self-configuration.** When asked, bots can save skills, memory, instructions and project notes for themselves.
- **PC control for coding and tests.** Optional per-bot file and shell tools (`list_dir`, `read_file`, `write_file`, `run_command`) for coding and running tests.
- **Opt-in web search and fetch.** Web access only runs through a small, isolated, standard-library-only Python helper, behind a global Offline/Web Armed switch and a per-bot Allow Web setting. Private, LAN and localhost addresses are blocked (SSRF protection), and web content is treated as untrusted.
- **Approve / Deny cards.** Actions that change files, run commands or use the web show an in-chat Approve / Deny card before they run, unless you explicitly turn on auto-approve for that bot.
- **GGUF safety checks.** Models are checked with SHA-256, inspected for unexpected trailing data, and embedded chat templates are ignored by default.

## Building from Source

Dependencies (`llama.cpp`, SDL3, Dear ImGui and nlohmann/json) are downloaded by CMake at pinned revisions during the first configure, so the first build needs an internet connection. Building does not download any models.

### Windows (MSVC 2022 + CMake)

**Prerequisites**

- [Git](https://git-scm.com/)
- [CMake](https://cmake.org/) 3.24 or newer
- Visual Studio 2022 with the **Desktop development with C++** workload (MSVC x64 tools; the bundled Ninja is used automatically)
- Optional: NVIDIA CUDA Toolkit (`nvcc`) for GPU acceleration, e.g. `winget install Nvidia.CUDA`

**CPU build**

```powershell
cd SkyAI
powershell -ExecutionPolicy Bypass -File scripts\build_windows.ps1
```

**CUDA GPU build**

```powershell
powershell -ExecutionPolicy Bypass -File scripts\build_windows.ps1 -Cuda -Clean
```

The script configures a Release build in `build\`, copies the result to `bin\SkyAI.exe`, and runs `bin\SkyAI.exe --self-test`. Add `-CpuOnly` to force the CPU backend, or `-Clean` to rebuild from scratch.

Without the CUDA Toolkit the script builds the CPU backend automatically, and models load into system RAM.

### Linux (GCC/Clang + CMake + Ninja)

**Prerequisites**

- `cmake` 3.24 or newer and `ninja-build`
- A C++20 compiler (GCC 12+ or Clang 15+)
- Git
- Vulkan development files (`libvulkan-dev` and the Vulkan headers/loader)
- SDL3 build dependencies for X11/Wayland (see the [SDL3 documentation](https://wiki.libsdl.org/SDL3/README-linux))
- Optional: NVIDIA CUDA Toolkit for GPU acceleration

**Build**

```bash
cd SkyAI
chmod +x scripts/build_linux.sh
./scripts/build_linux.sh
```

Pass `--cuda` to require CUDA, `--cpu-only` to force the CPU backend, or `--clean` to rebuild from scratch. The binary is copied to `bin/skyai`, and the script runs `bin/skyai --self-test`.

## Quick Start

1. **Add models.** Put GGUF files in these folders (models are **not** included in this repository):

   | Folder | Contents |
   | --- | --- |
   | `models/base/` | Base chat models |
   | `models/loras/` | LoRA adapters |
   | `models/embeddings/` | Embedding models |

   Small permissively licensed models such as Qwen3-0.6B, Qwen3-1.7B or Qwen3-4B work well on 8 GB GPUs. See [docs/MODELS_AND_LORA.md](docs/MODELS_AND_LORA.md).

2. **Run SkyAI.** Start `bin\SkyAI.exe`, open **Models**, and load a model. Then pick or create a bot in the sidebar and start chatting.

3. **Verify the build.**

   ```powershell
   bin\SkyAI.exe --self-test
   python scripts/web_helper.py self-test
   ```

   The web helper self-test checks the SSRF and domain-policy blocks offline and makes no network calls. You can also inspect a model file with `bin\SkyAI.exe --inspect models\base\<model>.gguf`.

4. **Optional web domain rules.** Copy `security_policy.example.json` to `security_policy.json` in the SkyAI folder and fill in `allowed_domains` and/or `blocked_domains`. If `allowed_domains` is not empty, only those domains can be reached. `security_policy.json` is ignored by Git.

## Documentation

| Document | Contents |
| --- | --- |
| [docs/ARCHITECTURE.md](docs/ARCHITECTURE.md) | Stack, process layout, module boundaries, threading model and UI design |
| [docs/PRIVACY_AND_SECURITY.md](docs/PRIVACY_AND_SECURITY.md) | Offline-by-default rules, opt-in web access, GGUF safety checks and tool sandboxing |
| [docs/VRAM_BUDGET.md](docs/VRAM_BUDGET.md) | VRAM budgeting, VRAM-to-RAM spillover, KV cache settings and the resident model pool |
| [docs/BOTS_AND_SKILLS.md](docs/BOTS_AND_SKILLS.md) | Bots, skills, per-bot memory, saved and archived conversations |
| [docs/TOOLS_AND_PC_CONTROL.md](docs/TOOLS_AND_PC_CONTROL.md) | Bot self-configuration, PC file and shell tools, permissions and Approve / Deny cards |
| [docs/WORKSPACES_AND_CONTEXT.md](docs/WORKSPACES_AND_CONTEXT.md) | Projects, codebase learning, checkpoints and automatic context compaction |
| [docs/FLOW_SPEC.md](docs/FLOW_SPEC.md) | Flow graph node types, JSON schema, grammar-constrained routing and context handoff |
| [docs/MODELS_AND_LORA.md](docs/MODELS_AND_LORA.md) | Suggested small models, quantisation guide and LoRA conventions |
| [docs/TRAINING.md](docs/TRAINING.md) | Local LoRA training, datasets, 8 GB QLoRA recipe and GGUF LoRA export |
| [docs/BUILD.md](docs/BUILD.md) | Build system details, pinned dependency revisions and toolchain notes |
| [docs/ROADMAP.md](docs/ROADMAP.md) | Development phases and planned work |

## Third-Party Libraries

SkyAI builds on these open-source projects, which keep their own licences:

| Library | Purpose | Licence |
| --- | --- | --- |
| [llama.cpp](https://github.com/ggml-org/llama.cpp) (`libllama` / `libggml`) | Model inference, LoRA adapters, grammars | MIT |
| [SDL3](https://github.com/libsdl-org/SDL) | Window, input and events | zlib |
| [Dear ImGui](https://github.com/ocornut/imgui) | User interface | MIT |
| [nlohmann/json](https://github.com/nlohmann/json) | JSON parsing | MIT |

The pinned revisions are listed in [docs/BUILD.md](docs/BUILD.md).

## License

SkyAI is released under the [MIT License](LICENSE).

The software is provided **"AS IS"**, without warranty of any kind, express or implied, and the authors or copyright holders are not liable for any claim, damages or other liability arising from the software or its use. See [LICENSE](LICENSE) for the full terms.

The optional PC Control and Web tools run local commands, change files and make network requests only under your own approval and responsibility. Review each Approve / Deny card before allowing an action, and only enable auto-approve for bots and folders you trust.
