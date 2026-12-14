# Kantoku（監督）実装タスクカード

出典: [basic-design.md](./basic-design.md)（v1.0 Baseline ＋ Supervisor ハーネス設計議論の反映）

- 形式: Hancho `direction import` 互換（`## <番号> <タイトル>` + `Depends on:`）
- 進め方: Phase 0 → Phase 1 でヘッドレス＆TUI（`kantoku-cli`）を実用化し、Phase 2 で WebView GUI（`kantoku`）、Phase 3 で Hancho/MCP 連携、Phase 4 で Optional PTY と Linux/macOS 展開を行う。

## MVP トラック（最初に作る範囲）

設計書 §1.4 の MVP だけを先に作る。下記カードを「MVP 版」の範囲で実装し、範囲外の作業は各カードの本来の Phase に残す。

| 順 | カード | MVP 版で作るもの | MVP 版で作らないもの |
| :--- | :--- | :--- | :--- |
| 1 | `100-1` | CMake / MSVC、`kantoku_core` と `kantoku-cli`、`platform_windows.cpp`（UTF-8 パス・data-dir 解決・WinHTTP） | PTY オプション、ファイルロック |
| 2 | `100-2` | JSONL Session Store（直線履歴）、`compaction`、`usage`、`session_output` / `session_input` エントリ | 分岐・Fork、`context_edit`、`branch_summary`、`label` |
| 3 | `100-3` | OpenAI 互換 Provider（Streaming SSE・tool_calls・usage）、`--model` 優先、リトライ | Anthropic、モデル一覧検証、キャンセル |
| 4 | `100-4` | Context Assembler（静的 Prefix / 履歴 / Ephemeral BRIEF）、Agent Loop、`read`、閾値での LLM 要約、`kantoku-cli -p` | Steering / Follow-up、`skill_load`、機械的圧縮の前段、`ICompactor` 差し替え |
| 5 | `101-1` | Task / Card CRUD、`dependsOn`（循環検出）、状態 `queued` / `running` / `done` / `failed`、`exitCode` / `outputRegex` 検証 | Takeover、Markdown インポート、Escalation / Triage、制御系の状態 |
| 6 | `101-2` | Pipe Runner（Job Object・タイムアウト・`close_stdin`・UTF-8・環境変数フィルタ・外付け隔離ラッパー境界）、ログ全文保存（シークレットマスク付）、末尾優先トリミング＋上限バイト | `stream-json` 正規化、JSON フィールド射影 |
| 7 | `101-3` | `supervise` ループ（Task 完了 / 失敗で起床、待機中 LLM 呼び出しゼロ）、`SUPERVISOR BRIEF`（隔離レベル表示含む）、一手ずつの強制、Supervisor の Worker 化防止ガード（`exec` の短時間・読み取り限定・連続回数上限）、破壊的操作の `confirm`、LLM 同時リクエスト数／Worker 同時実行数の制御、`task_manage` / `dispatch` / `exec` / `session_manage` | Escalation、エラー正規化、ツール単位ポリシー設定、セッション作成提案 |
| 8 | `101-6` | Workspace 起点（Project なしで開始可）、Workspace・Project・Session のピン止め、子 Session の作成・親の付け替え・子 → 親の出力受け渡し・親 → 子の `send`、Project 区画の作成・`move`・`connect` / `disconnect`（CLI コマンド）、`graph.json`、Project（任意ゴール）、`plan` / 動的 `create` / `publish_output` / `switch`、`when` = `every_publish` / `manual`、`active` / `idle` / `dormant`、状態インジケーター（`kantoku-cli sessions` で記号表示）、ゴール達成判定、`kantoku-cli supervise --project` | カスタムポート（MVP は組み込みポートのみ）、`decision:` / `artifact:` 条件、差分通知、再計画の自動化 |
| 9 | `103-1` | MCP クライアント（stdio、ユーザー共通＋Workspace の `mcp.json`、`tools/list` / `tools/call`、ツール単位タイムアウト、承認ポリシー、出力射影、`mcp_enable` によるオンデマンド展開） | Named Pipe 常駐、Streamable HTTP、`progressToken` / キャンセル、ツール一覧キャッシュ |

- **MVP の完了条件**: モック Provider の統合テストと実 API（OpenAI 互換：ローカル Ollama またはクラウド）の両方で、Workspace を開いて `kantoku-cli supervise --project "<ゴール>"` が「Session 分割 → 各 Session で Task 投入・待機・失敗時再投入 → `publish_output` が `edges` で下流 Session に渡り起床 → ゴール達成で全 Session が `dormant`」まで完走し、Session の Project 間移動と Project をまたぐ接続が CLI から行え、`mcp.json` に設定した MCP サーバーのツールを `mcp_enable` で有効化して使える。
- MVP 後は 101-4（TUI）→ 102-x（GUI）→ 101-5 / 103-x → 104-x の順に、後回しにした機能を足す。

## 全体依存マップ

