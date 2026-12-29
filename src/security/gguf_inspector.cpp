#include "security/gguf_inspector.hpp"

#include <algorithm>
#include <array>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <sstream>

namespace skyai {

const char* builtin_template_name(BuiltinTemplate t) {
    switch (t) {
        case BuiltinTemplate::ChatML_Qwen: return "ChatML / Qwen";
        case BuiltinTemplate::Phi4:        return "Phi-4 / Phi-3";
        case BuiltinTemplate::Gemma:       return "Gemma";
        case BuiltinTemplate::SmolLM3:     return "SmolLM3";
        case BuiltinTemplate::Raw:         return "Raw";
    }
    return "ChatML / Qwen";
}

std::string format_with_builtin_template(BuiltinTemplate tpl,
                                         const std::string& system_prompt,
                                         const std::vector<ChatMessage>& history) {
    std::ostringstream out;
    switch (tpl) {
        case BuiltinTemplate::ChatML_Qwen:
        case BuiltinTemplate::SmolLM3: {
            if (!system_prompt.empty()) {
                out << "<|im_start|>system\n" << system_prompt << "<|im_end|>\n";
            }
            for (const auto& m : history) {
                out << "<|im_start|>" << m.role << "\n" << m.content << "<|im_end|>\n";
            }
            out << "<|im_start|>assistant\n";
            break;
        }
        case BuiltinTemplate::Phi4: {
            if (!system_prompt.empty()) {
                out << "<|system|>\n" << system_prompt << "<|end|>\n";
            }
            for (const auto& m : history) {
                out << "<|" << m.role << "|>\n" << m.content << "<|end|>\n";
            }
            out << "<|assistant|>\n";
            break;
        }
        case BuiltinTemplate::Gemma: {
            bool prepended_sys = false;
            for (const auto& m : history) {
                const std::string role = (m.role == "assistant") ? "model" : "user";
                out << "<start_of_turn>" << role << "\n";
                if (!prepended_sys && role == "user" && !system_prompt.empty()) {
                    out << system_prompt << "\n\n";
                    prepended_sys = true;
                }
                out << m.content << "<end_of_turn>\n";
            }
            out << "<start_of_turn>model\n";
            break;
        }
        case BuiltinTemplate::Raw: {
            if (!system_prompt.empty()) out << system_prompt << "\n\n";
            for (const auto& m : history) {
                out << m.role << ": " << m.content << "\n";
            }
            out << "assistant: ";
            break;
        }
    }
    return out.str();
}

namespace {

class Sha256 {
public:
    Sha256() { reset(); }

    void reset() {
        h_ = {
            0x6a09e667u, 0xbb67ae85u, 0x3c6ef372u, 0xa54ff53au,
            0x510e527fu, 0x9b05688cu, 0x1f83d9abu, 0x5be0cd19u
        };
        total_bits_ = 0;
        buf_len_ = 0;
    }

    void update(const uint8_t* data, size_t len) {
        for (size_t i = 0; i < len; ++i) {
            buf_[buf_len_++] = data[i];
            if (buf_len_ == 64) {
                compress(buf_.data());
                total_bits_ += 512;
                buf_len_ = 0;
            }
        }
    }

    std::string final_hex() {
        total_bits_ += static_cast<uint64_t>(buf_len_) * 8ULL;
        buf_[buf_len_++] = 0x80;
        if (buf_len_ > 56) {
            while (buf_len_ < 64) buf_[buf_len_++] = 0;
            compress(buf_.data());
            buf_len_ = 0;
        }
        while (buf_len_ < 56) buf_[buf_len_++] = 0;
        for (int i = 7; i >= 0; --i) {
            buf_[buf_len_++] = static_cast<uint8_t>((total_bits_ >> (i * 8)) & 0xffu);
        }
        compress(buf_.data());

        static const char* hex = "0123456789abcdef";
        std::string out(64, '0');
        for (int i = 0; i < 8; ++i) {
            for (int j = 0; j < 8; ++j) {
                out[i * 8 + j] = hex[(h_[i] >> ((7 - j) * 4)) & 0xfu];
            }
        }
        return out;
    }

private:
    static inline uint32_t rotr(uint32_t x, uint32_t n) { return (x >> n) | (x << (32u - n)); }

