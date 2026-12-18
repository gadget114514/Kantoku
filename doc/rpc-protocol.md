# Kantoku RPC プロトコル (JSONL / JSON-RPC 2.0)

- バージョン: `1.0`（`protocolVersion`）
- 実装: `src/core/rpc/`（`RpcDispatcher` / `RpcLineServer`）
- 利用者: `kantoku-cli --mode rpc`（stdin/stdout）、WebView ネイティブブリッジ（設計書 7.1 節）、将来の MCP サーバー公開（設計書 9.3 節）

このプロトコルは、CLI・GUI・MCP サーバー公開で同じコマンド体系を使うための単一のメッセージスキーマである。JSON-RPC 2.0 のエンベロープ（`jsonrpc` / `id` / `method` / `params` / `result` / `error`）に従い、1 行 1 JSON ドキュメント（JSONL）で転送する。

---

## 1. トランスポート

| トランスポート | 入出力 | 備考 |
| :--- | :--- | :--- |
| CLI JSONL | `kantoku-cli --mode rpc` の stdin / stdout | Windows ではバイナリモードで LF を保つ。1 行 1 メッセージ。 |
| WebView ブリッジ | `PostWebMessageAsJson` と等価な文字列 | 同じ JSON ドキュメントを行単位ではなくメッセージ単位で送受信する。 |

- メッセージは UTF-8（BOM なし）の JSON オブジェクト 1 個。
- 空行は無視する。`\r\n` の `\r` は受け側で取り除く。
- サーバーは起動時に `event`（`server.ready`）を 1 件 push する。
- クライアントは `rpc.shutdown` を送るか、stdin を閉じる（EOF）まで接続を維持できる。

---

## 2. メッセージエンベロープ

### 2.1 Request

```json
{"jsonrpc":"2.0","id":1,"method":"session.list","params":{"projectId":"P-1"}}
```

| フィールド | 型 | 必須 | 説明 |
| :--- | :--- | :--- | :--- |
| `jsonrpc` | string | 任意（省略時 `"2.0"` 扱い） | 指定する場合は `"2.0"` のみ。 |
| `id` | string / number / null | 任意 | レスポンスにそのまま返す。省略すると通知（Notification）になり、レスポンスを返さない。 |
| `method` | string | 必須 | `namespace.action` 形式（例: `task.create`）。 |
| `params` | object / array / null | 任意 | 本プロトコルの全メソッドは名前付き引数（object）を取る。省略時は `{}`。 |

### 2.2 Response（成功）

```json
{"jsonrpc":"2.0","id":1,"result":{"sessions":[],"count":0}}
```

### 2.3 Response（エラー）

```json
{"jsonrpc":"2.0","id":1,"error":{"code":-32601,"message":"unknown method: foo.bar","data":{"method":"foo.bar"}}}
```

- `data` は任意。アプリケーションエラーでは `errorClass` / `nextActions` / `needsConfirmation` などを含む（後述）。

### 2.4 Event Push（通知）

`id` を持たない。イベント名は `params.type`、単調増加する `params.seq` が付く。

```json
{"jsonrpc":"2.0","method":"event","params":{"type":"agent.text_delta","seq":12,"sessionId":"sess_...","runId":"run-1","text":"Hello"}}
```

- イベントはレスポンスより先に出力されることがある（ストリーミングイベント）。
- 購読の概念はなく、接続中のクライアントへ全イベントが流れる。`params.type` でフィルタする。
- `seq` はサーバー内で単調増加する。欠番は「購読していないイベント」ではなく、イベントシンク未接続時の採番も含むため、順序判定にのみ使う。

---

## 3. エラーコード

| code | 名前 | 用途 |
| :--- | :--- | :--- |
| `-32700` | `parse_error` | 行が JSON として不正。`id` は `null`。 |
| `-32600` | `invalid_request` | エンベロープ不正（`method` 欠落など）。 |
| `-32601` | `method_not_found` | 未知のメソッド。 |
| `-32602` | `invalid_params` | 引数の型・必須項目・値が不正。 |
| `-32603` | `internal_error` | 想定外の内部例外。 |
| `-32000` | `application_error` | 一般的なアプリケーションエラー。 |
| `-32001` | `not_found` | Session / Task / Project / Escalation / Approval が見つからない。 |
| `-32002` | `conflict` | 状態遷移不正、依存関係の循環、二重回答など。 |
| `-32003` | `unsupported` | この接続では利用できない機能（例: MCP マネージャ未設定）。 |
| `-32004` | `approval_required` | ユーザー承認が必要（`needsConfirmation: true`）。 |
| `-32005` | `busy` | 実行中の処理と競合（例: 二重の agent 実行）。 |
| `-32006` | `timeout` | タイムアウト。 |

アプリケーションエラーの `data` 例:

```json
{"errorClass":"scope_outside_parent","nextActions":["confirm with the user","retry with approved=true"],"needsConfirmation":true}
```

---

## 4. 共通の慣習

