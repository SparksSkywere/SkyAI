# SkyAI Build

Status: design, Phase 1. No build files or scripts exist yet. Scripts listed here are **planned** for Phase 2.

## 1. Build system

- **CMake** (3.25+ recommended) with **Ninja**.
- One top-level `CMakeLists.txt` (Phase 2) producing `SkyAI` (`SkyAI.exe` on Windows).
- Output copied or written to `bin/`.
- Build type: `Release` for normal use, `RelWithDebInfo` for profiling.
- C++20 throughout.

### CUDA

- `CMAKE_CUDA_ARCHITECTURES=75` for the RTX 2060 SUPER (Turing SM 7.5).
- llama.cpp options (names to confirm against the pinned commit): `GGML_CUDA=ON`, `GGML_NATIVE=ON` for CPU tuning on the build machine.
- Build only the library targets SkyAI needs (`llama`, `ggml`). Do **not** build `llama-server`, the web UI, or other tools, except `llama-quantize` if useful for local quantisation.

### Render backends

| Platform | Window | Renderer | ImGui backends |
| --- | --- | --- | --- |
| Windows 11 | SDL3 | DirectX 11 | `imgui_impl_sdl3` + `imgui_impl_dx11` |
| Linux | SDL3 | Vulkan | `imgui_impl_sdl3` + `imgui_impl_vulkan` |

Linux GPU compute: CUDA if the NVIDIA toolkit is installed; otherwise Vulkan compute backend of ggml as an alternative, or CPU fallback.

## 2. Dependencies and pinning

Pin every dependency to an exact tag or commit and record it here in Phase 2. Fetch at configure time (CMake `FetchContent` with a fixed `GIT_TAG` commit) or vendor into `third_party/`. Prefer vendoring for reproducible offline builds.

| Dependency | Purpose | Licence | Pinned revision |
| --- | --- | --- | --- |
| llama.cpp (`libllama`, `libggml`) | Inference, LoRA, grammars, KV quant | MIT | TBD in Phase 2 |
| SDL3 | Window, input, drag-and-drop | zlib | TBD in Phase 2 |
| Dear ImGui (docking branch) | UI | MIT | TBD in Phase 2 |
| imgui-node-editor | Flow Canvas | MIT | TBD in Phase 2 |
| nlohmann/json | JSON for flows, settings, registry | MIT | TBD in Phase 2 |

Pinning rules:

- Use commit hashes, not moving branches.
- Record the date and reason for any bump.
- After bumping llama.cpp, re-run model load tests and the security checks in [PRIVACY_AND_SECURITY.md](PRIVACY_AND_SECURITY.md).

## 3. Windows 11 Pro (SP-MAIN)

### Required toolchain

| Tool | Notes |
| --- | --- |
| Visual Studio 2022 Build Tools (or full VS) | "Desktop development with C++" workload, MSVC v143 toolset, Windows 11 SDK |
| CMake | 3.25+ |
| Ninja | Bundled with VS or installed separately |
| CUDA Toolkit | Version that supports SM 7.5 and the installed NVIDIA driver; includes `nvcc` |
| NVIDIA driver | Recent driver compatible with the CUDA Toolkit version |
| Git | For fetching pinned dependencies (or vendor them) |

### Configure and build (planned)

Run from a **x64 Native Tools Command Prompt for VS 2022** or after importing the VS environment, in `S:\_AI\SkyAI`:

```bat
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release -DCMAKE_CUDA_ARCHITECTURES=75 -DGGML_CUDA=ON -DSKYAI_RENDER_BACKEND=dx11
cmake --build build --config Release
```

Output: `bin\SkyAI.exe` plus required runtime DLLs (CUDA runtime DLLs if not statically linked, SDL3 DLL if dynamically linked). Prefer static linking of SkyAI's own libraries where licences allow, to keep deployment simple.

## 4. Linux

### Required toolchain

| Tool | Notes |
| --- | --- |
| GCC 12+ or Clang 15+ | C++20 support |
| CMake, Ninja | Build |
| CUDA Toolkit | For NVIDIA GPUs |
| Vulkan SDK / loader + headers | Vulkan renderer (`libvulkan-dev`, `vulkan-validationlayers` optional) |
| SDL3 build dependencies | As per SDL3 docs for X11/Wayland |

### Configure and build (planned)

```bash
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release -DCMAKE_CUDA_ARCHITECTURES=75 -DGGML_CUDA=ON -DSKYAI_RENDER_BACKEND=vulkan
cmake --build build
```