    void compress(const uint8_t* block) {
        static constexpr uint32_t K[64] = {
            0x428a2f98u,0x71374491u,0xb5c0fbcfu,0xe9b5dba5u,0x3956c25bu,0x59f111f1u,0x923f82a4u,0xab1c5ed5u,
            0xd807aa98u,0x12835b01u,0x243185beu,0x550c7dc3u,0x72be5d74u,0x80deb1feu,0x9bdc06a7u,0xc19bf174u,
            0xe49b69c1u,0xefbe4786u,0x0fc19dc6u,0x240ca1ccu,0x2de92c6fu,0x4a7484aau,0x5cb0a9dcu,0x76f988dau,
            0x983e5152u,0xa831c66du,0xb00327c8u,0xbf597fc7u,0xc6e00bf3u,0xd5a79147u,0x06ca6351u,0x14292967u,
            0x27b70a85u,0x2e1b2138u,0x4d2c6dfcu,0x53380d13u,0x650a7354u,0x766a0abbu,0x81c2c92eu,0x92722c85u,
            0xa2bfe8a1u,0xa81a664bu,0xc24b8b70u,0xc76c51a3u,0xd192e819u,0xd6990624u,0xf40e3585u,0x106aa070u,
            0x19a4c116u,0x1e376c08u,0x2748774cu,0x34b0bcb5u,0x391c0cb3u,0x4ed8aa4au,0x5b9cca4fu,0x682e6ff3u,
            0x748f82eeu,0x78a5636fu,0x84c87814u,0x8cc70208u,0x90befffau,0xa4506cebu,0xbef9a3f7u,0xc67178f2u
        };
        uint32_t w[64];
        for (int i = 0; i < 16; ++i) {
            w[i] = (uint32_t(block[i*4]) << 24) | (uint32_t(block[i*4+1]) << 16) |
                   (uint32_t(block[i*4+2]) << 8) | uint32_t(block[i*4+3]);
        }
        for (int i = 16; i < 64; ++i) {
            uint32_t s0 = rotr(w[i-15], 7) ^ rotr(w[i-15], 18) ^ (w[i-15] >> 3);
            uint32_t s1 = rotr(w[i-2], 17) ^ rotr(w[i-2], 19) ^ (w[i-2] >> 10);
            w[i] = w[i-16] + s0 + w[i-7] + s1;
        }
        uint32_t a=h_[0], b=h_[1], c=h_[2], d=h_[3], e=h_[4], f=h_[5], g=h_[6], h=h_[7];
        for (int i = 0; i < 64; ++i) {
            uint32_t S1 = rotr(e, 6) ^ rotr(e, 11) ^ rotr(e, 25);
            uint32_t ch = (e & f) ^ ((~e) & g);
            uint32_t temp1 = h + S1 + ch + K[i] + w[i];
            uint32_t S0 = rotr(a, 2) ^ rotr(a, 13) ^ rotr(a, 22);
            uint32_t maj = (a & b) ^ (a & c) ^ (b & c);
            uint32_t temp2 = S0 + maj;
            h = g; g = f; f = e; e = d + temp1;
            d = c; c = b; b = a; a = temp1 + temp2;
        }
        h_[0]+=a; h_[1]+=b; h_[2]+=c; h_[3]+=d; h_[4]+=e; h_[5]+=f; h_[6]+=g; h_[7]+=h;
    }