- `sessionId` を省略できるメソッドは、直前に `session.create` / `session.use` で確立した既定 Session を使う。
- Session / Task / Project の ID はそれぞれ `sess_...` / `T-n` / `P-n`。
- パスは UTF-8 文字列。`workspace.status` が解決済みの `workspace` / `dataDir` を返す。
- 破壊的操作（`session.archive` など）は `approved: true` がない限り `-32004` を返す。
- エスカレーション回答には `rationale` が必須（設計書 6.4 節）。
- 成功レスポンスの `result` は、原則として対象エンティティの JSON か、`{ ok, ... }` 形式の操作結果。

---

## 5. メソッド一覧

### 5.1 `workspace.*`

| メソッド | params | result |
| :--- | :--- | :--- |
| `workspace.status` | なし | `workspace`, `dataDir`, `protocolVersion`, `model`, `sessionId`, `sessions`, `sessionRoots`, `projects`, `tasks`, `taskSummary`, `escalations`, `triage`, `pendingApprovals`, `mcpServers`, `agentConfigured`, `agent?` |
| `workspace.graph` | `projectId?` | `nodes[]`（SessionNode + `statusSymbol` / `statusLabel` / `unread`）, `edges[]`, `count` |

`workspace.status` はヘッダ表示（設計書 7.2 節）に必要な情報を 1 回で返す。

### 5.2 `project.*`

| メソッド | params | result |
| :--- | :--- | :--- |
| `project.list` | `ordered?`（既定 `true`） | `projects[]`（ピン留め先頭→更新順） |
| `project.get` | `projectId` | Project JSON |
| `project.create` | `title`, `goal?`, `projectId?` | 作成された Project JSON |
| `project.update` | `projectId`, `title?`, `goal?`, `status?`, `tasks?` | 更新後の Project JSON |
| `project.pin` | `projectId`, `pinned?`（既定 `true`）, `order?` | 更新後の Project JSON |
| `project.archive` | `projectId` | `{projectId, archived:true}` |
| `project.merge` | `sourceId`, `targetId` | `{sourceId, targetId, merged:true}`（Session の所属も付け替える） |

### 5.3 `session.*`

`session.create` / `fork` / `branch` / `switch` / `plan` / `move` / `send` / `publish` / `connect` / `disconnect` / `archive` は `SessionManager`（`src/core/supervisor/session_manager.*`）に委譲する。成功時は共通形式:

```json
{"ok":true,"needsConfirmation":false,"sessionId":"sess_...","errorClass":"","error":"","nextActions":[],"data":{...}}
```

| メソッド | 主な params | 備考 |
| :--- | :--- | :--- |
| `session.list` | `projectId?`, `parentSessionId?`, `includeArchived?` | `sessions[]`, `count`。各要素は `sessionId`, `parentSessionId`, `projectId`, `purpose`, `status`, `statusSymbol`, `statusLabel`, `unread`, `attention`, `taskIds`, `scope`, `depth`, `outputVersion`, `lastSeenOutputVersion`, `children`, `path`。 |
| `session.get` | `sessionId?` | `session`（ヘッダ）, `path`, `entryCount`, `activeLeaf`, `leafCount`, `usage`, `node?`, `info?`。 |
| `session.read` | `sessionId?`, `types?`, `limit?`（既定 50・末尾から）, `fromStart?` | `entries[]`（生エントリ）, `matched`, `total`, `activeLeaf`。 |
| `session.command.run` | `sessionId?`, `suggestionId`, `timeoutMs?`（既定 60000・最大 300000） | セッション内の `command_suggestion` エントリ（同じ `suggestionId`）をユーザー操作として実行する。`{ok, suggestionId, command, cwd, exitCode, output, timedOut, spawned, truncated, error?}`。存在しない ID や提案以外のエントリは `not_found`。 |
| `session.command.decide` | `suggestionId`, `decision`（`approved` / `always` / `denied`） | 危険コマンド承認待ち（`requiresApproval:true` の `command_suggestion`）に回答する。`approved` は今回だけ AI に実行を許可、`always` は `<data_dir>/command-allowlist.json` にコマンドを保存して今後も許可、`denied` は拒否。`{suggestionId, decision}` を返し `command.decided` イベントを発行する。待機中の提案が無ければ `not_found`。 |
| `session.output` | `sessionId?` | 最新の `session_output` エントリ: `found`, `entryId`, `version`, `output`。 |
| `session.use` | `sessionId` | 既定 Session を確立し未読を解除する。`{sessionId, path, default:true}`。 |
| `session.create` | `purpose`, `parentSessionId?`, `projectId?`, `scope?`, `ports?`, `taskIds?`, `message?`, `harness?` | 作成した Session が既定になる。`harness` はヘッダ既定として保存される。 |
| `session.fork` | `sessionId`, `entryId?` | 分岐コピーを作る。 |
| `session.branch` | `sessionId`, `entryId` | アクティブリーフを切り替える。 |
| `session.switch` | `sessionId` | Supervisor の現在 Session を切り替える。 |
| `session.rename` | `sessionId?`, `title` | Session の表示名（ヘッダ `title` とグラフ `purpose`）を変更する。空文字は拒否。 |
| `session.harness.get` | `sessionId?`, `leaf?` | `{sessionId, harness, source, entryId, leaf}`。`source` は `header` / `change` / `default`。 |
| `session.harness.set` | `sessionId?`, `harness`, `reason?` | `harness_change` エントリを追加する。実行中なら `{pending:true}` を返し、次ターンから適用する。 |
| `session.topic_shift.resolve` | `proposalId`, `accept` | 話題転換の提案を解決する。`accept:true` は子セッション（`parentSessionId` = 親）を作成し、そこで元の入力を実行する。`accept:false` は現セッションで実行し、クールダウンを開始する。結果は `agent.prompt` と同じ形式に `accepted` / `proposalId`（accept 時は `parentSessionId` / `childSessionId`）を加えたもの。 |
| `session.plan` | `plan` / `sessions`, `projectId?`, `goal?` | Session Plan を検証して一括作成する。 |
| `session.move` | `sessionId`, `projectId?` / `parentSessionId?` / `root:true`, `approved?` | 子孫ごと移動。循環は拒否。 |
| `session.send` | `sessionId?`, `message` | `in.instructions` に書き込み、下流を起床する。 |
| `session.publish` | `sessionId?`, `output`（`summary` 等） | ポートへ版付きで書き込み、接続先へ配信する。 |
| `session.connect` | `fromSession`, `toSession`, `fromPort?`, `toPort?`, `when?` | `fromSession` は `sourceSessionId`、`toSession` は `sessionId` の別名。 |
| `session.disconnect` | 同上 | 一致する edge を削除する。 |
| `session.archive` | `sessionId?`, `approved?`, `parentSessionId?` | 承認必須。子孫の扱いを `parentSessionId` で指定できる。 |
| `session.pin` | `sessionId?`, `pinned?`, `order?` | `{sessionId, pinned, pinOrder}`。 |
| `session.status` | `sessionId?`, `status` | `active` / `idle` / `dormant` / `archived`。 |