Output: `bin/skyai`.

## 5. Planned scripts

These will be written in Phase 2 onwards. `scripts/` is empty for now.

| Script | Purpose |
| --- | --- |
| `scripts/build_windows.ps1` | Check toolchain, configure with CMake + Ninja + CUDA SM 7.5, build Release, copy outputs to `bin/`, print summary |
| `scripts/build_linux.sh` | Same for Linux |
| `scripts/setup_training_env.ps1` | Create `training/.venv` and install pinned training packages (Phase 5) |
| `scripts/setup_training_env.sh` | Same for Linux (Phase 5) |
| `scripts/check_toolchain.ps1` / `.sh` | Optional: report installed tool versions for the checklist below |

Script rules:

- Work relative to the SkyAI root; never write to `D:\`.
- Fail loudly with a clear message if a tool is missing.
- No downloads unless explicitly requested by a flag.

## 6. Pre-Phase-2 toolchain verification checklist (SP-MAIN)

Run these in PowerShell on SP-MAIN and record the results before starting Phase 2:

- [ ] `S:\_AI\SkyAI` exists and is writable; free space on `S:` is sufficient for models and builds.
- [ ] `cmake --version` (3.25+).
- [ ] `ninja --version`.
- [ ] MSVC: `cl` available from the x64 Native Tools prompt, `cl` version 19.3x+.
- [ ] Windows SDK installed.
- [ ] `nvcc --version` (CUDA Toolkit present, supports SM 7.5).
- [ ] `nvidia-smi` shows RTX 2060 SUPER, 8192 MiB, driver version.
- [ ] `git --version`.
- [ ] Python version for the later training venv (`py -0p` or `python --version`), 3.11/3.12 preferred.
- [ ] Visual C++ redistributable availability for running built binaries.

If anything is missing, install it before Phase 2 rather than working around it.

## 7. Build verification (Phase 2 exit)

- Clean configure and build on Windows with no warnings treated as errors left unresolved (warnings reviewed).
- `SkyAI.exe` starts, shows the UI, and reports GPU name and VRAM.
- No network connections from the running app (see privacy checks).
- Linux build succeeds with the Vulkan backend.

## Phase 2 verified build record (SP-MAIN, 2026-12-28)

### Pinned dependencies built in `CMakeLists.txt`

| Dependency | Repository | Pinned Ref / Commit | Notes |
| --- | --- | --- | --- |
| `llama.cpp` | `https://github.com/ggml-org/llama.cpp.git` | `2da0b02475e852c933bc6613ca86b9a2161440ee` | Static `libllama` + `libggml` only (`LLAMA_BUILD_SERVER=OFF`, `LLAMA_CURL=OFF`, `LLAMA_OPENSSL=OFF`) |
| `SDL3` | `https://github.com/libsdl-org/SDL.git` | `release-3.4.22` (`4efb4a0d95e8187a77f2574d197e6843e483c5bf`) | Static window/input backend |
| `Dear ImGui` | `https://github.com/ocornut/imgui.git` | `b8287e786bd5003f5c9f6e41949a2bf9f66ed819` (`docking`) | SDL3 + DirectX 11 (Windows) / Vulkan (Linux) |
| `nlohmann/json` | `https://github.com/nlohmann/json.git` | `v3.12.0` (`65ee68451d8eb2b5f3a30b410476ab83deb289b`) | Header-only JSON |

### SP-MAIN toolchain check (2026-12-28)

- **Git:** `2.56.1.windows.2`
- **CMake:** `4.4.4`
- **MSVC:** Visual Studio 2022 Community `17.14.42` (MSVC `19.38.33145.0`, C++ x64 tools + bundled Ninja)
- **NVIDIA GPU / Driver:** GeForce RTX 2060 SUPER, `8192 MiB`, driver `621.47`
- **CUDA Toolkit (`nvcc`):** Not yet installed (built with CPU backend; auto-enables CUDA SM 7.5 once installed)
- **Python:** `3.15.3`
- **Free space on `S:`:** `2214.7 GB`

### Enabling RTX 2060 SUPER CUDA SM 7.5 acceleration

Once you install the NVIDIA CUDA Toolkit (e.g. `winget install Nvidia.CUDA` or from NVIDIA's CUDA Toolkit installer), open a new terminal and rebuild:

```powershell
powershell -ExecutionPolicy Bypass -File S:\_AI\SkyAI\scripts\build_windows.ps1 -Cuda -Clean
```