| Phase | カード | 概要 | Depends on |
| :--- | :--- | :--- | :--- |
| **Phase 0** | `100-1` | CMake + C++20 ビルド基盤と `platform/` 抽象境界（Win32） | — |
| | `100-2` | ツリー型 JSONL Session Store（Branch / `context_edit` / Compaction） | `100-1` |
| | `100-3` | LLM Provider レイヤ（Streaming SSE + モデル検証 + Usage 計測） | `100-1` |
| | `100-4` | 最小 Agent Loop・KV Cache 最適コンテキスト組立・`kantoku-cli -p` | `100-2, 100-3` |
| **Phase 1** | `101-1` | Task Store（Session 疎結合 DAG・検証条件・Escalation/Triage） | `100-1` |
| | `101-2` | Local Pipe Runner（Job Object・UTF-8/PS7・ストリーム正規化・出力射影） | `100-1` |
| | `101-3` | Supervisor Engine（圧縮ダイジェスト・`supervise` ループ・承認ポリシー・`session_manage`） | `100-4, 101-1, 101-2` |
| | `101-4` | `kantoku-cli tui`（ゼロ依存 VT 差分レンダラ・対話操作） | `101-3` |
| | `101-5` | RAG Recall（Worker 生出力の外部ストア索引・断片検索） | `101-2` |
| | `101-6` | Project Store & Session Planning（ゴール → Session 分割・動的追加・出力接続・入出力ポート・Workspace 起点の移動と接続・親子 Session） | `100-2, 101-1, 101-3` |
| **Phase 2** | `102-1` | JSONL RPC プロトコル & 共通コマンドディスパッチャ | `101-3, 101-6` |
| | `102-2` | Win32 + WebView2 ホストシェル & 埋め込みアセット・ネイティブブリッジ | `102-1` |
| | `102-3` | 3ペイン・タブ切替 WebView UI（Sessions/Tasks・Chat・Resources/PTY） | `102-2` |
| | `102-4` | GUI 監督操作（チェックボックス・分岐・`context_edit` 剪定・Usage メーター） | `102-3` |
| **Phase 3** | `103-1` | MCP クライアント（stdio は MVP、Named Pipe / Streamable HTTP・長期タイムアウト・キャッシュ） | `101-2, 101-3` |
| | `103-2` | Hancho ブリッジ（Task/Queue/BT/Triage/Usage/Memory 同期） | `101-3, 103-1` |
| | `103-3` | 圧縮戦略ルーター・差し替え可能コンポーネント・実タスク分布リプレイ評価 | `100-4, 101-3, 101-5` |
| | `103-4` | Kantoku の MCP サーバー公開（`kantoku-cli mcp serve`） | `102-1, 101-6` |
| **Phase 4** | `104-1` | Optional PTY モジュール `kantoku_pty`（Windows ConPTY + 共通 VT バッファ） | `100-1` |
| | `104-2` | GUI 右ペイン `PTY` タブ連携（Attach / Detach / ストリーム入出力） | `102-3, 104-1` |
| | `104-3` | POSIX 移植（`platform_posix.cpp`・POSIX PTY・Linux/macOS ビルド） | `101-4, 102-1, 104-1` |

---

## Phase 0: ビルド基盤とコア骨格

## 100-1 CMake + C++20 ビルド基盤と platform 抽象境界

- **目的**: Windows 優先・将来 Linux/macOS 移植可能な C++20/CMake プロジェクト骨格と、`src/platform/` の OS 抽象境界を確立する。
- **作業**:
  - ルート `CMakeLists.txt` を作成し、`kantoku_core`（静的ライブラリ）、`kantoku-cli`（実行ファイル）、`kantoku_tests`（単体テスト）のターゲットを定義する。
  - `KANTOKU_ENABLE_PTY` オプション（既定 `OFF`）を用意し、`kantoku_core` が PTY に依存しないことを構造上保証する。
  - `src/platform/platform.h` に OS 抽象インタフェース（UTF-8 パス変換、設定ディレクトリ解決、ファイルロック、固定 `data-dir` 解決、HTTP クライアント境界、環境変数／OS 資格情報ストアからのシークレット解決境界）を定義し、`src/platform/platform_windows.cpp`（Credential Manager 含む）を実装する。API キーやプライベートな機密データは Kantoku フォルダ配下に保存しない（設計書 9.1.1 節）。
  - JSON ライブラリ（`nlohmann/json` 等）とテストフレームワーク（CTest）を統合する。
- **触ってよいファイル**: `CMakeLists.txt`, `src/platform/**`, `src/cli/main.cpp`, `tests/**`
- **完了条件**: `cmake --build` と `ctest --output-on-failure` が Windows (MSVC) で通り、`kantoku-cli --version` が終了コード 0 で応答する。

## 100-2 ツリー型 JSONL Session Store

Depends on: 100-1

- **目的**: `pi` 参考の Append-only JSONL ツリー型セッション管理（分岐・Fork・非破壊 `context_edit`・Compaction・Usage 集計）を実装する。
- **作業**:
  - `<data-dir>/sessions/<ts>_<id>.jsonl` の読み書きと、`id` / `parentId` によるツリー構築・アクティブリーフ管理を実装する。
  - エントリ種別（`session`, `message`, `model_change`, `compaction`, `branch_summary`, `project_move`, `parent_change`, `session_input`, `session_output`, `context_edit`, `task_link`, `usage`, `label`）のシリアライズ／デシリアライズを実装する。
  - インプレース分岐（Branch）、別ファイルへの Fork/Clone、アクティブブランチからのモデルコンテキスト再構築（`compaction` の `firstKeptEntryId` 適用および `context_edit` の上書き・除外適用）を実装する。
  - Session 内・ブランチ別のトークン／コスト集計 API を実装する。
- **触ってよいファイル**: `src/core/session/**`, `tests/test_session*.cpp`, `CMakeLists.txt`
- **完了条件**: 分岐・巻き戻し・`context_edit`（生ログ不変かつコンテキスト反映）・`compaction`・`usage` 集計を網羅する単体テストがすべて pass する。

## 100-3 LLM Provider レイヤ（Streaming SSE + モデル検証 + Usage 計測）

Depends on: 100-1

- **目的**: OpenAI 互換 API および Anthropic Messages API に対する Streaming SSE クライアントと、起動時モデル検証・Usage 抽出を実装する。
- **作業**:
  - `IHttpClient`（Windows は WinHTTP または `libcurl`）上に SSE ストリーミングパーサを実装する。
  - OpenAI 互換（Chat Completions / tool_calls / usage）と Anthropic Messages（content blocks / tool_use / `cache_read_input_tokens`・`cache_creation_input_tokens`）の共通 `ILlmProvider` アダプタを実装する。
  - 起動時モデル検証（無効モデル検出と候補提示）および `--model` 最優先ルールを実装する。
  - API キーは環境変数または OS 資格情報ストア（`100-1` の境界）からのみ取得し、Kantoku フォルダ配下の設定・セッション・ログ・エラーメッセージに平文出力しない（自動マスク適用、設計書 9.1.1 節）。
  - キャンセル（Abort）とネットワーク一時障害のリトライ（指数バックオフ）を実装する。
- **触ってよいファイル**: `src/core/llm/**`, `src/platform/**`, `tests/test_llm*.cpp`, `CMakeLists.txt`
- **完了条件**: モック SSE ストリームを用いた単体テストで、テキスト・tool_call・cache usage・キャンセル・`--model` 優先順位がすべて pass する。

## 100-4 最小 Agent Loop・KV Cache 最適コンテキスト組立・kantoku-cli -p

Depends on: 100-2, 100-3

