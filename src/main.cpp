#include "engine/context_manager.hpp"
#include "engine/llama_engine.hpp"
#include "workspace/project_store.hpp"
#include "mcp/mcp_server.hpp"
#include "models/model_download.hpp"
#include "security/gguf_inspector.hpp"
#include "storage/bot_store.hpp"
#include "telemetry/telemetry.hpp"
#include "tools/tool_engine.hpp"
#include "ui/app_ui.hpp"
#include "flows/flow.hpp"
#include "flows/flow_runner.hpp"
#include "ui/app_icon_data.hpp"

#include "imgui.h"
#include "imgui_impl_sdl3.h"
#include <SDL3/SDL.h>

#include <chrono>
#include <cstdlib>
#include <cstdio>
#include <thread>
#include <cstring>
#include <filesystem>
#include <iostream>
#include <string>

#ifdef _WIN32
#include <windows.h>
#include <d3d11.h>
#include "imgui_impl_dx11.h"
#else
#include <vulkan/vulkan.h>
#include <SDL3/SDL_vulkan.h>
#include "imgui_impl_vulkan.h"
#endif

namespace {

std::filesystem::path get_executable_dir(const char* argv0) {
    std::error_code ec;
#ifdef _WIN32
    wchar_t buf[MAX_PATH * 4]{};
    DWORD len = GetModuleFileNameW(nullptr, buf, static_cast<DWORD>(sizeof(buf) / sizeof(buf[0])));
    if (len > 0 && len < (sizeof(buf) / sizeof(buf[0]))) {
        return std::filesystem::path(buf).parent_path();
    }
#else
    auto self_exe = std::filesystem::read_symlink("/proc/self/exe", ec);
    if (!ec && !self_exe.empty()) {
        return self_exe.parent_path();
    }
#endif
    if (argv0 && argv0[0] != '\0') {
        auto p = std::filesystem::weakly_canonical(argv0, ec);
        if (!ec && !p.empty()) return p.parent_path();
    }
    return std::filesystem::current_path(ec);
}

std::string detect_workspace_root(const char* argv0) {
    std::error_code ec;
    std::filesystem::path exe_dir = get_executable_dir(argv0);
    // If launched from <workspace>/bin/SkyAI.exe (e.g. double-clicked in Explorer),
    // ALWAYS resolve workspace_root to <workspace> regardless of process cwd.
    if (exe_dir.filename() == "bin") {
        return exe_dir.parent_path().string();
    }
    if (std::filesystem::exists(exe_dir / "models", ec) || std::filesystem::exists(exe_dir / "bots", ec)) {
        return exe_dir.string();
    }
    return exe_dir.string();
}

int run_self_test() {
    std::cout << "=== SkyAI v" SKYAI_VERSION " Self-Test ===" << std::endl;
    std::cout << "[Policy]   Offline Walled Garden: LOCKED (zero network code compiled in)" << std::endl;

    skyai::Telemetry telemetry;
    telemetry.poll();
    auto snap = telemetry.snapshot();
    std::cout << "[GPU]      " << snap.gpu_name;
    if (snap.nvml_available) {
        std::cout << " | VRAM: " << snap.vram_used_mb << " / " << snap.vram_total_mb << " MiB"
                  << " | Temp: " << snap.gpu_temp_c << " C";
    }
    std::cout << std::endl;
    std::cout << "[RAM]      System: " << snap.ram_used_mb << " / " << snap.ram_total_mb
              << " MiB | Process RSS: " << snap.app_ram_mb << " MiB" << std::endl;

    std::string llama_report;
    if (!skyai::LlamaEngine::run_self_test(llama_report)) {
        std::cerr << "[Engine]   FAILED: " << llama_report << std::endl;
        return 1;
    }
    std::cout << "[Engine]   " << llama_report << std::endl;

    std::string gguf_report;
    if (!skyai::GgufInspector::run_self_test(gguf_report)) {
        std::cerr << "[Security] FAILED: " << gguf_report << std::endl;
        return 1;
    }
    std::cout << "[Security] " << gguf_report << std::endl;

    std::string storage_report;
    if (!skyai::BotStore::run_self_test(storage_report)) {
        std::cerr << "[Storage]  FAILED: " << storage_report << std::endl;
        return 1;
    }
    std::cout << "[Storage]  " << storage_report << std::endl;

    std::string tools_report;
    if (!skyai::ToolEngine::run_self_test(tools_report)) {
        std::cerr << "[Tools]    FAILED: " << tools_report << std::endl;
        return 1;
    }
    std::cout << "[Tools]    " << tools_report << std::endl;

    std::string workspace_report;
    if (!skyai::ProjectStore::run_self_test(workspace_report)) {
        std::cerr << "[Workspace] FAILED: " << workspace_report << std::endl;
        return 1;
    }
    std::cout << "[Workspace] " << workspace_report << std::endl;

    std::string context_report;
    if (!skyai::ContextManager::run_self_test(context_report)) {
        std::cerr << "[Context]  FAILED: " << context_report << std::endl;
        return 1;
    }
    std::cout << "[Context]  " << context_report << std::endl;
    std::string download_report;
    if (!skyai::ModelDownloader::run_self_test(download_report)) {
        std::cerr << "[Download] FAILED: " << download_report << std::endl;
        return 1;
    }
    std::cout << "[Download] " << download_report << std::endl;
    std::cout << "=== Self-Test PASSED ===" << std::endl;
    return 0;
}

int run_inspect_cli(const std::string& path) {
    auto insp = skyai::GgufInspector::inspect_file(path, true);
    std::cout << "=== SkyAI GGUF Safety Inspector ===" << std::endl;
    std::cout << "File:              " << insp.file_path << std::endl;
    std::cout << "Size:              " << insp.file_size_bytes << " bytes" << std::endl;
    if (!insp.valid_gguf) {
        std::cerr << "Status:            INVALID GGUF (" << insp.error << ")" << std::endl;
        return 1;
    }
    std::cout << "GGUF Version:      " << insp.gguf_version << std::endl;
    std::cout << "Architecture:      " << (insp.architecture.empty() ? "(unknown)" : insp.architecture) << std::endl;
    std::cout << "Model Name:        " << (insp.model_name.empty() ? "(unset)" : insp.model_name) << std::endl;
    std::cout << "Context Length:    " << insp.context_length << std::endl;
    std::cout << "Tensors / KV:      " << insp.tensor_count << " tensors, " << insp.metadata_kv_count << " metadata KVs" << std::endl;
    std::cout << "SHA-256:           " << insp.sha256_hex << std::endl;
    if (insp.has_trailing_data) {
        std::cout << "Trailing Bytes:    WARNING (+" << insp.trailing_bytes << " unexpected trailing bytes)" << std::endl;
    } else {
        std::cout << "Trailing Bytes:    CLEAN (0 trailing bytes)" << std::endl;
    }
    std::cout << "Embedded Template: " << (insp.has_embedded_template ? "Present (IGNORED by default)" : "None") << std::endl;
    return insp.has_trailing_data ? 1 : 0;
}

int run_test_load_cli(const std::string& path) {
    std::cout << "=== SkyAI Headless Model Load & Generation Smoke Test ===" << std::endl;
    std::cout << "Model: " << path << std::endl;

    skyai::Telemetry   telemetry;
    skyai::LlamaEngine engine(telemetry);

    skyai::LoadOptions lopts;
    lopts.memory_mode   = skyai::MemoryMode::AutoSpillover;
    lopts.n_ctx         = 2048;
    lopts.flash_attn    = true;
    lopts.kv_cache_type = skyai::KvCacheType::Q8_0;

    engine.request_load_model(path, lopts);

    bool loaded = false;
    bool failed = false;
    double load_ms = 0.0;
    while (!loaded && !failed) {
        for (const auto& ev : engine.poll_events()) {
            if (ev.type == skyai::EngineEvent::Type::ModelLoaded) {
                loaded = true;
                load_ms = ev.metric_ms_or_tps;
            } else if (ev.type == skyai::EngineEvent::Type::Error) {
                std::cerr << "[Error] " << ev.text << std::endl;
                failed = true;
            }
        }
        if (!loaded && !failed) {
            std::this_thread::sleep_for(std::chrono::milliseconds(15));
        }
    }
    if (!loaded) return 1;

    auto p = engine.active_placement();
    std::cout << "[Placement] Label:             " << p.placement_label << std::endl;
    std::cout << "[Placement] GPU Layers:        " << p.applied_gpu_layers << " / " << p.total_layers << std::endl;
    std::cout << "[Placement] Model / Est KV:    " << p.model_size_mb << " MiB / " << p.estimated_kv_mb << " MiB" << std::endl;
    std::cout << "[Placement] Fell Back To RAM:  " << (p.fell_back_to_ram ? "true" : "false") << std::endl;
    std::cout << "[Placement] Reason:            " << p.reason << std::endl;
    std::cout << "[Load Time] " << load_ms << " ms" << std::endl;

    std::vector<skyai::ChatMessage> hist = {
        {"user", "Reply with OK and nothing else."}
    };
    std::string prompt = skyai::format_with_builtin_template(
        skyai::BuiltinTemplate::ChatML_Qwen,
        "You are a concise local assistant. Do not think aloud; reply directly.",
        hist);

    skyai::GenerateOptions gopts;
    gopts.max_tokens  = 24;
    gopts.temperature = 0.0f;
    gopts.top_p       = 1.0f;
    gopts.min_p       = 0.0f;
    gopts.seed        = 42;

    engine.request_generate(prompt, gopts);

    std::string generated_text;
    double tok_s = 0.0;
    bool done = false;
    while (!done && !failed) {
        for (const auto& ev : engine.poll_events()) {
            if (ev.type == skyai::EngineEvent::Type::Token) {
                generated_text += ev.text;
                tok_s = ev.metric_ms_or_tps;
            } else if (ev.type == skyai::EngineEvent::Type::GenerationDone) {
                if (ev.metric_ms_or_tps > 0.0) tok_s = ev.metric_ms_or_tps;
                done = true;
            } else if (ev.type == skyai::EngineEvent::Type::Error) {
                std::cerr << "[Error] " << ev.text << std::endl;
                failed = true;
            }
        }
        if (!done && !failed) {
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
    }

    std::cout << "[Output]    " << generated_text << std::endl;
    std::cout << "[Speed]     " << tok_s << " tok/s" << std::endl;

    engine.request_unload_model();
    bool unloaded = false;
    auto u0 = std::chrono::steady_clock::now();
    while (!unloaded) {
        for (const auto& ev : engine.poll_events()) {
            if (ev.type == skyai::EngineEvent::Type::ModelUnloaded) unloaded = true;
        }
        if (std::chrono::duration_cast<std::chrono::seconds>(std::chrono::steady_clock::now() - u0).count() > 5) break;
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }

    if (failed) return 1;
    std::cout << "=== Smoke Test PASSED ===" << std::endl;
    return 0;
}

int run_test_multi_load_cli(const std::string& path1, const std::string& path2) {
    std::cout << "=== SkyAI v" SKYAI_VERSION " Multi-Model Resident Pool Test ===" << std::endl;
    std::cout << "[Model 1]   " << path1 << std::endl;
    std::cout << "[Model 2]   " << path2 << std::endl;

    skyai::Telemetry telemetry;
    telemetry.poll();
    skyai::LlamaEngine engine(telemetry);

    skyai::LoadOptions lopts;
    lopts.memory_mode   = skyai::MemoryMode::AutoSpillover;
    lopts.n_ctx         = 2048;
    lopts.flash_attn    = true;
    lopts.kv_cache_type = skyai::KvCacheType::Q8_0;

    auto wait_load = [&](const std::string& p, std::string& out_key, double& out_ms) -> bool {
        engine.request_load_model(p, lopts);
        while (true) {
            for (const auto& ev : engine.poll_events()) {
                if (ev.type == skyai::EngineEvent::Type::ModelLoaded) {
                    out_key = ev.text;
                    out_ms  = ev.metric_ms_or_tps;
                    return true;
                }
                if (ev.type == skyai::EngineEvent::Type::Error) {
                    std::cerr << "[Error]     " << ev.text << std::endl;
                    return false;
                }
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
    };

    auto wait_switch = [&](const std::string& key, double& out_ms) -> bool {
        auto t0 = std::chrono::steady_clock::now();
        engine.request_set_active_model(key);
        while (true) {
            for (const auto& ev : engine.poll_events()) {
                if (ev.type == skyai::EngineEvent::Type::ModelSwitched) {
                    out_ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
                    return true;
                }
                if (ev.type == skyai::EngineEvent::Type::Error) {
                    std::cerr << "[Error]     " << ev.text << std::endl;
                    return false;
                }
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
        }
    };

    auto run_gen = [&](const std::string& user_msg, std::string& out_text, double& out_tps) -> bool {
        std::vector<skyai::ChatMessage> hist = {{"user", user_msg}};
        std::string prompt = skyai::format_with_builtin_template(
            skyai::BuiltinTemplate::ChatML_Qwen,
            "Reply very concisely in 1-5 words. Do not think aloud.",
            hist);
        skyai::GenerateOptions gopts;
        gopts.max_tokens  = 24;
        gopts.temperature = 0.0f;
        gopts.top_p       = 1.0f;
        gopts.min_p       = 0.0f;
        gopts.seed        = 42;
        engine.request_generate(prompt, gopts);
        out_text.clear();
        out_tps = 0.0;
        while (true) {
            for (const auto& ev : engine.poll_events()) {
                if (ev.type == skyai::EngineEvent::Type::Token) {
                    out_text += ev.text;
                    out_tps = ev.metric_ms_or_tps;
                } else if (ev.type == skyai::EngineEvent::Type::GenerationDone) {
                    if (ev.metric_ms_or_tps > 0.0) out_tps = ev.metric_ms_or_tps;
                    return true;
                } else if (ev.type == skyai::EngineEvent::Type::Error) {
                    std::cerr << "[Error]     " << ev.text << std::endl;
                    return false;
                }
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
    };

    std::string key1, key2;
    double ms1 = 0.0, ms2 = 0.0;
    if (!wait_load(path1, key1, ms1)) return 1;
    std::cout << "[Loaded 1]  " << key1 << " in " << ms1 << " ms | Pool count: " << engine.loaded_model_count() << std::endl;

    if (!wait_load(path2, key2, ms2)) return 1;
    std::cout << "[Loaded 2]  " << key2 << " in " << ms2 << " ms | Pool count: " << engine.loaded_model_count() << std::endl;

    if (engine.loaded_model_count() != 2) {
        std::cerr << "[FAIL]      Expected 2 resident models, got " << engine.loaded_model_count() << std::endl;
        return 1;
    }

    auto resident = engine.loaded_models();
    for (const auto& m : resident) {
        std::cout << "[Resident]  " << m.key << " | " << m.placement.placement_label
                  << " | Active: " << (m.is_active ? "YES" : "no") << std::endl;
    }

    double sw1 = 0.0, sw2 = 0.0;
    if (!wait_switch(key1, sw1)) return 1;
    std::cout << "[Switch->1] " << engine.active_model_name() << " in " << sw1 << " ms (0 reload)" << std::endl;
    std::string out1;
    double tps1 = 0.0;
    if (!run_gen("Say ONE.", out1, tps1)) return 1;
    std::cout << "[Gen 1]     " << tps1 << " tok/s | " << out1 << std::endl;

    if (!wait_switch(key2, sw2)) return 1;
    std::cout << "[Switch->2] " << engine.active_model_name() << " in " << sw2 << " ms (0 reload)" << std::endl;
    std::string out2;
    double tps2 = 0.0;
    if (!run_gen("Say TWO.", out2, tps2)) return 1;
    std::cout << "[Gen 2]     " << tps2 << " tok/s | " << out2 << std::endl;

    engine.request_unload_model(key1);
    auto u0 = std::chrono::steady_clock::now();
    while (engine.loaded_model_count() != 1) {
        engine.poll_events();
        if (std::chrono::duration_cast<std::chrono::seconds>(std::chrono::steady_clock::now() - u0).count() > 5) break;
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    std::cout << "[Unload 1]  Pool count now: " << engine.loaded_model_count()
              << " | Active: " << engine.active_model_name() << std::endl;
    if (engine.loaded_model_count() != 1) return 1;

    engine.request_unload_all_models();
    u0 = std::chrono::steady_clock::now();
    while (engine.loaded_model_count() != 0) {
        engine.poll_events();
        if (std::chrono::duration_cast<std::chrono::seconds>(std::chrono::steady_clock::now() - u0).count() > 5) break;
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    std::cout << "[UnloadAll] Pool count now: " << engine.loaded_model_count() << std::endl;
    if (engine.loaded_model_count() != 0) return 1;

    std::cout << "=== Multi-Model Resident Pool Test PASSED ===" << std::endl;
    return 0;
}




#ifdef _WIN32
ID3D11Device*           g_pd3dDevice           = nullptr;
ID3D11DeviceContext*    g_pd3dDeviceContext    = nullptr;
IDXGISwapChain*         g_pSwapChain           = nullptr;
ID3D11RenderTargetView* g_mainRenderTargetView = nullptr;

void CreateRenderTarget() {
    ID3D11Texture2D* pBackBuffer = nullptr;
    g_pSwapChain->GetBuffer(0, IID_PPV_ARGS(&pBackBuffer));
    if (pBackBuffer) {
        g_pd3dDevice->CreateRenderTargetView(pBackBuffer, nullptr, &g_mainRenderTargetView);
        pBackBuffer->Release();
    }
}

void CleanupRenderTarget() {
    if (g_mainRenderTargetView) { g_mainRenderTargetView->Release(); g_mainRenderTargetView = nullptr; }
}

bool CreateDeviceD3D(HWND hWnd) {
    DXGI_SWAP_CHAIN_DESC sd{};
    sd.BufferCount                        = 2;
    sd.BufferDesc.Width                   = 0;
    sd.BufferDesc.Height                  = 0;
    sd.BufferDesc.Format                  = DXGI_FORMAT_R8G8B8A8_UNORM;
    sd.BufferDesc.RefreshRate.Numerator   = 60;
    sd.BufferDesc.RefreshRate.Denominator = 1;
    sd.Flags                              = DXGI_SWAP_CHAIN_FLAG_ALLOW_MODE_SWITCH;
    sd.BufferUsage                        = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    sd.OutputWindow                       = hWnd;
    sd.SampleDesc.Count                   = 1;
    sd.SampleDesc.Quality                 = 0;
    sd.Windowed                           = TRUE;
    sd.SwapEffect                         = DXGI_SWAP_EFFECT_DISCARD;

    D3D_FEATURE_LEVEL featureLevel;
    const D3D_FEATURE_LEVEL featureLevelArray[2] = { D3D_FEATURE_LEVEL_11_0, D3D_FEATURE_LEVEL_10_0 };
    HRESULT res = D3D11CreateDeviceAndSwapChain(
        nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0,
        featureLevelArray, 2, D3D11_SDK_VERSION,
        &sd, &g_pSwapChain, &g_pd3dDevice, &featureLevel, &g_pd3dDeviceContext);
    if (res == DXGI_ERROR_UNSUPPORTED) {
        res = D3D11CreateDeviceAndSwapChain(
            nullptr, D3D_DRIVER_TYPE_WARP, nullptr, 0,
            featureLevelArray, 2, D3D11_SDK_VERSION,
            &sd, &g_pSwapChain, &g_pd3dDevice, &featureLevel, &g_pd3dDeviceContext);
    }
    if (res != S_OK) return false;
    CreateRenderTarget();
    return true;
}

void CleanupDeviceD3D() {
    CleanupRenderTarget();
    if (g_pSwapChain)        { g_pSwapChain->Release();        g_pSwapChain = nullptr; }
    if (g_pd3dDeviceContext) { g_pd3dDeviceContext->Release(); g_pd3dDeviceContext = nullptr; }
    if (g_pd3dDevice)        { g_pd3dDevice->Release();        g_pd3dDevice = nullptr; }
}
#endif

} // namespace


int run_test_flow_cli(const std::string& root, const std::string& flow_path, const std::string& input, int stop_after_ms = 0) {
    skyai::Flow f;
    std::string err;
    std::filesystem::path p(flow_path);
    if (!p.is_absolute()) p = std::filesystem::path(root) / flow_path;
    if (!skyai::load_flow(p.string(), f, err)) {
        std::cerr << "Load failed: " << err << "\n";
        return 2;
    }
    skyai::Telemetry telemetry;
    skyai::LlamaEngine engine(telemetry);
    skyai::BotStore store(root);
    skyai::FlowRunner runner(engine, store, root);
    if (!runner.start(f, input, err)) {
        std::cerr << "Start failed: " << err << "\n";
        return 2;
    }
    auto t0 = std::chrono::steady_clock::now();
    bool stop_sent = false;
    while (runner.running()) {
        if (stop_after_ms > 0 && !stop_sent &&
            std::chrono::steady_clock::now() - t0 > std::chrono::milliseconds(stop_after_ms)) {
            runner.stop();
            stop_sent = true;
            std::cout << "stop requested after " << stop_after_ms << " ms\n";
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    if (stop_sent) {
        auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count();
        std::cout << "run ended " << ms << " ms after start\n";
    }
    skyai::FlowRunState st;
    runner.consume_finished(st);
    st = runner.state();
    std::cout << "flow: " << f.name << "\n";
    for (const auto& n : f.nodes) {
        auto it = st.nodes.find(n.id);
        std::string status = it == st.nodes.end() ? "idle" : it->second.status;
        std::string out = it == st.nodes.end() ? "" : it->second.output;
        std::cout << "[" << status << "] " << n.title << " (" << n.type << "): " << out << "\n";
    }
    std::cout << "route: " << st.route << "\n";
    std::cout << "ok: " << (st.ok ? "yes" : "no") << "\n";
    std::cout << "message: " << st.message << "\n";
    std::cout << "result:\n" << st.result << "\n";
    return st.ok ? 0 : 1;
}

int main(int argc, char** argv) {
    for (int i = 1; i < argc; ++i) {
        if (std::strcmp(argv[i], "--mcp") == 0) {
            return skyai::run_mcp_stdio(detect_workspace_root(argc > 0 ? argv[0] : "."));
        }
        if (std::strcmp(argv[i], "--test-flow") == 0 && i + 2 < argc) {
            return run_test_flow_cli(detect_workspace_root(argv[0]), argv[i + 1], argv[i + 2]);
        }
        if (std::strcmp(argv[i], "--test-flow-stop") == 0 && i + 3 < argc) {
            return run_test_flow_cli(detect_workspace_root(argv[0]), argv[i + 1], argv[i + 2], std::atoi(argv[i + 3]));
        }
        if (std::strcmp(argv[i], "--self-test") == 0) {
            return run_self_test();
        }
        if (std::strcmp(argv[i], "--inspect") == 0 && i + 1 < argc) {
            return run_inspect_cli(argv[i + 1]);
        }
        if (std::strcmp(argv[i], "--test-load") == 0 && i + 1 < argc) {
            return run_test_load_cli(argv[i + 1]);
        }
        if (std::strcmp(argv[i], "--test-multi-load") == 0 && i + 2 < argc) {
            return run_test_multi_load_cli(argv[i + 1], argv[i + 2]);
        }
    }

    if (!SDL_Init(SDL_INIT_VIDEO)) {
        std::cerr << "SDL_Init failed: " << SDL_GetError() << std::endl;
        return 1;
    }

    std::string workspace_root = detect_workspace_root(argc > 0 ? argv[0] : ".");
    skyai::Telemetry   telemetry;
    skyai::LlamaEngine engine(telemetry);
    skyai::AppUI       ui(workspace_root, telemetry, engine);

#ifdef _WIN32
    SDL_Window* window = SDL_CreateWindow(
        "SkyAI — Private Local AI Platform",
        1280, 820,
        SDL_WINDOW_RESIZABLE | SDL_WINDOW_HIGH_PIXEL_DENSITY);
    if (!window) {
        std::cerr << "SDL_CreateWindow failed: " << SDL_GetError() << std::endl;
        SDL_Quit();
        return 1;
    }

    // Live window/taskbar icon from the embedded 64x64 RGBA pixels (no runtime file needed).
    if (SDL_Surface* icon_surf = SDL_CreateSurfaceFrom(
            skyai::SKYAI_ICON_W, skyai::SKYAI_ICON_H, SDL_PIXELFORMAT_RGBA32,
            const_cast<unsigned char*>(skyai::SKYAI_ICON_RGBA), skyai::SKYAI_ICON_W * 4)) {
        if (!SDL_SetWindowIcon(window, icon_surf)) {
            std::cerr << "SDL_SetWindowIcon failed: " << SDL_GetError() << std::endl;
        }
        SDL_DestroySurface(icon_surf);
    } else {
        std::cerr << "SDL_CreateSurfaceFrom (app icon) failed: " << SDL_GetError() << std::endl;
    }

    HWND hwnd = static_cast<HWND>(SDL_GetPointerProperty(
        SDL_GetWindowProperties(window), SDL_PROP_WINDOW_WIN32_HWND_POINTER, nullptr));
    if (!hwnd || !CreateDeviceD3D(hwnd)) {
        std::cerr << "Failed to initialize DirectX 11 device." << std::endl;
        CleanupDeviceD3D();
        SDL_DestroyWindow(window);
        SDL_Quit();
        return 1;
    }

    IMGUI_CHECKVERSION();
    ImGui::CreateContext();
    ImGuiIO& io = ImGui::GetIO();
    io.ConfigFlags |= ImGuiConfigFlags_NavEnableKeyboard;
    io.ConfigFlags |= ImGuiConfigFlags_DockingEnable;
    ui.apply_theme();

    ImGui_ImplSDL3_InitForD3D(window);
    ImGui_ImplDX11_Init(g_pd3dDevice, g_pd3dDeviceContext);

    bool running = true;
    const float clear_col[4] = { 0.08f, 0.09f, 0.11f, 1.00f };

    while (running) {
        SDL_Event event;
        while (SDL_PollEvent(&event)) {
            ImGui_ImplSDL3_ProcessEvent(&event);
            if (event.type == SDL_EVENT_QUIT) running = false;
            if (event.type == SDL_EVENT_WINDOW_RESIZED && event.window.windowID == SDL_GetWindowID(window)) {
                CleanupRenderTarget();
                g_pSwapChain->ResizeBuffers(0, static_cast<UINT>(event.window.data1),
                                            static_cast<UINT>(event.window.data2), DXGI_FORMAT_UNKNOWN, 0);
                CreateRenderTarget();
            }
        }

        ImGui_ImplDX11_NewFrame();
        ImGui_ImplSDL3_NewFrame();
        ImGui::NewFrame();

        ui.render();

        ImGui::Render();
        g_pd3dDeviceContext->OMSetRenderTargets(1, &g_mainRenderTargetView, nullptr);
        g_pd3dDeviceContext->ClearRenderTargetView(g_mainRenderTargetView, clear_col);
        ImGui_ImplDX11_RenderDrawData(ImGui::GetDrawData());
        g_pSwapChain->Present(1, 0); // VSync for low idle GPU/CPU usage
    }

    ui.on_shutdown();

    ImGui_ImplDX11_Shutdown();
    ImGui_ImplSDL3_Shutdown();
    ImGui::DestroyContext();
    CleanupDeviceD3D();
    SDL_DestroyWindow(window);
    SDL_Quit();
    return 0;
#else
    std::cerr << "Linux GUI entry point: build with Vulkan swapchain enabled (headless --self-test is ready)." << std::endl;
    SDL_Quit();
    return 0;
#endif
}
