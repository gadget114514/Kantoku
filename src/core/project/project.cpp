#include "core/project/project.h"

#include <algorithm>
#include <cctype>
#include <fstream>
#include <set>
#include <sstream>

#include "core/session/session.h"
#include "platform/platform.h"

namespace kantoku::project {
namespace {

std::string string_field(const nlohmann::json& value, const char* key) {
  if (!value.is_object() || !value.contains(key) || !value.at(key).is_string()) {
    return {};
  }
  return value.at(key).get<std::string>();
}

bool read_json_file(const std::filesystem::path& path, nlohmann::json* out,
                    std::string* error) {
  std::ifstream stream(path, std::ios::binary);
  if (!stream) {
    if (error != nullptr) {
      *error = "failed to open " + path.string();
    }
    return false;
  }
  try {
    stream >> *out;
  } catch (const std::exception& exception) {
    if (error != nullptr) {
      *error = "invalid json in " + path.string() + ": " + exception.what();
    }
    return false;
  }
  return true;
}

bool write_json_file(const std::filesystem::path& path,
                     const nlohmann::json& value, std::string* error) {
  std::error_code code;
  if (path.has_parent_path()) {
    std::filesystem::create_directories(path.parent_path(), code);
  }
  std::ofstream stream(path, std::ios::binary | std::ios::trunc);
  if (!stream) {
    if (error != nullptr) {
      *error = "failed to open " + path.string() + " for writing";
    }
    return false;
  }
  stream << value.dump(2) << "\n";
  if (!stream) {
    if (error != nullptr) {
      *error = "failed to write " + path.string();
    }
    return false;
  }
  return true;
}

std::string trimmed(std::string value) {
  const auto not_space = [](unsigned char c) { return std::isspace(c) == 0; };
  value.erase(value.begin(),
              std::find_if(value.begin(), value.end(), not_space));
  value.erase(std::find_if(value.rbegin(), value.rend(), not_space).base(),
              value.end());
  return value;
}

}  // namespace

nlohmann::json Project::to_json() const {
  nlohmann::json value = {
      {"id", id},       {"title", title},   {"status", status},
      {"pinned", pinned}, {"pinOrder", pinOrder}, {"tasks", tasks},
      {"createdAt", createdAt}, {"updatedAt", updatedAt},
  };
  if (!goal.empty()) {
    value["goal"] = goal;
  }
  return value;
}

Project Project::from_json(const nlohmann::json& value) {
  Project project;
  project.id = string_field(value, "id");
  project.title = string_field(value, "title");
  project.goal = string_field(value, "goal");
  project.status = string_field(value, "status");
  if (project.status.empty()) {
    project.status = "active";
  }
  if (value.is_object() && value.contains("pinned") &&
      value.at("pinned").is_boolean()) {
    project.pinned = value.at("pinned").get<bool>();
  }
  if (value.is_object() && value.contains("pinOrder") &&
      value.at("pinOrder").is_number()) {
    project.pinOrder = value.at("pinOrder").get<int>();
  }
  if (value.is_object() && value.contains("tasks") &&
      value.at("tasks").is_array()) {
    for (const auto& item : value.at("tasks")) {
      if (item.is_string()) {
        project.tasks.push_back(item.get<std::string>());
      }
    }
  }
  project.createdAt = string_field(value, "createdAt");
  project.updatedAt = string_field(value, "updatedAt");
  return project;
}

ProjectStore::ProjectStore(std::filesystem::path data_dir)
    : data_dir_(std::move(data_dir)) {}

std::filesystem::path ProjectStore::directory() const {
  return data_dir_ / "projects";
}

std::filesystem::path ProjectStore::project_path(
    const std::string& id) const {
  return directory() / (id + ".json");
}

bool ProjectStore::initialize(std::string* error) {
  std::error_code code;
  std::filesystem::create_directories(directory(), code);
  if (code) {
    if (error != nullptr) {
      *error = "failed to create " + directory().string() + ": " +
               code.message();
    }
    return false;
  }
  return true;
}

std::vector<Project> ProjectStore::list(std::string* error) const {
  std::vector<Project> result;
  std::error_code code;
  if (!std::filesystem::is_directory(directory(), code)) {
    return result;
  }
  for (const auto& item : std::filesystem::directory_iterator(directory(), code)) {
    if (code) {
      break;
    }
    if (!item.is_regular_file(code) || item.path().extension() != ".json") {
      continue;
    }
    nlohmann::json document;
    std::string read_error;
    if (!read_json_file(item.path(), &document, &read_error)) {
      if (error != nullptr && error->empty()) {
        *error = read_error;
      }
      continue;
    }
    Project project = Project::from_json(document);
    if (project.id.empty()) {
      project.id = item.path().stem().string();
    }
    result.push_back(std::move(project));
  }
  std::sort(result.begin(), result.end(), [](const Project& a, const Project& b) {
    return a.id < b.id;
  });
  return result;
}

std::vector<Project> ProjectStore::ordered(std::string* error) const {
  std::vector<Project> result = list(error);
  std::sort(result.begin(), result.end(), [](const Project& a, const Project& b) {
    if (a.pinned != b.pinned) {
      return a.pinned;
    }
    if (a.pinned && a.pinOrder != b.pinOrder) {
      return a.pinOrder < b.pinOrder;
    }
    return a.updatedAt > b.updatedAt;
  });
  return result;
}

std::optional<Project> ProjectStore::get(const std::string& id,
                                         std::string* error) const {
  const std::filesystem::path path = project_path(id);
  std::error_code code;
  if (!std::filesystem::is_regular_file(path, code)) {
    if (error != nullptr) {
      *error = "project not found: " + id;
    }
    return std::nullopt;
  }
  nlohmann::json document;
  if (!read_json_file(path, &document, error)) {
    return std::nullopt;
  }
  Project project = Project::from_json(document);
  if (project.id.empty()) {
    project.id = id;
  }
  return project;
}

std::string ProjectStore::next_id(std::string* error) const {
  int max_id = 0;
  const auto projects = list(error);
  for (const auto& item : projects) {
    if (item.id.size() > 2 && item.id[0] == 'P' && item.id[1] == '-') {
      try {
        max_id = std::max(max_id, std::stoi(item.id.substr(2)));
      } catch (const std::exception&) {
      }
    }
  }
  return "P-" + std::to_string(max_id + 1);
}

std::optional<Project> ProjectStore::create(const std::string& title,
                                            const std::string& goal,
                                            std::string* error,
                                            const std::string& explicit_id) {
  if (trimmed(title).empty()) {
    if (error != nullptr) {
      *error = "project title must not be empty";
    }
    return std::nullopt;
  }
  if (!initialize(error)) {
    return std::nullopt;
  }
  Project project;
  project.id = explicit_id.empty() ? next_id(error) : explicit_id;
  project.title = title;
  project.goal = goal;
  project.createdAt = session::iso8601_now();
  project.updatedAt = project.createdAt;
  if (!save(project, error)) {
    return std::nullopt;
  }
  return project;
}

bool ProjectStore::save(const Project& project, std::string* error) {
  if (project.id.empty()) {
    if (error != nullptr) {
      *error = "project id must not be empty";
    }
    return false;
  }
  return write_json_file(project_path(project.id), project.to_json(), error);
}

bool ProjectStore::update(const std::string& id, const nlohmann::json& fields,
                          std::string* error) {
  auto project = get(id, error);
  if (!project.has_value()) {
    return false;
  }
  if (fields.is_object()) {
    if (fields.contains("title") && fields.at("title").is_string()) {
      project->title = fields.at("title").get<std::string>();
    }
    if (fields.contains("goal") && fields.at("goal").is_string()) {
      project->goal = fields.at("goal").get<std::string>();
    }
    if (fields.contains("status") && fields.at("status").is_string()) {
      project->status = fields.at("status").get<std::string>();
    }
    if (fields.contains("pinned") && fields.at("pinned").is_boolean()) {
      project->pinned = fields.at("pinned").get<bool>();
    }
    if (fields.contains("pinOrder") && fields.at("pinOrder").is_number()) {
      project->pinOrder = fields.at("pinOrder").get<int>();
    }
    if (fields.contains("tasks") && fields.at("tasks").is_array()) {
      std::set<std::string> seen(project->tasks.begin(), project->tasks.end());
      for (const auto& item : fields.at("tasks")) {
        if (item.is_string() && seen.insert(item.get<std::string>()).second) {
          project->tasks.push_back(item.get<std::string>());
        }
      }
    }
  }
  project->updatedAt = session::iso8601_now();
  return save(*project, error);
}

bool ProjectStore::merge(const std::string& source_id,
                         const std::string& target_id, std::string* error) {
  if (source_id == target_id) {
    if (error != nullptr) {
      *error = "cannot merge a project into itself";
    }
    return false;
  }
  auto source = get(source_id, error);
  if (!source.has_value()) {
    return false;
  }
  auto target = get(target_id, error);
  if (!target.has_value()) {
    return false;
  }
  std::set<std::string> seen(target->tasks.begin(), target->tasks.end());
  for (const auto& task_id : source->tasks) {
    if (seen.insert(task_id).second) {
      target->tasks.push_back(task_id);
    }
  }
  if (target->goal.empty()) {
    target->goal = source->goal;
  }
  target->updatedAt = session::iso8601_now();
  if (!save(*target, error)) {
    return false;
  }
  source->status = "archived";
  source->updatedAt = target->updatedAt;
  source->pinned = false;
  return save(*source, error);
}

bool ProjectStore::archive(const std::string& id, std::string* error) {
  return update(id, {{"status", "archived"}, {"pinned", false}}, error);
}

bool ProjectStore::remove(const std::string& id, std::string* error) {
  std::error_code code;
  const bool removed = std::filesystem::remove(project_path(id), code);
  if (!removed && error != nullptr) {
    *error = "failed to remove project " + id + ": " + code.message();
  }
  return removed;
}

bool ProjectStore::set_pin(const std::string& id, bool pinned, int order,
                           std::string* error) {
  auto project = get(id, error);
  if (!project.has_value()) {
    return false;
  }
  project->pinned = pinned;
  if (pinned) {
    project->pinOrder = order >= 0 ? order : project->pinOrder;
  } else {
    project->pinOrder = 0;
  }
  project->updatedAt = session::iso8601_now();
  return save(*project, error);
}

nlohmann::json WorkspaceEntry::to_json() const {
  nlohmann::json value = {
      {"path", path},
      {"pinned", pinned},
      {"pinOrder", pinOrder},
  };
  if (!lastOpenedAt.empty()) {
    value["lastOpenedAt"] = lastOpenedAt;
  }
  return value;
}

WorkspaceEntry WorkspaceEntry::from_json(const nlohmann::json& value) {
  WorkspaceEntry entry;
  entry.path = string_field(value, "path");
  if (value.is_object() && value.contains("pinned") &&
      value.at("pinned").is_boolean()) {
    entry.pinned = value.at("pinned").get<bool>();
  }
  if (value.is_object() && value.contains("pinOrder") &&
      value.at("pinOrder").is_number()) {
    entry.pinOrder = value.at("pinOrder").get<int>();
  }
  entry.lastOpenedAt = string_field(value, "lastOpenedAt");
  return entry;
}

WorkspaceRegistry::WorkspaceRegistry(std::filesystem::path file)
    : file_(std::move(file)) {}

WorkspaceRegistry WorkspaceRegistry::user_default() {
  std::filesystem::path directory = kantoku::platform::resolve_config_dir();
  if (directory.empty()) {
    directory = std::filesystem::current_path();
  }
  return WorkspaceRegistry(directory / "workspaces.json");
}

bool WorkspaceRegistry::load(std::string* error) {
  entries_.clear();
  loaded_ = true;
  std::error_code code;
  if (!std::filesystem::is_regular_file(file_, code)) {
    return true;
  }
  nlohmann::json document;
  if (!read_json_file(file_, &document, error)) {
    return false;
  }
  const nlohmann::json* list = &document;
  if (document.is_object() && document.contains("workspaces")) {
    list = &document.at("workspaces");
  }
  if (list->is_array()) {
    for (const auto& item : *list) {
      WorkspaceEntry entry = WorkspaceEntry::from_json(item);
      if (!entry.path.empty()) {
        entries_.push_back(std::move(entry));
      }
    }
  }
  return true;
}

bool WorkspaceRegistry::save(std::string* error) const {
  nlohmann::json list = nlohmann::json::array();
  for (const auto& entry : ordered()) {
    list.push_back(entry.to_json());
  }
  return write_json_file(file_, {{"workspaces", list}}, error);
}

std::vector<WorkspaceEntry> WorkspaceRegistry::ordered() const {
  std::vector<WorkspaceEntry> result = entries_;
  std::sort(result.begin(), result.end(),
            [](const WorkspaceEntry& a, const WorkspaceEntry& b) {
              if (a.pinned != b.pinned) {
                return a.pinned;
              }
              if (a.pinned && a.pinOrder != b.pinOrder) {
                return a.pinOrder < b.pinOrder;
              }
              return a.lastOpenedAt > b.lastOpenedAt;
            });
  std::vector<WorkspaceEntry> pinned;
  std::vector<WorkspaceEntry> recent;
  for (auto& entry : result) {
    if (entry.pinned) {
      pinned.push_back(std::move(entry));
    } else if (recent.size() < kMaxRecent) {
      recent.push_back(std::move(entry));
    }
  }
  pinned.insert(pinned.end(), recent.begin(), recent.end());
  return pinned;
}

void WorkspaceRegistry::record_open(const std::string& path) {
  if (path.empty()) {
    return;
  }
  if (!loaded_) {
    load();
  }
  const std::string stamp = session::iso8601_now();
  for (auto& entry : entries_) {
    if (entry.path == path) {
      entry.lastOpenedAt = stamp;
      return;
    }
  }
  WorkspaceEntry entry;
  entry.path = path;
  entry.lastOpenedAt = stamp;
  entries_.push_back(std::move(entry));
}

bool WorkspaceRegistry::set_pin(const std::string& path, bool pinned,
                                int order) {
  if (!loaded_) {
    load();
  }
  for (auto& entry : entries_) {
    if (entry.path == path) {
      entry.pinned = pinned;
      entry.pinOrder = pinned ? (order >= 0 ? order : entry.pinOrder) : 0;
      return true;
    }
  }
  WorkspaceEntry entry;
  entry.path = path;
  entry.pinned = pinned;
  entry.pinOrder = pinned ? std::max(0, order) : 0;
  entry.lastOpenedAt = session::iso8601_now();
  entries_.push_back(std::move(entry));
  return true;
}

}  // namespace kantoku::project