- **目的**: 静的 Prefix / Append-only 履歴 / Ephemeral 動的セクションの 3 層コンテキスト組立と、最小ツールセットで動作する Agent Loop を完成させ、`kantoku-cli -p` で会話できるようにする。
- **作業**:
  - 役割別モデル割り当て（設計書 1.5 節: `roles` の Design / Supervisor / Compaction、既定は同一モデル）と、役割ごとの `usage` 記録を実装する。
  - Context Assembler を実装し、静的 System Prefix の不変性と過去 Ephemeral Brief の自動除外を保証する。
  - Steering キュー（ターン途中割込）と Follow-up キュー（完了後投入）を備えた Agent Loop を実装する。
  - 最小組み込みツール登録機構（`read` 行範囲制限付、`skill_load` オンデマンド読込）と、Compaction 自動トリガー（コンテキスト窓の 70〜80%、設定可能）を実装する。
  - 圧縮エンドポイントを `ICompactor` として抽象化し、機械的圧縮（定型ログ除去・重複行折りたたみ・末尾優先切り詰め）→ 閾値超過時のみ LLM 要約、のハイブリッドを既定とする。LLM 要約先は OpenAI 互換エンドポイント（Ollama + Qwen 系などのローカル LLM／安価なクラウドモデル）を設定で差し替え可能にする。
  - `kantoku-cli -p "<prompt>"` および `--resume` / `--branch` / `--model` / `--data-dir` CLI オプションを接続する。
- **触ってよいファイル**: `src/core/agent/**`, `src/core/tools/**`, `src/cli/**`, `tests/test_agent*.cpp`, `CMakeLists.txt`
- **完了条件**: モック Provider を用いた統合テストで、ツール実行・Steering/Follow-up・Compaction（機械的のみで閾値未満に収まる場合は LLM を呼ばないことを含む）・セッション永続化＆再開が通り、`kantoku-cli -p` が実 API で 1 ターン完走できる。

---

## Phase 1: Supervisor コア・Task 管理・最小 TUI

## 101-1 Task Store（Session 疎結合 DAG・検証条件・Escalation/Triage）

Depends on: 100-1

- **目的**: Session と独立して永続化する柔軟な Task / Card 管理基盤と、Escalation / Triage のファーストクラスモデルを実装する。
- **作業**:
  - `<data-dir>/tasks/`（`index.json`, `<task-id>.json`, `events.jsonl`）の永続化と CRUD を実装する。
  - 階層化（`parentId`）、`dependsOn` DAG（循環検出付）、状態遷移（`draft`/`ready`/`queued`/`running`/`verifying`/`done`/`blocked`/`waiting_decision`/`paused`/`failed`/`cancelled`）、Takeover・手動完了時の後続 `blocked` 自動解除を実装する。
  - 機械的成功検証（`exitCode`, `filesNewer`, `outputRegex`, `outputSchema`）を実装する。
  - Escalation パケット（`question`, `guidance`, `expect[]`, `rationale` 必須回答）と Triage カード（失敗分類・推奨候補）を実装する。
  - Hancho 互換の Markdown カード一括インポート（`## <id> <title>`, `Depends on:`）を実装する。
- **触ってよいファイル**: `src/core/task/**`, `tests/test_task*.cpp`, `CMakeLists.txt`
- **完了条件**: DAG 依存解決・循環拒否・Takeover 後の後続解除・成功検証・Markdown インポート・Escalation 回答の単体テストがすべて pass する。

## 101-2 Local Pipe Runner（Job Object・UTF-8/PS7・ストリーム正規化・出力射影）

Depends on: 100-1

- **目的**: コア専用の Pipe 実行エンジン、Job Object ツリー kill、Worker `stream-json` 正規化、およびトークン節約のための出力射影エンジンを実装する。
- **作業**:
  - `IProcessRunner` の Windows 実装（`CreateProcessW` + Job Object `KILL_ON_JOB_CLOSE` + `close_stdin` 既定 + タイムアウト）を実装する。
  - 隔離境界（設計書 8.3 節）を実装する: L0（`host-guarded`: 環境変数フィルタによる API キー等の非継承・作業ディレクトリ固定・危険コマンド／ワークスペース外パスのルール検査）と、L1（`external-sandbox`: `sbx` 等の外付け隔離 CLI で Worker コマンドを包む `SandboxProfile` ラッパー）／L2（`worker-native`）の設定切替・現在レベルのメタデータ出力。
  - UTF-8（BOM 除去・LF 正規化）と PowerShell 7 (`pwsh`) 優先起動・JSON の標準入力／一時ファイル渡しを実装する。
  - 実行ログの `<data-dir>/logs/` 全文保存（シークレット自動マスク付）と、LLM 返却前の出力射影（JSON フィールド抽出・末尾優先トリミング・`max_bytes` 上限＋全文パス付記）を実装する。
  - `claude` / `opencode` / `codex` / `agy` の `stream-json` 出力を共通イベント（`text`, `tool_call`, `tool_result`, `usage`, `error`, `done`）へ正規化するアダプタを実装する。
- **触ってよいファイル**: `src/core/exec/**`, `src/platform/**`, `tests/test_exec*.cpp`, `CMakeLists.txt`
- **完了条件**: 子・孫プロセスのツリー kill 確認、タイムアウト強制終了、出力射影（末尾保持＋上限カット）、`stream-json` 正規化のテストがすべて pass する。

## 101-3 Supervisor Engine（圧縮ダイジェスト・supervise ループ・承認ポリシー・session_manage）

Depends on: 100-4, 101-1, 101-2

