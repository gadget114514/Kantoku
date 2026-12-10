#pragma once

#include <string>
#include <vector>

namespace kantoku::cli {

// `kantoku-cli mcp serve`: exposes the RPC command set as an MCP server over
// stdio (newline-delimited JSON-RPC), design §9.3.
int run_mcp_serve(const std::string& data_dir_arg,
                  const std::string& workspace_arg,
                  const std::string& model_override,
                  const std::string& session_selector);

// Parses `kantoku-cli mcp <subcommand> [flags]` and runs it.
int run_mcp_command(const std::vector<std::string>& args);

}  // namespace kantoku::cli
