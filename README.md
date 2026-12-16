# Kantoku

[English](README.md) | [日本語](README-ja.md)

**Kantoku** is a native C++20 coding & supervisor agent harness with a Win32 + WebView2 three-pane desktop GUI (`kantoku.exe`) and a unified CLI / TUI / JSON-RPC / MCP server (`kantoku-cli.exe`).

[![Kantoku main window](doc/images/appmain.jpg)](doc/images/appmain.jpg)

## Features

- **Native Desktop GUI & Embedded WebView2**: Single-binary desktop app (`kantoku.exe`) with a three-pane layout (**Providers / Sessions / Tasks**, **Chat**, **Resources / Graph / PTY**), no local HTTP server required, and automatic window size/position save & restore.
- **Multi-Provider LLM Support & Unified Catalog**:
  - Built-in support for `opencode`, `opencode-go`, `openai`, and `anthropic` (loaded via `predefined-ai-apis` / `config/builtin-providers.json`), plus external free-AI provider catalog import and model probing.
  - API keys are stored in the user's private folder (`%USERPROFILE%\.kantoku\private\api_keys.json`) and referenced as `key:<provider>` (`env:` / `cred:` references still work); every agent tool is always denied access to that folder.
  - Active provider/model is selected from the left **Providers** tab with collapsible groups and pinned display.
- **Local LLM Endpoint**: Optional localhost-only HTTP endpoint (`127.0.0.1`) that serves an OpenAI / Anthropic compatible LLM backed by your configured provider/model, with automatic fallback to other usable free providers on error.
- **Minimal Core Toolset**: `read`, `write`, `edit`, `bash` (with UTF-8 output handling, raw log capture, and tail-first projection), `session` (`publish` structured output to the session graph), `comfyui` (local image generation), `mcp` (`list` / `enable` / `disable` / `register`), and `memory_query`.
- **Switchable Harnesses & Topic-Shift Detection**:
  - Each session runs under a harness (`supervisor` / `design` / `coding`) defining its system prompt, tool set, permissions, compaction, and loop limits as JSON data (built-ins plus overrides in `<data_dir>/harnesses/`), switchable from both RPC and the GUI harness switcher while preserving conversation history.
  - Topic-shift detection (`session.topic_shift_proposed`) renders an interactive **TOPIC SHIFT SUGGESTED** card in chat (`Continue here` or `New session`).
- **Multi-Level Collapsible Chat Timeline**:
  - Conversations (`Prompt` / `Reply`), auto-injected context sections (`[Session folders]`, `[Session info]`, `[CLAUDE.md]`, etc.), extracted URLs with copy buttons, tool calls/results, and system messages are organized into nested collapsible folds.
- **Session Graph & Auto Titles**:
  - Interactive session dependency graph editor (drag-and-drop layout persistence, reparenting/unparenting, port connections) and automatic LLM session title generation.
- **Granular File Access Control**:
  - **Global Settings** (Built-in Catalog, Catalog, Display Language `en` / `ja` / `es`, Auto-Send Text / Auto-Title, Global File Permissions, Proxy)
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
powershell -ExecutionPolicy Bypass -File scripts\package-windows.ps1 -Version 0.0.4
```

Or directly with Inno Setup 6 (`ISCC.exe`) after staging binaries into `dist\win64\`:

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
- [Adding a Local LLM Provider](doc/local-llm-provider.md)

## License

See [LICENSE](LICENSE).
