#include <algorithm>
#include <filesystem>
#include <fstream>
#include <limits>
#include <string>

#include "core/project/graph.h"
#include "core/project/plan.h"
#include "core/project/ports.h"
#include "core/project/project.h"
#include "core/session/session.h"
#include "core/supervisor/session_manager.h"
#include "core/supervisor/supervisor_loop.h"
#include "core/tools/supervisor_tools.h"
#include "core/tools/tool_registry.h"
#include "test_support.h"

namespace fs = std::filesystem;
using kantoku::project::GraphEdge;
using kantoku::project::PortDefinition;
using kantoku::project::ProjectStore;
using kantoku::project::SessionNode;
using kantoku::project::SessionPlan;
using kantoku::project::WorkspaceGraph;
using kantoku::project::WorkspaceRegistry;
using kantoku::supervisor::ISupervisorLlm;
using kantoku::supervisor::SessionManageRequest;
using kantoku::supervisor::SessionManager;
using kantoku::supervisor::SessionManagerOptions;
using kantoku::supervisor::SupervisorLimits;
using kantoku::supervisor::SupervisorLoop;
using kantoku::supervisor::SupervisorLoopDeps;
using kantoku::supervisor::SupervisorLoopOptions;
using kantoku::supervisor::SupervisorPrompt;
using kantoku::supervisor::SupervisorResponse;
using kantoku::supervisor::SupervisorStopReason;