### 5.3.1 `harness.*`

| メソッド | params | result |
| :--- | :--- | :--- |
| `harness.list` | なし | `harnesses[]`（`id`, `label`, `driver`, `modelRole`, `tools{allow,deny}`, `permissions{write,writeScope,exec}`, `context`, `ui`）, `errors[]`（不正な定義の読み込みエラー） |

### 5.4 `port.*`

| メソッド | params | result |
| :--- | :--- | :--- |
| `port.list` | `sessionId?` | `in[]`, `out[]`, `outValues{}`, `inValues{}`, `missingRequired[]`, `requiredSatisfied` |
| `port.set` | `sessionId?`, `ports?` または `portName` + `portValue` | `session.ports` と同じ結果 |
| `port.publish` | `sessionId?`, `output` | `session.publish` の別名 |
| `port.connect` | `fromSession`, `toSession`, `fromPort?`, `toPort?` | `session.connect` の別名 |
| `port.disconnect` | 同上 | `session.disconnect` の別名 |

`outValues.<name>` は `{version, value, updatedAt}`、`inValues.<name>[]` は `{fromSession, port, version, value, at}`。

### 5.5 `task.*`

| メソッド | params | result |
| :--- | :--- | :--- |
| `task.list` | `status?`, `projectId?` | `tasks[]`, `summary`（`count`, `open`, `byStatus`） |
| `task.get` | `taskId` | Task JSON |
| `task.create` | `title`, `taskId?`, `projectId?`, `parentId?`, `priority?`, `dependsOn?`, `labels?`, `spec?`, `success?`, `execution?`, `status?` | 作成された Task JSON（ID 省略時は `T-n` を採番） |
| `task.update` | `taskId`, 任意の Task フィールド, `status?`, `actor?`, `reason?` | 更新後の Task JSON |
| `task.delete` | `taskId` | `{taskId, deleted:true}` |
| `task.status` | `taskId`, `status`, `actor?`, `reason?`, `complete?` | `{taskId, status}`。遷移不正は `-32002`。 |
| `task.depends.add` | `taskId`, `dependencyId` | `{taskId, dependencyId, action:"add"}` |
| `task.depends.remove` | `taskId`, `dependencyId` | `{taskId, dependencyId, action:"remove"}` |
| `task.import` | `markdown`, `overwrite?` | `{ok, importedIds[], errors[]}` |
| `task.events` | `limit?` | `events[]`, `total` |

Task JSON は設計書 6.2 節の形式（`id`, `projectId`, `parentId`, `title`, `status`, `priority`, `dependsOn`, `labels`, `linkedSessions`, `backend`, `spec`, `success`, `execution`, `artifacts`, `notes`, `createdAt`, `updatedAt`）。

### 5.6 `agent.*`

