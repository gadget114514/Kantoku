#pragma once

#include <string>

namespace kantoku::cli {

// `kantoku-cli --mode rpc`: JSONL JSON-RPC over stdin/stdout.
int run_rpc_mode(const std::string& data_dir_arg,
                 const std::string& workspace_arg,
                 const std::string& model_override,
                 const std::string& session_selector,
                 bool trust_workspace = false);

}  // namespace kantoku::cli
