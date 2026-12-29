#pragma once

#include "storage/bot_store.hpp"

#include <cstddef>
#include <string>
#include <vector>

namespace skyai {

struct ProjectProfile {
    std::string id;
    std::string name;
    std::string root_path;
    std::string description;
    std::string last_learned_at;
    size_t      file_count = 0;
    std::string created_at;
    std::string updated_at;
};

struct ProjectCheckpoint {
    std::string               id;
    std::string               name;
    std::string               chat_id;
    std::string               bot_id;
    std::string               timestamp;
    size_t                    message_count = 0;
    std::string               summary;
    std::vector<SavedMessage> messages_snapshot;
    std::string               compacted_summary;
    size_t                    compacted_up_to = 0;
};

class ProjectStore {
public:
    explicit ProjectStore(const std::string& workspace_root);

    void ensure_directories();

    // Projects (projects/<id>/project.json)
    std::vector<ProjectProfile> list_projects() const;
    bool load_project(const std::string& project_id, ProjectProfile& out) const;
    bool save_project(ProjectProfile& proj, std::string* err = nullptr);
    bool delete_project(const std::string& project_id, std::string* err = nullptr);

    // Living knowledge base (projects/<id>/knowledge.md)
    std::string load_knowledge(const std::string& project_id) const;
    bool        save_knowledge(const std::string& project_id, const std::string& markdown, std::string* err = nullptr);
    std::string knowledge_excerpt(const std::string& project_id, size_t max_chars = 2400) const;

    // Fast native C++20 codebase scanner (0 LLM tokens used). Preserves ## Learned Notes!
    bool learn_workspace(const std::string& project_id, std::string& out_knowledge, std::string* err = nullptr);

    // Append a persistent architectural finding or decision under ## Learned Notes
    bool append_project_note(const std::string& project_id, const std::string& note, std::string* err = nullptr);

    // Project-scoped checkpoints (projects/<id>/checkpoints/<cp_id>.json)
    std::vector<ProjectCheckpoint> list_checkpoints(const std::string& project_id) const;
    bool save_checkpoint(const std::string& project_id, ProjectCheckpoint& cp, std::string* err = nullptr);
    bool load_checkpoint(const std::string& project_id, const std::string& cp_id, ProjectCheckpoint& out) const;
    bool delete_checkpoint(const std::string& project_id, const std::string& cp_id, std::string* err = nullptr);

    // Headless self-test for --self-test
    static bool run_self_test(std::string& report);

    const std::string& workspace_root() const { return workspace_root_; }

private:
    std::string workspace_root_;
};

} // namespace skyai
