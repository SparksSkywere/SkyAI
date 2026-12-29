#include "workspace/project_store.hpp"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <cctype>
#include <filesystem>
#include <fstream>
#include <map>
#include <set>
#include <sstream>

#ifdef _WIN32
#include <windows.h>
#endif

namespace fs = std::filesystem;
using json = nlohmann::json;

namespace skyai {

namespace {

bool read_file_str(const fs::path& p, std::string& out) {
    std::ifstream f(p, std::ios::binary);
    if (!f) return false;
    std::ostringstream ss;
    ss << f.rdbuf();
    out = ss.str();
    return true;
}

bool write_file_atomic(const fs::path& p, const std::string& content, std::string* err) {
    std::error_code ec;
    fs::create_directories(p.parent_path(), ec);
    fs::path tmp = p;
    tmp += ".tmp";

    {
        std::ofstream f(tmp, std::ios::binary | std::ios::trunc);
        if (!f) {
            if (err) *err = "Failed to open temp file for writing: " + tmp.string();
            return false;
        }
        f.write(content.data(), static_cast<std::streamsize>(content.size()));
        f.flush();
        if (!f.good()) {
            if (err) *err = "Failed while writing: " + tmp.string();
            return false;
        }
    }

#ifdef _WIN32
    if (!MoveFileExW(tmp.c_str(), p.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
        DWORD dw = GetLastError();
        fs::remove(tmp, ec);
        if (err) *err = "MoveFileExW failed for " + p.string() + " (err " + std::to_string(dw) + ")";
        return false;
    }
#else
    fs::rename(tmp, p, ec);
    if (ec) {
        fs::remove(tmp, ec);
        if (err) *err = "rename failed: " + ec.message();
        return false;
    }
#endif
    return true;
}

std::string to_lower_ascii(std::string s) {
    for (char& c : s) {
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    }
    return s;
}

std::string trim_ws(const std::string& s) {
    size_t a = 0;
    while (a < s.size() && std::isspace(static_cast<unsigned char>(s[a]))) ++a;
    size_t b = s.size();
    while (b > a && std::isspace(static_cast<unsigned char>(s[b - 1]))) --b;
    return s.substr(a, b - a);
}

bool is_skipped_dir(const std::string& name) {
    static const std::set<std::string> kSkipDirs = {
        ".git", ".svn", ".hg", ".vs", ".vscode", ".idea", ".cache", ".next",
        "build", "out", "dist", "target", "bin", "obj", "node_modules",
        ".venv", "venv", "__pycache__", "_deps", "coverage", "third_party"
    };
    return kSkipDirs.count(to_lower_ascii(name)) > 0;
}

bool is_binary_ext(const std::string& ext_lower) {
    static const std::set<std::string> kBinExts = {
        ".gguf", ".exe", ".dll", ".obj", ".lib", ".pdb", ".so", ".a", ".dylib",
        ".png", ".jpg", ".jpeg", ".gif", ".webp", ".bmp", ".ico", ".tga", ".psd",
        ".zip", ".7z", ".tar", ".gz", ".bz2", ".xz", ".rar",
        ".pdf", ".mp4", ".mov", ".avi", ".mp3", ".wav", ".ogg", ".flac",
        ".ttf", ".otf", ".woff", ".woff2", ".pyc", ".pyo", ".class", ".wasm",
        ".bin", ".dat", ".sqlite", ".db", ".safetensors", ".pt", ".pth", ".onnx"
    };
    return kBinExts.count(ext_lower) > 0;
}

bool is_manifest_file(const std::string& filename_lower) {
    static const std::set<std::string> kManifests = {
        "cmakelists.txt", "package.json", "cargo.toml", "pyproject.toml",
        "makefile", "setup.py", "go.mod", "readme.md", "meson.build",
        "build.gradle", "pom.xml", "composer.json", "gemfile"
    };
    if (kManifests.count(filename_lower) > 0) return true;
    if (filename_lower.size() > 4 && filename_lower.substr(filename_lower.size() - 4) == ".sln") return true;
    if (filename_lower.size() > 7 && filename_lower.substr(filename_lower.size() - 7) == ".csproj") return true;
    return false;
}

bool is_symbol_source_ext(const std::string& ext_lower) {
    static const std::set<std::string> kSrcExts = {
        ".hpp", ".h", ".hh", ".cpp", ".cc", ".cxx", ".c",
        ".py", ".ts", ".tsx", ".js", ".jsx", ".rs", ".go", ".cs", ".java"
    };
    return kSrcExts.count(ext_lower) > 0;
}

bool starts_with(const std::string& s, const char* prefix) {
    size_t n = std::char_traits<char>::length(prefix);
    return s.size() >= n && s.compare(0, n, prefix) == 0;
}

// Fast, zero-backtracking symbol extractor for key source files
std::vector<std::string> extract_symbols_from_file(const fs::path& p, size_t max_symbols = 10) {
    std::vector<std::string> out;
    std::ifstream f(p, std::ios::binary);
    if (!f) return out;

    std::string line;
    size_t lines_read = 0;
    while (std::getline(f, line) && lines_read < 500 && out.size() < max_symbols) {
        ++lines_read;
        std::string t = trim_ws(line);
        if (t.empty() || t.size() > 140) continue;
        if (starts_with(t, "//") || starts_with(t, "#") || starts_with(t, "*") || starts_with(t, "/*")) {
            continue;
        }

        bool match =
            starts_with(t, "class ") ||
            starts_with(t, "struct ") ||
            starts_with(t, "namespace ") ||
            starts_with(t, "enum class ") ||
            starts_with(t, "def ") ||
            starts_with(t, "async def ") ||
            starts_with(t, "fn ") ||
            starts_with(t, "pub fn ") ||
            starts_with(t, "pub struct ") ||
            starts_with(t, "func ") ||
            starts_with(t, "export function ") ||
            starts_with(t, "export async function ") ||
            starts_with(t, "export class ") ||
            starts_with(t, "export interface ") ||
            starts_with(t, "interface ");

        if (!match) continue;
        // Skip forward declarations like "class Foo;"
        if (t.back() == ';') continue;

        // Clean trailing '{' or ':'
        while (!t.empty() && (t.back() == '{' || t.back() == ':' || t.back() == ' ')) {
            t.pop_back();
        }
        if (t.size() > 96) t = t.substr(0, 96) + "...";
        if (!t.empty()) out.push_back(t);
    }
    return out;
}

std::string extract_existing_learned_notes(const std::string& old_md) {
    if (old_md.empty()) return {};
    const std::string marker = "## Learned Notes";
    size_t pos = old_md.find(marker);
    if (pos == std::string::npos) return {};
    size_t body_start = old_md.find('\n', pos);
    if (body_start == std::string::npos) return {};
    std::string tail = old_md.substr(body_start + 1);
    return trim_ws(tail);
}

void build_tree_lines(const fs::path& dir,
                      int depth,
                      int max_depth,
                      std::vector<std::string>& lines,
                      size_t max_lines) {
    if (depth > max_depth || lines.size() >= max_lines) return;
    std::error_code ec;
    std::vector<fs::directory_entry> entries;
    for (const auto& entry : fs::directory_iterator(dir, ec)) {
        std::string name = entry.path().filename().string();
        if (entry.is_directory(ec) && is_skipped_dir(name)) continue;
        entries.push_back(entry);
    }
    std::sort(entries.begin(), entries.end(), [](const fs::directory_entry& a, const fs::directory_entry& b) {
        std::error_code e1, e2;
        bool da = a.is_directory(e1);
        bool db = b.is_directory(e2);
        if (da != db) return da > db;
        return a.path().filename().string() < b.path().filename().string();
    });

    std::string indent(static_cast<size_t>(depth) * 2, ' ');
    for (const auto& entry : entries) {
        if (lines.size() >= max_lines) {
            lines.push_back(indent + "... (truncated)");
            return;
        }
        std::string name = entry.path().filename().string();
        bool is_dir = entry.is_directory(ec);
        if (is_dir) {
            lines.push_back(indent + name + "/");
            if (depth < max_depth) {
                build_tree_lines(entry.path(), depth + 1, max_depth, lines, max_lines);
            }
        } else {
            lines.push_back(indent + name);
        }
    }
}

} // namespace

ProjectStore::ProjectStore(const std::string& workspace_root)
    : workspace_root_(workspace_root) {}

void ProjectStore::ensure_directories() {
    std::error_code ec;
    fs::create_directories(fs::path(workspace_root_) / "projects", ec);
}

std::vector<ProjectProfile> ProjectStore::list_projects() const {
    std::vector<ProjectProfile> out;
    fs::path dir = fs::path(workspace_root_) / "projects";
    std::error_code ec;
    if (!fs::exists(dir, ec)) return out;

    for (const auto& entry : fs::directory_iterator(dir, ec)) {
        if (!entry.is_directory(ec)) continue;
        ProjectProfile p;
        if (load_project(entry.path().filename().string(), p)) {
            out.push_back(std::move(p));
        }
    }
    std::sort(out.begin(), out.end(), [](const ProjectProfile& a, const ProjectProfile& b) {
        return a.updated_at > b.updated_at;
    });
    return out;
}

bool ProjectStore::load_project(const std::string& project_id, ProjectProfile& out) const {
    if (project_id.empty()) return false;
    fs::path p = fs::path(workspace_root_) / "projects" / project_id / "project.json";
    std::string raw;
    if (!read_file_str(p, raw)) return false;
    try {
        json j = json::parse(raw);
        out = ProjectProfile{};
        out.id              = j.value("id", project_id);
        out.name            = j.value("name", project_id);
        out.root_path       = j.value("root_path", std::string{});
        out.description     = j.value("description", std::string{});
        out.last_learned_at = j.value("last_learned_at", std::string{});
        out.file_count      = j.value("file_count", static_cast<size_t>(0));
        out.created_at      = j.value("created_at", std::string{});
        out.updated_at      = j.value("updated_at", std::string{});
        return true;
    } catch (...) {
        return false;
    }
}

bool ProjectStore::save_project(ProjectProfile& proj, std::string* err) {
    if (proj.id.empty()) {
        proj.id = BotStore::slugify(proj.name);
        if (proj.id.empty()) proj.id = BotStore::make_unique_id("proj");
    } else {
        proj.id = BotStore::slugify(proj.id);
    }
    std::string now = BotStore::now_iso8601_utc();
    if (proj.created_at.empty()) proj.created_at = now;
    proj.updated_at = now;

    fs::path pdir = fs::path(workspace_root_) / "projects" / proj.id;
    std::error_code ec;
    fs::create_directories(pdir / "checkpoints", ec);

    json j;
    j["id"]              = proj.id;
    j["name"]            = proj.name;
    j["root_path"]       = proj.root_path;
    j["description"]     = proj.description;
    j["last_learned_at"] = proj.last_learned_at;
    j["file_count"]      = proj.file_count;
    j["created_at"]      = proj.created_at;
    j["updated_at"]      = proj.updated_at;

    return write_file_atomic(pdir / "project.json", j.dump(2) + "\n", err);
}

bool ProjectStore::delete_project(const std::string& project_id, std::string* err) {
    if (project_id.empty()) return false;
    std::error_code ec;
    fs::remove_all(fs::path(workspace_root_) / "projects" / project_id, ec);
    if (ec) {
        if (err) *err = ec.message();
        return false;
    }
    return true;
}

std::string ProjectStore::load_knowledge(const std::string& project_id) const {
    if (project_id.empty()) return {};
    std::string out;
    read_file_str(fs::path(workspace_root_) / "projects" / project_id / "knowledge.md", out);
    return out;
}

bool ProjectStore::save_knowledge(const std::string& project_id, const std::string& markdown, std::string* err) {
    if (project_id.empty()) {
        if (err) *err = "project_id is empty.";
        return false;
    }
    return write_file_atomic(fs::path(workspace_root_) / "projects" / project_id / "knowledge.md", markdown, err);
}

std::string ProjectStore::knowledge_excerpt(const std::string& project_id, size_t max_chars) const {
    std::string md = load_knowledge(project_id);
    if (md.empty() || md.size() <= max_chars) return md;

    // Preserve ## Learned Notes even when truncating the middle so bot discoveries never vanish
    std::string notes = extract_existing_learned_notes(md);
    if (!notes.empty()) {
        std::string notes_block = "\n\n## Learned Notes\n" + notes;
        if (notes_block.size() < max_chars / 2) {
            size_t head_cap = max_chars - notes_block.size() - 32;
            return md.substr(0, head_cap) + "\n... (map truncated)" + notes_block;
        }
    }
    return md.substr(0, max_chars) + "\n... (truncated)";
}

bool ProjectStore::learn_workspace(const std::string& project_id, std::string& out_knowledge, std::string* err) {
    ProjectProfile proj;
    if (!load_project(project_id, proj)) {
        if (err) *err = "Project '" + project_id + "' not found.";
        return false;
    }
    if (proj.root_path.empty()) {
        if (err) *err = "Project root_path is empty.";
        return false;
    }

    std::error_code ec;
    fs::path root(proj.root_path);
    if (!fs::exists(root, ec) || !fs::is_directory(root, ec)) {
        if (err) *err = "Project folder does not exist: " + proj.root_path;
        return false;
    }

    // Preserve existing ## Learned Notes across re-learns
    std::string prior_notes = extract_existing_learned_notes(load_knowledge(project_id));

    constexpr size_t kMaxFilesScan = 1500;
    size_t scanned_files = 0;
    bool   hit_file_cap  = false;
    std::map<std::string, size_t> ext_counts;
    std::vector<std::string> manifests;
    std::vector<fs::path>    symbol_candidates;

    fs::recursive_directory_iterator it(root, fs::directory_options::skip_permission_denied, ec);
    fs::recursive_directory_iterator end;
    while (!ec && it != end) {
        const fs::path p = it->path();
        if (it->is_directory(ec)) {
            if (is_skipped_dir(p.filename().string())) {
                it.disable_recursion_pending();
            }
            it.increment(ec);
            continue;
        }
        if (it->is_regular_file(ec)) {
            ++scanned_files;
            std::string fname_low = to_lower_ascii(p.filename().string());
            std::string ext_low   = to_lower_ascii(p.extension().string());
            std::string rel       = fs::relative(p, root, ec).generic_string();

            if (!ext_low.empty()) {
                ext_counts[ext_low]++;
            } else {
                ext_counts["(no-ext)"]++;
            }

            if (is_manifest_file(fname_low)) {
                manifests.push_back(rel);
            }

            if (!is_binary_ext(ext_low) && is_symbol_source_ext(ext_low) && symbol_candidates.size() < 60) {
                auto fsz = it->file_size(ec);
                if (!ec && fsz > 0 && fsz <= 256 * 1024) {
                    symbol_candidates.push_back(p);
                }
            }

            if (scanned_files >= kMaxFilesScan) {
                hit_file_cap = true;
                break;
            }
        }
        it.increment(ec);
    }

    // Sort extension counts descending
    std::vector<std::pair<std::string, size_t>> sorted_exts(ext_counts.begin(), ext_counts.end());
    std::sort(sorted_exts.begin(), sorted_exts.end(), [](const auto& a, const auto& b) {
        return a.second > b.second;
    });
    std::sort(manifests.begin(), manifests.end());

    // Build compact directory map (depth <= 3, max 90 lines)
    std::vector<std::string> tree_lines;
    build_tree_lines(root, 0, 2, tree_lines, 90);

    // Extract key symbols (capped at 80 total symbol lines for small-model token efficiency)
    std::ostringstream sym_ss;
    size_t total_syms = 0;
    for (const auto& sp : symbol_candidates) {
        if (total_syms >= 80) break;
        auto syms = extract_symbols_from_file(sp, 8);
        if (syms.empty()) continue;
        std::string rel = fs::relative(sp, root, ec).generic_string();
        sym_ss << "- `" << rel << "`: ";
        for (size_t i = 0; i < syms.size(); ++i) {
            if (i > 0) sym_ss << " | ";
            sym_ss << syms[i];
            ++total_syms;
            if (total_syms >= 80) break;
        }
        sym_ss << "\n";
    }

    std::string now = BotStore::now_iso8601_utc();
    std::ostringstream md;
    md << "# Project Knowledge: " << proj.name << "\n\n";
    md << "## Overview\n";
    md << "- **Root:** `" << proj.root_path << "`\n";
    if (!proj.description.empty()) {
        md << "- **Description:** " << proj.description << "\n";
    }
    md << "- **Scanned:** " << now << " (" << scanned_files << (hit_file_cap ? "+ files, capped)" : " files)") << "\n";
    if (!sorted_exts.empty()) {
        md << "- **Top File Types:** ";
        size_t show = std::min<size_t>(sorted_exts.size(), 8);
        for (size_t i = 0; i < show; ++i) {
            if (i > 0) md << ", ";
            md << sorted_exts[i].first << " (" << sorted_exts[i].second << ")";
        }
        md << "\n";
    }
    if (!manifests.empty()) {
        md << "- **Manifests / Build Files:** ";
        size_t show = std::min<size_t>(manifests.size(), 10);
        for (size_t i = 0; i < show; ++i) {
            if (i > 0) md << ", ";
            md << "`" << manifests[i] << "`";
        }
        md << "\n";
    }

    md << "\n## Directory Map\n```\n";
    for (const auto& tl : tree_lines) {
        md << tl << "\n";
    }
    md << "```\n";

    md << "\n## Key Files & Symbols\n";
    std::string sym_str = sym_ss.str();
    if (sym_str.empty()) {
        md << "(No source symbols extracted.)\n";
    } else {
        md << sym_str;
    }

    md << "\n## Learned Notes\n";
    if (!prior_notes.empty()) {
        md << prior_notes << "\n";
    } else {
        md << "<!-- Persistent notes saved by you or bots survive re-learns. -->\n";
    }

    out_knowledge = md.str();
    if (!save_knowledge(project_id, out_knowledge, err)) {
        return false;
    }

    proj.last_learned_at = now;
    proj.file_count      = scanned_files;
    return save_project(proj, err);
}

bool ProjectStore::append_project_note(const std::string& project_id, const std::string& note, std::string* err) {
    std::string clean = trim_ws(note);
    if (clean.empty()) {
        if (err) *err = "Note cannot be empty.";
        return false;
    }
    std::string md = load_knowledge(project_id);
    if (md.empty()) {
        md = "# Project Knowledge\n\n## Learned Notes\n";
    } else if (md.find("## Learned Notes") == std::string::npos) {
        md += "\n\n## Learned Notes\n";
    }
    if (!md.empty() && md.back() != '\n') md += "\n";
    md += "- [" + BotStore::now_iso8601_utc() + "] " + clean + "\n";
    return save_knowledge(project_id, md, err);
}

std::vector<ProjectCheckpoint> ProjectStore::list_checkpoints(const std::string& project_id) const {
    std::vector<ProjectCheckpoint> out;
    fs::path dir = fs::path(workspace_root_) / "projects" / project_id / "checkpoints";
    std::error_code ec;
    if (!fs::exists(dir, ec)) return out;

    for (const auto& entry : fs::directory_iterator(dir, ec)) {
        if (!entry.is_regular_file(ec) || entry.path().extension() != ".json") continue;
        ProjectCheckpoint cp;
        if (load_checkpoint(project_id, entry.path().stem().string(), cp)) {
            out.push_back(std::move(cp));
        }
    }
    std::sort(out.begin(), out.end(), [](const ProjectCheckpoint& a, const ProjectCheckpoint& b) {
        return a.timestamp > b.timestamp;
    });
    return out;
}

bool ProjectStore::save_checkpoint(const std::string& project_id, ProjectCheckpoint& cp, std::string* err) {
    if (project_id.empty()) {
        if (err) *err = "project_id is empty.";
        return false;
    }
    if (cp.id.empty()) cp.id = BotStore::make_unique_id("cp");
    if (cp.timestamp.empty()) cp.timestamp = BotStore::now_iso8601_utc();
    cp.message_count = cp.messages_snapshot.size();

    json msgs = json::array();
    for (const auto& m : cp.messages_snapshot) {
        msgs.push_back({
            {"role",        m.role},
            {"content",     m.content},
            {"timestamp",   m.timestamp},
            {"model_used",  m.model_used},
            {"tok_per_sec", m.tok_per_sec}
        });
    }

    json j;
    j["id"]                = cp.id;
    j["name"]              = cp.name;
    j["chat_id"]           = cp.chat_id;
    j["bot_id"]            = cp.bot_id;
    j["timestamp"]         = cp.timestamp;
    j["message_count"]     = cp.message_count;
    j["summary"]           = cp.summary;
    j["compacted_summary"] = cp.compacted_summary;
    j["compacted_up_to"]   = cp.compacted_up_to;
    j["messages_snapshot"] = std::move(msgs);

    fs::path p = fs::path(workspace_root_) / "projects" / project_id / "checkpoints" / (cp.id + ".json");
    return write_file_atomic(p, j.dump(2) + "\n", err);
}

bool ProjectStore::load_checkpoint(const std::string& project_id, const std::string& cp_id, ProjectCheckpoint& out) const {
    if (project_id.empty() || cp_id.empty()) return false;
    fs::path p = fs::path(workspace_root_) / "projects" / project_id / "checkpoints" / (cp_id + ".json");
    std::string raw;
    if (!read_file_str(p, raw)) return false;
    try {
        json j = json::parse(raw);
        out = ProjectCheckpoint{};
        out.id                = j.value("id", cp_id);
        out.name              = j.value("name", cp_id);
        out.chat_id           = j.value("chat_id", std::string{});
        out.bot_id            = j.value("bot_id", std::string{});
        out.timestamp         = j.value("timestamp", std::string{});
        out.message_count     = j.value("message_count", static_cast<size_t>(0));
        out.summary           = j.value("summary", std::string{});
        out.compacted_summary = j.value("compacted_summary", std::string{});
        out.compacted_up_to   = j.value("compacted_up_to", static_cast<size_t>(0));
        if (j.contains("messages_snapshot") && j["messages_snapshot"].is_array()) {
            for (const auto& m : j["messages_snapshot"]) {
                SavedMessage sm;
                sm.role        = m.value("role", std::string{"user"});
                sm.content     = m.value("content", std::string{});
                sm.timestamp   = m.value("timestamp", std::string{});
                sm.model_used  = m.value("model_used", std::string{});
                sm.tok_per_sec = m.value("tok_per_sec", 0.0);
                out.messages_snapshot.push_back(std::move(sm));
            }
        }
        return true;
    } catch (...) {
        return false;
    }
}

bool ProjectStore::delete_checkpoint(const std::string& project_id, const std::string& cp_id, std::string* err) {
    if (project_id.empty() || cp_id.empty()) return false;
    std::error_code ec;
    fs::remove(fs::path(workspace_root_) / "projects" / project_id / "checkpoints" / (cp_id + ".json"), ec);
    if (ec) {
        if (err) *err = ec.message();
        return false;
    }
    return true;
}

bool ProjectStore::run_self_test(std::string& report) {
    std::error_code ec;
    fs::path tmp_root = fs::temp_directory_path(ec) / ("skyai_ws_selftest_" + BotStore::make_unique_id("t"));
    fs::path sample_repo = tmp_root / "sample_repo";
    fs::create_directories(sample_repo / "src", ec);
    fs::create_directories(sample_repo / "build", ec);

    auto cleanup = [&]() {
        std::error_code ce;
        fs::remove_all(tmp_root, ce);
    };

    try {
        std::string err;
        write_file_atomic(sample_repo / "CMakeLists.txt", "cmake_minimum_required(VERSION 3.24)\nproject(Sample)\n", &err);
        write_file_atomic(sample_repo / "src" / "engine.hpp",
                          "#pragma once\nnamespace demo {\nclass DemoEngine {\npublic:\n  void run();\n};\nstruct DemoConfig { int x; };\n}\n", &err);
        write_file_atomic(sample_repo / "src" / "helper.py", "def compute_metrics(items):\n    return len(items)\n", &err);
        write_file_atomic(sample_repo / "build" / "ignored.cpp", "class ShouldBeSkipped {};\n", &err);

        ProjectStore store(tmp_root.string());
        store.ensure_directories();

        ProjectProfile proj;
        proj.name        = "Sample Repo";
        proj.root_path   = sample_repo.string();
        proj.description = "Self-test project";
        if (!store.save_project(proj, &err)) {
            report = "save_project failed: " + err;
            cleanup();
            return false;
        }

        // First learn
        std::string md1;
        if (!store.learn_workspace(proj.id, md1, &err)) {
            report = "learn_workspace #1 failed: " + err;
            cleanup();
            return false;
        }
        if (md1.find("CMakeLists.txt") == std::string::npos ||
            md1.find("class DemoEngine") == std::string::npos ||
            md1.find("def compute_metrics") == std::string::npos ||
            md1.find("ShouldBeSkipped") != std::string::npos) {
            report = "learn_workspace output missing expected manifest/symbols or failed to skip build/";
            cleanup();
            return false;
        }

        // Add a persistent note and re-learn -> verify note survives!
        if (!store.append_project_note(proj.id, "Keep VRAM under 7 GB on Turing.", &err)) {
            report = "append_project_note failed: " + err;
            cleanup();
            return false;
        }
        std::string md2;
        if (!store.learn_workspace(proj.id, md2, &err)) {
            report = "learn_workspace #2 failed: " + err;
            cleanup();
            return false;
        }
        if (md2.find("Keep VRAM under 7 GB on Turing.") == std::string::npos) {
            report = "Re-learn did not preserve ## Learned Notes";
            cleanup();
            return false;
        }

        // Checkpoint save & restore round-trip
        ProjectCheckpoint cp;
        cp.name    = "Before refactor";
        cp.chat_id = "chat-demo";
        cp.bot_id  = "bot-demo";
        cp.summary = "Engine verified clean";
        cp.messages_snapshot.push_back({"user", "Check DemoEngine", "2026-12-29T00:00:00Z", "", 0.0});
        cp.messages_snapshot.push_back({"assistant", "DemoEngine looks clean.", "2026-12-29T00:00:01Z", "qwen", 42.0});
        if (!store.save_checkpoint(proj.id, cp, &err)) {
            report = "save_checkpoint failed: " + err;
            cleanup();
            return false;
        }
        ProjectCheckpoint loaded;
        if (!store.load_checkpoint(proj.id, cp.id, loaded) ||
            loaded.name != "Before refactor" ||
            loaded.messages_snapshot.size() != 2) {
            report = "load_checkpoint round-trip mismatch";
            cleanup();
            return false;
        }

        report = "Native C++20 scanner OK (manifests + symbols + build/ skipped + Learned Notes preserved + checkpoint round-trip OK)";
        cleanup();
        return true;
    } catch (const std::exception& e) {
        report = std::string("Exception: ") + e.what();
        cleanup();
        return false;
    }
}

} // namespace skyai
