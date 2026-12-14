#include "core/tools/comfyui_tools.h"

#include <algorithm>
#include <chrono>
#include <cctype>
#include <cstdint>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <sstream>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include <nlohmann/json.hpp>

#include "platform/platform.h"

namespace kantoku::tools {
namespace {

namespace fs = std::filesystem;

std::string lower(std::string value) {
  for (char& c : value) {
    c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
  }
  return value;
}

std::string string_field(const nlohmann::json& value, const char* key,
                         const std::string& fallback = {}) {
  if (!value.is_object() || !value.contains(key) ||
      !value.at(key).is_string()) {
    return fallback;
  }
  return value.at(key).get<std::string>();
}

int int_field(const nlohmann::json& value, const char* key, int fallback) {
  if (!value.is_object() || !value.contains(key) ||
      !value.at(key).is_number_integer()) {
    return fallback;
  }
  return value.at(key).get<int>();
}

double number_field(const nlohmann::json& value, const char* key,
                    double fallback) {
  if (!value.is_object() || !value.contains(key) ||
      !value.at(key).is_number()) {
    return fallback;
  }
  return value.at(key).get<double>();
}

bool is_loopback_url(std::string_view url) {
  const std::string lowered = lower(std::string(url));
  const auto starts = [&](std::string_view prefix) {
    return lowered.rfind(prefix, 0) == 0;
  };
  std::string_view rest;
  if (starts("http://")) {
    rest = std::string_view(lowered).substr(7);
  } else if (starts("https://")) {
    rest = std::string_view(lowered).substr(8);
  } else {
    return false;
  }
  const auto slash = rest.find('/');
  if (slash != std::string_view::npos) {
    rest = rest.substr(0, slash);
  }
  const auto at = rest.rfind('@');
  if (at != std::string_view::npos) {
    rest = rest.substr(at + 1);
  }
  std::string_view host;
  if (!rest.empty() && rest.front() == '[') {
    const auto end = rest.find(']');
    if (end == std::string_view::npos) {
      return false;
    }
    host = rest.substr(1, end - 1);
  } else {
    const auto colon = rest.find(':');
    host = rest.substr(0, colon);
  }
  return host == "127.0.0.1" || host == "localhost" || host == "::1";
}

std::string join_url(std::string base, const std::string& path) {
  while (!base.empty() && base.back() == '/') {
    base.pop_back();
  }
  return base + path;
}

std::string url_encode(std::string_view value) {
  static constexpr char kHex[] = "0123456789ABCDEF";
  std::string out;
  for (const unsigned char c : value) {
    if (std::isalnum(c) || c == '-' || c == '_' || c == '.' || c == '~') {
      out.push_back(static_cast<char>(c));
    } else {
      out.push_back('%');
      out.push_back(kHex[c >> 4]);
      out.push_back(kHex[c & 0x0F]);
    }
  }
  return out;
}

bool path_within(const fs::path& root, const fs::path& candidate) {
  const fs::path canonical_root = platform::canonicalize_for_security(root);
  if (canonical_root.empty()) {
    return false;
  }
  const fs::path canonical_candidate =
      platform::canonicalize_for_security(candidate);
  if (canonical_candidate.empty()) {
    return false;
  }
  std::string root_text = lower(platform::path_to_utf8(canonical_root));
  std::string candidate_text =
      lower(platform::path_to_utf8(canonical_candidate));
  std::replace(root_text.begin(), root_text.end(), '\\', '/');
  std::replace(candidate_text.begin(), candidate_text.end(), '\\', '/');
  if (candidate_text == root_text) {
    return true;
  }
  if (!root_text.empty() && root_text.back() != '/') {
    root_text.push_back('/');
  }
  return candidate_text.rfind(root_text, 0) == 0;
}

bool write_allowed(const ToolContext& context, const fs::path& candidate,
                   std::string* error) {
  for (const auto& denied : context.denied_dirs) {
    if (path_within(denied, candidate)) {
      if (error != nullptr) {
        *error = "output path is denied: " +
                 platform::path_to_utf8(candidate);
      }
      return false;
    }
  }
  if (context.allowed_write_dirs.empty()) {
    return true;
  }
  for (const auto& allowed : context.allowed_write_dirs) {
    if (path_within(allowed, candidate)) {
      return true;
    }
  }
  if (error != nullptr) {
    *error = "output path is outside the allowed write folders";
  }
  return false;
}

std::string safe_file_stem(const std::string& value) {
  std::string out;
  for (const char c : value) {
    if (std::isalnum(static_cast<unsigned char>(c)) || c == '-' || c == '_') {
      out.push_back(c);
    } else {
      out.push_back('_');
    }
  }
  return out.empty() ? "image" : out;
}

std::string timestamp_stem() {
  const std::time_t now = std::time(nullptr);
  std::tm local{};
#ifdef _WIN32
  localtime_s(&local, &now);
#else
  localtime_r(&now, &local);
#endif
  char buffer[32]{};
  std::strftime(buffer, sizeof(buffer), "%Y%m%d-%H%M%S", &local);
  return buffer;
}

bool parse_size(const std::string& text, int* width, int* height) {
  const auto x = text.find_first_of("xX*");
  if (x == std::string::npos) {
    return false;
  }
  try {
    const int w = std::stoi(text.substr(0, x));
    const int h = std::stoi(text.substr(x + 1));
    if (w <= 0 || h <= 0) {
      return false;
    }
    *width = w;
    *height = h;
    return true;
  } catch (const std::exception&) {
    return false;
  }
}

std::vector<fs::path> workflow_roots(const ToolContext& context) {
  std::vector<fs::path> roots;
  if (!context.workspace.empty()) {
    roots.push_back(context.workspace / "misc" / "comfyui-workflows");
  }
  const fs::path exe_dir = platform::executable_dir();
  if (!exe_dir.empty()) {
    roots.push_back(exe_dir / "misc" / "comfyui-workflows");
  }
  return roots;
}

fs::path resolve_workflow(const ToolContext& context,
                          const std::string& requested, std::string* error) {
  const std::string name =
      requested.empty() ? "z-image-turbo" : requested;
  const auto exists = [](const fs::path& path) {
    std::error_code ec;
    return fs::is_regular_file(path, ec);
  };

  if (name.size() > 5 &&
      lower(name.substr(name.size() - 5)) == ".json") {
    fs::path candidate = platform::path_from_utf8(name);
    if (candidate.is_relative()) {
      candidate = context.workspace / candidate;
    }
    if (exists(candidate) && path_within(context.workspace, candidate)) {
      return candidate;
    }
  }
  if (name.find('/') != std::string::npos ||
      name.find('\\') != std::string::npos) {
    fs::path candidate = platform::path_from_utf8(name);
    if (candidate.is_relative()) {
      candidate = context.workspace / candidate;
    }
    if (exists(candidate) &&
        (path_within(context.workspace, candidate) ||
         path_within(platform::executable_dir(), candidate))) {
      return candidate;
    }
  }

  std::vector<std::string> stems = {name};
  const std::string dashed = name;
  std::string underscored = dashed;
  std::replace(underscored.begin(), underscored.end(), '-', '_');
  if (underscored != dashed) {
    stems.push_back(underscored);
  }
  for (const auto& root : workflow_roots(context)) {
    for (const auto& stem : stems) {
      const fs::path candidate = root / (stem + ".json");
      if (exists(candidate)) {
        return candidate;
      }
    }
  }
  if (error != nullptr) {
    *error = "ComfyUI workflow not found: " + name;
  }
  return {};
}

bool set_text_node(nlohmann::json* workflow, const nlohmann::json& reference,
                   const std::string& text) {
  if (!reference.is_array() || reference.empty() ||
      !reference.at(0).is_string()) {
    return false;
  }
  auto found = workflow->find(reference.at(0).get<std::string>());
  if (found == workflow->end() || !found->is_object()) {
    return false;
  }
  if (string_field(*found, "class_type") != "CLIPTextEncode") {
    return false;
  }
  (*found)["inputs"]["text"] = text;
  return true;
}

bool set_latent_size(nlohmann::json* workflow,
                     const nlohmann::json& reference, int width, int height,
                     int batch) {
  if (!reference.is_array() || reference.empty() ||
      !reference.at(0).is_string()) {
    return false;
  }
  auto found = workflow->find(reference.at(0).get<std::string>());
  if (found == workflow->end() || !found->is_object()) {
    return false;
  }
  const std::string type = string_field(*found, "class_type");
  if (type != "EmptyLatentImage" && type != "EmptySD3LatentImage") {
    return false;
  }
  (*found)["inputs"]["width"] = width;
  (*found)["inputs"]["height"] = height;
  (*found)["inputs"]["batch_size"] = batch;
  return true;
}

bool inject_workflow(nlohmann::json* workflow, const std::string& prompt,
                     const std::string& negative_prompt,
                     const std::string& size, int batch, int seed, int steps,
                     double cfg, const std::string& sampler,
                     const std::string& scheduler, double denoise,
                     std::string* error) {
  int width = 0;
  int height = 0;
  if (!size.empty() && !parse_size(size, &width, &height)) {
    if (error != nullptr) {
      *error = "size must be WxH (for example 1024x1024)";
    }
    return false;
  }

  bool patched = false;
  bool prompt_applied = false;
  for (auto& [id, node] : workflow->items()) {
    (void)id;
    if (!node.is_object()) {
      continue;
    }
    const std::string type = string_field(node, "class_type");
    if (type != "KSampler" && type != "KSamplerAdvanced") {
      continue;
    }
    if (!node.contains("inputs") || !node["inputs"].is_object()) {
      continue;
    }
    nlohmann::json& inputs = node["inputs"];
    if (inputs.contains("positive")) {
      prompt_applied =
          set_text_node(workflow, inputs["positive"], prompt) || prompt_applied;
    }
    if (!negative_prompt.empty() && inputs.contains("negative")) {
      set_text_node(workflow, inputs["negative"], negative_prompt);
    }
    if (width > 0 && height > 0 && inputs.contains("latent_image")) {
      set_latent_size(workflow, inputs["latent_image"], width, height, batch);
    } else if (inputs.contains("latent_image")) {
      // Keep the workflow's default size, but apply n.
      if (inputs["latent_image"].is_array() && !inputs["latent_image"].empty()) {
        auto latent = workflow->find(inputs["latent_image"].at(0).get<std::string>());
        if (latent != workflow->end() && latent->is_object()) {
          (*latent)["inputs"]["batch_size"] = batch;
        }
      }
    }
    if (inputs.contains("seed")) {
      inputs["seed"] = seed;
    } else if (inputs.contains("noise_seed")) {
      inputs["noise_seed"] = seed;
    }
    if (steps > 0 && inputs.contains("steps")) {
      inputs["steps"] = steps;
    }
    if (cfg > 0 && inputs.contains("cfg")) {
      inputs["cfg"] = cfg;
    }
    if (!sampler.empty() && inputs.contains("sampler_name")) {
      inputs["sampler_name"] = sampler;
    }
    if (!scheduler.empty() && inputs.contains("scheduler")) {
      inputs["scheduler"] = scheduler;
    }
    if (denoise >= 0 && inputs.contains("denoise")) {
      inputs["denoise"] = denoise;
    }
    patched = true;
  }
  if (!patched) {
    if (error != nullptr) {
      *error = "workflow has no KSampler node";
    }
    return false;
  }
  if (!prompt_applied) {
    if (error != nullptr) {
      *error = "workflow has no CLIPTextEncode connected to KSampler.positive";
    }
    return false;
  }
  return true;
}

std::vector<nlohmann::json> workflow_list(const ToolContext& context) {
  std::vector<nlohmann::json> result;
  std::vector<std::string> seen;
  for (const auto& root : workflow_roots(context)) {
    std::error_code ec;
    if (!fs::is_directory(root, ec)) {
      continue;
    }
    for (const auto& entry : fs::directory_iterator(root, ec)) {
      if (ec) {
        break;
      }
      if (!entry.is_regular_file(ec) ||
          lower(entry.path().extension().string()) != ".json") {
        continue;
      }
      const std::string name = platform::path_to_utf8(entry.path().stem());
      if (std::find(seen.begin(), seen.end(), name) != seen.end()) {
        continue;
      }
      seen.push_back(name);
      result.push_back(
          {{"name", name},
           {"path", platform::path_to_utf8(entry.path())}});
    }
  }
  return result;
}

std::string configured_base_url(const ToolContext& context) {
  if (context.data_dir.empty()) {
    return {};
  }
  const fs::path path = context.data_dir / "config.json";
  std::lock_guard<std::mutex> guard(platform::config_file_mutex());
  std::ifstream stream(path, std::ios::binary);
  if (!stream) {
    return {};
  }
  const nlohmann::json document =
      nlohmann::json::parse(stream, nullptr, false);
  if (!document.is_object() || !document.contains("comfyuiBaseUrl") ||
      !document.at("comfyuiBaseUrl").is_string()) {
    return {};
  }
  return document.at("comfyuiBaseUrl").get<std::string>();
}

bool save_base_url(const ToolContext& context, const std::string& base_url,
                   std::string* error) {
  if (context.data_dir.empty()) {
    if (error != nullptr) {
      *error = "data directory is not configured";
    }
    return false;
  }
  std::error_code ec;
  fs::create_directories(context.data_dir, ec);
  const fs::path path = context.data_dir / "config.json";
  std::lock_guard<std::mutex> guard(platform::config_file_mutex());
  nlohmann::json document = nlohmann::json::object();
  std::ifstream stream(path, std::ios::binary);
  if (stream) {
    const nlohmann::json parsed =
        nlohmann::json::parse(stream, nullptr, false);
    if (parsed.is_object()) {
      document = parsed;
    }
  }
  document["comfyuiBaseUrl"] = base_url;
  std::string write_error;
  if (!platform::write_file_atomic(path, document.dump(2) + "\n",
                                   &write_error)) {
    if (error != nullptr) {
      *error = write_error.empty() ? "failed to write config.json"
                                   : write_error;
    }
    return false;
  }
  return true;
}

ToolResult comfyui_action(const nlohmann::json& arguments,
                          const ToolContext& context,
                          const ComfyUiToolDeps& deps) {
  if (deps.http == nullptr) {
    return ToolResult::failure("ComfyUI HTTP client is unavailable",
                               "comfyui_unavailable");
  }
  if (!arguments.is_object()) {
    return ToolResult::failure("comfyui expects an object",
                               "invalid_arguments");
  }
  const std::string action = string_field(arguments, "action", "generate");
  if (action == "config") {
    const std::string requested = string_field(arguments, "baseUrl");
    std::string current = configured_base_url(context);
    if (current.empty()) {
      current = deps.default_base_url;
    }
    if (requested.empty()) {
      return ToolResult::success(
          nlohmann::json({{"ok", true}, {"baseUrl", current}}).dump(2));
    }
    if (!is_loopback_url(requested)) {
      return ToolResult::failure(
          "comfyui baseUrl must be a loopback URL (127.0.0.1 / localhost / [::1])",
          "invalid_arguments");
    }
    std::string error;
    if (!save_base_url(context, requested, &error)) {
      return ToolResult::failure(error, "io_error");
    }
    return ToolResult::success(
        nlohmann::json({{"ok", true}, {"baseUrl", requested}}).dump(2));
  }
  if (action == "workflows") {
    return ToolResult::success(
        nlohmann::json({{"ok", true},
                        {"workflows", workflow_list(context)}})
            .dump(2));
  }
  if (action != "generate") {
    return ToolResult::failure("unknown comfyui action: " + action,
                               "invalid_arguments",
                               {"use action='config', 'workflows' or 'generate'"});
  }

  std::string base_url = string_field(arguments, "baseUrl");
  if (base_url.empty()) {
    base_url = configured_base_url(context);
  }
  if (base_url.empty()) {
    base_url = deps.default_base_url;
  }
  if (!is_loopback_url(base_url)) {
    return ToolResult::failure(
        "comfyui baseUrl must be a loopback URL (127.0.0.1 / localhost / [::1])",
        "invalid_arguments");
  }

  const std::string prompt = string_field(arguments, "prompt");
  if (prompt.empty()) {
    return ToolResult::failure("comfyui generate requires a non-empty prompt",
                               "invalid_arguments");
  }
  const std::string requested_workflow =
      string_field(arguments, "workflow", "z-image-turbo");
  std::string workflow_error;
  const fs::path workflow_path =
      resolve_workflow(context, requested_workflow, &workflow_error);
  if (workflow_path.empty()) {
    return ToolResult::failure(workflow_error, "workflow_not_found",
                               {"use action='workflows' to list workflows"});
  }
  std::ifstream workflow_stream(workflow_path, std::ios::binary);
  if (!workflow_stream) {
    return ToolResult::failure("failed to read workflow: " +
                                   platform::path_to_utf8(workflow_path),
                               "io_error");
  }
  std::ostringstream workflow_buffer;
  workflow_buffer << workflow_stream.rdbuf();
  nlohmann::json workflow =
      nlohmann::json::parse(workflow_buffer.str(), nullptr, false);
  if (workflow.is_discarded() || !workflow.is_object()) {
    return ToolResult::failure("workflow is not a JSON object",
                               "invalid_workflow");
  }

  const std::string negative_prompt =
      string_field(arguments, "negativePrompt");
  const std::string size = string_field(arguments, "size");
  int count = int_field(arguments, "n", 1);
  count = std::max(1, std::min(count, 4));
  int seed = int_field(arguments, "seed", -1);
  if (seed < 0) {
    seed = static_cast<int>(
        std::chrono::system_clock::now().time_since_epoch().count() &
        0x7fffffff);
  }
  const int steps = int_field(arguments, "steps", 0);
  const double cfg = number_field(arguments, "cfg", -1.0);
  const std::string sampler = string_field(arguments, "sampler");
  const std::string scheduler = string_field(arguments, "scheduler");
  const double denoise = number_field(arguments, "denoise", -1.0);
  if (!inject_workflow(&workflow, prompt, negative_prompt, size, count, seed,
                       steps, cfg, sampler, scheduler, denoise,
                       &workflow_error)) {
    return ToolResult::failure(workflow_error, "invalid_workflow");
  }

  const std::string client_id = "kantoku-" + timestamp_stem();
  nlohmann::json submit = {{"prompt", workflow}, {"client_id", client_id}};
  platform::HttpRequest request;
  request.method = "POST";
  request.url = join_url(base_url, "/prompt");
  request.timeout_ms = 30000;
  request.headers.emplace_back("Content-Type", "application/json");
  request.body = submit.dump();
  const platform::HttpResponse submitted = deps.http->send(request);
  if (!submitted.ok()) {
    return ToolResult::failure(
        submitted.error.empty()
            ? "ComfyUI /prompt failed (HTTP " +
                  std::to_string(submitted.status_code) + ")"
            : submitted.error,
        "comfyui_http_error");
  }
  const nlohmann::json submit_json =
      nlohmann::json::parse(submitted.body, nullptr, false);
  if (submit_json.is_discarded() || !submit_json.is_object()) {
    return ToolResult::failure("ComfyUI /prompt returned invalid JSON",
                               "comfyui_invalid_response");
  }
  if (submit_json.contains("node_errors") &&
      submit_json.at("node_errors").is_object() &&
      !submit_json.at("node_errors").empty()) {
    return ToolResult::failure(
        "ComfyUI rejected the workflow: " +
            submit_json.at("node_errors").dump(),
        "comfyui_workflow_error");
  }
  const std::string prompt_id = string_field(submit_json, "prompt_id");
  if (prompt_id.empty()) {
    return ToolResult::failure("ComfyUI did not return a prompt_id",
                               "comfyui_invalid_response");
  }

  int timeout_seconds = int_field(arguments, "timeoutSeconds", 600);
  timeout_seconds = std::max(10, std::min(timeout_seconds, 1800));
  const auto deadline = std::chrono::steady_clock::now() +
                        std::chrono::seconds(timeout_seconds);
  nlohmann::json history;
  bool completed = false;
  while (std::chrono::steady_clock::now() < deadline) {
    platform::HttpRequest poll;
    poll.method = "GET";
    poll.url = join_url(base_url, "/history/" + prompt_id);
    poll.timeout_ms = 15000;
    const platform::HttpResponse response = deps.http->send(poll);
    if (response.ok()) {
      const nlohmann::json parsed =
          nlohmann::json::parse(response.body, nullptr, false);
      if (parsed.is_object() && parsed.contains(prompt_id) &&
          parsed.at(prompt_id).is_object()) {
        history = parsed.at(prompt_id);
        if (history.contains("status") &&
            history.at("status").is_object()) {
          const nlohmann::json& status = history.at("status");
          const std::string state = string_field(status, "status_str");
          if (state == "error") {
            return ToolResult::failure(
                "ComfyUI execution failed: " + status.dump(),
                "comfyui_execution_error");
          }
          if (status.value("completed", false) || state == "success") {
            completed = true;
            break;
          }
        }
      }
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(250));
  }
  if (!completed) {
    return ToolResult::failure("ComfyUI generation timed out after " +
                                   std::to_string(timeout_seconds) + "s",
                               "comfyui_timeout");
  }

  std::vector<nlohmann::json> images;
  if (history.contains("outputs") && history.at("outputs").is_object()) {
    for (const auto& [node_id, node] : history.at("outputs").items()) {
      (void)node_id;
      if (!node.is_object() || !node.contains("images") ||
          !node.at("images").is_array()) {
        continue;
      }
      for (const auto& image : node.at("images")) {
        if (!image.is_object()) {
          continue;
        }
        const std::string filename = string_field(image, "filename");
        if (filename.empty()) {
          continue;
        }
        const std::string subfolder = string_field(image, "subfolder");
        const std::string type = string_field(image, "type", "output");
        platform::HttpRequest view;
        view.method = "GET";
        view.url = join_url(base_url,
                            "/view?filename=" + url_encode(filename) +
                                "&subfolder=" + url_encode(subfolder) +
                                "&type=" + url_encode(type));
        view.timeout_ms = 60000;
        const platform::HttpResponse downloaded = deps.http->send(view);
        if (!downloaded.ok()) {
          return ToolResult::failure(
              "failed to download a ComfyUI image: " +
                  (downloaded.error.empty()
                       ? "HTTP " + std::to_string(downloaded.status_code)
                       : downloaded.error),
              "comfyui_http_error");
        }
        images.push_back(
            {{"filename", filename}, {"bytes", downloaded.body.size()},
             {"data", downloaded.body}});
      }
    }
  }
  if (images.empty()) {
    return ToolResult::failure("ComfyUI completed without image outputs",
                               "comfyui_invalid_response");
  }

  std::string output_dir_text = string_field(arguments, "outputDir");
  if (output_dir_text.empty()) {
    output_dir_text = "out/comfyui";
  }
  fs::path output_dir = platform::path_from_utf8(output_dir_text);
  if (output_dir.is_relative()) {
    output_dir = context.workspace / output_dir;
  }
  std::string path_error;
  if (!path_within(context.workspace, output_dir)) {
    return ToolResult::failure("outputDir escapes the workspace",
                               "permission_denied");
  }
  if (!write_allowed(context, output_dir, &path_error)) {
    return ToolResult::failure(path_error, "permission_denied");
  }
  std::error_code ec;
  fs::create_directories(output_dir, ec);
  if (ec) {
    return ToolResult::failure("failed to create output directory: " +
                                   ec.message(),
                               "io_error");
  }

  const std::string stem =
      "comfyui-" + timestamp_stem() + "-" +
      safe_file_stem(workflow_path.stem().string());
  nlohmann::json saved = nlohmann::json::array();
  int index = 1;
  for (const auto& image : images) {
    std::string filename = string_field(image, "filename");
    std::string extension = lower(fs::path(filename).extension().string());
    if (extension != ".png" && extension != ".jpg" && extension != ".jpeg" &&
        extension != ".webp") {
      extension = ".png";
    }
    const fs::path output_path =
        output_dir / (stem + "-" + std::to_string(index) + extension);
    std::ofstream stream(output_path, std::ios::binary | std::ios::trunc);
    if (!stream) {
      return ToolResult::failure("failed to open output image: " +
                                     platform::path_to_utf8(output_path),
                                 "io_error");
    }
    const std::string& data = image.at("data").get_ref<const std::string&>();
    stream.write(data.data(), static_cast<std::streamsize>(data.size()));
    stream.close();
    if (!stream) {
      return ToolResult::failure("failed to write output image: " +
                                     platform::path_to_utf8(output_path),
                                 "io_error");
    }
    const fs::path relative = fs::relative(output_path, context.workspace, ec);
    saved.push_back(
        {{"path", platform::path_to_utf8(ec ? output_path : relative)},
         {"filename", filename},
         {"bytes", data.size()}});
    ++index;
  }

  return ToolResult::success(
      nlohmann::json({{"ok", true},
                      {"promptId", prompt_id},
                      {"workflow", platform::path_to_utf8(workflow_path)},
                      {"seed", seed},
                      {"images", std::move(saved)}})
          .dump(2));
}

}  // namespace

std::vector<ToolDefinition> make_comfyui_tools(ComfyUiToolDeps deps) {
  std::vector<ToolDefinition> tools;
  ToolDefinition comfyui;
  comfyui.name = "comfyui";
  comfyui.description =
      "Run a local ComfyUI workflow through the native API: POST /prompt, "
      "poll /history, download /view, and save images under out/comfyui. "
      "action='config' gets or sets the ComfyUI base URL (persisted in "
      "config.json); action='workflows' lists the bundled API-format "
      "workflows; action='generate' injects prompt/size/seed/steps/cfg/"
      "sampler into the workflow. Only loopback base URLs are accepted.";
  comfyui.parameters = {
      {"type", "object"},
      {"properties",
       {{"action",
         {{"type", "string"},
          {"enum", nlohmann::json::array({"config", "workflows", "generate"})},
          {"description", "Operation to run."}}},
        {"prompt",
         {{"type", "string"},
          {"description", "Image prompt. Required for generate."}}},
        {"workflow",
         {{"type", "string"},
          {"description",
           "Workflow name or JSON path (default z-image-turbo)."}}},
        {"negativePrompt", {{"type", "string"}}},
        {"size",
         {{"type", "string"},
          {"description", "WxH, e.g. 1024x1024 (default from the workflow)."}}},
        {"n", {{"type", "integer"}, {"minimum", 1}, {"maximum", 4}}},
        {"seed", {{"type", "integer"}}},
        {"steps", {{"type", "integer"}}},
        {"cfg", {{"type", "number"}}},
        {"sampler", {{"type", "string"}}},
        {"scheduler", {{"type", "string"}}},
        {"denoise", {{"type", "number"}}},
        {"outputDir",
         {{"type", "string"},
          {"description",
           "Relative output folder under the workspace (default out/comfyui)."}}},
        {"timeoutSeconds", {{"type", "integer"}, {"minimum", 10}}},
        {"baseUrl",
         {{"type", "string"},
          {"description",
           "Loopback ComfyUI URL. For action='config', omit to read or set to "
           "persist (default http://127.0.0.1:8188)."}}}}},
      {"required", nlohmann::json::array({"action"})},
      {"additionalProperties", false}};
  ComfyUiToolDeps handler_deps = std::move(deps);
  comfyui.handler = [handler_deps = std::move(handler_deps)](
                        const nlohmann::json& arguments,
                        const ToolContext& context) {
    return comfyui_action(arguments, context, handler_deps);
  };
  tools.push_back(std::move(comfyui));
  return tools;
}

void register_comfyui_tools(ToolRegistry& registry, ComfyUiToolDeps deps) {
  for (auto& tool : make_comfyui_tools(std::move(deps))) {
    registry.add(std::move(tool));
  }
}

}  // namespace kantoku::tools
