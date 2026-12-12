# Kantoku

[English](README.md) | [日本語](README-ja.md)

**Kantoku** is a native C++20 coding & supervisor agent harness with a zero-server Win32 + WebView2 three-pane desktop GUI (`kantoku.exe`) and a unified CLI / TUI / JSON-RPC / MCP server (`kantoku-cli.exe`).

## Features

- **Native Desktop GUI & Embedded WebView2**: Single-binary desktop app (`kantoku.exe`) with a three-pane layout (Sessions/Tasks, Chat, Resources/Graph/PTY) and no local HTTP server required.
- **Multi-Provider LLM Support**: Built-in support for `opencode`, `opencode-go`, `openai`, and `anthropic`. API keys are stored as plain JSON in the user's private folder (`%USERPROFILE%\.kantoku\private\api_keys.json`) and referenced as `key:<provider>`; `env:` / `cred:` references still work. Every agent tool is always denied access to that folder.
- **Minimal Core Toolset**: `read`, `write`, `edit`, `bash` (with UTF-8 output handling, raw log capture, and tail-first projection), `mcp` (`list` / `enable` / `disable` / `register`), and `memory_query`.
- **Switchable Harnesses**: Each session runs under a harness (`supervisor` / `design` / `coding`) that defines its system prompt, tool set, permissions, compaction and loop limits as JSON data (built-ins plus overrides in `<data_dir>/harnesses/`). Harnesses can only narrow session permissions, and switching mid-session keeps the same conversation history. Exposed over RPC (`harness.list`, `session.harness.get` / `set`); the GUI switcher is in progress.
- **Granular File Access Control**:
  - **Global Settings** (`Provider Setting`, `Session Auto-Send`, `Global File Permissions`, UI Language: `en` / `ja` / `es`)
  - **Project Settings** (per-project title & Read/Write/Deny folder permissions)
  - **Session Permissions & Approvals** (multi-folder sessions, `Build`/`Plan` mode with `writableDir`, lazy-loading `🔒 Permissions` tree, and `ApprovalGate` with `Approve (Session)` & `Always Allow Folder`)
- **Productivity & Persistence**:
  - Slash commands (`/help`, `/new`, `/attach`, `/folder`, `/permissions`, `/mode`, `/model`, `/models`, `/provider`, `/mcp`, `/skill`, `/settings`, `/clear`, `/cancel`)
  - File attachments (`📎 Attach`), input history (`🕘 History`), and full session/UI state restoration via `.kantoku/gui-state.json`.
- **CLI, TUI & MCP Integration**:
  - `kantoku-cli` supports interactive TUI, single-prompt (`-p`), `supervise`, `--mode rpc`, `mcp <serve|list|enable|register>`, and `skill <list|load>`.

## Building from Source (Windows)

```powershell
cmake -S . -B build
cmake --build build --config Release
```

## Building the Windows Installer (Inno Setup 6)

```powershell
powershell -ExecutionPolicy Bypass -File scripts\package-windows.ps1
```

Or directly with Inno Setup 6 (`ISCC.exe`) after staging binaries into `installer\dist\win64\`:

```powershell
ISCC.exe installer\Kantoku.iss
```

The installer uses `images\appicon2.ico` (`images\appicon.ico` for `kantoku.exe`), supports English / Japanese / Spanish, and includes an option to add Kantoku to `PATH`.

## Documentation

- [UI & Provider Specification](doc/ui-and-provider-spec.md)
- [Basic Design](doc/basic-design.md)
- [JSON-RPC Protocol](doc/rpc-protocol.md)
- [Task Cards](doc/task-cards.md)
- [Harness Switching](doc/harness-switching-spec.md)
- [Free Provider Catalog & Routing](doc/free-provider-routing-spec.md)

## License

See [LICENSE](LICENSE).