エージェント実行は `IAgentService`（`src/core/rpc/rpc_agent.h`）経由。CLI では `SessionAgentService` が実際の `AgentLoop` を回す。

| メソッド | params | result |
| :--- | :--- | :--- |
| `agent.prompt` | `prompt`, `sessionId?`, `model?`, `harness?`, `provider?`, `apiKeySpec?`, `allowedDirs?`, `allowedReadDirs?`, `allowedWriteDirs?`, `deniedDirs?`, `maxTurns?`, `runId?`, `skipTopicCheck?` | `runId`, `sessionId`, `status`, `text`, `turns`, `toolCalls`, `steeringConsumed`, `followupsConsumed`, `usage`, `error`。話題転換が提案された場合は実行せず `{status:"topic_shift_proposed", proposal:{proposalId,title,harness,confidence,prompt}}` を返す。 |
| `agent.steer` | `text`, `sessionId?` | `{ok, sessionId, action:"steer"}` |
| `agent.follow_up` | `text`, `sessionId?` | `{ok, sessionId, action:"follow_up", followUpId}`（`followUpId` は実行中のキュー項目を個別キャンセルするための ID） |
| `agent.follow_up_cancel` | `followUpId`, `sessionId?` | `{ok, sessionId, action:"follow_up_cancel", followUpId}`。指定した待機中 follow-up だけをキューから取り消す（実行中のターンは継続） |
| `agent.cancel` | `sessionId?` | `{ok, sessionId, action:"cancel"}`（実行中の停止と保留中の steering / follow-up の破棄。UI は follow-up のキュー表示をキャンセル済みとして保持する） |
| `agent.status` | なし | `configured`, `running`, `sessionId`, `runId`, `runs`, `activeRuns[]`（`activeRuns[]` には各実行の `followUps[]`（`id`, `text`）を含む） |

`agent.prompt` 実行中は以下が `event` としてストリームされる:

| type | 主な params |
| :--- | :--- |
| `agent.text_delta` | `runId`, `sessionId`, `text` |
| `agent.tool_call` | `runId`, `sessionId`, `tool`, `arguments` |
| `agent.tool_result` | `runId`, `sessionId`, `tool`, `detail`, `text` |
| `agent.command_suggestion` | `runId`, `sessionId`, `suggestionId`, `command`, `cwd`, `reason`, `tool`, `requiresApproval`。危険な `bash` コマンドは `requiresApproval:true` で承認カードを表示し、`suggest_command` ツールによる推薦コマンドは `requiresApproval:false` の実行／コピーカードを表示する。 |
| `agent.notice` | `runId`, `sessionId`, `name`, `detail`, `text`。`name:"follow_up"` の場合は消費したキュー項目の `followUpId` を含む。 |
| `agent.compaction` | `runId`, `sessionId`, `summary`, `tokensBefore`, `tokensAfter`, `text` |
| `agent.usage` | `runId`, `sessionId`, `usage`（`inputTokens`, `outputTokens`, `cacheReadTokens`, `cacheWriteTokens`, `totalTokens`） |
| `agent.done` | `runId`, `sessionId`, `status`（`completed` / `max_turns` / `error` / `empty`）, `text`, `turns`, `toolCalls`, `usage`, `error?` |

`agent.prompt` の `harness` は `session.harness.set` と同義で、`harness_change` エントリとして記録されてからそのターンが実行される。`harness` 省略時はセッションの実効ハーネス（`harness_change` → ヘッダ既定 → `coding`）を使う。

`agent.prompt` は実行前に話題転換の判定を行う（`skipTopicCheck: true` で省略）。提案時はイベント `session.topic_shift_proposed`（params: `sessionId`, `proposal`）を発行し、`session.topic_shift.resolve` で accept / reject を決める。accept の子セッションは親の cwd・権限ディレクトリを引き継ぎ、親の直近要約を ephemeral ブロックとして 1 回だけ受け取る。親には子を指す `label` エントリが残る。

### 5.7 `mcp.*`

`McpManager`（`src/core/mcp/mcp_manager.h`）が接続されている場合のみ有効。未接続は `-32003`。

| メソッド | params | result |
| :--- | :--- | :--- |
| `mcp.list` | なし | `servers[]`（`name`, `description`, `transport`, `enabled`, `connected`, `toolCount`, `processId`, `error`） |
| `mcp.enable` | `server` | `{server, enabled:true}`（stdio/HTTP/Named Pipe を常駐接続） |
| `mcp.disable` | `server` | `{server, enabled:false}` |
| `mcp.register` | `name`, `command?`, `args?`, `url?`, `pipe?`, `env?`, `description?`, `enable?` | `{ok, server, enabled}`（`mcp.json` へ保存し、既定で即有効化） |
| `mcp.tools` | なし | `tools[]`（`server`, `name`, `qualifiedName`, `description`, `inputSchema`, `readOnly`, `approval`） |
| `mcp.call` | `tool`（qualified name）, `arguments?`, `timeoutMs?`, `maxBytes?`, `fields?` | `McpToolResult` JSON（`ok`, `isError`, `text`, `structured`, `truncated`, `fullLogPath`, `error` 等） |

