#pragma once

#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include <nlohmann/json.hpp>

namespace kantoku::project {

// Port kinds from design §6.0.3.
enum class PortKind { Text, Summary, Decisions, Artifact, Json };

std::string_view port_kind_name(PortKind kind);
std::optional<PortKind> parse_port_kind(std::string_view name);

struct PortDefinition {
  std::string name;
  std::string kind = "text";
  bool required = false;
  std::string accept = "one";  // one | many (inputs only)
  std::string glob;           // artifact only
  nlohmann::json schema;      // json only
  std::string description;

  nlohmann::json to_json() const;
  static PortDefinition from_json(const nlohmann::json& value);
  bool is_builtin() const;
};

struct PortValidation {
  bool ok = true;
  std::string error;
  nlohmann::json normalized;
};

// Validates a value against a port definition (design §6.0.3 (4)).
PortValidation validate_port_value(const PortDefinition& port,
                                   const nlohmann::json& value,
                                   const std::filesystem::path& workspace = {});

struct ConnectCheck {
  bool ok = true;
  std::string error;
  std::string warning;
};

// Type compatibility between an output port and an input port
// (design §6.0.3 (5)).
ConnectCheck check_port_connection(const PortDefinition& from,
                                   const PortDefinition& to);

// Converts a value for a compatible connection.  Returns nullopt when the
// connection is not convertible.
std::optional<nlohmann::json> convert_port_value(
    const PortDefinition& from, const PortDefinition& to,
    const nlohmann::json& value);

// Renders the session_input text for an incoming port value
// (design §6.0.3 (6)).
std::string render_port_injection(const PortDefinition& port,
                                  const nlohmann::json& value,
                                  const std::string& from_session, int version);

std::vector<PortDefinition> builtin_input_ports();
std::vector<PortDefinition> builtin_output_ports();
std::optional<PortDefinition> find_builtin_port(const std::string& name);

// Minimal glob matching used by artifact ports: `*`, `**` and `?`.
bool glob_matches(std::string_view pattern, std::string_view path);

// Human readable one-line description used by BRIEF / tool results.
std::string describe_port(const PortDefinition& port);

}  // namespace kantoku::project
