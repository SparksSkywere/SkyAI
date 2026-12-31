#pragma once

#include <map>
#include <string>
#include <utility>
#include <vector>

namespace skyai {

struct FlowNode {
    std::string id;
    std::string type;   // input | router | specialist | guardrail | output
    std::string title;
    float x = 40.0f;
    float y = 40.0f;
    // params (flat, depending on type)
    std::string model;          // filename in models/base, or relative models/base/...
    std::string lora;           // filename in models/loras
    float       lora_scale = 1.0f;
    std::string bot;            // optional bot id: uses bot instructions + model
    std::string system_prompt;
    float       temperature = 0.7f;
    int         max_tokens = 512;
    std::vector<std::string> routes;
    std::map<std::string, std::string> route_descriptions;          // optional, per route
    std::vector<std::pair<std::string, std::string>> route_examples; // optional {user text, route}
    std::string fallback_route;
    bool        strip_thinking = true;
    int         max_chars = 0;
};

struct FlowLink {
    std::string id;
    std::string from_node;
    std::string from_pin;  // "out" or "route:<name>"
    std::string to_node;
};

struct Flow {
    int schema_version = 1;
    std::string id;
    std::string name;
    std::string description;
    int max_node_executions = 16;
    std::vector<FlowNode> nodes;
    std::vector<FlowLink> links;
    std::string extra_json; // unused
};

std::vector<std::string> flow_output_pins(const FlowNode& n);

bool load_flow(const std::string& path, Flow& out, std::string& err);
bool save_flow(const std::string& path, const Flow& f, std::string& err);
// Returns errors; empty = valid. Warnings appended separately.
std::vector<std::string> validate_flow(const Flow& f, const std::string& workspace_root, std::vector<std::string>* warnings = nullptr);
std::string router_grammar(const std::vector<std::string>& routes);
bool ensure_example_flow(const std::string& workspace_root);

} // namespace skyai
