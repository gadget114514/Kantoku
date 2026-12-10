#include "core/exec/projection.h"

#include "core/exec/text.h"

namespace kantoku::exec {
namespace {

std::size_t utf8_suffix_start(std::string_view text, std::size_t max_bytes) {
  if (text.size() <= max_bytes) {
    return 0;
  }
  std::size_t start = text.size() - max_bytes;
  while (start < text.size() &&
         (static_cast<unsigned char>(text[start]) & 0xC0) == 0x80) {
    ++start;
  }
  return start;
}

std::string make_footer(std::size_t total_lines, std::size_t original_bytes,
                        const Path& full_log_path) {
  std::string footer = "\n[truncated: total ";
  footer += std::to_string(total_lines);
  footer += " lines, ";
  footer += std::to_string(original_bytes);
  footer += " bytes; full log: ";
  footer += full_log_path.empty() ? std::string("<none>")
                                  : full_log_path.string();
  footer += "]\n";
  return footer;
}

std::string cap_to_bytes(std::string text, std::size_t max_bytes) {
  if (max_bytes == 0 || text.size() <= max_bytes) {
    return text;
  }
  const std::size_t start = utf8_suffix_start(text, max_bytes);
  return text.substr(start);
}

nlohmann::json project_json(const nlohmann::json& source,
                            const std::vector<std::string>& fields,
                            bool* projected) {
  *projected = true;
  if (source.is_array()) {
    nlohmann::json out = nlohmann::json::array();
    for (const auto& item : source) {
      out.push_back(project_json(item, fields, projected));
    }
    return out;
  }
  if (!source.is_object()) {
    *projected = false;
    return source;
  }
  nlohmann::json out = nlohmann::json::object();
  bool found = false;
  for (const auto& field : fields) {
    if (source.contains(field)) {
      out[field] = source.at(field);
      found = true;
    }
  }
  if (!found) {
    *projected = false;
  }
  return out;
}

}  // namespace

nlohmann::json ProjectedOutput::to_json() const {
  nlohmann::json value;
  value["text"] = text;
  value["truncated"] = truncated;
  value["jsonProjected"] = json_projected;
  value["totalLines"] = total_lines;
  value["originalBytes"] = original_bytes;
  value["fullLogPath"] =
      full_log_path.empty() ? std::string() : full_log_path.string();
  return value;
}

ProjectedOutput project_output(std::string_view raw,
                               const ProjectionOptions& options) {
  ProjectedOutput result;
  result.full_log_path = options.full_log_path;
  result.original_bytes = raw.size();

  const std::string normalized = normalize_utf8_output(raw);

  if (options.json_projection && !options.json_fields.empty()) {
    try {
      const nlohmann::json parsed = nlohmann::json::parse(normalized);
      bool projected = false;
      const nlohmann::json selected =
          project_json(parsed, options.json_fields, &projected);
      if (projected) {
        result.text = selected.dump();
        result.json_projected = true;
        result.total_lines = 1;
        result.truncated = result.text.size() > options.max_bytes &&
                           options.max_bytes != 0;
        if (result.truncated) {
          result.text = cap_to_bytes(result.text, options.max_bytes);
        }
        return result;
      }
    } catch (const nlohmann::json::exception&) {
    }
  }

  const std::vector<std::string> lines = split_lines(normalized);
  result.total_lines = lines.size();

  std::string text = normalized;
  bool truncated = false;

  const std::size_t keep = options.head_lines + options.tail_lines;
  if (keep > 0 && lines.size() > keep) {
    std::string rebuilt;
    for (std::size_t i = 0; i < options.head_lines && i < lines.size(); ++i) {
      rebuilt += lines[i];
      rebuilt.push_back('\n');
    }
    const std::size_t omitted =
        lines.size() - options.head_lines - options.tail_lines;
    rebuilt += "... (";
    rebuilt += std::to_string(omitted);
    rebuilt += " lines omitted) ...\n";
    const std::size_t tail_start = lines.size() - options.tail_lines;
    for (std::size_t i = tail_start; i < lines.size(); ++i) {
      rebuilt += lines[i];
      rebuilt.push_back('\n');
    }
    text = std::move(rebuilt);
    truncated = true;
  }

  if (options.max_bytes != 0 && text.size() > options.max_bytes) {
    truncated = true;
  }

  if (truncated) {
    const std::string footer =
        make_footer(result.total_lines, result.original_bytes,
                    options.full_log_path);
    std::size_t budget = options.max_bytes;
    if (budget != 0 && budget <= footer.size()) {
      result.text = cap_to_bytes(text, budget);
    } else {
      if (budget != 0) {
        budget -= footer.size();
      }
      if (budget == 0) {
        result.text = std::move(text);
      } else {
        const std::size_t start = utf8_suffix_start(text, budget);
        result.text = text.substr(start);
        result.text += footer;
      }
    }
  } else {
    result.text = std::move(text);
  }

  result.truncated = truncated;
  if (options.max_bytes != 0 && result.text.size() > options.max_bytes) {
    result.text = cap_to_bytes(result.text, options.max_bytes);
  }
  return result;
}

}  // namespace kantoku::exec