- **目的**: Supervisor LLM 特化の心臓部（圧縮ダイジェスト自動注入、イベント駆動 `supervise` ループ、破壊的操作の承認ガード、統合コスト集計）を実装する。
- **作業**:
  - `SUPERVISOR BRIEF` 生成器を実装する（Open Task・稼働中 Worker・現在の隔離レベル・Escalation・Triage・Supervisor+Worker 合算 Usage を 300〜600 tokens 以内に圧縮し、毎ターン＆`--resume` 時に Ephemeral 注入）。
  - イベント駆動 `supervise` ループを実装する（並列投入 → 待機中は LLM 呼び出しゼロ → 完了/失敗/Escalation/Triage 到着で自動起床 → 全 Task 終端で停止）。
  - ツール単位の `allow` / `confirm` / `deny` ポリシーエンジンと承認待ちイベントを実装する。
  - `exec` / `task_manage` / `dispatch` / `resolve` / `memory_query` の Supervisor 組み込みツールとエラー正規化（`error_class`, `next_actions`）を接続する。
  - **Supervisor の Worker 化防止ガード**（設計書 8.3 節）を実装する: `write`/`edit` ツールを持たず、`exec` に短時間タイムアウト上限（既定 15 秒）・書き込み／破壊／ビルド系コマンド拒否（`supervisor_boundary_violation` で `dispatch` へ誘導）・連続 `read`/`exec` 回数上限を適用する。
  - 「一手ずつ」プロトコルをハーネス側で強制する（設計書 3.5/3.6 節）: 応答の厳格パース、1 ターン 1 アクション検証（複数アクション・スキーマ不一致・空応答の検出）、修正要求の自動再プロンプト（最大 1〜2 回、超過で Escalation）、最大ターン数・連続同一アクション・予算上限によるループ停止。
  - Worker の生出力は Supervisor に直接渡さず、射影・要約した結果のみを次ターンへフィードバックする。
  - `session_manage` ツール（`create` / `fork` / `branch` / `switch` / `publish_output` / `archive`）を接続する（設計書 5.4 節）。LLM は `purpose`・`taskIds` 等の最小引数のみ指定し、初期コンテキスト（親要約・`task_link`・目的）はハーネスが組み立てる。Session 数は無制限・分岐深さの上限超過のみ Escalation、LLM 同時リクエスト数（Provider ごと、既定 2）と Worker 同時実行ジョブ数（既定 4）の順番待ち制御、BRIEF への active / 順番待ち件数の表示、子セッションから親へは `publish_output` の出力のみを戻すこと、`archive` の `confirm` ポリシー、`actor`・`rationale` 付き監査記録を実装する。
  - Compaction の頻発・無関係 Task の混在・調査トークン超過を検出し、`SUPERVISOR BRIEF` にセッション作成提案を載せる。
- **触ってよいファイル**: `src/core/supervisor/**`, `src/core/tools/**`, `src/cli/**`, `tests/test_supervisor*.cpp`, `CMakeLists.txt`
- **完了条件**: `kantoku-cli supervise` の自動テストで「Task 作成 → 並列投入 → スリープ待機 → 失敗検知＆起床 → リトライ → 完了」、承認ガード発動、不正応答（複数アクション・パース不能）に対する再プロンプト→Escalation とループ停止条件、および LLM によるセッション作成→子セッションの `publish_output` で親へ要約が戻る流れと、LLM 同時リクエスト・Worker 同時実行の上限超過時に順番待ちになることが確認できる。

## 101-4 kantoku-cli tui（ゼロ依存 VT 差分レンダラ・対話操作）

Depends on: 101-3

- **目的**: GUI なし環境・SSH・Linux/macOS でも主力として使える軽量 TUI を `kantoku-cli tui` に実装する。
- **作業**:
  - 外部ライブラリなしの VT100/ANSI 差分レンダラ（Win32 Console VT Mode 対応、Alternate Screen、リサイズ追従）を実装する。
  - 上部ヘッダ（モデル・モード・Supervisor/Worker 合算トークン＆キャッシュ率・コンテキスト残量バー・要対応／未読 Session 数）、Session 一覧の状態インジケーター（記号）、中央タイムライン（折りたたみツール結果・Escalation 強調）、下部 Task サマリ＆入力行を実装する。
  - スラッシュコマンドとオーバーレイ（`/workspace`, `/tree`, `/project`, `/move`, `/connect`, `/pin`, `/tasks`, `/graph`, `/triage`, `/mcp`, `/prune`, `/compact`, `/branch`, `/resume`, `/model`）および Steering / Follow-up 入力を実装する。
- **触ってよいファイル**: `src/tui/**`, `src/cli/**`, `tests/test_tui*.cpp`, `CMakeLists.txt`
- **完了条件**: 仮想画面バッファテストで差分描画・リサイズ・オーバーレイ切替が pass し、Windows Terminal 上で `kantoku-cli tui` が対話動作する。

## 101-5 RAG Recall（Worker 生出力の外部ストア索引・断片検索）

Depends on: 101-2

- **目的**: Supervisor の窓には要約だけを置き、Worker の生出力・過去履歴は外部ストアから関連断片だけを検索して渡す（設計書 4.6 節）。
- **作業**:
  - `<data-dir>/logs/` と Session 履歴を対象に、軽量なキーワード／BM25 インデックス（増分更新）を実装する。
  - `memory_query`（または専用 `recall`）ツールから、Task ID・ジョブ ID・キーワードで断片（前後行付き・上限バイト付き）を取り出せるようにする。
  - 埋め込み検索（ローカル埋め込みモデル）を後から差し替えられるよう、検索バックエンドをインターフェース化する。
- **触ってよいファイル**: `src/core/recall/**`, `src/core/tools/**`, `tests/test_recall*.cpp`, `CMakeLists.txt`
- **完了条件**: 大量ログに対し、関連断片だけが上限内で返り、全文がコンテキストに入らないことを単体テストで確認できる。

## 101-6 Project Store & Session Planning（ゴール → Session 分割）

Depends on: 100-2, 101-1, 101-3