namespace {

fs::path fresh_root(const std::string& name) {
  const fs::path root = fs::path(KANTOKU_TEST_TEMP_DIR) / name;
  std::error_code code;
  fs::remove_all(root, code);
  fs::create_directories(root, code);
  return root;
}

void write_file(const fs::path& path, const std::string& content) {
  std::error_code code;
  fs::create_directories(path.parent_path(), code);
  std::ofstream stream(path, std::ios::binary | std::ios::trunc);
  stream << content;
}

bool contains(const std::string& text, const std::string& needle) {
  return text.find(needle) != std::string::npos;
}

bool has_session_input(const kantoku::session::Session& session,
                       const std::string& needle) {
  for (const auto& entry : session.entries()) {
    if (entry.type == kantoku::session::EntryType::SessionInput &&
        contains(entry.value.value("content", ""), needle)) {
      return true;
    }
  }
  return false;
}

void test_ports() {
  PortDefinition text;
  text.name = "note";
  text.kind = "text";
  CHECK(!kantoku::project::validate_port_value(text, "").ok);
  CHECK(kantoku::project::validate_port_value(text, "hello").ok);

  PortDefinition summary;
  summary.name = "sum";
  summary.kind = "summary";
  CHECK(!kantoku::project::validate_port_value(
             summary, std::string(5000, 'x'))
             .ok);
  CHECK(kantoku::project::validate_port_value(summary, "short").ok);

  PortDefinition decisions;
  decisions.name = "dec";
  decisions.kind = "decisions";
  CHECK(!kantoku::project::validate_port_value(
             decisions, nlohmann::json::array({nlohmann::json::object()}))
             .ok);
  CHECK(!kantoku::project::validate_port_value(
             decisions, nlohmann::json::array({{{"key", "k"}}}))
             .ok);
  const auto decision_ok = kantoku::project::validate_port_value(
      decisions, nlohmann::json::array(
                     {{{"decision", "keep"}, {"rationale", "because"}}}));
  CHECK(decision_ok.ok);
  CHECK_EQ(decision_ok.normalized.at(0).at("key").get<std::string>(),
           std::string("keep"));
  CHECK_EQ(decision_ok.normalized.at(0).at("rationale").get<std::string>(),
           std::string("because"));

  const fs::path root = fresh_root("ports");
  write_file(root / "out" / "a.txt", "payload");
  PortDefinition artifact;
  artifact.name = "files";
  artifact.kind = "artifact";
  artifact.glob = "out/*.txt";
  CHECK(kantoku::project::validate_port_value(artifact, "out/a.txt", root).ok);
  CHECK(!kantoku::project::validate_port_value(artifact, "out/b.txt", root).ok);
  CHECK(!kantoku::project::validate_port_value(artifact, "other/a.txt", root).ok);

  PortDefinition json_port;
  json_port.name = "payload";
  json_port.kind = "json";
  json_port.schema = {{"type", "object"},
                      {"required", nlohmann::json::array({"name"})}};
  CHECK(!kantoku::project::validate_port_value(json_port, {{"other", 1}}).ok);
  CHECK(kantoku::project::validate_port_value(json_port, {{"name", "x"}}).ok);

  PortDefinition text_target;
  text_target.name = "text";
  text_target.kind = "text";
  CHECK(kantoku::project::check_port_connection(summary, text_target).ok);
  CHECK(!kantoku::project::check_port_connection(artifact, text_target).ok);
  CHECK(kantoku::project::convert_port_value(
             decisions, summary, nlohmann::json::array({{{"key", "k"},
                                                        {"rationale", "r"}}}))
             .has_value());

  CHECK(kantoku::project::glob_matches("src/**", "src/auth/a.cpp"));
  CHECK(kantoku::project::glob_matches("src/*.cpp", "src/a.cpp"));
  CHECK(!kantoku::project::glob_matches("src/*.cpp", "src/auth/a.cpp"));
}

void test_project_store() {
  const fs::path root = fresh_root("projects");
  ProjectStore store(root);
  std::string error;
  CHECK(store.initialize(&error));
  const auto auth = store.create("Auth", "refresh auth", &error);
  CHECK(auth.has_value());
  const auto cli = store.create("CLI", "test the CLI", &error);
  CHECK(cli.has_value());
  CHECK(!store.create("", {}, &error).has_value());

  CHECK(store.set_pin(cli->id, true, 0, &error));
  auto ordered = store.ordered(&error);
  CHECK_EQ(ordered.front().id, cli->id);

  CHECK(store.update(auth->id,
                     {{"tasks", nlohmann::json::array({"T-1", "T-2"})}},
                     &error));
  CHECK(store.merge(auth->id, cli->id, &error));
  const auto merged = store.get(cli->id, &error);
  CHECK(merged.has_value());
  CHECK_EQ(merged->tasks.size(), std::size_t(2));
  const auto archived_source = store.get(auth->id, &error);
  CHECK(archived_source.has_value());
  CHECK_EQ(archived_source->status, std::string("archived"));

  CHECK(store.archive(cli->id, &error));
  const auto archived = store.get(cli->id, &error);
  CHECK(archived.has_value());
  CHECK_EQ(archived->status, std::string("archived"));
  CHECK(!archived->pinned);
}

void test_workspace_registry() {
  const fs::path root = fresh_root("workspaces");
  WorkspaceRegistry registry(root / "workspaces.json");
  std::string error;
  CHECK(registry.load(&error));
  registry.record_open("D:/one");
  registry.record_open("D:/two");
  registry.record_open("D:/three");
  registry.record_open("D:/one");  // most recent
  auto ordered = registry.ordered();
  CHECK_EQ(ordered.front().path, std::string("D:/one"));
  CHECK(registry.set_pin("D:/two", true, 0));
  ordered = registry.ordered();
  CHECK_EQ(ordered.front().path, std::string("D:/two"));
  CHECK(registry.save(&error));

  WorkspaceRegistry reloaded(root / "workspaces.json");
  CHECK(reloaded.load(&error));
  CHECK_EQ(reloaded.entries().size(), std::size_t(3));
  CHECK(reloaded.set_pin("D:/two", false));
  CHECK(reloaded.save(&error));
}

void test_graph() {
  const fs::path root = fresh_root("graph");
  const fs::path data = root / ".kantoku";
  fs::create_directories(data);
  WorkspaceGraph graph(data, root);
  std::string error;
  CHECK(graph.load(&error));
  CHECK_EQ(GraphEdge{}.when, std::string("every_publish"));

  SessionNode a;
  a.sessionId = "sess_a";
  a.projectId = "P-1";
  a.purpose = "A";
  a.updatedAt = "2026-01-01T00:00:03Z";
  graph.upsert(a);
  SessionNode b;
  b.sessionId = "sess_b";
  b.parentSessionId = "sess_a";
  b.purpose = "B";
  b.updatedAt = "2026-01-01T00:00:02Z";
  graph.upsert(b);
  SessionNode c;
  c.sessionId = "sess_c";
  c.purpose = "C";
  c.updatedAt = "2026-01-01T00:00:01Z";
  graph.upsert(c);

  CHECK_EQ(graph.project_of("sess_b"), std::string("P-1"));
  CHECK(graph.set_parent("sess_b", "sess_c", &error));
  CHECK(graph.project_of("sess_b").empty());
  CHECK(graph.set_parent("sess_b", "sess_a", &error));
  CHECK(!graph.set_parent("sess_a", "sess_b", &error));

  GraphEdge edge;
  edge.fromSession = "sess_a";
  edge.fromPort = "summary";
  edge.toSession = "sess_c";
  edge.toPort = "instructions";
  // Legacy alias for every_publish must keep delivering.
  edge.when = "first_publish";
  CHECK(graph.connect(edge, &error));
  GraphEdge bad;
  bad.fromSession = "sess_a";
  bad.fromPort = "artifacts";
  bad.toSession = "sess_c";
  bad.toPort = "instructions";
  CHECK(!graph.connect(bad, &error));

  GraphEdge c_to_b;
  c_to_b.fromSession = "sess_c";
  c_to_b.fromPort = "summary";
  c_to_b.toSession = "sess_b";
  c_to_b.toPort = "instructions";
  CHECK(graph.connect(c_to_b, &error));
  GraphEdge closes;
  closes.fromSession = "sess_b";
  closes.fromPort = "summary";
  closes.toSession = "sess_a";
  closes.toPort = "instructions";
  CHECK(!graph.connect(closes, &error));
  CHECK(contains(error, "cycle"));

  GraphEdge a_to_b;
  a_to_b.fromSession = "sess_a";
  a_to_b.fromPort = "summary";
  a_to_b.toSession = "sess_b";
  a_to_b.toPort = "instructions";
  CHECK_EQ(a_to_b.when, std::string("every_publish"));
  CHECK(graph.connect(a_to_b, &error));

  auto out = graph.publish("sess_a", {{"summary", "A-OUT-1"}});
  CHECK(out.ok);
  CHECK_EQ(out.outputVersion, 1);
  bool delivered_c = false;
  bool delivered_b = false;
  for (const auto& delivery : out.deliveries) {
    if (delivery.toSession == "sess_c") {
      delivered_c = true;
      CHECK(contains(delivery.content, "A-OUT-1"));
    }
    if (delivery.toSession == "sess_b") {
      delivered_b = true;
    }
  }
  CHECK(delivered_c);
  CHECK(delivered_b);

  out = graph.publish("sess_a", {{"summary", "A-OUT-2"}});
  CHECK(out.ok);
  CHECK_EQ(out.outputVersion, 2);
  bool saw_diff = false;
  bool saw_canonical_diff = false;
  for (const auto& delivery : out.deliveries) {
    if (delivery.toSession == "sess_c") {
      saw_diff = delivery.diff && contains(delivery.content, "A-OUT-2");
    }
    if (delivery.toSession == "sess_b") {
      saw_canonical_diff =
          delivery.diff && contains(delivery.content, "A-OUT-2");
    }
  }
  CHECK(saw_diff);
  CHECK(saw_canonical_diff);

  // Required input gates waking.
  PortDefinition required;
  required.name = "api";
  required.kind = "text";
  required.required = true;
  graph.find("sess_b")->inPorts.push_back(required);
  graph.set_status("sess_b", "idle");
  out = graph.publish("sess_a", {{"summary", "A-OUT-3"}});
  CHECK(!graph.missing_required("sess_b").empty());
  CHECK_EQ(graph.find("sess_b")->status, std::string("idle"));
  CHECK(graph.set_input("sess_b", "api", "TOKEN", "user", &error));
  CHECK(graph.required_satisfied("sess_b"));
  CHECK_EQ(graph.find("sess_b")->status, std::string("active"));

  graph.set_status("sess_b", "idle");
  graph.publish("sess_b", {{"summary", "B-OUT"}});
  graph.set_status("sess_b", "idle");
  CHECK_EQ(graph.status_symbol("sess_b"), std::string("*"));
  CHECK(graph.mark_seen("sess_b"));
  CHECK_EQ(graph.status_symbol("sess_b"), std::string("\u25cb"));
  graph.find("sess_c")->attention = true;
  CHECK_EQ(graph.status_symbol("sess_c"), std::string("!"));

  // Artifact ports with a glob are filled automatically from the workspace.
  PortDefinition artifact;
  artifact.name = "report";
  artifact.kind = "artifact";
  artifact.glob = "out/*.txt";
  graph.find("sess_c")->outPorts.push_back(artifact);
  write_file(root / "out" / "report.txt", "generated");
  const auto artifact_publish =
      graph.publish("sess_c", {{"summary", "artifact summary"}});
  CHECK(artifact_publish.ok);
  CHECK_EQ(graph.find("sess_c")->outValues.at("report").version, 1);

  // Invalid port values are re-prompted twice, then only that port escalates.
  PortDefinition strict;
  strict.name = "strict";
  strict.kind = "decisions";
  graph.find("sess_c")->outPorts.push_back(strict);
  const nlohmann::json bad_decisions = nlohmann::json::array({nlohmann::json::object()});
  std::map<std::string, nlohmann::json> mixed_ports;
  mixed_ports["summary"] = "kept";
  mixed_ports["strict"] = bad_decisions;
  const auto fail1 = graph.publish("sess_c", mixed_ports);
  CHECK(!fail1.ok);
  CHECK(fail1.reprompt);
  CHECK_EQ(fail1.error_class, std::string("port_validation_failed"));
  CHECK_EQ(graph.find("sess_c")->outValues.at("summary").value.get<std::string>(),
           std::string("kept"));
  std::map<std::string, nlohmann::json> strict_ports;
  strict_ports["strict"] = bad_decisions;
  const auto fail2 = graph.publish("sess_c", strict_ports);
  CHECK(!fail2.ok);
  CHECK(fail2.reprompt);
  const auto fail3 = graph.publish("sess_c", strict_ports);
  CHECK(!fail3.ok);
  CHECK(!fail3.reprompt);
  CHECK_EQ(fail3.error_class, std::string("port_escalated"));
  CHECK_EQ(fail3.escalatedPorts.size(), std::size_t(1));
  CHECK(graph.find("sess_c")->attention);

  // Dragged layout positions persist in graph.json and survive reload from
  // another data copy.
  CHECK(graph.set_layout("sess_a", 240.5, 135.0, &error));
  CHECK(graph.set_layout("sess_c", 480.0, 210.0, &error));
  CHECK(!graph.set_layout("missing_sess", 10.0, 20.0, &error));
  CHECK(!graph.set_layout("sess_a", 10.0, std::nullopt, &error));
  CHECK(!graph.set_layout("sess_a", std::numeric_limits<double>::quiet_NaN(),
                          20.0, &error));

  // Upserting metadata without layout coordinates preserves existing layout.
  SessionNode a_refresh;
  a_refresh.sessionId = "sess_a";
  a_refresh.projectId = "P-1";
  a_refresh.purpose = "A updated";
  graph.upsert(a_refresh);
  CHECK(graph.find("sess_a")->layoutX.has_value());
  CHECK_EQ(*graph.find("sess_a")->layoutX, 240.5);
  CHECK_EQ(*graph.find("sess_a")->layoutY, 135.0);

  CHECK(graph.save(&error));
  WorkspaceGraph reloaded(data, root);
  CHECK(reloaded.load(&error));
  CHECK_EQ(reloaded.nodes().size(), std::size_t(3));
  CHECK_EQ(reloaded.edges().size(), std::size_t(3));
  CHECK_EQ(reloaded.find("sess_a")->outValues.at("summary").version, 3);
  CHECK(reloaded.find("sess_a")->layoutX.has_value());
  CHECK(reloaded.find("sess_a")->layoutY.has_value());
  CHECK_EQ(*reloaded.find("sess_a")->layoutX, 240.5);
  CHECK_EQ(*reloaded.find("sess_a")->layoutY, 135.0);
  CHECK(!reloaded.find("sess_b")->layoutX.has_value());
  CHECK(!reloaded.find("sess_b")->layoutY.has_value());
  CHECK(reloaded.find("sess_c")->layoutX.has_value());
  CHECK_EQ(*reloaded.find("sess_c")->layoutX, 480.0);
  CHECK_EQ(*reloaded.find("sess_c")->layoutY, 210.0);

  // Copy graph.json into a separate data directory and reload to verify
  // positions survive moving/sharing across machines.
  const fs::path data_copy = root / ".kantoku-copy";
  fs::create_directories(data_copy);
  fs::copy_file(data / "graph.json", data_copy / "graph.json",
                fs::copy_options::overwrite_existing);
  WorkspaceGraph copied(data_copy, root);
  CHECK(copied.load(&error));
  CHECK(copied.find("sess_a")->layoutX.has_value());
  CHECK_EQ(*copied.find("sess_a")->layoutX, 240.5);
  CHECK_EQ(*copied.find("sess_a")->layoutY, 135.0);
  CHECK(copied.find("sess_c")->layoutX.has_value());
  CHECK_EQ(*copied.find("sess_c")->layoutX, 480.0);
  CHECK_EQ(*copied.find("sess_c")->layoutY, 210.0);

  // Clearing layouts removes layoutX/layoutY from graph.json.
  const auto cleared_p1 = copied.clear_layouts("P-1");
  CHECK_EQ(cleared_p1.size(), std::size_t(1));
  CHECK_EQ(cleared_p1[0], std::string("sess_a"));
  CHECK(!copied.find("sess_a")->layoutX.has_value());
  CHECK(copied.find("sess_c")->layoutX.has_value());
  CHECK(copied.set_layout("sess_c", std::nullopt, std::nullopt, &error));
  CHECK(copied.save(&error));
  WorkspaceGraph after_clear(data_copy, root);
  CHECK(after_clear.load(&error));
  CHECK(!after_clear.find("sess_a")->layoutX.has_value());
  CHECK(!after_clear.find("sess_c")->layoutX.has_value());
}

nlohmann::json valid_plan() {
  nlohmann::json s0 = {
      {"id", "s0"},
      {"purpose", "Auth"},
      {"scope", nlohmann::json::array({"src/auth/**"})},
  };
  s0["ports"] = {
      {"out", nlohmann::json::array(
                  {{{"name", "auth_api"}, {"kind", "summary"}}})}};
  nlohmann::json s1 = {
      {"id", "s1"},
      {"purpose", "Tests"},
      {"scope", nlohmann::json::array({"tests/**"})},
  };
  return {
      {"goal", "Build auth"},
      {"sessions", nlohmann::json::array({s0, s1})},
      {"edges", nlohmann::json::array({{{"from", "s0.out.auth_api"},
                                        {"to", "s1.in.instructions"},
                                        {"when", "first_publish"}}})},
  };
}

void test_plan() {
  SessionPlan plan;
  auto validation = kantoku::project::parse_session_plan(valid_plan(), &plan);
  CHECK(validation.ok);
  CHECK_EQ(plan.sessions.size(), std::size_t(2));
  CHECK_EQ(plan.edges.size(), std::size_t(1));

  auto invalid = valid_plan();
  invalid["sessions"][0]["purpose"] = "";
  validation = kantoku::project::parse_session_plan(invalid, &plan);
  CHECK(!validation.ok);
  CHECK(contains(validation.error, "purpose"));

  invalid = valid_plan();
  invalid["sessions"][1]["scope"] = nlohmann::json::array({"src/auth/**"});
  validation = kantoku::project::parse_session_plan(invalid, &plan);
  CHECK(!validation.ok);
  CHECK(contains(validation.error, "same scope"));

  invalid = valid_plan();
  invalid["edges"].push_back({{"from", "s1.out.summary"},
                              {"to", "s0.in.instructions"}});
  validation = kantoku::project::parse_session_plan(invalid, &plan);
  CHECK(!validation.ok);
  CHECK(contains(validation.error, "cycle"));

  invalid = valid_plan();
  invalid["edges"][0]["from"] = "s9.out.summary";
  validation = kantoku::project::parse_session_plan(invalid, &plan);
  CHECK(!validation.ok);
  CHECK(contains(validation.error, "unknown session"));
}

void test_session_manager_plan() {
  const fs::path root = fresh_root("manager-plan");
  kantoku::session::Session root_session =
      kantoku::session::Session::create_in(root, "root", root.string());
  SessionManagerOptions options;
  options.data_dir = root;
  options.workspace = root;
  SessionManager manager(options);
  manager.attach_root(root_session, "root purpose");

  SessionManageRequest plan_request;
  plan_request.action = "plan";
  plan_request.project_id = "P-1";
  plan_request.goal = "Build auth";
  plan_request.approved = true;
  plan_request.plan = valid_plan();
  const auto planned = manager.handle(plan_request, "supervisor", "split");
  CHECK(planned.ok);
  CHECK_EQ(planned.data.at("sessions").size(), std::size_t(2));
  const std::string session_a =
      planned.data.at("sessions").at(0).at("sessionId").get<std::string>();
  const std::string session_b =
      planned.data.at("sessions").at(1).at("sessionId").get<std::string>();
  CHECK(!session_a.empty());
  CHECK(!session_b.empty());
  CHECK(manager.projects().get("P-1").has_value());
  CHECK_EQ(manager.graph().find(session_a)->addedBy, std::string("plan"));

  SessionManageRequest publish;
  publish.action = "publish_output";
  publish.session_id = session_a;
  publish.output = {{"auth_api", "UPSTREAM-1"}};
  auto published = manager.handle(publish);
  CHECK(published.ok);
  auto child = manager.session(session_b);
  CHECK(child.has_value());
  CHECK(has_session_input(*child, "UPSTREAM-1"));

  publish.output = {{"auth_api", "UPSTREAM-2"}};
  published = manager.handle(publish);
  CHECK(published.ok);
  child = manager.session(session_b);
  CHECK(child.has_value());
  CHECK(has_session_input(*child, "changed"));
  CHECK(has_session_input(*child, "UPSTREAM-2"));

  // Dynamic session with projectId and ports.
  SessionManageRequest dynamic;
  dynamic.action = "create";
  dynamic.purpose = "Dynamic";
  dynamic.has_project_id = true;
  dynamic.project_id = "P-1";
  dynamic.ports = {
      {"in", nlohmann::json::array(
                 {{{"name", "api"}, {"kind", "text"}, {"required", true}}})}};
  const auto created = manager.handle(dynamic);
  CHECK(created.ok);
  CHECK_EQ(manager.graph().find(created.session_id)->addedBy,
           std::string("dynamic"));
  CHECK_EQ(manager.graph().project_of(created.session_id), std::string("P-1"));

  // Moving keeps the session intact and updates the project.
  std::string error;
  CHECK(manager.projects().create("Other", "other goal", &error));
  SessionManageRequest move;
  move.action = "move";
  move.session_id = session_b;
  move.has_project_id = true;
  move.project_id = "P-2";
  move.approved = true;
  const auto moved = manager.handle(move);
  CHECK(moved.ok);
  CHECK_EQ(manager.graph().project_of(session_b), std::string("P-2"));

  // Connections survive the move and still deliver across Projects.
  publish.output = {{"auth_api", "UPSTREAM-3"}};
  const auto cross_project = manager.handle(publish);
  CHECK(cross_project.ok);
  CHECK(has_session_input(*manager.session(session_b), "UPSTREAM-3"));

  // A session cannot move below its own descendant.
  SessionManageRequest spawn;
  spawn.action = "create";
  spawn.purpose = "Child of B";
  spawn.session_id = session_b;
  const auto spawned = manager.handle(spawn);
  CHECK(spawned.ok);
  SessionManageRequest bad_move;
  bad_move.action = "move";
  bad_move.session_id = session_b;
  bad_move.has_source_session_id = true;
  bad_move.source_session_id = spawned.session_id;
  const auto rejected = manager.handle(bad_move);
  CHECK(!rejected.ok);
  CHECK_EQ(rejected.error_class, std::string("invalid_move"));

  // Re-parenting notifies the old parent and catches the new parent up.
  SessionManageRequest second_parent;
  second_parent.action = "create";
  second_parent.purpose = "Second parent";
  second_parent.has_parent_session_id = true;
  second_parent.has_project_id = true;
  second_parent.project_id = "P-2";
  const auto p2 = manager.handle(second_parent);
  CHECK(p2.ok);
  SessionManageRequest reparent;
  reparent.action = "move";
  reparent.session_id = spawned.session_id;
  reparent.has_parent_session_id = true;
  reparent.parent_session_id = p2.session_id;
  reparent.approved = true;
  const auto reparented = manager.handle(reparent);
  CHECK(reparented.ok);
  CHECK(has_session_input(*manager.session(session_b), "CHILD LEFT"));
  CHECK(has_session_input(*manager.session(p2.session_id), "new child"));

  // Project completion puts the remaining sessions to sleep.
  SessionManageRequest complete;
  complete.action = "complete_project";
  complete.project_id = "P-2";
  const auto completed = manager.handle(complete);
  CHECK(completed.ok);
  CHECK_EQ(manager.graph().find(session_b)->status, std::string("dormant"));

  // Ports + manual input satisfy a required port.
  SessionManageRequest ports;
  ports.action = "ports";
  ports.session_id = created.session_id;
  ports.ports = {{"in", nlohmann::json::array(
                          {{{"name", "token"}, {"kind", "text"}, {"required", true}}})}};
  const auto port_result = manager.handle(ports);
  CHECK(port_result.ok);
  CHECK_EQ(manager.graph().missing_required(created.session_id).size(),
           std::size_t(1));
  SessionManageRequest port_set;
  port_set.action = "port_set";
  port_set.session_id = created.session_id;
  port_set.port_name = "token";
  port_set.port_value = "secret";
  const auto set_result = manager.handle(port_set);
  CHECK(set_result.ok);
  CHECK(manager.graph().required_satisfied(created.session_id));

  SessionManageRequest replan;
  replan.action = "replan";
  replan.project_id = "P-2";
  const auto replanned = manager.handle(replan);
  CHECK(replanned.ok);
  CHECK(replanned.data.at("sessions").size() >= 1);

  SessionManageRequest idle;
  idle.action = "mark_idle";
  idle.session_id = session_a;
  const auto idled = manager.handle(idle);
  CHECK(idled.ok);
  CHECK(idled.data.at("publishPrompt").get<bool>());

  SessionManageRequest complete_first;
  complete_first.action = "complete_project";
  complete_first.project_id = "P-1";
  const auto first_completed = manager.handle(complete_first);
  CHECK(first_completed.ok);
  CHECK_EQ(manager.graph().find(session_a)->status, std::string("dormant"));

  // A new manager restores the graph's sessions from disk.
  SessionManager resumed(options);
  CHECK(resumed.graph().find(session_b) != nullptr);
  CHECK(resumed.session(session_b).has_value());
}

struct ScriptedLlm : ISupervisorLlm {
  std::vector<SupervisorResponse> script;
  std::size_t index = 0;
  std::vector<SupervisorPrompt> prompts;