承認が必要な MCP ツールは、承認ハンドラが接続されていない限り `approval_required` エラーを返す。

### 5.8 `escalate.*`

| メソッド | params | result |
| :--- | :--- | :--- |
| `escalate.list` | `openOnly?` | `escalations[]` |
| `escalate.get` | `escalationId` | Escalation JSON |
| `escalate.create` | `taskId`, `question`, `guidance?`, `expect?`, `context?` | 作成された Escalation JSON |
| `escalate.answer` | `escalationId`, `answer`, `rationale`（必須） | 回答後の Escalation JSON |

Escalation JSON は `id`, `taskId`, `question`, `guidance`, `expect[]`, `context`, `answer`, `rationale`, `status`, `answered`, `createdAt`, `answeredAt`。`expect` が非空なら `answer` はその要素のいずれかでなければならない。

### 5.9 `triage.*`

| メソッド | params | result |
| :--- | :--- | :--- |
| `triage.list` | `taskId?` | `triage[]` |
| `triage.create` | `taskId`, `failureClass?`, `detail?`, `recommendations?` | 作成された TriageCard JSON |
| `triage.resolve` | `triageId`, `action`, `rationale?`, `actor?`, `model?` | `{triageId, taskId, action, ok}` |

`triage.resolve` の `action`:

| action | 効果 |
| :--- | :--- |
| `retry` | Task を `ready`（`blocked` なら `queued`）へ戻す。 |
| `retry_raise_timeout` | `execution.timeoutSec` を 2 倍（最大 86400）にしてから再投入。 |
| `switch_model` | `model` を `execution.model` に設定して再投入。 |
| `takeover` | 人間が引き取り `done` にする。 |
| `complete` | 理由付きで完了する。 |
| `cancel` | `cancelled` にする。 |
| `pause` | `paused` にする。 |

TriageCard JSON は `id`, `taskId`, `failureClass`, `detail`, `recommendations[]`, `createdAt`。

### 5.10 `usage.*` / `memory.*` / `workspace.*`

| メソッド | params | result |
| :--- | :--- | :--- |
| `usage.get` | `sessionId?` | `sessionId`, `sessions`, `totals`（`inputTokens`, `outputTokens`, `cacheReadTokens`, `cacheWriteTokens`, `totalTokens`, `cost`）, `byRole{}` |
| `memory.query` | `query?`, `taskId?`, `jobId?`, `limit?` | `{ok, available, documentCount, documentsConsidered, fragments[]}` |
| `workspace.list` | なし | `{ok, file, workspaces[]}`（`workspaces.json` 一覧） |
| `workspace.pin` | `path`, `pinned?`, `order?` | `{ok, path, pinned, workspaces[]}` |

### 5.10a `catalog.*`（プロバイダカタログ / オンボーディング）

`CatalogRpcService`（`src/core/rpc/rpc_catalog.*`）が `catalog_loaders.json`、`catalog/<source>.json`、`providers.override.json` を扱う。設定ディレクトリは既定で `platform::resolve_config_dir()`（Windows: `%LOCALAPPDATA%\\Kantoku`）。

