# Kantoku

[English](README.md) | [日本語](README-ja.md)

**Kantoku** is a native C++20 coding & supervisor agent harness with a Win32 + WebView2 three-pane desktop GUI (`kantoku.exe`) and a unified CLI / TUI / JSON-RPC / MCP server (`kantoku-cli.exe`).

[![Kantoku main window](doc/images/appmain.jpg)](doc/images/appmain.jpg)

## Features

- **Native Desktop GUI & Embedded WebView2**: Single-binary desktop app (`kantoku.exe`) with a three-pane layout (**Providers / Sessions / Files**, **Chat**, **Resources / Graph / Docs / Viewer / PTY**), no local HTTP server required, and automatic window size/position save & restore.
- **Session Groups**: Sessions are organized under groups (`+ New Group`) instead of projects. Sessions can be moved between groups by drag-and-drop or the session menu; group menus support pin, rename, merge, archive, and per-group file permissions.
- **Session Naming & Context Summary**: The session context menu can name a session with its own LLM (using that session's selected provider/model and summarizing its opening message) or summarize the conversation context on demand, immediately updating the context usage display.
- **Files, Viewer & Docs**: A lazy filesystem tree shows folder depth, supports Show in Explorer / Copy path, and previews text/images in the right-pane Viewer; the Docs tab lists Markdown files in compact rows with name, modified time, size, and full path.
- **Independent Session Runs, Background & Interrupt**: Agent runs are tracked per session, so multiple sessions can work concurrently. Steering/cancel target the selected session, and Interrupt stops the active run immediately without scheduling another LLM turn. Follow-up messages queued during a run can be cancelled individually from the queue list above the composer; interrupting cancels all queued items but keeps them visible as cancelled. The **Background** button (`agent.background`) detaches the active run, unlocks the session immediately for a new prompt, and delivers the completed result back to the parent session as a `session_input` report.
- **Workspace PTY**: The right-pane **PTY** tab runs one persistent workspace terminal rendered by **xterm.js** (`web/vendor/xterm`, raw PTY bytes over the JSON-RPC bridge), with ANSI/VT colors, SGR attributes, alternate screen, scrollback and IME/paste. Settings → **PTY** selects the shell (**PowerShell** / **bash**, on Windows auto-detecting Git Bash) or a custom shell command line. The PTY is shared across the workspace instead of per session.
- **Localization & About**: Settings (`設定`), right-pane tabs, and major navigation labels are localized (English / Japanese / Spanish); theme selection lives in Settings → Display, and the Version tab shows the app version and third-party copyright notices. Settings → Display also configures chat font size/line spacing, USER (default 0px), SUPERVISOR (default 10px), and `🛠️`/`⚡` (tool/activity, default 10px) indentation, hiding repeated SUPERVISOR / `[Chat]` / provider-model headers until they change (default ON), the target language for chat translation, and the approval request display mode (inline in chat by default, or dialog window). The Settings → **Context** tab configures the context window size in tokens (default 200k), persisting it to `config.json` (`compaction.contextWindow`) and applying it to the top bar / Resources `used / max` display and automatic context compaction. Each LLM reply has **Translate** and **Paraphrase** buttons that append the translated / translated-and-paraphrased text to the same message box asynchronously via the session's LLM, and the composer has a **Proofread** button that corrects the current prompt with the LLM.
- **Multi-Provider LLM Support & Unified Catalog**:
  - Built-in support for `opencode`, `opencode-go`, `openai`, and `anthropic` (loaded via `predefined-ai-apis` / `config/builtin-providers.json`), plus external free-AI provider catalog import and model probing.
  - API keys are stored in the user's private folder (`%USERPROFILE%\.kantoku\private\api_keys.json`) and referenced as `key:<provider>` (`env:` / `cred:` references still work); every agent tool is always denied access to that folder.
  - Active provider/model is selected from the left **Providers** tab with collapsible groups and pinned display.
- **Local LLM Endpoint**: Optional localhost-only HTTP endpoint (`127.0.0.1`) that serves an OpenAI / Anthropic compatible LLM backed by your configured provider/model, with automatic fallback to other usable free providers on error.
- **Minimal Core Toolset & Tool Plugins**: `read`, `write`, `edit`, `bash` (with UTF-8 output handling, raw log capture, and tail-first projection), `suggest` (shows a user-runnable command suggestion card), `session` (`publish` structured output to the session graph), `mcp` (`list` / `enable` / `disable` / `register`), `memory` (`query` subcommand searches past logs and session history), and `progress` (`set_plan` / `update_step` reports the LLM's user-facing intent and live step plan inside the Supervisor waiting box). Plugin folders are discovered by reading `plugin.json` and `.dll` / `.exe` / script files (`.py`, `.js`, `.ps1`, `.sh`, ...) are registered as tool plugins; `comfyui` (local image generation) ships as a bundled DLL plugin.
- **Command Suggestions & Dangerous Command Approval**: When the agent attempts a dangerous `bash` command, Kantoku does not run it automatically and instead shows a command card in chat with **Approve and run**, **Always allow**, **Deny**, and **Copy**. **Always allow** persists the command in `<data_dir>/command-allowlist.json`. Commands recommended by the AI via the `suggest` tool use the same card with **Run** / **Copy** buttons, and execution output is shown inline in the card.
- **Switchable Harnesses & Topic-Shift Detection**:
  - Each session runs under a harness (`supervisor` / `design` / `coding`) defining its system prompt, tool set, permissions, compaction, and loop limits as JSON data (built-ins plus overrides in `<data_dir>/harnesses/`), switchable from both RPC and the GUI harness switcher while preserving conversation history.
  - Topic-shift detection (`session.topic_shift_proposed`) renders an interactive **TOPIC SHIFT SUGGESTED** card in chat (`Continue here` or `New session`).
- **Multi-Level Collapsible Chat Timeline**:
  - Conversations (`Prompt` / `Reply`), auto-injected context sections (`[Session folders]`, `[Session info]`, `[CLAUDE.md]`, etc.), extracted URLs with copy buttons, tool calls/results, and system messages are organized into nested collapsible folds.
- **Session Graph & Auto Titles**:
  - Interactive session dependency graph editor (drag-and-drop layout persistence, reparenting/unparenting, port connections, and solid cubic Bezier edges with obstacle-avoiding routing that keeps lines clear of node boxes) and automatic LLM session title generation.
- **Granular File Access Control**:
  - **Global Settings** (Built-in Catalog, Catalog, Display Language `en` / `ja` / `es`, Auto-Send Text / Auto-Title, Global File Permissions, Proxy)
  - **Project Settings** (per-project title & Read/Write/Deny folder permissions)
  - **Session Permissions & Approvals** (multi-folder sessions, `Build`/`Plan` mode with `writableDir`, lazy-loading `🔒 Permissions` tree, and `ApprovalGate` with `Approve (Session)` & `Always Allow Folder`; approval requests render inline in chat by default or in a dialog, selectable in Settings → Display)
  - **Workspace Trust**: the top bar always shows a Trusted / Untrusted badge for the current workspace. Right-click the workspace button or badge to trust or untrust it; MCP configuration (`.kantoku/mcp.json`) reloads immediately on trust changes, and ignored workspace config is reported with its reason.
- **Productivity & Persistence**:
  - Slash commands (`/help`, `/new`, `/attach`, `/folder`, `/permissions`, `/mode`, `/model`, `/models`, `/provider`, `/mcp`, `/skill`, `/settings`, `/clear`, `/cancel`)
  - File attachments (`📎 Attach`), input history (`🕘 History`), and full session/UI state restoration via `.kantoku/gui-state.json`.
- **CLI, TUI & MCP Integration**:
  - `kantoku-cli` supports interactive TUI, single-prompt (`-p`), `supervise`, `--mode rpc`, `mcp <serve|list|enable|register>`, and `skill <list|load>`.

## Git Worktree Integration

When creating a session from a folder inside a Git repository, enable **Use a Git worktree** in the New Session dialog (off by default; non-Git folders fall back to a normal session).

- **Automatic branch & worktree**: Each session gets `<repo_root>/.worktrees/<session_id>` on a unique `wt/<session_id>` branch (a timestamp suffix is added on collision), starting from the repository's current branch/HEAD.
- **Clean parent checkout**: `.worktrees/` is appended to `.git/info/exclude` so the main checkout is not dirtied by worktrees.
- **Persistent session data**: The binding is stored in the session header under `worktree` with `session_id`, `mode` (`worktree` / `standard`), `repo_root`, `active_cwd`, `worktree_path`, `branch_name`, `base_branch`, `status`, and `created_at`.
- **Transparent working directory**: Agent tools and PTY shells run with the session's `cwd` (the worktree path in worktree mode, or the parent repository in standard mode).
- **Live status**: The chat header displays the bound branch name and dirty/clean state; the session context menu can copy the worktree path/branch, reveal the folder in Explorer, switch an existing session into a worktree, return to standard mode, or close and clean up the worktree.
- **Mid-session switching**: Switching standard → worktree stashes dirty parent changes and pops them into the new worktree. Returning worktree → standard supports merge into the base branch, carrying changes into the parent working tree, keeping the branch, or discarding; session-end cleanup asks how to handle uncommitted changes (commit / stash / discard).
- **Windows-safe cleanup**: The session `cwd` and live PTYs are moved back to the parent repository before removing the worktree directory.
- **Orphan recovery**: On startup, worktrees under `.worktrees/` that no active session owns are detected and can be pruned.
- **RPC methods**: `worktree.detect`, `worktree.status`, `worktree.attach`, `worktree.detach`, `worktree.close`, `worktree.orphans`, `worktree.prune`.
- Initialization hooks for linking/copying heavy folders (such as Unity `Library/` or `node_modules/`) are intentionally not included for now.

## Building from Source (Windows)

```powershell
cmake -S . -B build
cmake --build build --config Release
```

## Building the Windows Installer (Inno Setup 6)

```powershell
powershell -ExecutionPolicy Bypass -File scripts\package-windows.ps1 -Version 0.0.7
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
- [Tool Plugins (.dll / .exe / scripts)](doc/plugins.md)

## License

See [LICENSE](LICENSE).