  SupervisorResponse respond(const SupervisorPrompt& prompt) override {
    prompts.push_back(prompt);
    if (index >= script.size()) {
      return {};
    }
    return script[index++];
  }
};

SupervisorResponse tool_response(const std::string& name,
                                 const nlohmann::json& arguments) {
  SupervisorResponse response;
  response.tool_calls.push_back({"call_1", name, arguments.dump()});
  return response;
}

SupervisorResponse text_response(const std::string& text) {
  SupervisorResponse response;
  response.text = text;
  return response;
}

void test_design_llm_handoff() {
  const fs::path root = fresh_root("design-handoff");
  auto root_session =
      kantoku::session::Session::create_in(root, "root", root.string());
  SessionManagerOptions options;
  options.data_dir = root;
  options.workspace = root;
  SessionManager manager(options);
  manager.attach_root(root_session, "root purpose");

  kantoku::tools::ToolRegistry tools;
  kantoku::tools::SupervisorToolDeps tool_deps;
  tool_deps.sessions = &manager;
  kantoku::tools::register_supervisor_tools(tools, tool_deps);

  ScriptedLlm supervisor_llm;
  supervisor_llm.script = {
      tool_response("session_manage",
                    {{"action", "plan"},
                     {"projectId", "P-1"},
                     {"goal", "Build auth"}}),
      text_response("plan created"),
  };

  nlohmann::json plan = {
      {"goal", "Build auth"},
      {"sessions",
       nlohmann::json::array(
           {{{"purpose", "Auth"},
             {"scope", nlohmann::json::array({"src/auth/**"})}},
            {{"purpose", "Tests"},
             {"scope", nlohmann::json::array({"tests/**"})}}})},
      {"edges", nlohmann::json::array({{{"from", "s0.out.summary"},
                                        {"to", "s1.in.instructions"}}})},
  };
  ScriptedLlm design_llm;
  design_llm.script = {text_response(plan.dump())};

  SupervisorLoopDeps deps;
  deps.llm = &supervisor_llm;
  deps.design_llm = &design_llm;
  deps.tools = &tools;
  deps.sessions = &manager;

  SupervisorLoopOptions loop_options;
  loop_options.goal = "Build auth";
  loop_options.current_session_id = root_session.header().id;
  loop_options.workspace = root;
  loop_options.data_dir = root;
  SupervisorLimits limits;
  limits.max_turns = 5;

  SupervisorLoop loop(deps, loop_options, limits);
  const auto result = loop.run();
  CHECK(result.reason == SupervisorStopReason::Final);
  CHECK_EQ(result.design_calls, 1);
  CHECK_EQ(design_llm.prompts.size(), std::size_t(1));
  CHECK_EQ(manager.graph().in_project("P-1").size(), std::size_t(2));

  // The raw design response is not replayed as an assistant turn.
  bool design_leaked = false;
  for (const auto& prompt : supervisor_llm.prompts) {
    for (const auto& message : prompt.messages) {
      if (message.role == "assistant" &&
          contains(message.content, "\"sessions\"")) {
        design_leaked = true;
      }
    }
  }
  CHECK(!design_leaked);
}

void test_unparent_preserves_project_across_reload() {
  const auto root = fresh_root("unparent");

  SessionManagerOptions options;
  options.workspace = root;
  options.data_dir = root;
  SessionManager manager(options);

  SessionManageRequest create_proj;
  create_proj.action = "project_create";
  create_proj.title = "Core";
  create_proj.goal = "Keep project on unparent";
  const auto proj = manager.handle(create_proj);
  CHECK(proj.ok);
  const std::string project_id =
      proj.data.at("project").at("id").get<std::string>();

  SessionManageRequest create_parent;
  create_parent.action = "create";
  create_parent.purpose = "Parent session";
  create_parent.has_parent_session_id = true;
  create_parent.has_project_id = true;
  create_parent.project_id = project_id;
  const auto parent = manager.handle(create_parent);
  CHECK(parent.ok);

  SessionManageRequest create_child;
  create_child.action = "create";
  create_child.purpose = "Child session";
  create_child.session_id = parent.session_id;
  const auto child = manager.handle(create_child);
  CHECK(child.ok);
  CHECK_EQ(manager.graph().find(child.session_id)->parentSessionId,
           parent.session_id);
  CHECK_EQ(manager.graph().project_of(child.session_id), project_id);

  // Unparent via empty parentSessionId: detaches from parent while keeping
  // the inherited projectId in both graph.json and the session header.
  SessionManageRequest unparent;
  unparent.action = "move";
  unparent.session_id = child.session_id;
  unparent.has_parent_session_id = true;
  unparent.parent_session_id = "";
  unparent.approved = true;
  const auto unparented = manager.handle(unparent);
  CHECK(unparented.ok);
  CHECK(unparented.data.at("parentSessionId").get<std::string>().empty());
  CHECK_EQ(unparented.data.at("projectId").get<std::string>(), project_id);
  CHECK(manager.graph().find(child.session_id)->parentSessionId.empty());
  CHECK_EQ(manager.graph().project_of(child.session_id), project_id);

  const auto saved_child = manager.session(child.session_id);
  CHECK(saved_child.has_value());
  if (saved_child.has_value()) {
    CHECK(saved_child->header().parentSessionId.empty());
    CHECK_EQ(saved_child->header().projectId, project_id);
  }

  // Reload in a fresh SessionManager: child stays unparented in the same project.
  SessionManager reloaded(options);
  const auto* reloaded_node = reloaded.graph().find(child.session_id);
  CHECK(reloaded_node != nullptr);
  if (reloaded_node != nullptr) {
    CHECK(reloaded_node->parentSessionId.empty());
    CHECK_EQ(reloaded.graph().project_of(child.session_id), project_id);
  }
  const auto reloaded_session = reloaded.session(child.session_id);
  CHECK(reloaded_session.has_value());
  if (reloaded_session.has_value()) {
    CHECK(reloaded_session->header().parentSessionId.empty());
    CHECK_EQ(reloaded_session->header().projectId, project_id);
  }
}

}  // namespace

int main() {
  test_ports();
  test_project_store();
  test_workspace_registry();
  test_graph();
  test_plan();
  test_session_manager_plan();
  test_design_llm_handoff();
  test_unparent_preserves_project_across_reload();
  return kantoku_test::failures() == 0 ? 0 : 1;
}