| メソッド | params | result |
| :--- | :--- | :--- |
| `catalog.list_loaders` | なし | `{ok, path, catalogDir, loaders[], errors[], warnings[], providerCount, staged[]}`。各 loader は `name`, `enabled`, `program`, `args`, `timeoutSec`, `providerCount`, `lastUpdated`, `lastUpdatedMs`, `lastResult`。 |
| `catalog.load` | `names[]` または `all:true` | `{ok, results[], loaded, failed, unknown[], errors[]}`。各結果は `{name, ok, staged, diff{added,removed,changedLimits}, error, stderrTail, providerCount}`。実行中は `catalog.progress` イベントを push する。 |
| `catalog.commit` | `names[]` | `{ok, committed[], failed[], reloaded, reloadError, providerCount, warnings[]}`。ステージ済みファイルを `catalog/<name>.json` へ原子的に置換し、統合カタログを再読込する。 |
| `catalog.discard` | `names[]` | `{ok, discarded[], notStaged[]}` |
| `catalog.open_definition` | なし | `{ok, path, error}`。`catalog_loaders.json` が無ければテンプレートを作成して既定アプリで開く。 |
| `catalog.reload` | なし | `{ok, loaderCount, providerCount, warnings[], errors[], error}` |
| `catalog.providers` | `filter?` | `{ok, providers[], count, filtered, warnings[], cachePath, error?}`。`filter` は検索文字列、または `{text, openaiOnly, anthropicOnly, noKeyNeeded, hasKey, tools, anonymous}` のオブジェクト。各 provider は `id`, `name`, `tier`, `enabled`, `source`, `endpoints{openai,anthropic}`, `auth{type,anonymous,keyUrl,keyPrefix,env,signup,card,phone}`, `limits`, `pricing`, `free`（`full`/`trial`/`limited`/`unknown`）, `usable`, `unusableReason`, `models[]`（`id`, `context`, `tools`, `vision`, `tier`, `free`, `pricing`）, `hasKey`（`api_keys.json` に該当 provider のキーがある）, `envDetected`（`auth.env` が環境に設定済み）, `capability`（`capability_cache.json` の該当ノード、無ければ `null`）。 |
| `catalog.open_key_page` | `providerId` | `{ok, providerId, url, error}`。`auth.key_url` を既定ブラウザで開く。`https` 以外は拒否する。 |
| `catalog.set_key` | `providerId`, `key` | `{ok, providerId, hasKey, envDetected}`。キーは `api_keys.json`（`%USERPROFILE%\.kantoku\private`）にのみ保存し、レスポンスには決して返さない。 |
| `catalog.delete_key` | `providerId` | `{ok, providerId, deleted, hasKey, envDetected}` |
| `catalog.probe` | `providerId`, `model?` | `{ok, providerId, model, endpointKind, checks{models,chat,tools,streaming}, checkedAt, cacheError?}`。各 check は `{ok, error}`。`/models`、1 トークン応答、ツール呼び出し 1 回、ストリーミングを短いタイムアウトで試し、結果を `<config_dir>/capability_cache.json` に provider+model 単位で保存する。 |
| `catalog.use` | `providerId`, `model?` | `{ok, providerId, model, providerKind, baseUrl, apiKeySpec, applied, needsRestart, configPath, applyError?}`。`<data-dir>/config.json` の `provider` を更新する（Provider Setting タブと同じ保存形式）。`apiKeySpec` は保存済みキーなら `key:<id>`、環境変数検出時は `env:<NAME>`、匿名なら空。実行中の Agent に反映できた場合は `applied:true`、再起動が必要な場合は `needsRestart:true`。 |

`secrets.*`（API キー管理）:

| メソッド | params | result |
| :--- | :--- | :--- |
| `secrets.migrate_credentials` | なし | `{ok, migrated, providerIds[], error?}`。`<data-dir>/config.json` 内の旧 `cred:kantoku-<id>` 仕様を `api_keys.json`（`%USERPROFILE%\.kantoku\private`）へコピーし、`key:<id>` に切り替える。資格情報はキーファイルと config の両方を書き込めた後にのみ削除する。キーそのものは返さない。再実行しても移行対象が無ければ `migrated:0`。 |

`provider.*`（New Session ダイアログ / `/provider` / `/models` 用）:

| メソッド | params | result |
| :--- | :--- | :--- |
| `provider.list` | `filter?` | `{ok, providers[], count, usableCount, warnings[], error?}`。組み込み provider（`opencode`, `opencode-go`, `openai`, `anthropic`）と取り込み済みカタログ provider を 1 つの形にマージする。`filter` は検索文字列、または `{text, usableOnly, freeOnly}`。各 entry は `id`, `label`, `kind`（`openai`/`anthropic`）, `baseUrl`, `models[]`（`id`, `context`, `tools`, `vision`, `free`, `pricing`）, `apiKeySpec`（`key:<catalogId>` / 空（匿名）/ `env:<NAME>`（検出時）/ 組み込みの `opencode:<id>`・`key:<id>`・`cred:`・`env:`）, `origin`（`builtin` または `catalog:<source>`）, `catalogId`, `auth{kind,status,keyUrl,setupHint}`（kind は `opencode`/`key`/`cred`/`env`/`anonymous`）, `free`, `usable`, `unusableReason`, `hasKey`, `envDetected`, `capability`。ID が組み込みと衝突したカタログ provider は `<id>~<source>` に接尾辞される（組み込みが優先）。 |
| `provider.resolve` | `providerId`, `model?` | `{ok, providerId, entryId, kind, baseUrl, apiKeySpec, anonymous, headers{}, models[], model}`。New Session で選んだ entry を Agent 実行設定へ解決する。組み込み ID は `apply_provider_override` が担当するためエラーを返す。 |
| `provider.hide` | `providerId`, `hidden?` (default true) | `{ok, providerId, hidden, hiddenProviders}`. Removes (or restores) an entry from the provider pickers; persisted in config.json `hiddenProviders`. `provider.list` entries carry `hidden`; pass `includeHidden:false` to drop them server-side. |

`usable` の規則: カタログが匿名利用可（API キー不要）と言っている、または `api_keys.json` にその provider のキーがある場合のみ `true`。環境変数とプローブ結果は `usable` を変えない（バッジ・ヒント表示のみ）。組み込み provider は認証（OpenCode 認証 / `cred:` / `env:` / `key:`）が解決できる場合に `true`。`agent.prompt` は `provider` に `provider.list` の entry ID を受け取り、カタログ provider なら `kind`/`baseUrl`/`apiKeySpec` をここから解決する。

`capability_cache.json` の形式:

