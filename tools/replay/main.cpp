#include <fstream>
#include <iostream>
#include <optional>
#include <string>
#include <vector>

#include "replay.h"

namespace {

void print_usage() {
  std::cout
      << "Usage: kantoku-replay [options] [session.jsonl ...]\n"
         "\n"
         "Replays real session logs through each compression strategy and\n"
         "reports decision agreement, re-investigations, token reduction and\n"
         "compression cost per strategy.\n"
         "\n"
         "Options:\n"
         "  -h, --help             Show this help message\n"
         "      --session <path>   Session log to replay (repeatable)\n"
         "      --data-dir <dir>   Scan <dir>/sessions for *.jsonl logs\n"
         "      --config <path>    Pipeline definition (JSON)\n"
         "      --task-kind <k>    investigation | implementation_supervision |\n"
         "                         incident_response | general\n"
         "      --route            Show the strategy the task router picks\n"
         "      --important        Mark tasks as important (enables LLM eval)\n"
         "      --strategy <name>  mechanical | structured_summary |\n"
         "                         task_unit_rag (repeatable; default all)\n"
         "      --window <n>       Context window used for the trigger\n"
         "      --trigger <ratio>  Compaction trigger ratio (default 0.75)\n"
         "      --every <n>        Messages between compaction checks (default 8)\n"
         "      --lookahead <n>    Assistant decisions used for agreement (default 3)\n"
         "      --max-events <n>   Compaction events per session (default 20)\n"
         "      --min-history <n>  Messages required before replaying (default 6)\n"
         "      --json             Emit the report as JSON\n"
         "      --out <path>       Write the report to <path> instead of stdout\n";
}

std::optional<std::string> take_value(const std::vector<std::string>& args,
                                      std::size_t& index) {
  if (index + 1 >= args.size()) {
    return std::nullopt;
  }
  const std::string& next = args[index + 1];
  if (next.rfind("--", 0) == 0) {
    return std::nullopt;
  }
  ++index;
  return next;
}

bool parse_int(const std::string& text, std::int64_t& value) {
  try {
    std::size_t consumed = 0;
    value = std::stoll(text, &consumed);
    return consumed == text.size();
  } catch (const std::exception&) {
    return false;
  }
}

bool parse_double(const std::string& text, double& value) {
  try {
    std::size_t consumed = 0;
    value = std::stod(text, &consumed);
    return consumed == text.size();
  } catch (const std::exception&) {
    return false;
  }
}

}  // namespace

int main(int argc, char** argv) {
  std::vector<std::string> args(argv + 1, argv + argc);

  kantoku::replay::ReplayOptions options;
  std::string out_path;

  for (std::size_t i = 0; i < args.size(); ++i) {
    const std::string& arg = args[i];

    if (arg == "-h" || arg == "--help" || arg == "help") {
      print_usage();
      return 0;
    }
    if (arg == "--json") {
      options.json = true;
      continue;
    }
    if (arg == "--route") {
      options.use_task_router = true;
      continue;
    }
    if (arg == "--important") {
      options.important_task = true;
      continue;
    }
    if (arg == "--session") {
      const auto value = take_value(args, i);
      if (!value.has_value()) {
        std::cerr << "--session requires a path\n";
        return 2;
      }
      options.session_paths.emplace_back(*value);
      continue;
    }
    if (arg == "--data-dir") {
      const auto value = take_value(args, i);
      if (!value.has_value()) {
        std::cerr << "--data-dir requires a path\n";
        return 2;
      }
      options.data_dir = *value;
      continue;
    }
    if (arg == "--config") {
      const auto value = take_value(args, i);
      if (!value.has_value()) {
        std::cerr << "--config requires a path\n";
        return 2;
      }
      options.config_path = *value;
      continue;
    }
    if (arg == "--task-kind") {
      const auto value = take_value(args, i);
      if (!value.has_value()) {
        std::cerr << "--task-kind requires a value\n";
        return 2;
      }
      const auto kind = kantoku::router::task_kind_from_string(*value);
      if (!kind.has_value()) {
        std::cerr << "unknown task kind: " << *value << "\n";
        return 2;
      }
      options.task_kind = *kind;
      continue;
    }
    if (arg == "--strategy") {
      const auto value = take_value(args, i);
      if (!value.has_value()) {
        std::cerr << "--strategy requires a value\n";
        return 2;
      }
      options.strategies.push_back(*value);
      continue;
    }
    if (arg == "--out") {
      const auto value = take_value(args, i);
      if (!value.has_value()) {
        std::cerr << "--out requires a path\n";
        return 2;
      }
      out_path = *value;
      continue;
    }
    if (arg == "--window" || arg == "--trigger" || arg == "--every" ||
        arg == "--lookahead" || arg == "--max-events" || arg == "--min-history") {
      const auto value = take_value(args, i);
      if (!value.has_value()) {
        std::cerr << arg << " requires a value\n";
        return 2;
      }
      std::int64_t integer = 0;
      double number = 0.0;
      if (arg == "--trigger") {
        if (!parse_double(*value, number) || !(number > 0.0) || number >= 1.0) {
          std::cerr << "invalid --trigger value\n";
          return 2;
        }
        options.trigger_ratio = number;
        continue;
      }
      if (!parse_int(*value, integer) || integer <= 0) {
        std::cerr << "invalid value for " << arg << "\n";
        return 2;
      }
      if (arg == "--window") {
        options.context_window = integer;
      } else if (arg == "--every") {
        options.checkpoint_every = static_cast<std::size_t>(integer);
      } else if (arg == "--lookahead") {
        options.lookahead_decisions = static_cast<std::size_t>(integer);
      } else if (arg == "--max-events") {
        options.max_events_per_session = static_cast<std::size_t>(integer);
      } else if (arg == "--min-history") {
        options.min_history = static_cast<std::size_t>(integer);
      }
      continue;
    }
    if (arg.rfind("--", 0) == 0) {
      std::cerr << "unknown option: " << arg << "\n";
      return 2;
    }
    options.session_paths.emplace_back(arg);
  }

  std::string error;
  const kantoku::replay::ReplayReport report =
      kantoku::replay::run_replay(options, &error);
  if (!error.empty()) {
    std::cerr << "replay error: " << error << "\n";
    return 1;
  }

  const std::string output =
      options.json ? report.to_json().dump(2) + "\n" : report.to_text();
  if (!out_path.empty()) {
    std::ofstream stream(out_path, std::ios::binary | std::ios::trunc);
    if (!stream) {
      std::cerr << "failed to open output file: " << out_path << "\n";
      return 1;
    }
    stream << output;
  } else {
    std::cout << output;
  }
  return 0;
}
