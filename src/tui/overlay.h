#pragma once

#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "tui/model.h"

namespace kantoku::tui {

enum class OverlayKind {
  CommandPalette,
  Workspace,
  Tree,
  Project,
  Move,
  Connect,
  Pin,
  Tasks,
  Graph,
  Triage,
  Mcp,
  Prune,
  Compact,
  Branch,
  Resume,
  Model,
  Help,
  Error,
};

std::string_view overlay_kind_name(OverlayKind kind);
std::optional<OverlayKind> overlay_kind_for_command(std::string_view name);

struct OverlayItem {
  std::string id;
  std::string label;
  std::string detail;
  std::string badge;
  bool checked = false;
  bool enabled = true;
};

struct Overlay {
  OverlayKind kind = OverlayKind::Help;
  std::string title;
  std::string hint;
  std::vector<OverlayItem> items;
  std::vector<std::string> lines;
  std::string context;
  int selected = 0;
  int scroll = 0;
  bool filterable = false;
  bool show_filter = false;
  bool show_checks = false;
  std::string filter;
};

std::vector<int> visible_overlay_indices(const Overlay& overlay);
std::vector<const OverlayItem*> visible_overlay_items(const Overlay& overlay);
const OverlayItem* selected_overlay_item(const Overlay& overlay);
OverlayItem* selected_overlay_item(Overlay& overlay);

Overlay make_overlay(OverlayKind kind, const TuiModel& model,
                     std::string argument = {});
Overlay make_command_palette(std::string filter = {});
Overlay make_help_overlay();
Overlay make_error_overlay(std::string message);

}  // namespace kantoku::tui