- **目的**: Workspace を起点に、Project を任意の区画として切り、Session を自由に移動・接続できるようにする。ゴール付き Project では、Supervisor が最初の一手として Session に分割し、各 Session で Task 分解・投入へ進める（設計書 6.0 節）。
- **作業**:
  - Workspace 起点の起動（Project なしで Session を開始できる）と、`<data-dir>/projects/<project-id>.json`（`title`, 任意の `goal`, `status`, `tasks[]`）の CRUD・統合・アーカイブを実装する。
  - `<data-dir>/graph.json`（Session ノード・ポート・`edges`）を Workspace 単位で実装し、Session の `projectId`（`null` = Workspace 直下）を正とする。
  - `session_manage` の `move`（Project 間・Workspace 直下への移動、履歴・出力・接続を保持、`project_move` エントリ記録）と `connect` / `disconnect`（Project をまたぐ接続、循環検出）、`project_*` アクションを実装し、`kantoku-cli project` / `session move` / `session connect` コマンドを接続する。
  - `plan`・再計画・ポート提案・Task 分解の一手は Design LLM で呼ぶ（ハーネスがその 1 ターンだけモデルを切り替え、結果のみを Supervisor の履歴に残す）。
  - `session_manage` に `plan` アクションを追加し、ゴール付き Project について構造化出力 `sessions[]: {purpose, scope, ports?}` と `edges[]` を厳格パース・検証（空 `purpose`・重複 `scope`・循環）して Session を一括作成する。
  - Plan のユーザー確認・修正（`plan` の `allow` / `confirm` ポリシー切替）と、`publish_output` 受信・`idle` 移行時の再計画（追加・統合・休眠）を実装する。
  - 実行中の動的 Session 追加（`create` に `projectId`・`ports` を指定、`graph.json` の `nodes` に `addedBy: "dynamic"` で記録）を実装する。
  - Session 間の出力接続（設計書 6.0.1 節）: 構造化 Session Output（`summary` / `decisions` / `artifacts` / `openIssues`）、版付き `publish_output`、Workspace の `edges[]`（`from` / `to` / `when`: `every_publish` / `decision:` / `artifact:` / `manual`（旧 `first_publish` は互換 alias））に従った `session_input` 注入と下流の起床、新しい版の差分通知、Session DAG の循環検出を実装する。
  - Session の親子関係（設計書 6.0.4 節）:
    - `create` の `parentSessionId` 指定による子 Session 作成（初期コンテキストは親の `purpose`・指示・選択した親出力・子 `scope`、`scope` は親の範囲内に制限、ポリシー継承、LLM 作成時は深さ 3 まで）。
    - 子 → 親の暗黙の上向き接続（既定 `summary` / `openIssues`）と親の起床、親 → 子の `send`、親の BRIEF への子一覧表示。
    - `move` による親の付け替え（子孫ごと移動、循環禁止、旧親への通知・新親への最新出力の追いつき・`parent_change` 記録、`scope` 逸脱時の確認、LLM は自分の子孫のみ `allow`）。
    - 子の要対応／未読の親インジケーターへの集約、親 `archive` 時の「子孫ごと」か「付け替え」かの確認、ゴール判定での子孫の扱い。
  - Session の入出力ポート（設計書 6.0.3 節）:
    - 組み込みポート（`out.summary` / `out.decisions` / `out.artifacts` / `out.openIssues` / `in.instructions` / `in.children`）と、親子の暗黙接続・`send`・`select` をこれに載せる。
    - カスタムポート（`kind` / `required` / `accept` / `glob` / `schema` / `description`）の定義・変更と、合わなくなった接続の「切断状態」表示。
    - ポート単位の版と部分更新の `publish_output`、`glob` に合うファイルの `artifact` 自動書き込み。
    - `kind` ごとの検証と再プロンプト（最大 2 回、超過でそのポートのみ Escalation）、接続時の型チェックと変換（`summary`→`text` など）。
    - `kind` ごとの注入形式（`artifact` はパスのみ等）、`accept: one / many`、`required` 入力の待機・タイムアウト・`port set` による手入力、使った版の記録。
  - ピン止め（設計書 6.0.5 節）: Workspace（ユーザー共通設定の `workspaces.json`、最近使った一覧 20 件＋ピン止め、`kantoku-cli workspace list` / `workspace pin`）、Project の `pinned` / `pinOrder`、Project 内・Workspace 直下・親の下での Session の `pinned` / `pinOrder`、移動・統合時の保持、アーカイブ時の解除、`kantoku-cli project pin` / `session pin`（`--off` / `--order`）と一覧の先頭表示を実装する（ユーザー操作のみ、LLM ツールには含めない）。
  - Session 状態インジケーター（設計書 6.0.2 節）: 実行中／要対応／未読／待機／休眠の判定、`lastSeenOutputVersion` による未読管理、`kantoku-cli sessions` の一覧表示（記号 `●` `!` `*` `○`）を実装する。
  - 終わらない Session のライフサイクル（設計書 6.0.2 節）: `active` / `idle` / `dormant` の状態遷移と再開、`idle` 移行時の publish 促し（または自動要約）、ゴール達成条件による Project 完了判定と残り Session の一括 `dormant` 化を実装する。
  - `kantoku-cli supervise --project "<goal>"` を接続する。
- **触ってよいファイル**: `src/core/project/**`, `src/core/supervisor/**`, `src/core/session/**`, `src/cli/**`, `tests/test_project*.cpp`, `CMakeLists.txt`
- **完了条件**: 子 Session を作ると子の出力が親に届いて親が起床し、親の `send` で子が起床すること、親の付け替えで子孫ごと移動して旧親・新親に通知が届き、自分の子孫の下への移動が拒否されること。Project なしで Session を開始でき、Session の Project 間移動後も履歴・出力・接続が保たれ、Project をまたぐ接続で出力が渡ること。さらにモック Provider で「ゴール投入 → Session Plan 生成・検証 → Session 一括作成 → 上流 Output が下流に `session_input` として渡り起床 → 上流の新しい版が差分通知される → 実行中の動的 Session 追加 → `idle` 移行で publish 促し → 再計画 → ゴール達成で Project 完了・残り Session が `dormant`」が通り、ポートの検証不合格が再プロンプトされ、型の合わない `connect` が拒否され、`artifact` ポートが自動で更新され、`required` 入力がそろうまで待機し、不正な Plan・循環する `edges` が拒否される。

---

## Phase 2: OS 標準 WebView GUI MVP

## 102-1 JSONL RPC プロトコル & 共通コマンドディスパッチャ

Depends on: 101-3, 101-6

- **目的**: `kantoku-cli --mode rpc` と WebView ネイティブブリッジの両方で使う統一 JSON-RPC プロトコルを実装する。
- **作業**:
  - Request / Response / Event Push の JSON スキーマ（`workspace.*`, `project.*`, `session.*`, `port.*`, `task.*`, `agent.*`, `mcp.*`, `escalate.*`, `triage.*`, `usage.*`, `approval.*`）を定義し、`doc/rpc-protocol.md` に記載する。
  - `kantoku_core` のイベント購読とコマンドディスパッチを 1 つの `RpcDispatcher` に集約する。
  - `kantoku-cli --mode rpc`（stdin/stdout JSONL）を接続する。
- **触ってよいファイル**: `src/core/rpc/**`, `src/cli/**`, `doc/rpc-protocol.md`, `tests/test_rpc*.cpp`, `CMakeLists.txt`
- **完了条件**: stdin/stdout JSONL 経由でセッション操作・タスク操作・プロンプト送信・ストリーミングイベント受信・Escalation 回答がテストで完走する。

## 102-2 Win32 + WebView2 ホストシェル & 埋め込みアセット・ネイティブブリッジ

Depends on: 102-1

