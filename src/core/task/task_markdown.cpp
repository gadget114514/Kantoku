#include "core/task/task.h"

#include <algorithm>
#include <cctype>
#include <set>
#include <sstream>

namespace kantoku::task {
namespace {

std::string trim_copy(std::string_view value) {
  std::size_t begin = 0;
  std::size_t end = value.size();
  while (begin < end &&
         std::isspace(static_cast<unsigned char>(value[begin])) != 0) {
    ++begin;
  }
  while (end > begin &&
         std::isspace(static_cast<unsigned char>(value[end - 1])) != 0) {
    --end;
  }
  return std::string(value.substr(begin, end - begin));
}

bool starts_with_ci(std::string_view text, std::string_view prefix) {
  if (text.size() < prefix.size()) {
    return false;
  }
  for (std::size_t i = 0; i < prefix.size(); ++i) {
    const unsigned char a = static_cast<unsigned char>(text[i]);
    const unsigned char b = static_cast<unsigned char>(prefix[i]);
    if (std::tolower(a) != std::tolower(b)) {
      return false;
    }
  }
  return true;
}

std::vector<std::string> split_dependencies(std::string_view text) {
  std::vector<std::string> deps;
  std::string current;
  auto flush = [&]() {
    const std::string item = trim_copy(current);
    if (!item.empty()) {
      deps.push_back(item);
    }
    current.clear();
  };
  for (char c : text) {
    if (c == ',' || c == ';' ||
        std::isspace(static_cast<unsigned char>(c)) != 0) {
      flush();
    } else {
      current.push_back(c);
    }
  }
  flush();
  return deps;
}

}  // namespace

std::vector<ParsedCard> parse_markdown_cards(std::string_view markdown,
                                             std::string* error) {
  std::vector<ParsedCard> cards;
  std::set<std::string> seen_ids;

  ParsedCard current;
  bool has_current = false;

  auto flush = [&]() {
    if (!has_current) {
      return;
    }
    current.body = trim_copy(current.body);
    cards.push_back(current);
    has_current = false;
  };

  std::istringstream stream{std::string(markdown)};
  std::string line;
  while (std::getline(stream, line)) {
    if (!line.empty() && line.back() == '\r') {
      line.pop_back();
    }
    const std::string trimmed = trim_copy(line);

    if (trimmed.rfind("## ", 0) == 0) {
      flush();
      std::string rest = trim_copy(std::string_view(trimmed).substr(3));
      if (rest.empty()) {
        if (error) {
          *error = "card heading is missing an id";
        }
        return {};
      }
      const std::size_t split = rest.find_first_of(" \t");
      std::string id = split == std::string::npos ? rest : rest.substr(0, split);
      std::string title =
          split == std::string::npos ? std::string() : trim_copy(rest.substr(split));
      if (id.empty()) {
        if (error) {
          *error = "card heading is missing an id";
        }
        return {};
      }
      if (!seen_ids.insert(id).second) {
        if (error) {
          *error = "duplicate card id: " + id;
        }
        return {};
      }
      current = ParsedCard{};
      current.id = id;
      current.title = title;
      has_current = true;
      continue;
    }

    if (!has_current) {
      continue;
    }

    std::string probe = trimmed;
    if (probe.rfind("- ", 0) == 0 || probe.rfind("* ", 0) == 0) {
      probe = trim_copy(std::string_view(probe).substr(2));
    }
    if (starts_with_ci(probe, "depends on:")) {
      const std::string tail = probe.substr(std::string("Depends on:").size());
      for (const auto& dependency : split_dependencies(tail)) {
        current.depends_on.push_back(dependency);
      }
      continue;
    }

    current.body += line;
    current.body.push_back('\n');
  }
  flush();

  if (cards.empty()) {
    if (error) {
      *error = "no cards found in markdown";
    }
    return {};
  }
  return cards;
}

}  // namespace kantoku::task