    std::array<uint32_t, 8>  h_{};
    std::array<uint8_t, 64>  buf_{};
    size_t                   buf_len_ = 0;
    uint64_t                 total_bits_ = 0;
};

enum GgufType : uint32_t {
    GGUF_TYPE_UINT8   = 0,
    GGUF_TYPE_INT8    = 1,
    GGUF_TYPE_UINT16  = 2,
    GGUF_TYPE_INT16   = 3,
    GGUF_TYPE_UINT32  = 4,
    GGUF_TYPE_INT32   = 5,
    GGUF_TYPE_FLOAT32 = 6,
    GGUF_TYPE_BOOL    = 7,
    GGUF_TYPE_STRING  = 8,
    GGUF_TYPE_ARRAY   = 9,
    GGUF_TYPE_UINT64  = 10,
    GGUF_TYPE_INT64   = 11,
    GGUF_TYPE_FLOAT64 = 12,
};

template <typename T>
bool read_pod(std::ifstream& f, T& out) {
    return static_cast<bool>(f.read(reinterpret_cast<char*>(&out), sizeof(T)));
}

bool read_gguf_string(std::ifstream& f, std::string& out, uint64_t max_len = 8ULL * 1024ULL * 1024ULL) {
    uint64_t len = 0;
    if (!read_pod(f, len)) return false;
    if (len > max_len) return false;
    out.resize(static_cast<size_t>(len));
    if (len > 0 && !f.read(out.data(), static_cast<std::streamsize>(len))) return false;
    return true;
}

bool skip_gguf_value(std::ifstream& f, uint32_t vtype, int depth = 0) {
    if (depth > 8) return false;
    switch (vtype) {
        case GGUF_TYPE_UINT8:
        case GGUF_TYPE_INT8:
        case GGUF_TYPE_BOOL:    f.seekg(1, std::ios::cur); return static_cast<bool>(f);
        case GGUF_TYPE_UINT16:
        case GGUF_TYPE_INT16:   f.seekg(2, std::ios::cur); return static_cast<bool>(f);
        case GGUF_TYPE_UINT32:
        case GGUF_TYPE_INT32:
        case GGUF_TYPE_FLOAT32: f.seekg(4, std::ios::cur); return static_cast<bool>(f);
        case GGUF_TYPE_UINT64:
        case GGUF_TYPE_INT64:
        case GGUF_TYPE_FLOAT64: f.seekg(8, std::ios::cur); return static_cast<bool>(f);
        case GGUF_TYPE_STRING: {
            uint64_t len = 0;
            if (!read_pod(f, len) || len > 64ULL * 1024ULL * 1024ULL) return false;
            f.seekg(static_cast<std::streamoff>(len), std::ios::cur);
            return static_cast<bool>(f);
        }
        case GGUF_TYPE_ARRAY: {
            uint32_t elem_type = 0;
            uint64_t count = 0;
            if (!read_pod(f, elem_type) || !read_pod(f, count)) return false;
            if (count > 5000000ULL) return false;
            size_t fixed = 0;
            if (elem_type == GGUF_TYPE_UINT8 || elem_type == GGUF_TYPE_INT8 || elem_type == GGUF_TYPE_BOOL) fixed = 1;
            else if (elem_type == GGUF_TYPE_UINT16 || elem_type == GGUF_TYPE_INT16) fixed = 2;
            else if (elem_type == GGUF_TYPE_UINT32 || elem_type == GGUF_TYPE_INT32 || elem_type == GGUF_TYPE_FLOAT32) fixed = 4;
            else if (elem_type == GGUF_TYPE_UINT64 || elem_type == GGUF_TYPE_INT64 || elem_type == GGUF_TYPE_FLOAT64) fixed = 8;
            if (fixed > 0) {
                f.seekg(static_cast<std::streamoff>(count * fixed), std::ios::cur);
                return static_cast<bool>(f);
            }
            for (uint64_t i = 0; i < count; ++i) {
                if (!skip_gguf_value(f, elem_type, depth + 1)) return false;
            }
            return true;
        }
        default:
            return false;
    }
}

struct GgmlTypeInfo { uint64_t block_size; uint64_t type_size; };
GgmlTypeInfo ggml_type_info(uint32_t t) {
    switch (t) {
        case 0:  return {1, 4};       // F32
        case 1:  return {1, 2};       // F16
        case 2:  return {32, 18};     // Q4_0
        case 3:  return {32, 20};     // Q4_1
        case 6:  return {32, 22};     // Q5_0
        case 7:  return {32, 24};     // Q5_1
        case 8:  return {32, 34};     // Q8_0
        case 9:  return {32, 36};     // Q8_1
        case 10: return {256, 84};    // Q2_K
        case 11: return {256, 110};   // Q3_K
        case 12: return {256, 144};   // Q4_K
        case 13: return {256, 176};   // Q5_K
        case 14: return {256, 210};   // Q6_K
        case 15: return {256, 292};   // Q8_K
        case 16: return {256, 54};    // IQ2_XXS
        case 17: return {256, 66};    // IQ2_XS
        case 18: return {256, 102};   // IQ3_XXS
        case 19: return {256, 50};    // IQ1_S
        case 20: return {32, 18};     // IQ4_NL
        case 21: return {256, 110};   // IQ3_S
        case 22: return {256, 82};    // IQ2_S
        case 23: return {256, 136};   // IQ4_XS
        case 24: return {1, 1};       // I8
        case 25: return {1, 2};       // I16
        case 26: return {1, 4};       // I32
        case 27: return {1, 8};       // I64
        case 28: return {1, 8};       // F64
        case 29: return {256, 56};    // IQ1_M
        case 30: return {1, 2};       // BF16
        default: return {0, 0};
    }
}

uint64_t align_up(uint64_t v, uint64_t alignment) {
    if (alignment <= 1) return v;
    return ((v + alignment - 1) / alignment) * alignment;
}

} // namespace

std::string GgufInspector::sha256_bytes(const uint8_t* data, size_t len) {
    Sha256 s;
    s.update(data, len);
    return s.final_hex();
}

std::string GgufInspector::sha256_file(const std::string& path, std::string* err_out) {
    std::ifstream f(path, std::ios::binary);
    if (!f) {
        if (err_out) *err_out = "Unable to open file for SHA-256";
        return {};
    }
    Sha256 s;
    std::vector<uint8_t> buf(1024 * 1024);
    while (f) {
        f.read(reinterpret_cast<char*>(buf.data()), static_cast<std::streamsize>(buf.size()));
        std::streamsize got = f.gcount();
        if (got > 0) s.update(buf.data(), static_cast<size_t>(got));
    }
    return s.final_hex();
}

GgufInspection GgufInspector::inspect_file(const std::string& path, bool compute_sha256) {
    GgufInspection res;
    res.file_path = path;

    std::error_code ec;
    res.file_size_bytes = std::filesystem::file_size(path, ec);
    if (ec) {
        res.error = "File not found or unreadable";
        return res;
    }

    std::ifstream f(path, std::ios::binary);
    if (!f) {
        res.error = "Failed to open file";
        return res;
    }

    char magic[4] = {};
    if (!f.read(magic, 4) || std::memcmp(magic, "GGUF", 4) != 0) {
        res.error = "Invalid GGUF magic header";
        return res;
    }

    if (!read_pod(f, res.gguf_version) ||
        !read_pod(f, res.tensor_count) ||
        !read_pod(f, res.metadata_kv_count)) {
        res.error = "Truncated GGUF header";
        return res;
    }

    if (res.gguf_version < 2 || res.gguf_version > 3) {
        res.error = "Unsupported GGUF version: " + std::to_string(res.gguf_version);
        return res;
    }

    for (uint64_t i = 0; i < res.metadata_kv_count; ++i) {
        std::string key;
        uint32_t vtype = 0;
        if (!read_gguf_string(f, key, 4096) || !read_pod(f, vtype)) {
            res.error = "Corrupt GGUF metadata entry";
            return res;
        }

        if (key == "general.architecture" && vtype == GGUF_TYPE_STRING) {
            if (!read_gguf_string(f, res.architecture, 256)) { res.error = "Bad architecture string"; return res; }
        } else if (key == "general.name" && vtype == GGUF_TYPE_STRING) {
            if (!read_gguf_string(f, res.model_name, 512)) { res.error = "Bad model name"; return res; }
        } else if (key == "general.alignment" && vtype == GGUF_TYPE_UINT32) {
            uint32_t a = 32;
            if (!read_pod(f, a)) { res.error = "Bad alignment"; return res; }
            if (a > 0) res.alignment = a;
        } else if (key == "tokenizer.chat_template" && vtype == GGUF_TYPE_STRING) {
            if (!read_gguf_string(f, res.embedded_template, 256 * 1024)) { res.error = "Bad chat_template"; return res; }
            res.has_embedded_template = !res.embedded_template.empty();
        } else if (key.size() > 15 && key.rfind(".context_length") == key.size() - 15 && vtype == GGUF_TYPE_UINT32) {
            read_pod(f, res.context_length);
        } else {
            if (!skip_gguf_value(f, vtype)) {
                res.error = "Failed to skip metadata value for key: " + key;
                return res;
            }
        }
    }

    bool all_types_known = true;
    uint64_t max_tensor_end = 0;
    for (uint64_t t = 0; t < res.tensor_count; ++t) {
        std::string tname;
        uint32_t n_dims = 0;
        if (!read_gguf_string(f, tname, 1024) || !read_pod(f, n_dims) || n_dims > 8) {
            res.error = "Corrupt tensor descriptor";
            return res;
        }
        uint64_t n_elems = 1;
        for (uint32_t d = 0; d < n_dims; ++d) {
            uint64_t dim = 0;
            if (!read_pod(f, dim)) { res.error = "Truncated tensor dims"; return res; }
            n_elems *= dim;
        }
        uint32_t ggml_type = 0;
        uint64_t offset = 0;
        if (!read_pod(f, ggml_type) || !read_pod(f, offset)) {
            res.error = "Truncated tensor type/offset";
            return res;
        }
        auto info = ggml_type_info(ggml_type);
        if (info.block_size == 0) {
            all_types_known = false;
        } else {
            uint64_t n_blocks = (n_elems + info.block_size - 1) / info.block_size;
            uint64_t byte_len = n_blocks * info.type_size;
            uint64_t end_off  = align_up(offset + byte_len, res.alignment);
            if (end_off > max_tensor_end) max_tensor_end = end_off;
        }
    }

    uint64_t header_end = static_cast<uint64_t>(f.tellg());
    uint64_t data_start = align_up(header_end, res.alignment);
    res.expected_data_end = data_start + max_tensor_end;

    if (all_types_known && res.file_size_bytes > res.expected_data_end) {
        res.trailing_bytes = res.file_size_bytes - res.expected_data_end;
        if (res.trailing_bytes > res.alignment) {
            res.has_trailing_data = true;
        }
    }

    res.valid_gguf = true;

    if (compute_sha256) {
        res.sha256_hex = sha256_file(path);
    }
    return res;
}

bool GgufInspector::run_self_test(std::string& report) {
    const char* msg = "abc";
    const std::string got = sha256_bytes(reinterpret_cast<const uint8_t*>(msg), 3);
    const std::string want = "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad";
    if (got != want) {
        report = "SHA-256 self-test FAILED: got " + got;
        return false;
    }

    auto tmp_dir = std::filesystem::temp_directory_path();
    auto clean_path  = (tmp_dir / "skyai_selftest_clean.gguf").string();
    auto poison_path = (tmp_dir / "skyai_selftest_poison.gguf").string();

    auto write_test_gguf = [](const std::string& p, size_t extra_trailing_bytes) {
        std::ofstream f(p, std::ios::binary | std::ios::trunc);
        f.write("GGUF", 4);
        uint32_t ver = 3; f.write(reinterpret_cast<char*>(&ver), 4);
        uint64_t tc = 1, kvc = 1;
        f.write(reinterpret_cast<char*>(&tc), 8);
        f.write(reinterpret_cast<char*>(&kvc), 8);

        std::string k = "tokenizer.chat_template";
        uint64_t kl = k.size(); f.write(reinterpret_cast<char*>(&kl), 8); f.write(k.data(), kl);
        uint32_t vt = GGUF_TYPE_STRING; f.write(reinterpret_cast<char*>(&vt), 4);
        std::string v = "EMBEDDED_TEST";
        uint64_t vl = v.size(); f.write(reinterpret_cast<char*>(&vl), 8); f.write(v.data(), vl);

        std::string tn = "w0";
        uint64_t tnl = tn.size(); f.write(reinterpret_cast<char*>(&tnl), 8); f.write(tn.data(), tnl);
        uint32_t nd = 1; f.write(reinterpret_cast<char*>(&nd), 4);
        uint64_t dim0 = 8; f.write(reinterpret_cast<char*>(&dim0), 8);
        uint32_t gtype = 0; f.write(reinterpret_cast<char*>(&gtype), 4);
        uint64_t off = 0; f.write(reinterpret_cast<char*>(&off), 8);

        uint64_t pos = static_cast<uint64_t>(f.tellp());
        uint64_t pad = align_up(pos, 32) - pos;
        std::vector<char> zeros(pad + 32 + extra_trailing_bytes, 0);
        f.write(zeros.data(), static_cast<std::streamsize>(zeros.size()));
    };

    write_test_gguf(clean_path, 0);
    write_test_gguf(poison_path, 4096);

    auto r_clean  = inspect_file(clean_path, true);
    auto r_poison = inspect_file(poison_path, false);

    std::error_code ec;
    std::filesystem::remove(clean_path, ec);
    std::filesystem::remove(poison_path, ec);

    if (!r_clean.valid_gguf || r_clean.has_trailing_data || !r_clean.has_embedded_template) {
        report = "Clean GGUF check FAILED: " + r_clean.error;
        return false;
    }
    if (!r_poison.valid_gguf || !r_poison.has_trailing_data || r_poison.trailing_bytes != 4096) {
        report = "Trailing-payload GGUF check FAILED (expected 4096 trailing bytes)";
        return false;
    }

    report = "SHA-256 OK, clean GGUF OK, trailing-payload detection (4096 B) OK, embedded-template isolation OK";
    return true;
}

} // namespace skyai