- **目的**: Windows ネイティブ GUI バイナリ `kantoku.exe`（`/SUBSYSTEM:WINDOWS`）の土台となる WebView2 ホストと安全なネイティブブリッジを実装する。
- **作業**:
  - CMake に `kantoku` GUI ターゲットを追加し、WebView2 SDK（ローダー静的リンク）を組み込む。
  - `web/` 配下の HTML/CSS/JS ファイルをビルド時に C++ 配列へ埋め込み、仮想ホスト／カスタムスキーム経由でローカル配信する（外部ネットワーク遮断・CSP 適用）。
  - `PostWebMessageAsJson` ↔ `RpcDispatcher` の双方向ブリッジを接続し、起動時に最小限のヘルスチェック画面で疎通確認できるようにする。
- **触ってよいファイル**: `src/gui/**`, `web/**`, `CMakeLists.txt`
- **完了条件**: `kantoku.exe` が単独起動し、外部サーバーなしで埋め込み HTML を表示し、JS ↔ C++ 間で JSON-RPC の往復通信ができる。

## 102-3 3ペイン・タブ切替 WebView UI（Sessions/Tasks・Chat・Resources/PTY）

Depends on: 102-2

- **目的**: 設計書 7.2 節の 3 ペイン＋左右タブ切替レイアウトとリアルタイムチャット表示を Vanilla HTML/CSS/JS で実装する。
- **作業**:
  - 上部ステータスバー（ワークスペース・Project・モデル・モード・Supervisor/Worker 合算 Usage・キャッシュ率・コンテキスト残量バー）を実装する。
  - スプリッタ調整・折りたたみ対応の 3 ペインを実装する:
    - 左ペイン: `Sessions`（一覧＋ツリー分岐）/ `Tasks`（階層・DAG・未処理バッジ）タブ切替
    - ナビゲーション表示（設計書 7.2.1 節、必須）: Workspace 切替メニュー（最近使った一覧＋ピン止め先頭表示）、Project 区画見出し（Workspace 直下は「未分類」）、親子 Session ツリー（折りたたみ可、子の要対応／未読を親に集約）、状態インジケーター（緑＝実行中／橙＝要対応／青＝未読／灰＝待機、開くと未読解除）、要対応／未読数のヘッダ表示とジャンプ
    - 右ペイン `Resources` に MCP サーバーの接続状態と有効化中のツール数
    - 中央ペイン: `Chat`（Markdown サニタイズ描画・コードブロックコピー・`<details>` 折りたたみツール結果・Escalation/承認カード・日本語 IME 対応複数行入力欄・Send/Steer）
    - 右ペイン: `Resources`（稼働中 Worker・Triage・ログ参照・関連ファイル・メモリ・Usage 内訳）/ `PTY`（プレースホルダ＋Phase 4 接続口）タブ切替
  - ストリーミング出力時の末尾 DOM 差分更新を実装する。
- **触ってよいファイル**: `web/**`, `src/gui/**`
- **完了条件**: `kantoku.exe` 上で 3 ペイン切替・日本語 IME 入力・チャット文面のドラッグ選択コピー・ストリーミング表示・折りたたみ・Escalation カード表示が動作する。

## 102-4 GUI 監督操作（チェックボックス・分岐・context_edit 剪定・Usage メーター）

Depends on: 102-3

- **目的**: Supervisor としての日常操作（タスクのチェックボックス操作、セッション分岐、トークン剪定、承認）を GUI 上で完結させる。
- **作業**:
  - Project の Session グラフを見るだけの Graph 表示（ノード＝Session、エッジ＝ポート接続、状態と最新出力の版を表示）を追加する。
  - `Tasks` タブにチェックボックス・フィルタ・一括アクション（投入・Pause/Resume・Retry・Cancel・Takeover）および新規タスク作成／Markdown インポート UI を実装する。
  - Workspace・Project・Session のピン止め操作（ピンアイコン・右クリック、ピン止めグループ内のドラッグ並べ替え）を実装する。
  - `Sessions` タブでドラッグ＆ドロップ／右クリックによる Session の Project 間移動・親の付け替え（子孫ごと）・Session 間接続、および Project の作成・名前変更・統合・アーカイブ操作を実装する。
  - `Sessions` タブと各メッセージに `[Branch here]`・Fork・ラベル付け・`[Prune from context]`（`context_edit`）操作を実装する。
  - Escalation 回答フォーム（`expect` 選択＋`rationale` 入力）と破壊的操作の承認モーダルを実装する。
  - ダーク／ライトテーマ CSS とキーボードショートカット（ペイン切替・送信・検索）を整える。
- **触ってよいファイル**: `web/**`, `src/gui/**`, `tests/**`
- **完了条件**: GUI のみで「タスク作成＆チェックボックス操作 → 実行監督 → Escalation 回答 → セッション分岐 → `context_edit` 剪定 → Usage 確認」の一連フローが完結する。

---

## Phase 3: Hancho 連携 & 常駐 MCP

## 103-1 MCP クライアント（stdio は MVP、Named Pipe / Streamable HTTP・長期タイムアウト・キャッシュ）

Depends on: 101-2, 101-3

- **目的**: Windows 実戦知見（S-03〜S-06, S-14）を反映した安定・高速な MCP クライアントを実装する。
- **作業**:
  - 【MVP】ユーザー共通＋Workspace の `mcp.json`（`mcpServers` 形式、Workspace 側は信頼済みのみ、`env` は `${VAR}` 環境変数参照を展開し平文シークレットは警告・拒否）、stdio トランスポート（Session をまたいで常駐、Job Object 配下）、`tools/list` / `tools/call`、`mcp_enable` によるオンデマンド展開、承認ポリシー（`readOnlyHint` は `allow`、他は `confirm`）、出力射影とエラー正規化を実装する。
  - Windows Named Pipe・Streamable HTTP トランスポートを実装する。
  - ツール単位タイムアウト（最大 86400 秒）、`progressToken` 進捗通知、`notifications/cancelled` 送信、トランスポート失敗時リトライを実装する。
  - ツール一覧キャッシュ（`notifications/tools/list_changed` で無効化）、出力射影（`--fields`, `--max-bytes`）、ワークスペース別設定（信頼済み判定付）を実装する。
