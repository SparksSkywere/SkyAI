#pragma once

#include <cstdint>
#include <string>
#include <utility>
#include <vector>

namespace skyai {

enum class BuiltinTemplate {
    ChatML_Qwen = 0,
    Phi4        = 1,
    Gemma       = 2,
    SmolLM3     = 3,
    Raw         = 4
};

const char* builtin_template_name(BuiltinTemplate t);

struct ChatMessage {
    std::string role;
    std::string content;
};

std::string format_with_builtin_template(BuiltinTemplate tpl,
                                         const std::string& system_prompt,
                                         const std::vector<ChatMessage>& history);

struct GgufInspection {
    bool        valid_gguf            = false;
    std::string error;

    std::string file_path;
    uint64_t    file_size_bytes       = 0;
    uint32_t    gguf_version          = 0;
    uint64_t    tensor_count          = 0;
    uint64_t    metadata_kv_count     = 0;
    uint64_t    alignment             = 32;

    std::string architecture;
    std::string model_name;
    uint32_t    context_length        = 0;
    bool        has_embedded_template = false;
    std::string embedded_template;

    uint64_t    expected_data_end     = 0;
    uint64_t    trailing_bytes        = 0;
    bool        has_trailing_data     = false;

    std::string sha256_hex;
};

class GgufInspector {
public:
    static std::string sha256_bytes(const uint8_t* data, size_t len);
    static std::string sha256_file(const std::string& path, std::string* err_out = nullptr);
    static GgufInspection inspect_file(const std::string& path, bool compute_sha256 = false);
    static bool run_self_test(std::string& report);
};

} // namespace skyai
