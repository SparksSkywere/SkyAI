# SkyAI Build

Status: v0.8.0. The build scripts exist and are used for every build. Windows with the Vulkan backend is tested on SP-MAIN. The Linux build has not been tested.

## 1. Build system

- **CMake** (3.24+) with **Ninja** (the copy bundled with Visual Studio is used on Windows when Ninja is not on PATH).
- One top-level `CMakeLists.txt` builds `SkyAI` (`SkyAI.exe` on Windows), C++20.
- The build script copies the result to `bin/` and runs `--self-test`.
- Dependencies are fetched by CMake `FetchContent` at pinned revisions on the first configure, so the first build needs internet access. Later builds reuse `build/_deps`. Building never downloads models.

### Pinned dependencies

| Dependency | Repository | Pinned ref / commit | Notes |
| --- | --- | --- | --- |
| `llama.cpp` | `https://github.com/ggml-org/llama.cpp.git` | `2da0b02475e852c933bc6613ca86b9a2161440ee` | Static `libllama` + `libggml` only (`LLAMA_BUILD_SERVER=OFF`, `LLAMA_CURL=OFF`, `LLAMA_OPENSSL=OFF`) |
| `SDL3` | `https://github.com/libsdl-org/SDL.git` | `release-3.4.22` (`4efb4a0d95e8187a77f2574d197e6843e483c5bf`) | Static window/input backend |
| `Dear ImGui` | `https://github.com/ocornut/imgui.git` | `b8287e786bd5003f5c9f6e41949a2bf9f66ed819` (`docking`) | SDL3 + DirectX 11 (Windows) / Vulkan (Linux) |
| `nlohmann/json` | `https://github.com/nlohmann/json.git` | `v3.12.0` (`65ee68451d8eb2b5f3a30b410476ab83deb289b`) | Header-only JSON |

The flow editor is a custom Dear ImGui canvas, so no node-editor library is needed.

On MSVC, `cmake/llama-vulkan-msvc.patch` is applied automatically to the fetched llama.cpp to fix a Vulkan shader compile error.

After bumping llama.cpp, re-run the model load tests and the security checks in [PRIVACY_AND_SECURITY.md](PRIVACY_AND_SECURITY.md).

## 2. Compute backends

| Backend | CMake option | Default | Status |
| --- | --- | --- | --- |
| Vulkan (NVIDIA, AMD, Intel GPUs) | `SKYAI_VULKAN` | On | Tested on Windows with the RTX 2060 SUPER. AMD and Intel GPUs not tested |
| CUDA (NVIDIA) | `SKYAI_CUDA` = `AUTO` / `ON` / `OFF` | `AUTO` (on only if `nvcc` is found) | CUDA rebuild not tested; the CUDA Toolkit is not installed on SP-MAIN |
| CPU | always built | | Works |
| OpenVINO (Intel NPU) | `SKYAI_OPENVINO` | Off | Experimental, not built or tested |
| Hexagon (Qualcomm NPU) | `SKYAI_HEXAGON` | Off | Experimental, not built or tested |

CUDA targets `CMAKE_CUDA_ARCHITECTURES=75` (Turing SM 7.5).

## 3. Windows

### Requirements

| Tool | Notes |
| --- | --- |
| Visual Studio 2022 (or Build Tools) | "Desktop development with C++" workload, MSVC x64 tools, Windows SDK |
| CMake | 3.24+ |
| Ninja | Optional; the VS bundled Ninja is found automatically |
| Git | For fetching pinned dependencies |
| Vulkan SDK | Needed for the default GPU build. On SP-MAIN it is in `S:\_AI\VulkanSDK` |
| NVIDIA CUDA Toolkit | Optional, only for `-Cuda` |

### Build script

`scripts/build_windows.ps1` finds Visual Studio, imports the MSVC x64 environment, configures a Release build in `build/`, builds, copies `SkyAI.exe` (and any runtime DLLs) to `bin/`, and runs `bin\SkyAI.exe --self-test`.

```powershell
cd S:\_AI\SkyAI
powershell -ExecutionPolicy Bypass -File scripts\build_windows.ps1
```

| Switch | Effect |
| --- | --- |
| (none) | Vulkan GPU backend |
| `-NoVulkan` | No Vulkan backend; CPU only unless CUDA is enabled |
| `-Cuda` | Enable CUDA (fails if `nvcc` is not found) |
| `-CpuOnly` | Disable CUDA auto-detection |
| `-OpenVINO` | Experimental Intel NPU backend |
| `-Hexagon` | Experimental Qualcomm Hexagon backend |
| `-Clean` | Delete `build/` first |
| `-Jobs N` | Parallel build jobs |

The script uses `VULKAN_SDK`, or `S:\_AI\VulkanSDK` if that variable is unset and the SDK is there. If no Vulkan SDK is found, the Vulkan backend cannot be configured; install the SDK or pass `-NoVulkan`.

CUDA build (not tested):

```powershell
powershell -ExecutionPolicy Bypass -File scripts\build_windows.ps1 -Cuda -Clean
```

## 4. Linux (untested)

`scripts/build_linux.sh` configures with Ninja, builds, copies the binary to `bin/skyai` and runs `--self-test`. `SKYAI_VULKAN` defaults to on in `CMakeLists.txt`, so the Linux build uses Vulkan for both the GPU backend and the UI renderer. The script has no `--no-vulkan` switch.

Requirements: CMake 3.24+, Ninja, GCC 12+ or Clang 15+, Git, Vulkan development files (`libvulkan-dev`, headers and loader, plus `glslc` from the shader toolchain), and the SDL3 build dependencies for X11/Wayland.

```bash
cd SkyAI
chmod +x scripts/build_linux.sh
./scripts/build_linux.sh
```

`--cuda` requires CUDA, `--cpu-only` disables CUDA, `--clean` rebuilds from scratch. Neither flag turns Vulkan off.

The Linux build, including its Vulkan window, has not been tested.

## 5. Training environment

There is no separate setup script. **Studio > Training > Set up env** runs `training/sidecar/setup_env.py` on request and creates `training/.venv`. See [TRAINING.md](TRAINING.md).

## 6. SP-MAIN toolchain record (2026-12-28)

- **Git:** `2.56.1.windows.2`
- **CMake:** `4.4.4`
- **MSVC:** Visual Studio 2022 Community `17.14.42` (MSVC `19.38.33145.0`, C++ x64 tools + bundled Ninja)
- **NVIDIA GPU / Driver:** GeForce RTX 2060 SUPER, `8192 MiB`, driver `621.47`
- **CUDA Toolkit (`nvcc`):** not installed. GPU acceleration uses Vulkan instead.
- **Vulkan SDK:** installed in `S:\_AI\VulkanSDK` (v0.7.0 onwards)
- **Python:** `3.15.3` (too new for PyTorch; training setup uses Python 3.11 to 3.14)

## 7. Build checks

- Configure and build succeed, and `--self-test` passes.
- `SkyAI.exe` starts and shows the UI.
- `dumpbin /dependents bin\SkyAI.exe` shows no networking DLLs (`vulkan-1.dll` is the GPU loader, not a network library).