- **触ってよいファイル**: `src/core/mcp/**`, `src/platform/**`, `tests/test_mcp*.cpp`, `CMakeLists.txt`
- **完了条件**: モック MCP サーバーに対して常駐接続・オンデマンド展開・承認ポリシー・長時間待機・キャンセル・キャッシュ無効化・出力射影がすべて pass する（MVP 版は stdio・展開・ポリシー・射影まで）。

## 103-2 Hancho ブリッジ（Task/Queue/BT/Triage/Usage/Memory 同期）

Depends on: 101-3, 103-1

- **目的**: Hancho をバックエンドとして透過的に接続し、Kantoku を Hancho の最上位 Supervisor ハーネスとして機能させる。
- **作業**:
  - `.hancho/` 検出・設定による Hancho 連携モード切替と、固定 `data-dir` 表示を実装する。
  - Hancho の `task` / `taskqueue` / `bt` / `triage` / `usage` / `memory` を Kantoku の Task Store・`SUPERVISOR BRIEF`・`Resources` ペインへ統合するアダプタを実装する。
  - `taskqueue_wait` / `bt_wait` のイベントを `supervise` ループの起床トリガーに接続し、`ok:false` エラーを正規化する。
- **触ってよいファイル**: `src/core/hancho/**`, `src/core/supervisor/**`, `tests/test_hancho_bridge*.cpp`, `CMakeLists.txt`
- **完了条件**: 実 Hancho（またはモック）連携で、Hancho 上のキュー／BT／Triage／Usage が Kantoku のダイジェストと GUI/TUI に反映され、完了・Escalation で自動起床できる。

## 103-3 圧縮戦略ルーター・差し替え可能コンポーネント・リプレイ評価

Depends on: 100-4, 101-3, 101-5

- **目的**: 圧縮・ルーター・評価を差し替え可能にし、圧縮戦略をタスク種別で切り替え、その良し悪しを実際のタスク分布で測れるようにする（設計書 4.4.2 / 9.4 節）。
- **作業**:
  - `ICompactor` / `IRouter` / `IEvaluator` を設定（JSON のパイプライン定義）で差し替え可能にする。ノードエディタ UI は作らない。
  - 圧縮戦略ルーター（例: A=機械的のみ / B=構造化要約 / C=Task 単位要約＋RAG 退避）をタスク種別（調査・実装監督・障害対応）で選択する。
  - `IEvaluator` は既定で機械的成功検証を使い、LLM 評価は重要タスクのみ明示的に有効化する（層は 2〜3 層まで）。
  - 実セッションログのリプレイ評価ツールを実装し、判断一致率・再調査回数・トークン削減率・圧縮コストを戦略別に出力する。
- **触ってよいファイル**: `src/core/compaction/**`, `src/core/router/**`, `src/core/eval/**`, `tools/replay/**`, `tests/test_router*.cpp`, `CMakeLists.txt`
- **完了条件**: 設定変更のみで圧縮戦略・ルーター・評価器を切り替えられ、リプレイ評価が実セッションログに対し戦略別の指標レポートを出力できる。

## 103-4 Kantoku の MCP サーバー公開（`kantoku-cli mcp serve`）

Depends on: 102-1, 101-6

- **目的**: Claude Code など外部のエージェントから Kantoku の Workspace・Project・Session・ポートを操作できるようにする（設計書 9.3 節）。
- **作業**:
  - `kantoku-cli mcp serve`（stdio）を実装し、JSONL RPC と同じコマンドの一部（`workspace_status` / `project_*` / `session_list` / `session_read_output` / `session_send` / `port_set` など）を MCP ツールとして公開する。
  - 外部からの書き込み系操作に承認ポリシーを適用する。
- **触ってよいファイル**: `src/core/mcp/**`, `src/core/rpc/**`, `src/cli/**`, `tests/test_mcp_server*.cpp`, `CMakeLists.txt`
- **完了条件**: MCP クライアント（テスト用）から Project 作成・Session 出力の読み取り・`in.instructions` への書き込みができ、書き込み系に承認が効く。

---

## Phase 4: Optional PTY 内蔵 & Linux/macOS 展開

## 104-1 Optional PTY モジュール kantoku_pty（Windows ConPTY + 共通 VT バッファ）

Depends on: 100-1

- **目的**: コアから完全に隔離されたオプショナル PTY サブシステム（Windows ConPTY バックエンド＋OS 非依存 VT バッファ）を実装する。
- **作業**:
  - `ITerminalHost` インタフェースを定義し、`KANTOKU_ENABLE_PTY=OFF` 時に PTY 依存コードが一切リンクされないことを保証する。
  - Hancho の `ConPtySession` 知見を踏まえ、`CreatePseudoConsole` + 単一 I/O スレッド + OVERLAPPED Named Pipe + Job Object ツリー kill を実装する。
  - スクロールバック・リサイズ・デタッチ生存・スナップショット取得を備えた共通 VT バッファを実装する。
- **触ってよいファイル**: `src/pty/**`, `tests/test_pty*.cpp`, `CMakeLists.txt`
- **完了条件**: `KANTOKU_ENABLE_PTY=OFF` でコアビルドが PTY ゼロで通り、`ON` 時に ConPTY でのシェル起動・入出力・リサイズ・デタッチ生存・Job Object 終了のテストが pass する。

## 104-2 GUI 右ペイン PTY タブ連携（Attach / Detach / ストリーム入出力）

Depends on: 102-3, 104-1

- **目的**: 必要なときだけ GUI 右ペインの `PTY` タブから対話シェルや TUI Worker に直接介入できるようにする。
- **作業**:
  - `RpcDispatcher` に `pty.*`（`spawn`, `write`, `resize`, `attach`, `detach`, `kill`, `list`）と出力ストリームイベントを追加する。
  - GUI 右ペイン `PTY` タブに軽量端末ビュー（埋め込み `xterm.js` または軽量 ANSI レンダラ）を実装し、`Resources` タブの Worker 行から `[PTY ↗]` で即座に切替・介入できるようにする。
- **触ってよいファイル**: `web/**`, `src/gui/**`, `src/core/rpc/**`
- **完了条件**: GUI 右ペイン `PTY` タブで対話コマンド（PowerShell / TUI）の起動・キー入力・リサイズ・タブ切替後の再表示・終了が安定動作する。

## 104-3 POSIX 移植（platform_posix.cpp・POSIX PTY・Linux/macOS ビルド）

Depends on: 101-4, 102-1, 104-1

