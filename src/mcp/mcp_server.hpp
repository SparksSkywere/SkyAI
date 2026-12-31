#pragma once
#include <string>
namespace skyai {
// Local MCP server over stdio (JSON-RPC 2.0, newline-delimited). No sockets.
// Refuses to serve unless state.json has "mcp_enabled": true.
int run_mcp_stdio(const std::string& workspace_root);
}
