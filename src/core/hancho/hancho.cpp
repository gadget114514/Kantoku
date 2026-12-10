#include "core/hancho/hancho.h"

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <fstream>
#include <set>
#include <sstream>
#include <utility>

#include "platform/platform.h"

namespace kantoku::hancho {
namespace {

std::string lower(std::string value) {
  std::transform(value.begin(), value.end(), value.begin(),
                 [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
  return value;
}

std::string trim(std::string value) {
  const auto not_space = [](unsigned char c) { return std::isspace(c) == 0; };
  value.erase(value.begin(),
              std::find_if(value.begin(), value.end(), not_space));
  value.erase(std::find_if(value.rbegin(), value.rend(), not_space).base(),
              value.end());
  return value;
}

std::string json_string(const nlohmann::json& value,
                        std::initializer_list<const char*> keys) {
  if (!value.is_object()) {
    return {};
  }
  for (const char* key : keys) {
    const auto it = value.find(key);
    if (it != value.end() && it->is_string()) {
      return it->get<std::string>();
    }
  }
  return {};
}

int json_int(const nlohmann::json& value,
             std::initializer_list<const char*> keys, int fallback = 0) {
  if (!value.is_object()) {
    return fallback;
  }
  for (const char* key : keys) {
    const auto it = value.find(key);
    if (it != value.end()) {
      if (it->is_number_integer()) {
        return it->get<int>();
      }
      if (it->is_string()) {
        try {
          return std::stoi(it->get<std::string>());
        } catch (const std::exception&) {
        }
      }
    }
  }
  return fallback;
}

std::vector<std::string> json_strings(const nlohmann::json& value,
                                      std::initializer_list<const char*> keys) {
  std::vector<std::string> result;
  if (!value.is_object()) {
    return result;
  }
  for (const char* key : keys) {
    const auto it = value.find(key);
    if (it == value.end() || !it->is_array()) {
      continue;
    }
    for (const auto& item : *it) {
      if (item.is_string()) {
        result.push_back(item.get<std::string>());
      }
    }
    if (!result.empty()) {
      break;
    }
  }
  return result;
}

void collect_running_nodes(const nlohmann::json& node,
                           std::vector<std::string>* out, int depth) {
  if (!node.is_object() || out == nullptr || depth > 16) {
    return;
  }
  const std::string state =
      node.contains("status") && node.at("status").is_object()
          ? json_string(node.at("status"), {"state"})
          : json_string(node, {"state"});
  const std::string id = json_string(node, {"id", "nodeId", "node"});

  std::vector<std::string> children;
  for (const char* key : {"child", "children", "then", "else", "steps",
                          "nodes", "branches", "body"}) {
    const auto it = node.find(key);
    if (it == node.end()) {
      continue;
    }
    if (it->is_array()) {
      for (const auto& child : *it) {
        collect_running_nodes(child, &children, depth + 1);
      }
    } else {
      collect_running_nodes(*it, &children, depth + 1);
    }
  }
  if (!children.empty()) {
    out->insert(out->end(), children.begin(), children.end());
    return;
  }
  if (lower(state) == "running" && !id.empty()) {
    out->push_back(id);
  }
}

std::vector<fs::path> list_files_recursive(const fs::path& directory,
                                          std::string_view extension) {
  std::vector<fs::path> result;
  std::error_code ec;
  if (!fs::is_directory(directory, ec)) {
    return result;
  }
  for (fs::recursive_directory_iterator it(directory, ec), end; !ec && it != end;
       it.increment(ec)) {
    if (!it->is_regular_file(ec)) {
      continue;
    }
    const fs::path& path = it->path();
    if (path.extension() == extension) {
      result.push_back(path);
    }
  }
  std::sort(result.begin(), result.end());
  return result;
}

bool is_terminal_job_state(const std::string& raw) {
  return is_terminal_state(raw);
}

bool is_active_job_state(const std::string& raw) {
  return is_active_state(raw);
}

bool is_active_bt_state(const std::string& raw) {
  return is_active_state(raw);
}

fs::path resolve_path(const fs::path& base, const std::string& text) {
  fs::path path = platform::path_from_utf8(text);
  if (path.is_relative()) {
    path = base / path;
  }
  std::error_code ec;
  fs::path absolute = fs::absolute(path, ec);
  if (ec) {
    absolute = path;
  }
  return absolute.lexically_normal();
}

}  // namespace

std::string_view to_string(HanchoMode mode) {
  switch (mode) {
    case HanchoMode::Auto:
      return "auto";
    case HanchoMode::On:
      return "on";
    case HanchoMode::Off:
      return "off";
  }
  return "auto";
}

HanchoMode parse_hancho_mode(std::string_view text, HanchoMode fallback) {
  const std::string value = lower(std::string(text));
  if (value == "auto") {
    return HanchoMode::Auto;
  }
  if (value == "on" || value == "enabled" || value == "true" || value == "1" ||
      value == "hancho") {
    return HanchoMode::On;
  }
  if (value == "off" || value == "disabled" || value == "false" ||
      value == "0" || value == "standalone") {
    return HanchoMode::Off;
  }
  return fallback;
}

bool is_hancho_data_dir(const fs::path& directory) {
  std::error_code ec;
  return fs::is_directory(directory, ec);
}

bool is_terminal_state(std::string_view raw) {
  const std::string state = lower(std::string(raw));
  return state == "succeeded" || state == "success" || state == "completed" ||
         state == "done" || state == "failed" || state == "cancelled" ||
         state == "canceled" || state == "killed" || state == "blocked" ||
         state == "timeout" || state == "timed_out" || state == "closed";
}

bool is_active_state(std::string_view raw) {
  const std::string state = lower(std::string(raw));
  return state == "running" || state == "waiting" || state == "queued" ||
         state == "pending" || state == "standby" ||
         state == "waiting_permit" || state == "waiting_user" ||
         state == "waitinguser" || state == "paused" ||
         state == "escalated" || state == "escalate";
}

HanchoSettings resolve_hancho_settings(const fs::path& workspace,
                                       const fs::path& kantoku_data_dir,
                                       HanchoMode mode_override,
                                       const fs::path& data_dir_override) {
  HanchoSettings settings;
  settings.workspace = workspace;

  nlohmann::json hancho_config = nlohmann::json::object();
  fs::path config_path = kantoku_data_dir.empty() ? fs::path()
                                                 : kantoku_data_dir / "config.json";
  if (config_path.empty() && !workspace.empty()) {
    config_path = workspace / ".kantoku" / "config.json";
  }
  if (!config_path.empty()) {
    const auto document = read_json_file(config_path);
    if (document.has_value() && document->is_object() &&
        document->contains("hancho") && document->at("hancho").is_object()) {
      hancho_config = document->at("hancho");
    }
  }

  HanchoMode mode = mode_override;
  if (mode == HanchoMode::Auto) {
    const std::string configured =
        json_string(hancho_config, {"mode", "hancho_mode"});
    if (!configured.empty()) {
      mode = parse_hancho_mode(configured, HanchoMode::Auto);
    } else if (const auto env = platform::get_env("KANTOKU_HANCHO_MODE");
               env.has_value()) {
      mode = parse_hancho_mode(*env, HanchoMode::Auto);
    }
  }
  settings.mode = mode;

  fs::path data_dir;
  std::string source;
  if (!data_dir_override.empty()) {
    data_dir = data_dir_override;
    source = "option";
  }
  if (data_dir.empty()) {
    std::string configured = json_string(hancho_config, {"dataDir", "data_dir"});
    if (!configured.empty()) {
      bool missing = false;
      configured = platform::expand_env_references(configured, &missing);
      if (!missing) {
        data_dir = resolve_path(workspace, configured);
        source = "config";
      }
    }
  }
  if (data_dir.empty()) {
    if (const auto env = platform::get_env("HANCHO_LOG_DIR");
        env.has_value() && !env->empty()) {
      data_dir = resolve_path(workspace, *env);
      source = "env";
    }
  }
  if (data_dir.empty()) {
    data_dir = resolve_path(workspace, ".hancho");
    source = "workspace";
  }
  std::error_code ec;
  fs::path absolute = fs::absolute(data_dir, ec);
  settings.data_dir = (ec ? data_dir : absolute).lexically_normal();
  settings.data_dir_source = source;
  settings.detected = is_hancho_data_dir(settings.data_dir);

  const std::string cli = json_string(hancho_config, {"binary", "cli", "cliPath"});
  if (!cli.empty()) {
    settings.cli_path = resolve_path(workspace, cli);
  } else if (const auto env = platform::get_env("HANCHO_CLI");
             env.has_value() && !env->empty()) {
    settings.cli_path = resolve_path(workspace, *env);
  }

  settings.poll_interval_ms =
      std::clamp(json_int(hancho_config, {"pollMs", "poll_interval_ms"}, 250),
                 10, 60000);
  settings.default_wait_sec = std::clamp(
      json_int(hancho_config, {"defaultWaitSec", "default_wait_sec"}, 300), 1,
      86400);
  settings.max_wait_sec = std::clamp(
      json_int(hancho_config, {"maxWaitSec", "max_wait_sec"}, 86400), 1, 86400);
  if (hancho_config.is_object() && hancho_config.contains("mirrorTasks") &&
      hancho_config.at("mirrorTasks").is_boolean()) {
    settings.mirror_tasks = hancho_config.at("mirrorTasks").get<bool>();
  }

  switch (settings.mode) {
    case HanchoMode::Off:
      settings.enabled = false;
      break;
    case HanchoMode::On:
      settings.enabled = true;
      break;
    case HanchoMode::Auto:
      settings.enabled = settings.detected;
      break;
  }
  if (settings.enabled && !settings.detected) {
    settings.error = "Hancho data directory not found: " +
                     platform::path_to_utf8(settings.data_dir) +
                     " (create it or set hancho.dataDir)";
  }
  return settings;
}

const HanchoJobInfo* HanchoSnapshot::find_job(std::string_view id) const {
  for (const auto& job : jobs) {
    if (job.id == id) {
      return &job;
    }
  }
  return nullptr;
}

const HanchoBtInfo* HanchoSnapshot::find_bt(std::string_view id) const {
  for (const auto& bt : bts) {
    if (bt.id == id) {
      return &bt;
    }
  }
  return nullptr;
}

const HanchoTriageInfo* HanchoSnapshot::find_triage(std::string_view id) const {
  for (const auto& card : triage) {
    if (card.id == id) {
      return &card;
    }
  }
  return nullptr;
}

bool HanchoSnapshot::has_active_work() const {
  for (const auto& job : jobs) {
    if (is_active_job_state(job.state)) {
      return true;
    }
  }
  for (const auto& bt : bts) {
    if (is_active_bt_state(bt.state)) {
      return true;
    }
  }
  return false;
}

int HanchoSnapshot::count_jobs(std::string_view state) const {
  const std::string wanted = lower(std::string(state));
  int count = 0;
  for (const auto& job : jobs) {
    if (lower(job.state) == wanted) {
      ++count;
    }
  }
  return count;
}

HanchoSnapshot read_hancho_snapshot(const fs::path& root,
                                    const HanchoSnapshotOptions& options) {
  HanchoSnapshot snapshot;
  snapshot.root = root;
  std::error_code ec;
  if (!fs::is_directory(root, ec)) {
    snapshot.error = "Hancho data directory not found: " +
                     platform::path_to_utf8(root);
    return snapshot;
  }
  snapshot.loaded = true;

  if (const auto rev = read_json_file(root / "taskqueue_rev.json");
      rev.has_value() && rev->is_object()) {
    if (rev->contains("last_rev") && rev->at("last_rev").is_number()) {
      snapshot.rev = std::to_string(rev->at("last_rev").get<long long>());
    } else if (rev->contains("last_rev") && rev->at("last_rev").is_string()) {
      snapshot.rev = rev->at("last_rev").get<std::string>();
    }
  }

  for (const auto& path :
       list_files(options.tasks ? root / "tasks" : fs::path(), ".json")) {
    const auto document = read_json_file(path);
    if (!document.has_value() || !document->is_object()) {
      snapshot.warnings.push_back("unreadable task file: " +
                                  platform::path_to_utf8(path));
      continue;
    }
    HanchoTaskInfo info;
    info.id = json_string(*document, {"id"});
    if (info.id.empty()) {
      info.id = path.stem().string();
    }
    info.title = json_string(*document, {"title"});
    info.state = json_string(*document, {"state", "status"});
    info.intent = json_string(*document, {"intent", "goal"});
    info.updated_at = json_string(*document, {"updatedAt", "updated_at"});
    info.rev = json_int(*document, {"rev"}, 0);
    snapshot.tasks.push_back(std::move(info));
  }

  for (const auto& path : list_files(
           options.queues ? root / "taskqueues" : fs::path(), ".json")) {
    const auto document = read_json_file(path);
    if (!document.has_value() || !document->is_object()) {
      snapshot.warnings.push_back("unreadable taskqueue file: " +
                                  platform::path_to_utf8(path));
      continue;
    }
    HanchoQueueInfo queue;
    queue.name = json_string(*document, {"name"});
    if (queue.name.empty()) {
      queue.name = path.stem().string();
    }
    queue.concurrency = json_int(*document, {"concurrency"}, 1);
    queue.paused = document->contains("paused") &&
                   document->at("paused").is_boolean() &&
                   document->at("paused").get<bool>();
    if (document->contains("jobs") && document->at("jobs").is_array()) {
      for (const auto& item : document->at("jobs")) {
        if (!item.is_object()) {
          continue;
        }
        HanchoJobInfo job;
        job.id = json_string(item, {"id"});
        if (job.id.empty()) {
          continue;
        }
        job.queue = json_string(item, {"taskqueue", "queue"});
        if (job.queue.empty()) {
          job.queue = queue.name;
        }
        job.task_id = json_string(item, {"task_id", "taskId"});
        job.summary = json_string(item, {"summary", "name"});
        job.state = json_string(item, {"state", "status"});
        job.command = json_string(item, {"command"});
        job.cwd = json_string(item, {"cwd"});
        job.depends_on = json_strings(item, {"depends_on", "dependsOn"});
        job.blocked_by = json_string(item, {"blocked_by", "blockedBy"});
        job.updated_at = json_string(item, {"updated_at", "updatedAt"});
        if (item.contains("bt") && item.at("bt").is_object()) {
          job.bt_id = json_string(item.at("bt"), {"id"});
          job.bt_node = json_string(item.at("bt"), {"node"});
          job.bt_run = json_int(item.at("bt"), {"run"}, 0);
        }
        if (item.contains("attempts") && item.at("attempts").is_array()) {
          job.attempts = static_cast<int>(item.at("attempts").size());
          if (!item.at("attempts").empty() &&
              item.at("attempts").back().is_object()) {
            job.exit_code =
                json_int(item.at("attempts").back(), {"exit_code", "exitCode"},
                         -1);
          }
        }
        queue.job_ids.push_back(job.id);
        snapshot.jobs.push_back(std::move(job));
      }
    }
    snapshot.queues.push_back(std::move(queue));
  }

  for (const auto& path : list_files(
           options.behavior_trees ? root / "behaviortrees" : fs::path(),
           ".json")) {
    const auto document = read_json_file(path);
    if (!document.has_value() || !document->is_object()) {
      snapshot.warnings.push_back("unreadable behavior tree: " +
                                  platform::path_to_utf8(path));
      continue;
    }
    HanchoBtInfo info;
    info.id = json_string(*document, {"id"});
    if (info.id.empty()) {
      info.id = path.stem().string();
    }
    info.summary = json_string(*document, {"summary", "intent"});
    info.state = json_string(*document, {"state"});
    info.taskqueue = json_string(*document, {"taskqueue"});
    info.task_id = json_string(*document, {"taskId", "task_id"});
    info.node_runs = json_int(*document, {"nodeRuns"}, 0);
    if (document->contains("root")) {
      collect_running_nodes(document->at("root"), &info.running_nodes, 0);
    }
    snapshot.bts.push_back(std::move(info));
  }

  for (const auto& path : list_files_recursive(
           options.triage ? root / "triage" : fs::path(), ".json")) {
    const auto document = read_json_file(path);
    if (!document.has_value() || !document->is_object()) {
      continue;
    }
    HanchoTriageInfo card;
    card.id = json_string(*document, {"id", "cardId"});
    if (card.id.empty()) {
      card.id = path.stem().string();
    }
    card.task_id = json_string(*document, {"taskId", "task_id"});
    card.bt_id = json_string(*document, {"btId", "bt_id"});
    card.failure_class = json_string(
        *document, {"class", "failureClass", "failure_class", "type"});
    card.state = json_string(*document, {"state", "status"});
    card.detail = json_string(
        *document, {"detail", "question", "summary", "reason", "message"});
    card.recommendations =
        json_strings(*document, {"recommendations", "advice", "suggested"});
    snapshot.triage.push_back(std::move(card));
  }

  for (const auto& path :
       list_files(options.usage ? root / "usage" / "daily" : fs::path(),
                  ".jsonl")) {
    const auto text = read_text_file(path);
    if (!text.has_value()) {
      continue;
    }
    std::istringstream stream(*text);
    std::string line;
    while (std::getline(stream, line)) {
      if (trim(line).empty()) {
        continue;
      }
      nlohmann::json entry;
      try {
        entry = nlohmann::json::parse(line);
      } catch (const std::exception&) {
        continue;
      }
      if (!entry.is_object()) {
        continue;
      }
      const auto number = [&](const char* key) -> long long {
        const auto it = entry.find(key);
        if (it == entry.end() || !it->is_number()) {
          return 0;
        }
        if (it->is_number_integer()) {
          return it->get<long long>();
        }
        if (it->is_number_unsigned()) {
          return static_cast<long long>(it->get<unsigned long long>());
        }
        return static_cast<long long>(it->get<double>());
      };
      snapshot.usage.input_tokens += number("inputTokens");
      snapshot.usage.output_tokens += number("outputTokens");
      snapshot.usage.cache_read_tokens += number("cacheReadTokens");
      snapshot.usage.cache_write_tokens += number("cacheWriteTokens");
      long long total = number("totalTokens");
      if (total == 0) {
        total = number("inputTokens") + number("outputTokens");
      }
      snapshot.usage.total_tokens += total;
      if (entry.contains("costUsd") && entry.at("costUsd").is_number()) {
        snapshot.usage.cost_usd += entry.at("costUsd").get<double>();
      }
      snapshot.usage.runs += static_cast<int>(number("runs"));
      const std::string model = json_string(entry, {"model"});
      if (!model.empty() &&
          std::find(snapshot.usage.models.begin(), snapshot.usage.models.end(),
                    model) == snapshot.usage.models.end()) {
        snapshot.usage.models.push_back(model);
      }
    }
  }

  for (const auto& path :
       list_files(options.memory ? root / "memory" / "records" : fs::path(),
                  ".jsonl")) {
    const auto text = read_text_file(path);
    if (!text.has_value()) {
      continue;
    }
    std::istringstream stream(*text);
    std::string line;
    while (std::getline(stream, line)) {
      if (trim(line).empty()) {
        continue;
      }
      ++snapshot.memory.records;
      nlohmann::json entry;
      try {
        entry = nlohmann::json::parse(line);
      } catch (const std::exception&) {
        continue;
      }
      std::string summary =
          json_string(entry, {"text", "summary", "note", "title", "body"});
      if (!summary.empty()) {
        snapshot.memory.recent.push_back(summary);
        if (snapshot.memory.recent.size() > 8) {
          snapshot.memory.recent.erase(snapshot.memory.recent.begin());
        }
      }
    }
  }

  if (const auto state = read_json_file(
          options.processes ? root / "processes_state.json" : fs::path());
      state.has_value() && state->is_object() && state->contains("processes") &&
      state->at("processes").is_array()) {
    for (const auto& item : state->at("processes")) {
      if (!item.is_object()) {
        continue;
      }
      HanchoProcessInfo process;
      process.id = json_int(item, {"id"}, 0);
      process.name = json_string(item, {"name"});
      process.state = json_string(item, {"state"});
      process.job_key = json_string(item, {"job_key", "jobKey"});
      process.last_line = json_string(item, {"last_line", "lastLine"});
      snapshot.processes.push_back(std::move(process));
    }
  }

  return snapshot;
}

std::vector<std::string> search_hancho_memory(const fs::path& root,
                                             std::string_view query,
                                             int limit) {
  std::vector<std::string> results;
  if (limit <= 0 || query.empty()) {
    return results;
  }
  const std::string needle = lower(std::string(query));
  auto files = list_files(root / "memory" / "records", ".jsonl");
  std::reverse(files.begin(), files.end());
  for (const auto& path : files) {
    const auto text = read_text_file(path);
    if (!text.has_value()) {
      continue;
    }
    std::vector<std::string> lines;
    std::istringstream stream(*text);
    std::string line;
    while (std::getline(stream, line)) {
      if (!trim(line).empty()) {
        lines.push_back(line);
      }
    }
    for (auto it = lines.rbegin(); it != lines.rend(); ++it) {
      if (lower(*it).find(needle) == std::string::npos) {
        continue;
      }
      results.push_back(*it);
      if (static_cast<int>(results.size()) >= limit) {
        return results;
      }
    }
  }
  return results;
}

nlohmann::json HanchoError::to_json() const {
  nlohmann::json value = {{"ok", false},
                          {"error_class", error_class},
                          {"summary", summary}};
  if (!hint.empty()) {
    value["hint"] = hint;
  }
  value["next_actions"] = next_actions;
  return value;
}

HanchoError normalize_hancho_error(const nlohmann::json& response,
                                   std::string_view fallback_class) {
  HanchoError error;
  error.error_class.clear();  // the struct default is only a last resort
  if (!response.is_object()) {
    error.error_class = fallback_class.empty() ? "hancho_error"
                                               : std::string(fallback_class);
    error.summary = "Hancho returned a non-object response";
    error.next_actions = {"inspect the Hancho data directory",
                          "retry the Hancho call"};
    return error;
  }
  if (response.contains("ok") && response.at("ok").is_boolean() &&
      response.at("ok").get<bool>()) {
    return error;
  }

  nlohmann::json error_value;
  if (response.contains("error")) {
    error_value = response.at("error");
  }
  if (error_value.is_string()) {
    error.summary = error_value.get<std::string>();
  } else if (error_value.is_object()) {
    error.summary = json_string(error_value,
                                {"message", "summary", "error", "detail"});
    error.error_class =
        json_string(error_value, {"class", "code", "errorClass", "error_class"});
    error.hint = json_string(error_value, {"hint", "next"});
  }
  if (error.summary.empty()) {
    error.summary = json_string(response, {"message", "detail"});
  }
  if (error.summary.empty()) {
    error.summary = "Hancho call failed";
  }
  if (error.error_class.empty()) {
    error.error_class = json_string(
        response, {"errorClass", "error_class", "code", "error_code"});
  }
  if (error.error_class.empty()) {
    error.error_class =
        fallback_class.empty() ? "hancho_error" : std::string(fallback_class);
  }
  if (error.hint.empty()) {
    error.hint = json_string(response, {"hint"});
  }
  if (response.contains("nextActions") && response.at("nextActions").is_array()) {
    for (const auto& item : response.at("nextActions")) {
      if (item.is_string()) {
        error.next_actions.push_back(item.get<std::string>());
      }
    }
  } else if (response.contains("next_actions") &&
             response.at("next_actions").is_array()) {
    for (const auto& item : response.at("next_actions")) {
      if (item.is_string()) {
        error.next_actions.push_back(item.get<std::string>());
      }
    }
  }

  if (!error.hint.empty() && error.summary.find(error.hint) == std::string::npos) {
    error.summary += " (" + error.hint + ")";
  }
  if (error.next_actions.empty()) {
    const std::string klass = lower(error.error_class);
    if (klass.find("not_found") != std::string::npos ||
        klass.find("unknown") != std::string::npos) {
      error.next_actions = {"check the id with hancho_query",
                            "list the taskqueue or behavior tree first"};
    } else if (klass.find("timeout") != std::string::npos) {
      error.next_actions = {"raise timeoutSec",
                            "inspect the job log with hancho_query",
                            "retry the job with taskqueue_retry"};
    } else if (klass.find("blocked") != std::string::npos ||
               klass.find("depend") != std::string::npos) {
      error.next_actions = {"inspect the blocking dependency",
                            "fix the cause and retry"};
    } else if (klass.find("permit") != std::string::npos ||
               klass.find("permission") != std::string::npos) {
      error.next_actions = {"request a permit",
                            "use a permitted alternative"};
    } else if (klass.find("engine") != std::string::npos ||
               klass.find("llm") != std::string::npos) {
      error.next_actions = {"check the engine/model configuration",
                            "retry the job"};
    } else {
      error.next_actions = {"inspect with hancho_query",
                            "retry or escalate to the user"};
    }
  }
  return error;
}

std::string compact_number(long long value) {
  if (value >= 1000000) {
    char buffer[32];
    std::snprintf(buffer, sizeof(buffer), "%.1fM",
                  static_cast<double>(value) / 1000000.0);
    return buffer;
  }
  if (value >= 1000) {
    char buffer[32];
    std::snprintf(buffer, sizeof(buffer), "%.1fk",
                  static_cast<double>(value) / 1000.0);
    return buffer;
  }
  return std::to_string(value);
}

std::string format_money(double value) {
  char buffer[32];
  std::snprintf(buffer, sizeof(buffer), "$%.2f", value);
  return buffer;
}

std::optional<std::string> read_text_file(const fs::path& path) {
  std::ifstream file(path, std::ios::binary);
  if (!file) {
    return std::nullopt;
  }
  std::ostringstream out;
  out << file.rdbuf();
  return out.str();
}

std::optional<nlohmann::json> read_json_file(const fs::path& path) {
  const auto text = read_text_file(path);
  if (!text.has_value()) {
    return std::nullopt;
  }
  try {
    return nlohmann::json::parse(*text);
  } catch (const std::exception&) {
    return std::nullopt;
  }
}

std::vector<fs::path> list_files(const fs::path& directory,
                                std::string_view extension) {
  std::vector<fs::path> result;
  std::error_code ec;
  if (!fs::is_directory(directory, ec)) {
    return result;
  }
  for (fs::directory_iterator it(directory, ec), end; !ec && it != end;
       it.increment(ec)) {
    if (!it->is_regular_file(ec)) {
      continue;
    }
    const fs::path& path = it->path();
    if (extension.empty() || path.extension() == extension) {
      result.push_back(path);
    }
  }
  std::sort(result.begin(), result.end());
  return result;
}

}  // namespace kantoku::hancho