```json
{ "schema_version": 1,
  "providers": {
    "groq": {
      "updatedAt": "2026-12-12T10:00:00Z",
      "models": {
        "llama-3.3-70b-versatile": {
          "checkedAt": "2026-12-12T10:00:00Z",
          "ok": true,
          "checks": { "models": {"ok": true, "error": ""},
                      "chat": {"ok": true, "error": ""},
                      "tools": {"ok": true, "error": ""},
                      "streaming": {"ok": true, "error": ""} } } } } } }
```

### 5.11 `gui.*`（Windows GUI ホスト専用）

`kantoku.exe` の `main_windows.cpp` が WebView2 ブリッジ上で直接処理するローカル RPC（CLI `kantoku-cli --rpc` には含まれない）。

| メソッド | params | result |
| :--- | :--- | :--- |
| `gui.workspace.open` | `create?`, `initialDir?` | `{ok, workspace}` または `{ok:false, cancelled:true}` |
| `gui.folder.pick` | `title?`, `initialDir?` | `{ok:true, path}` または `{ok:false, cancelled:true}` |
| `gui.file.pick` | `title?`, `initialDir?`, `multiple?` | `{ok:true, paths[]}` または `{ok:false, cancelled:true}` |
| `gui.config.get` | なし | `{ok, providerKind, baseUrl, model, apiKeySpec, apiKeyResolved}` |
| `gui.config.save` | `providerKind`, `baseUrl?`, `model?`, `apiKeyInput?` | 保存し即時反映後の `{ok, providerKind, baseUrl, model, apiKeySpec, apiKeyResolved}` |
| `gui.state.get` | なし | `{ok, path, state: {lastActiveSessions, sessions, inputHistory, autoContext}}`（`<data-dir>/gui-state.json` を読込） |
| `gui.state.save` | `lastActiveSessions`, `sessions`, `inputHistory?`, `autoContext?` | `{ok, path}`（`<data-dir>/gui-state.json` へ保存） |
| `gui.claude_md.read` | `dir?` | `{ok, found, path, content}`（対象フォルダの `CLAUDE.md` を読込、最大 16 KB） |
| `gui.models.list` | `provider?` | `{ok, providerKind, model, models[], error}`（接続先 Provider のモデル一覧取得） |

`sessionId` を省略すると `sessions/` 配下の全 Session を合算する。`byRole` は `usage` エントリの `role`（`supervisor` / `design` / `compaction` 等）別の合計。

### 5.11 `approval.*`

| メソッド | params | result |
| :--- | :--- | :--- |
| `approval.list` | なし | `pending[]`, `decided[]`（各要素は `id`, `tool`, `arguments`, `reason`, `sessionId`, `outcome?`） |
| `approval.decide` | `approvalId`, `decision`（`approved` / `denied`） | `{approvalId, decision}` |

Supervisor ループが破壊的操作で承認待ちになると `pending` に積まれ、GUI / RPC から `approval.decide` で裁ける。

### 5.12 `rpc.*`

| メソッド | params | result |
| :--- | :--- | :--- |
| `rpc.ping` | なし | `{pong:true, protocolVersion, serverTime}` |
| `rpc.version` | なし | `{name, protocolVersion, jsonrpc, methods[]}` |
| `rpc.shutdown` | なし | `{ok:true, stopping:true}`。レスポンス後にサーバーが停止する。 |

---

## 6. イベントリファレンス

`event` の `params.type` 一覧（`seq` は全イベント共通）。