- **目的**: `kantoku-cli`（CLI / `supervise` / RPC / TUI）を Linux / macOS で動作させ、GUI の WKWebView / WebKitGTK シェル骨格を整える。
- **作業**:
  - `src/platform/platform_posix.cpp`（`posix_spawn`/`fork` + Process Group kill、`AF_UNIX` IPC、`flock`、XDG/macOS 設定パス、`libcurl` HTTP）を実装する。
  - `src/pty/pty_posix.cpp`（`openpty`/`forkpty` + `poll`）と、TUI の POSIX `termios` + `SIGWINCH` 対応を実装する。
  - Linux / macOS 向け CMake プリセットと CI ビルド検証、および WKWebView (macOS) / WebKitGTK (Linux) ホストシェルの最小実装を追加する。
- **触ってよいファイル**: `src/platform/platform_posix.cpp`, `src/pty/pty_posix.cpp`, `src/tui/**`, `src/gui/**`, `CMakeLists.txt`
- **完了条件**: Linux または macOS 環境で `kantoku-cli`（単体テスト・`-p`・`supervise`・`tui`・`--mode rpc`）がビルド・テスト green になる。

---

## Phase 5: GUI 拡張・権限モデル・設計書残項目

## 105-1 GUI 運用拡張・権限ツリー・恒久的承認・OpenCode/Go 統合（実装済み）

Depends on: 102-3, 102-4

- **目的**: 実運用で必要な Provider 設定・マルチフォルダ・添付・`/` コマンド・Read/Write 権限ツリー・都度／恒久的承認（`Always Allow Folder`）を GUI に統合する（`doc/ui-and-provider-spec.md`）。
- **作業**:
  - OpenCode / OpenCode Go（`x-opencode-session` 付与含む）と Windows 資格情報マネージャー連携を実装する。
  - 2 タブ設定モーダル（Provider Setting / Session Auto-Send + `CLAUDE.md` チェック）、入力ヒストリー、`gui-state.json` によるセッション・画面状態復元を実装する。
  - 遅延ロード式 `🔒 Permissions` ツリー、`ApprovalGate`（`Approve (Session)` / `Always Allow Folder`）、`read`/`write`/`edit`/`bash`/`mcp` の 5 ツール構成を実装する。
- **完了条件**: すべての機能が `kantoku.exe` 上で動作し、`kantoku_agent_tests` / `kantoku_rpc_tests` / `kantoku_llm_tests` / `kantoku_mcp_tests` が pass する。

## 105-2 起動時モデル検証（`validate_startup_model`）と `PipelineCompactor` の有効化

Depends on: 101-1, 103-3

- **目的**: 設計書 §3.4・§4.4.2 に合わせ、起動時のモデル候補提示と差し替え可能コンパクションパイプラインを CLI / RPC / GUI へ接続する。
- **作業**:
  - `src/cli/main.cpp`・`src/cli/rpc_mode.cpp`・`src/gui/main_windows.cpp` の起動時に `validate_startup_model()` を呼び出し、未一致時の候補をログ／警告に出す。
  - `HybridCompactor` 直接生成箇所を `PipelineCompactor` 経由に統一する。
- **触ってよいファイル**: `src/cli/**`, `src/gui/main_windows.cpp`, `src/core/compaction/**`, `tests/**`
- **完了条件**: 起動ログにモデル検証結果が出力され、既存テストがすべて pass する。

## 105-3 `supervise.*` RPC と GUI からのイベント駆動 Supervisor ループ連携

Depends on: 101-5, 102-1

- **目的**: 設計書 §2.1・§3.1・§7.2 のイベント駆動 `SupervisorLoop`（`task_manage` / `dispatch` / `resolve`）を GUI / RPC からも起動・監視できるようにする。
- **作業**:
  - `RpcDispatcher` に `supervise.start` / `supervise.status` / `supervise.stop` を追加し、`SupervisorLoop` のイベントを RPC イベントとして配信する。
- **触ってよいファイル**: `src/core/rpc/**`, `src/core/supervisor/**`, `web/**`, `tests/test_rpc.cpp`
- **完了条件**: GUI / RPC 経由で `SupervisorLoop` を起動・進捗監視・停止できる。

## 105-4 非 Windows GUI シェル（`src/gui/main.cpp`）のコア配線パリティ

Depends on: 104-3

- **目的**: Linux / macOS 用 `src/gui/main.cpp` にも `SessionAgentService`・`McpManager`・`RecallService`・`set_pty_host_factory()` を配線し、`main_windows.cpp` と同等にする。
- **触ってよいファイル**: `src/gui/main.cpp`, `CMakeLists.txt`
- **完了条件**: POSIX 環境で `kantoku-gui` がビルドでき、コアサービスと接続される。

## 105-5 全体ファイル許諾設定（Settings タブ 3）とプロジェクト設定ダイアログ

Depends on: 105-1

- **目的**: ファイル許諾設定を「全体設定（Settings ダイアログの `File Permissions` タブ）」と「プロジェクト単位設定（`Project Settings…` ダイアログ）」へ整理し、セッション単位設定と合わせて階層的に適用する。
- **作業**:
  - `gui-state.json` に `globalPermissions` と `projectSettings` を保存・復元する。
  - `openSettingsDialog` に 3 つ目のタブ `File Permissions` を追加する。
  - 左ペインのプロジェクトメニューへ `Project Settings…` を追加し、プロジェクト単位のタイトル・フォルダ権限ツリーを編集可能にする。
- **完了条件**: 全体・プロジェクト・セッションの権限設定が保存・復元され、`agent.prompt` に統合反映される。

## 105-6 多言語ローカライズ（en / ja / es）とローカライズデータ集約

Depends on: 105-5

- **目的**: 英語（`en`）・日本語（`ja`）・スペイン語（`es`）の UI 表示およびバルーンヘルプ（`title`）をソースコード内へインライン展開せず、独立したロケールファイルへ集約する。
- **作業**:
  - `web/locales/en.js`・`web/locales/ja.js`・`web/locales/es.js` に翻訳辞書を集約し、`web/js/i18n.js` で `getLocale()` / `setLocale()` / `t()` / `applyTranslations()` を提供する。
  - `web/index.html` に `data-i18n` / `data-i18n-title` / `data-i18n-placeholder` を付与し、`Global Settings` に言語切替セレクタを追加する。
- **完了条件**: `en` / `ja` / `es` の切り替えで全 UI ラベルとバルーンヘルプが即時切り替わり、再起動後も選択言語が保持される。
