# Regression suite

A data-driven regression runner: the runner is Python (standard library only),
the cases are JSON. It complements the C++ unit tests by exercising whole
components and real executables: the `kantoku-cli --mode rpc` JSONL server and
the Hancho work-backend dispatch path against a fake `hancho-cli`.

## Run

Build first, then either use ctest or run the script directly:

```sh
cmake --build build --config Debug
ctest --test-dir build -C Debug -R kantoku_regression --output-on-failure

python tests/regression/run_regression.py --build-dir build --config Debug
```

Options:

| Option | Meaning |
| --- | --- |
| `--build-dir` | CMake build directory (required). The runner looks for `kantoku-cli.exe` and `kantoku_regress_probe.exe` under `<build-dir>/<config>`. |
| `--config` | Build configuration, default `Debug`. |
| `--cases` | Case directory, default `tests/regression/cases`. |
| `--filter` | Only run cases whose `name` contains the substring. |
| `--verbose` | Print the spawned commands, requests, responses and probe output; temp directories are kept instead of deleted. |

The output is one `PASS|FAIL <name> (<ms>)` line per case, a diff for failures
and a final summary. The exit code is 1 when any case fails.

## Files

| Path | Purpose |
| --- | --- |
| `run_regression.py` | The runner (case loading, matching, process management). |
| `fake_hancho_cli.py` | A fake `hancho-cli` used by the dispatch cases. |
| `hancho_cli_grammar.json` | The argv grammar the fake validates against. |
| `probe_main.cpp` | `kantoku_regress_probe`: drives real C++ components and prints one JSON result. |
| `cases/*.json` | The cases. |

## Case file schema

```json
{
  "schema_version": 1,
  "cases": [
    { "name": "...", "kind": "rpc", "...": "..." }
  ]
}
```

Every case has a `name` (unique), a `kind` and an optional `timeout` in seconds
(default 60). The runner discovers every `*.json` file under `--cases`.

### `rpc` cases

Starts `kantoku-cli --mode rpc --data-dir <tmp>/.kantoku --dir <tmp>/workspace`
with a fresh data directory and workspace, then sends each step as one JSON-RPC
2.0 line and checks the response.

```json
{
  "name": "session harness get/set follows harness changes",
  "kind": "rpc",
  "fixture": { "notes/input.txt": "optional workspace files" },
  "steps": [
    {
      "request": { "method": "session.create",
                   "params": { "purpose": "demo", "harness": "design" } },
      "expect": { "result": { "ok": true, "sessionId": "$regex:^ses" } }
    },
    {
      "request": { "method": "session.harness.get",
                   "params": { "sessionId": "${steps.0.result.sessionId}" } },
      "expect": { "result": { "harness": "design" } }
    }
  ]
}
```

- `jsonrpc` (default `"2.0"`) and `id` (default: the 1-based step number) are
  filled in when omitted.
- `fixture` is an object of workspace-relative path to file content (a string
  is written verbatim, anything else as pretty JSON). A string value is treated
  as a directory under `tests/regression` to copy.
- `configFixture` is the same shape but is written under the case's isolated
  per-user config directory (`<tmp>/Kantoku`), for catalog / MCP definitions.
  The RPC child runs with `LOCALAPPDATA` (Windows) or `XDG_CONFIG_HOME`
  (POSIX) pointed at the case temp directory, so cases never touch the real
  user config.
- `env` adds environment variables to the RPC child. Values may reference
  `${tmp}`, `${workspace}`, `${dataDir}` and `${configDir}`.
- `expect` is matched against the whole response envelope, so
  `{"result": {...}}` and `{"error": {...}}` both work.
- Step references: `${steps.N.result.path.to.value}` resolves against the
  `result` member of step `N` (zero-based) of the same case. A reference may
  be the whole string or part of it.

### `hancho_cli` cases

Runs `kantoku_regress_probe hancho-dispatch --request <tmp>/request.json --cli
<python> fake_hancho_cli.py`, which builds a real `HanchoWorkBackend` and
dispatches one request through `hancho::make_cli_runner`. Every CLI call is
recorded by the fake.

```json
{
  "name": "bt dispatch creates a task then starts the tree",
  "kind": "hancho_cli",
  "request": { "title": "Fix parser", "goal": "Parse nested expressions",
               "bt": "tree.json" },
  "responses": { "task create": { "ok": true, "id": "task_1" },
                 "bt start":    { "ok": true, "id": "bt_1" } },
  "expect": {
    "ok": true,
    "ref": { "backend": "hancho", "id": "bt_1" },
    "calls": [
      { "verb": "task create",
        "globalFlags": { "$contains": ["--json", "--data-dir"] },
        "flags": { "--title": "Fix parser",
                   "--intent": "Parse nested expressions" } },
      { "verb": "bt start",
        "globalFlags": { "$contains": ["--json", "--data-dir"] },
        "flags": { "--file": "tree.json", "--task": "task_1" } }
    ]
  }
}
```

- `request` accepts the `DispatchRequest` fields: `taskIds`, `worker`, `model`,
  `backend`, `goal`, `title`, `queue`, `bt`, `sessionId`.
- `responses` is keyed by verb (for example `"task create"`) and is handed to
  the fake CLI; missing verbs answer `{"ok": true, "id": "task_1"}`.
- `expect.calls` is compared in order; each entry is subset-matched against a
  recorded call. A record contains `verb`, `argv`, `args`, `flags`,
  `positionals`, `globalFlags`, `json` and `dataDir`.
- `expect.ok`, `expect.ref` and `expect.error` are matched against the probe's
  JSON result.

The fake validates argv against `hancho_cli_grammar.json`: unknown verbs or
flags, missing required flags and wrong positional counts exit 2 with
`{"ok": false, "error": ...}` (which surfaces as a failed dispatch). Global
`--json` and `--data-dir` are accepted before or after the command.

## Matching rules

- Objects match as subsets: every expected key must exist and match.
- Arrays match positionally and must have the same length.
- `"$any"` matches any value.
- `"$regex:<pattern>"` matches a string searched by the regular expression.
- `{"$contains": [items...]}` matches an array containing every item (each
  item matched with these same rules).

## Adding a case

1. Pick the file for the area (or add `cases/<area>.json`) and append a case
   with a unique `name`.
2. For an `rpc` case, add one step per request. Use `$regex:` for ids and
   timestamps and a `${steps.N.result...}` reference to feed an earlier result
   into a later request.
3. For a `hancho_cli` case, describe the dispatch request and assert on the
   recorded calls. Add new verbs/flags to `hancho_cli_grammar.json` only when
   the real Hancho CLI has them (the grammar mirrors the CLI surface used by
   `src/core/hancho` and `src/core/supervisor/hancho_work_backend.cpp`).
4. Run with `--filter <part of the name> --verbose` until it passes, then run
   the whole suite.