| ドメイン | type | 発火タイミング |
| :--- | :--- | :--- |
| サーバー | `server.ready` | 起動直後（`workspace`, `dataDir`, `sessionId`, `agentConfigured`, `mcpServers`）。 |
| サーバー | `server.warning` | 設定・Provider の初期化に失敗したが RPC は継続する。 |
| サーバー | `server.shutdown` | `rpc.shutdown` 受信。 |
| Session | `session.created` | `session.create` 成功。 |
| Session | `session.output` | `session.publish` / `port.publish` 成功。 |
| Session | `session.input` | `session.send` 成功。 |
| Session | `session.connected` / `session.disconnected` | `connect` / `disconnect`。 |
| Session | `session.moved` | `session.move`。 |
| Session | `session.archived` | `session.archive`。 |
| Session | `session.plan` | `session.plan`。 |
| Session | `session.ports` | `port.set`。 |
| Session | `session.pinned` | `session.pin`。 |
| Session | `session.status` | `session.status`。 |
| Session | `session.harness_changed` | `session.harness.set` / `agent.prompt`（`harness` 指定）。params は `sessionId`, `harness`, `previous`, `reason`, `pending`。 |
| Session | `session.topic_shift_proposed` | `agent.prompt` が別話題と判定した。params は `sessionId`, `proposal`（`proposalId`, `title`, `harness`, `confidence`, `prompt`）。 |
| Session | `session.lifecycle` | `idle` / `dormant` / `wake` / `seen` 等。 |
| Project | `project.created` / `project.updated` / `project.pinned` / `project.archived` / `project.merged` | 各 `project.*` 操作。 |
| Task | `task.created` / `task.updated` / `task.status` / `task.dependency` / `task.imported` / `task.deleted` | 各 `task.*` 操作。 |
| Agent | `agent.*` | 5.6 節のストリーミングイベント。 |
| MCP | `mcp.status` / `mcp.tool_result` | enable/disable、ツール呼び出し結果。 |
| Escalation | `escalation.created` / `escalation.answered` | `escalate.create` / `escalate.answer`。 |
| Triage | `triage.created` / `triage.resolved` | `triage.create` / `triage.resolve`。 |
| Catalog | `catalog.progress` | `catalog.load` 実行中。params は `name`, `index`, `total`, `state`（`running` / `done` / `failed`）, `ok`, `error`, `providerCount`。 |
| Approval | `approval.decided` | `approval.decide`。 |
| Command | `command.decided` | `session.command.decide`。params は `suggestionId`, `decision`。 |
| Supervisor | `supervisor.job_succeeded` / `supervisor.job_failed` / `supervisor.escalation_arrived` / `supervisor.triage_arrived` / `supervisor.approval_requested` / `supervisor.approval_decided` / `supervisor.user_message` / `supervisor.session_output` / `supervisor.timer_tick` | `RpcDispatcher::pump_events(source)` が `IEventSource`（`TaskWorkerRuntime` など）から転送。params は `eventId`, `taskId`, `jobId`, `detail`, `data`。 |

---

## 7. スレッディングとライフサイクル

- `RpcDispatcher::handle` は複数スレッドから呼べる。Session / Task / Project の状態操作は内部で直列化される。
- `agent.prompt` は実行中の `AgentLoop` を登録するため、別スレッドからの `agent.steer` / `agent.follow_up` / `agent.cancel` が届く。同一 Session に対する二重の `agent.prompt` は `conflict` エラーになる。
- `rpc.shutdown` は処理中のメッセージのレスポンスを返してから停止する。停止後に受信した行は処理しない。
- イベントシンクはサーバー（`RpcLineServer`）が所有する。ブリッジ先が変わった場合は `set_event_sink` で差し替える。
- Supervisor の実行イベントは `pump_events(IEventSource&)` で RPC イベントへ転送する。ホスト（GUI / CLI）が待機ループの中で定期的に呼ぶ。

---

## 8. バージョニング

- `protocolVersion` は破壊的変更時にメジャー、追加のみの場合はマイナーを上げる。
- メソッドの追加・イベントの追加は後方互換。既存メソッドの params / result からの削除・改名は破壊的変更とする。
- クライアントは未知のメソッド・イベント・フィールドを無視すること。

---

## 付録 A. エンベロープ JSON Schema

JSON-RPC バッチ（配列）は未対応。1 メッセージ = 1 オブジェクト。

```json
{
  "$schema": "https://json-schema.org/draft/2020-12/schema",
  "$id": "kantoku://rpc/envelope",
  "$defs": {
    "id": { "type": ["string", "number", "null"] },
    "request": {
      "type": "object",
      "required": ["method"],
      "properties": {
        "jsonrpc": { "const": "2.0" },
        "id": { "$ref": "#/$defs/id" },
        "method": { "type": "string", "minLength": 1 },
        "params": { "type": ["object", "array", "null"] }
      },
      "not": {
        "required": ["method"],
        "properties": { "method": { "const": "event" } }
      }
    },
    "error": {
      "type": "object",
      "required": ["code", "message"],
      "properties": {
        "code": { "type": "integer" },
        "message": { "type": "string" },
        "data": {}
      }
    },
    "response": {
      "type": "object",
      "required": ["jsonrpc", "id"],
      "properties": {
        "jsonrpc": { "const": "2.0" },
        "id": { "$ref": "#/$defs/id" },
        "result": {},
        "error": { "$ref": "#/$defs/error" }
      },
      "oneOf": [{ "required": ["result"] }, { "required": ["error"] }]
    },
    "event": {
      "type": "object",
      "required": ["jsonrpc", "method", "params"],
      "properties": {
        "jsonrpc": { "const": "2.0" },
        "method": { "const": "event" },
        "params": {
          "type": "object",
          "required": ["type", "seq"],
          "properties": {
            "type": { "type": "string", "minLength": 1 },
            "seq": { "type": "integer", "minimum": 1 }
          }
        }
      },
      "not": { "required": ["id"] }
    }
  },
  "oneOf": [
    { "$ref": "#/$defs/request" },
    { "$ref": "#/$defs/response" },
    { "$ref": "#/$defs/event" }
  ]
}
```

- リクエストは `id` を省略すると通知になる。
- `params` は本プロトコルではオブジェクト推奨（配列はメソッド側で拒否される）。
- レスポンスは `result` と `error` のどちらか一方のみを持つ。
- イベントは `id` を持たず、`method` は常に `"event"`。

