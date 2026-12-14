# Kantoku（監督）基本設計書

- ステータス: v1.0 (Baseline)
- 対象リポジトリ: `D:\wsgit\Kantoku`
- タスクカード: [task-cards.md](./task-cards.md)
- 想定環境: 当面は Windows 11 (Native C++20 / MSVC / CMake) を第一ターゲットとしつつ、Linux / macOS への移植を前提とした設計（標準 C++20 コア＋薄い OS 抽象化層）
- 参考・知見元:
  - `d:/wsgit/pi`（ミニマルな Agent Harness、ツリー型 JSONL セッション、Compaction / `context_edit`、Steering / Follow-up、単一コア多インターフェース）
  - `d:/wsgit/Hancho`（Supervisor ↔ Worker 分離、Pipe + 構造化ストリーム実行、Job Object ツリー kill、ConPTY のコア隔離、圧縮ダイジェスト・イベント駆動 wakeup・Windows/MCP 実戦知見）

---

## 1. 目的と設計思想

### 1.1 コンセプト

**Kantoku（監督）** は、**Supervisor LLM に特化したミニマムなネイティブ LLM Agent Harness** である。

一般的なコーディングエージェント（コード編集を主目的とする Worker 型ハーネス）と異なり、Kantoku は「**計画・タスク分解・Worker/Hancho への委譲・異常検知・判断（Escalation 応答）・進捗とコストの統括**」に特化する。

```text
ユーザー
  │ 方針・指示・承認
  ▼
Kantoku（Supervisor LLM Harness）  … 計画・タスク/セッション管理・状態集約・判断
  │ Pipe / Named Pipe / MCP / CLI
  ▼
Hancho または ローカル実行層       … キュー・BT・タイムアウト・成功検証・再試行・ログ
  │ 1 job = 1 command (Pipe + stream-json)
  ▼
Worker（LLM CLI / ビルド / テスト） … 実作業（コード編集・ビルド・検証）
```

### 1.2 5つの設計原則

1. **Supervisor 特化（手を動かさず、現場を回す）**
   - 毎ターンの状態把握をハーネス側で自動圧縮し、Supervisor LLM が「状態確認のための無駄なツール連打」をしない構造にする。
   - 機械的に判定できる処理（成功検証、定型リトライ、完了待機）はハーネス／Hancho に逃がし、Supervisor LLM は**判断が必要なイベント（完了・失敗・Escalation・Triage）でのみ起床**する。
2. **トークン節約をアーキテクチャに組み込む**
   - KV Cache ヒット率を最大化するプロンプト構造、最小ツール定義、ツール出力の事前射影・末尾切り出し、`context_edit` による不要履歴の非破壊パージ、Compaction / Branch Summary を標準装備する。
3. **ミニマムに、でも情報量はしっかり出す**
   - コアはネイティブ C++20、GUI は **OS 標準 WebView（Windows: WebView2 / macOS: WKWebView / Linux: WebKitGTK）**＋バイナリ埋め込みの軽量 HTML/CSS/JS で構成する（Electron / Chromium 同梱 / Node.js ランタイムは不使用。バイナリは数 MB に収める）。
   - 一方で画面上には「Session ツリー」「Task 状態と依存」「Worker の稼働状況」「Escalation / Triage カード」「Supervisor＋Worker 合算のトークン・キャッシュ率・コスト」を一目で把握できる情報密度を持たせる。
4. **Task 管理と Session 管理の自由度（多対多・疎結合）**
   - Session は `pi` 流のツリー型 JSONL で自在に分岐・巻き戻し・圧縮できる。
   - Task は Session から独立した永続エンティティとし、1つの Task を複数 Session で継ぐことも、1つの Session で複数 Task を並列監督することもできる。
5. **ConPTY は「必要なら内蔵・コアとは隔離」**
   - Hancho の教訓（コアに PTY を混ぜると設計・テスト・保守が肥大化する）を踏まえ、コア実行経路は **Pipe + 構造化ストリーム** に純化する。
   - 対話 TUI や手動介入が必要な場合のみ使う ConPTY サブシステムを、ビルド時にも実行時にも切り離せる隔離モジュールとして内蔵可能にする。

### 1.3 非ゴール（やらないこと）

- Electron のような Chromium / Node.js ランタイム同梱による肥大化
- 汎用 IDE 化（高機能コードエディタや LSP 統合は持たない）
- 複雑なビヘイビアツリー実行エンジンや分散リモート管理の再実装（必要時は Hancho に委譲する）
- コアの Agent Loop からの ConPTY 直接依存

### 1.4 最小機能（MVP）の範囲

本書は将来像まで含むが、**最初に作るのは次の MVP だけ**とする。MVP の判定基準は「Workspace を開き、`kantoku-cli supervise --project "<ゴール>"` 1 本で、ゴール → Session 分割 → 各 Session で Task 投入 → 出力が次の Session に渡る → ゴール達成、が Windows 上で一通り回ること」。

| 領域 | MVP に入れる | MVP では後回し |
| :--- | :--- | :--- |
| インターフェース | `kantoku-cli` の CLI（`-p` / `supervise` / 素の行入力 REPL）、`kantoku-cli sessions` の一覧（状態インジケーターを記号で表示） | GUI（§7.1〜7.3）、TUI（§7.4）、JSONL RPC |
| LLM Provider | OpenAI 互換 API 1 本（ローカル Ollama とクラウドの両方をこれで扱う）、Streaming、Usage 記録 | Anthropic Messages API、モデル一覧検証 |
| Supervisor ループ | 一手ずつプロトコルの強制（パース・再プロンプト最大 2 回・最大ターン数）、イベント起床（Task 完了 / 失敗）、`SUPERVISOR BRIEF` | Steering / Follow-up キュー、Escalation / Triage カード（失敗はそのまま BRIEF に載せる） |
| ツール | `read` / `exec` / `task_manage` / `dispatch` / `session_manage`（`plan` / `create` / `move` / `send` / `connect` / `disconnect` / `publish_output` / `switch` / `project_*`）、`mcp_enable` と有効化した MCP ツール | `resolve`、`skill_load`、`memory_query`、`fork` / `branch` |
| 承認ポリシー | 破壊的操作（kill / cancel / ワークスペース外書き込み / `archive`）および `readOnlyHint` のない MCP ツールのみ `confirm` 固定 | ツール単位の設定変更 |
| Session | ツリー型 JSONL（直線履歴のみ使用）、閾値で LLM 要約による `compaction`、`session_output` / `session_input` | 分岐・Fork・`branch_summary`、`context_edit` 自動ルール |
| Workspace / Project / Session グラフ | Workspace 起点（Project なしで開始可）、Workspace・Project・Session のピン止め（CLI の一覧で先頭表示）、子 Session の作成と親の付け替え（`move --parent`、子孫ごと）・子 → 親の出力の自動受け渡し・親 → 子の `send`、Project 区画の作成・移動（`move`）・接続（`connect` / `disconnect`）を CLI コマンドで、Project（任意ゴール）と `graph.json`（`edges`）、`plan` と動的 `create`、版付き `publish_output`、`edges` の `when` は `every_publish` / `manual` のみ、状態は `active` / `idle` / `dormant` | カスタムポート・型変換・`artifact` 自動書き込み（§6.0.3：MVP は組み込みポートのみ）、`decision:` / `artifact:` 条件、版の差分通知（MVP は新しい版を丸ごと再注入）、Graph 表示 |
| Task | Task / Card の CRUD、`dependsOn`、状態（`queued` / `running` / `done` / `failed`）、成功検証は `exitCode` と `outputRegex` | `filesNewer` / `outputSchema`、Takeover、Markdown インポート、`paused` 等の制御状態 |
| 実行 | Local Pipe Runner（Job Object・タイムアウト・UTF-8・ログ全文保存・末尾優先トリミング） | `stream-json` 正規化（Worker の出力は生テキストとして扱う）、Hancho 連携 |
| MCP | MCP クライアント（stdio、`mcp.json` で設定、`tools/list` / `tools/call`、ツール単位タイムアウト、承認ポリシー適用、出力射影、オンデマンド展開） | Named Pipe 常駐、`progressToken` / キャンセル、ツール一覧キャッシュ、MCP サーバーとしての公開（§9.3） |
| 圧縮・記憶 | 出力射影（末尾 N 行＋上限バイト＋全文パス）、閾値超過時の LLM 要約 1 戦略 | `ICompactor` 差し替え、圧縮ルーター、RAG、評価器 |
| その他 | Windows / MSVC のみ | PTY、Linux / macOS |

MVP の既定値（§11 の決定事項のうち MVP で必要なもの）:

- HTTP: WinHTTP（`IHttpClient` の裏に隠す）／Provider: OpenAI 互換
- `plan` は自動実行（`allow`）、1 ターン 1 アクションを常に強制
- Session 数（作成・保持）は無制限。並行度は LLM 同時リクエスト数 2（Provider ごと）と Worker 同時実行ジョブ数 4 で制御する（§5.4）
- 圧縮先はメインと同じエンドポイント（別モデル指定のみ可）
- `roles`（Design / Supervisor / Compaction）は既定で全て同じモデル。役割別のモデル指定は設定で可能

### 1.5 役割と用語（LLM の役割・Hancho）

Kantoku では LLM を「モデルの種類」ではなく「**役割**」で呼び分ける。同じモデルが複数の役割を兼ねてもよく、役割ごとにモデルを割り当てる（`config.json` の `roles`）。

| 用語 | 役割 | 主に使う場所 | 推奨モデル |
| :--- | :--- | :--- | :--- |
| **Design LLM** | 考える担当。Project ゴールから設計を起こし、Session Planning（§6.0）、ポート定義の提案（§6.0.3）、Task / Card の分解と仕様（`spec` / `success`）を作る | `session_manage plan`、Project 作成時、再計画時 | 高性能モデル（呼び出し回数は少ない） |
| **Supervisor LLM** | 判断する担当。各 Session で「次の一手を一つだけ」決める（何を投げるか、失敗をどう解釈するか、計画を変えるか、ユーザーに何を聞くか、何を出力として公開するか）（§3.5） | 各 Session の `supervise` ループ | 中〜高性能、キャッシュが効くモデル（呼び出し回数が多い） |
| **Worker LLM** | 手を動かす担当。コード編集・ビルド・テストなどの実作業を行う（`claude` / `opencode` / `codex` 等の CLI） | Hancho または Local Pipe Runner の配下 | 安価・高速なモデル |
| **Compaction LLM** | 圧縮担当。履歴の要約（§4.4） | 圧縮エンドポイント | 安価なモデル／ローカル LLM |
| **Evaluator LLM**（任意） | 評価担当。重要タスクの結果を評価する（§9.4.1） | `IEvaluator` | 必要時のみ |
| **Hancho**（班長） | LLM ではなく**実行層**。決められた手順を判断なしで回す（キュー・依存順の実行・タイムアウト・成功検証・決められた回数の再試行・ログ）。Worker LLM を起動・監視する | Hancho 連携モード（§2.2） | — |

**Supervisor LLM と Hancho の境界**

どちらも「Worker を回す」ように見えるが、**判断が要るかどうか**で分ける。事前に書けるルールで決まることは Hancho、中身を読んで決めることは Supervisor LLM が担う。

| 観点 | Supervisor LLM | Hancho |
| :--- | :--- | :--- |
| 正体 | LLM（判断する） | 決定的なプログラム（判断しない） |
| 決めること | 次に何をやるか、どの Worker・モデルに任せるか、失敗の原因の解釈、計画の変更、Escalation するか | なし。渡された指示（コマンド・依存・`success` 条件・再試行回数・タイムアウト）どおりに実行する |
| 失敗したとき | 原因を読んで、直し方・別の手・中止を決める | `maxAttempts` までは機械的に再試行。尽きたら止めて Triage カードを出し、判断を Supervisor に返す |
| 待つこと | しない（待機中は LLM を呼ばず眠る） | する（キュー・ジョブ・BT の完了を待ち、イベントで Supervisor を起こす） |
| 成功の判定 | `success` 条件を決める（Design LLM と共に） | `success` 条件で機械的に判定する |
| 見る情報 | BRIEF と射影済みの要約だけ | Worker の生出力・ログ全文 |
| トークン消費 | あり（起床ごとに 1 ターン） | なし |
| Hancho がない場合 | 変わらない | Kantoku 内蔵の Local Pipe Runner ＋ Task Store が最小限の代わりをする（§2.2） |

- **原則**: Supervisor LLM は「待つ・数える・繰り返す」をしない。Hancho は「読んで解釈する・方針を変える」をしない。
- **グレーゾーンの扱い**: Hancho の BT の条件分岐や Triage の推奨アクションは、**事前に書かれたルール**なので Hancho 側。推奨に従うかどうかの決定と、ルールにない状況への対応は Supervisor 側。
- **よくある誤り**: Supervisor が状態確認のためにツールを連打する（→ BRIEF とイベント起床で不要にする、§3.1/§3.2）／Hancho 側で LLM を呼んで失敗を判断させる（→ Triage として Supervisor に返す）。

- **関係**: ユーザー →（ゴール）→ Design LLM が分割・設計 → 各 Session の Supervisor LLM が一手ずつ判断 →（`dispatch`：何をどの条件でやるかを指示）→ Hancho（または Local Pipe Runner）が手順どおりに実行・待機・再試行 → Worker LLM が実作業 →（完了・失敗・Triage のイベント）→ Supervisor LLM が起床して次を判断。
- **Design と Supervisor を分ける理由**: 設計は回数が少なく質が重要、監督は回数が多くコストとキャッシュが重要なため、モデルを分けると安く・確実になる。MVP では両方に同じモデルを割り当ててもよい（`roles` の既定は全役割で同じモデル）。
- **切り替えはハーネスが行う**: `plan` や再計画、ポート提案、Task 分解など設計系の一手を実行するときだけ、ハーネスがその 1 ターンを Design LLM で呼ぶ（Supervisor の履歴にはその結果だけを残す）。どの役割で呼んだかは `usage` エントリに記録し、役割別のトークン・コストを表示する。
- **用語の注意**: 「Task」は Kantoku の Task / Card（§6）、Hancho 側は「Hancho task / job」と呼び分ける。「Worker」は Worker LLM（またはそれを動かすプロセス）を指し、Kantoku の Session は Worker とは呼ばない。

---

## 2. 全体アーキテクチャ

### 2.1 モジュール構成

`pi` と同様に **単一のヘッドレスコア（`kantoku_core`）** を作り、GUI（OS 標準 WebView）、TUI（ゼロ依存 VT）、CLI、JSONL RPC の全インターフェースが同じコアを共有する。

```text
+-------------------------------------------------------------------------+
| Interfaces                                                              |
|  [kantoku: GUI (OS WebView: WebView2 / WKWebView / WebKitGTK)]          |
|  [kantoku-cli: TUI (VT差分描画) | CLI (-p / supervise) | JSONL RPC]     |
+-----------------------------------+-------------------------------------+
                                    |
+-----------------------------------v-------------------------------------+
| kantoku_core (Portable C++20 / PTY ゼロ / OS 依存は platform/ に隔離)   |
|                                                                         |
|  +--------------------+  +--------------------+  +-------------------+  |
|  | Agent Loop         |  | Context Assembler  |  | Supervisor Engine |  |
|  | - Turn / Tool exec |  | - Static prefix    |  | - Event wakeup    |  |
|  | - Steering queue   |  | - Digest injector  |  | - State brief     |  |
|  | - Follow-up queue  |  | - Compaction       |  | - Policy / Guard  |  |
|  | - Model validation |  | - context_edit     |  | - Cost aggregator |  |
|  +--------------------+  +--------------------+  +-------------------+  |
|                                                                         |
|  +--------------------+  +--------------------+  +-------------------+  |
|  | Session Store      |  | Task Store         |  | LLM Provider Layer|  |
|  | - JSONL Tree       |  | - Task / Card DAG  |  | - OpenAI / Compat |  |
|  | - Branch/Fork/Tag  |  | - Verify / Triage  |  | - Anthropic       |  |
|  | - Usage accounting |  | - Escalation pkt   |  | - Streaming SSE   |  |
|  +--------------------+  +--------------------+  +-------------------+  |
|                                                                         |
|  +--------------------+  +-------------------------------------------+  |
|  | Tool & Skill Reg.  |  | Execution & Platform Boundary (platform/) |  |
|  | - Minimal built-in |  | - Pipe Runner (Win: JobObj / POSIX: pgid) |  |
|  | - On-demand skills |  | - IPC (Win: NamedPipe / POSIX: AF_UNIX)   |  |
|  | - Output projector |  | - HTTP/TLS, FileLock, UTF-8 Path, Hancho  |  |
|  +--------------------+  +-------------------------------------------+  |
+-----------------------------------+-------------------------------------+
                                    | (Optional / Lazy-loaded / Compile switch)
+-----------------------------------v-------------------------------------+
| kantoku_pty (Optional Built-in PTY Module / KANTOKU_ENABLE_PTY)         |
|  - Win: ConPtySession (OVERLAPPED Named Pipe I/O + Job Object)          |
|  - POSIX (Linux/macOS): openpty/forkpty + poll + Process Group          |
|  - Lightweight VT Emulator + Scrollback Buffer + Attach/Detach/Snapshot |
+-------------------------------------------------------------------------+
```

### 2.2 Hancho との役割分担と連携モード

Kantoku は以下の 2 モードを透過的に切り替え・併用できる。

| モード | 用途 | 実行基盤 |
| :--- | :--- | :--- |
| **Standalone モード** | 軽い調査・小規模タスク・Hancho 未導入環境 | Kantoku 内蔵の Local Pipe Runner（Job Object 付）＋内蔵 Task Store |
| **Hancho 連携モード（推奨）** | 本格的な並列 Worker 運用・BT・リトライ・夜間バッチ・リモート実行 | Hancho Core（Named Pipe / MCP / CLI 経由）。Kantoku は Supervisor UI・セッション・判断・ダイジェスト生成に専念 |

### 2.3 クロスプラットフォーム移植方針（Windows 優先 → Linux / macOS）

当面の実装・検証は Windows 11（MSVC / CMake）に集中するが、後から書き直しが発生しないよう **Phase 0 から OS 依存コードを `src/platform/` と GUI シェルに隔離**する（Hancho の `platform_windows.cpp` / `platform_posix.cpp` の知見を最初から適用）。

| 領域 | コア側（OS 非依存 C++20） | Windows 実装（当面） | Linux / macOS 実装（将来） |
| :--- | :--- | :--- | :--- |
| プロセス実行・ツリー kill | `IProcessRunner` | `CreateProcessW` + Job Object | `posix_spawn`/`fork` + Process Group (`setpgid` / `kill(-pgid)`) |
| 常駐 IPC / MCP | `IIpcTransport` | Named Pipe (`\\.\pipe\...`) | Unix Domain Socket (`AF_UNIX`) |
| ファイルロック・パス | `std::filesystem` + UTF-8 統一 | 境界で UTF-16 変換、`LockFileEx` | UTF-8 そのまま、`flock` |
| HTTP / SSE 通信 | `IHttpClient` | WinHTTP または `libcurl` | `libcurl`（または macOS `NSURLSession`） |
| UI 描画・ロジック | 共通フロントエンド（埋込 HTML/CSS/JS） | Win32 + WebView2（OS 標準搭載） | macOS: WKWebView / Linux: WebKitGTK |
| TUI（端末 UI） | 共通 VT 差分レンダラ（依存ゼロ） | Win32 Console VT Mode | POSIX `termios` + `SIGWINCH` |
| Optional PTY | `ITerminalHost` | ConPTY (`CreatePseudoConsole`) | POSIX PTY (`openpty` / `forkpty`) |

- **バイナリ配布構成**:
  - **`kantoku-cli`（ヘッドレス統合シングルバイナリ）**: CLI (`-p` / `supervise`)・JSONL RPC・**TUI** を 1 バイナリに統合する。GUI 依存ゼロのため、Windows / Linux / macOS / SSH 環境すべてで単一バイナリとしてそのまま動作する。
  - **`kantoku`（ネイティブ GUI バイナリ）**: OS 標準 WebView をホストし、軽量 HTML/CSS/JS アセットをバイナリ内へ埋め込んだ GUI 版（Windows では `/SUBSYSTEM:WINDOWS` とし、CLI 側のパイプ・リダイレクトや完了待ちと衝突しないように分離する）。
- **ヘッドレス先行移植**: Linux / macOS へはまず `kantoku-cli`（CLI + `supervise` + RPC + TUI）を持ち込むことで、GUI 移植前でも実用的な監督環境を即座に成立させる。
- **文字列の内部表現**: プロジェクト全体で UTF-8（BOM なし）＋ LF 改行に統一し、Windows API 呼び出しの直前直後でのみ UTF-16 変換を行う。

---

## 3. Supervisor LLM 特化設計

Hancho × FreeHand の実運用で顕在化した課題（`20261206-freehand-supervisor.md` の S-01〜S-17）を、最初からハーネスの標準機能として解決する。

### 3.1 イベント駆動の常駐ループ（`supervise` モード）

従来の 1 メッセージ 1 ターン型チャットでは、長い Worker ジョブを投げた後に人間が話しかけるまで止まってしまう。Kantoku は以下のイベントで Supervisor ターンを自動起動する。

- **起床トリガー**:
  1. 監視中 Task / Job / BT の完了または失敗
  2. `escalate` パケットの到着（判断要求）
  3. 未処理 `triage` カードの追加
  4. ユーザーからの Steering（ターン途中割込）または Follow-up（ターン完了後投入）
- **スリープ条件**:
  - 実行中ジョブが存在し、かつ未処理の判断事項がない間は待機状態に入り、LLM API を一切呼ばない（トークン消費ゼロ）。
  - すべての監視対象 Task が終端状態（`done` / `blocked` / `cancelled`）になったらユーザーへ最終サマリを出して停止する。

### 3.2 毎ターンの圧縮状態ダイジェスト自動注入

モデルが毎ターン `task_list` / `job_list` / `triage_list` を叩いて巨大 JSON を読み比べる無駄をなくすため、ターン開始時（および `--resume` 時）にハーネス側で 1 ブロックの**圧縮ダイジェスト**を生成し、ユーザーメッセージ直前または動的システムセクションへ注入する。

```text
[SUPERVISOR BRIEF @ 2026-12-10 01:30:00 | data-dir: D:\wsgit\Proj\.kantoku]
Tasks: 2 open (T-12 "Auth refactor" [2/4 done, 1 running, 1 blocked], T-15 "CLI tests" [queued])
Running: J-44 (worker:opencode, 02:14 elapsed, last: "editing src/auth.cpp")
Needs attention:
  - ESCALATE E-03 (T-12/J-42): Build failed twice with LNK2019. expect=[pin-dep|revert|stop]
  - TRIAGE   TR-08 (T-12/J-41): timeout_exceeded (suggested: retry_raise_timeout x2)
Usage (session): sup=18.4k tok ($0.04, cache 84%) | workers=142.0k tok ($0.19)
```

- 目標サイズ: **300〜600 tokens 以内**に厳格に収める。
- 変化がないフィールドは省略し、注意が必要な項目（`Needs attention`）を最上位に置く。

### 3.3 安全ポリシーと承認ガード

Supervisor が誤って破壊的操作を実行しないよう、ツール単位で `allow` / `confirm` / `deny` ポリシーを設定可能にする（MCP ツール含む）。

- **既定 `confirm`（人間承認待ち）**: プロセス終了・中断系（`kill_process`, `task_manage` の `cancel`, Hancho の `bt_cancel`, `power_suspend`）、`session_manage` の `archive` / 削除・自分の子孫以外の `move`・他 Session のポート変更、ワークスペース外ファイル書き込み、承認外モデル変更、`readOnlyHint` のない MCP ツール。
- **既定 `allow`（自動許可）**: 読み取り系、タスク作成・更新・依存追加、ジョブ投入、待機、`memory_query`、`session_manage` の `plan` / `create` / `send` / `connect` / `disconnect` / `fork` / `branch` / `switch` / `publish_output`・自分の子孫の `move`、`readOnlyHint` 付き MCP ツール。
- 承認待ちになると GUI 上に承認カードが表示され、CLI/RPC モードでは承認イベントを出力して待機する。

### 3.4 起動時ヘルスチェックとエラー正規化

- **モデル検証**: 起動時に利用可能モデル一覧と照合し、接続既定モデルが無効なら最初のターンを待たずにエラー＋候補提示を行う。`--model` 指定は設定・セッション再開値より常に最優先とする。
- **エラー正規化**: Hancho / MCP / ローカルツールの `{ok: false, error, hint}` や非ゼロ終了コードを、統一フォーマット（`error_class`, `summary`, `next_actions[]`）へ変換してモデルに渡す。
- **メモリ自動参照**: セッション開始・タスク開始時に、関連する過去メモリ（失敗知見・規約）を 1 回だけ短く引いてコンテキストに含める。

### 3.5 Supervisor の定義と「一手ずつ」プロトコル

- **Supervisor LLM は特別なモデル種別ではない**。通常のチャットモデルに Supervisor 用システムプロンプトで役割を与えたものであり、Provider / モデルは自由に差し替えられる（ローカルモデル含む）。
- **基本動作は「ゴールを分割し、次の一手を一つだけ返す」**。1 ターンの出力は原則 1 アクション（ツール呼び出し 1 件、または並列投入をまとめた `dispatch` 1 件、または `resolve` / 最終報告）に限定する。
- **Supervisor は Worker の生の実行結果を直接見ない**。ハーネスが結果を整形・射影・要約（§4.3, §4.4）し、`SUPERVISOR BRIEF` と起床イベントとして次のプロンプトに渡す。

### 3.6 ハーネスの責務：「プロンプトがルール、コードが警察官」

プロンプトに書いた制約はモデルが破りうる。Kantoku ではプロンプトを「ルールの宣言」、ハーネスのコードを「ルールの強制」と位置づけ、以下をコード側で必ず担う。

| 責務 | 内容 |
| :--- | :--- |
| 出力パース | 応答を厳格にパースし、スキーマ不一致・複数アクション・空応答を検出 |
| ツール呼び出しへの変換 | 検証済みアクションを実ツール / `dispatch` / Hancho 呼び出しへ変換（§3.3 ポリシー適用） |
| ループ制御 | 起床・スリープ（§3.1）、最大ターン数・連続同一アクション・連続 `read`/`exec` 回数・予算上限で停止／介入 |
| 役割逸脱の防止 | Supervisor が Worker 化しない歯止めを強制（`write`/`edit` ツール非搭載、`exec` は短時間・読み取り限定とし書き込み・ビルド系コマンドは拒否して `dispatch` へ誘導、§8.3） |
| 失敗時の介入 | パース失敗は修正要求を 1〜2 回まで自動再プロンプト、超過したらユーザーへ Escalation |
| 結果のフィードバック | 実行結果を射影・要約して次ターンへ注入（生出力は外部ストアへ退避、§4.6） |

---

## 4. トークン節約アーキテクチャ

トークン消費を抑えつつ判断精度を維持するため、**入力削減・キャッシュ維持・履歴制御・実行オフロード**の 4 層で設計する。

### 4.1 プロンプトキャッシュ最適化（Prefix Stability）

Anthropic / OpenAI 等の Prompt Caching を最大限に効かせるため、リクエスト構造を厳格に分離する。

```text
[1. Static System Prefix]       ← セッション中不変（キャッシュヒット対象）
    - Supervisor 基本規約（最小限・~400 tokens）
    - 最小ツール定義（常駐 9 ツール以内、MVP は 6 ツール）
    - Skill インデックス（名前＋1行説明のみ）
[2. Conversation History]       ← append-only（Compaction 境界まで不変）
    - Compaction Summary（あれば）
    - User / Assistant / ToolResult メッセージ列
[3. Dynamic Turn Ephemeral]     ← 毎ターン末尾に付与（履歴に重複保存しない）
    - 圧縮状態ダイジェスト（SUPERVISOR BRIEF）
    - 今回起床させたイベント詳細（Escalation パケット等）
```

- 動的情報（現在時刻、実行中ジョブ一覧、タスク進捗）を System Prompt 先頭に入れないことで、**KV Cache の無効化を防ぐ**。
- `SUPERVISOR BRIEF` は「そのターンの最新スナップショット」として最新ユーザー入力に添付し、過去ターンに残った古い Brief は次ターン以降のモデル入力から自動除外（`ephemeral` 扱い）する。

### 4.2 最小ツールセット＋オンデマンド Skills

`pi` の哲学にならい、常時ロードする組み込みツールを最小限に絞る。

| カテゴリ | 組み込みツール（最小構成） | 備考 |
| :--- | :--- | :--- |
| ファイル閲覧 | `read`（行範囲指定必須/上限付） | 巨大な全文読み込みを禁止 |
| 軽量調査 | `exec`（短時間・読み取り専用 Pipe 実行） | 長時間処理・ファイル変更・ビルド実行はコード側で拒否し `dispatch` へ誘導（§8.3） |
| タスク制御 | `task_manage`（作成/分割/更新/依存/状態遷移） | 1ツールにアクション集約しスキーマ消費を削減 |
| 実行委譲 | `dispatch`（ジョブ/Worker/Hancho 投入・待機） | 並列投入＋単一 wait を標準サポート |
| 判断応答 | `resolve`（Escalation 回答 / Triage 決定） | `rationale` 必須 |
| 知識参照 | `skill_load` / `memory_query` | 必要時のみ詳細ドキュメントをロード |
| MCP | `mcp_enable`（サーバー単位でツール定義を展開） | 既定はサーバー名と 1 行説明のみ（§9.3） |
| セッション操作 | `session_manage`（作成/Fork/分岐/切替/要約持ち帰り/アーカイブ） | 初期コンテキストはハーネスが組み立てる（§5.4） |

- MCP サーバーのツールも全件を無条件に LLM へ渡さず、**プロファイルまたはオンデマンド展開**（ツール一覧の要約のみ見せ、必要なサーバーだけ有効化）を可能にする。
- **意図的に持たないツール**: Supervisor が自ら手を動かして Worker 化することを防ぐため、`write` / `edit` / `patch` 系のファイル編集ツールは組み込みツールに含めない（§8.3）。

### 4.3 ツール出力の事前射影と外部退避（Output Projection）

- すべてのツール・Worker 出力は必ず `<data-dir>/logs/` に全文保存する。
- LLM コンテキストへ返す前に、ハーネス側で以下を適用する:
  1. **フィールド射影**: JSON 出力は必要なキー（例: `id,state,exitCode,summary,error`）だけを抽出。
  2. **末尾優先トリミング**: ビルド・テストログは先頭ではなく**エラーが出やすい末尾 N 行＋先頭サマリ**を残す（中央カットによる重要情報の欠落を防ぐ）。
  3. **上限ガード**: 既定 `max_bytes`（例: 4KB〜8KB）を超えた分は切り詰め、「全文パスと総行数」を 1 行添える。

### 4.4 非破壊コンテキスト編集と圧縮（`pi` 由来）

セッションの生ログを壊さずに、LLM へ送るトークン量だけを自在に削減する 3 機構を持つ。

1. **`context_edit`（ピンポイント削減）**
   - 過去の巨大な `toolResult` や解決済み試行錯誤エントリに対し、`replacement: null`（除外）または短い 1 行要約への置換エントリを追記する。
   - 生履歴・UI 表示・監査ログ・コスト集計は一切破壊されない。自動ルール（例: 5 ターン以上前の大型 `toolResult` を自動でパス参照に折りたたむ）も設定可能。
2. **`compaction`（閾値自動／手動圧縮）**
   - コンテキスト使用率が閾値（例: 70%）を超えた際、または `/compact` 実行時に、古い履歴を構造化要約（目的・決定事項・未解決課題・参照ファイル・関連 Task ID）へ圧縮し、`firstKeptEntryId` を記録する。
   - Compaction 要約自体は安価な小型モデルに委譲可能とする。
3. **`branch_summary`（ブランチ要約）**
   - 調査用ブランチで大量のトークンを使って原因を特定した後、本流ブランチへ戻る際に「結論だけ」を要約エントリとして持ち帰る。

#### 4.4.1 圧縮エンドポイントの差し替えとハイブリッド圧縮

- **圧縮用エンドポイントは 1 つの抽象（`ICompactor`）として用意し、中身は差し替え可能**にする。実装候補:
  - ローカル LLM（Ollama + Qwen 系など、OpenAI 互換 API 経由）
  - 安価なクラウドモデル
  - 機械的圧縮のみ（LLM 呼び出しなし）
- **既定の発火閾値はコンテキスト窓の 70〜80%**（設定可能）。
- **ハイブリッド圧縮**: まず機械的圧縮（正規表現による定型ログ除去・重複行折りたたみ・末尾優先切り詰め・`context_edit` 自動ルール）で削れるだけ削り、それでも閾値を超える場合のみ LLM 要約を実行する。LLM コストと要約による情報欠落の両方を抑える。

#### 4.4.2 圧縮戦略ルーター（拡張テーマ）

- 圧縮戦略（例: A=機械的のみ / B=構造化要約 / C=Task 単位要約＋RAG 退避）を **タスク種別（調査・実装監督・障害対応など）で切り替えるルーター** を後付けできる構造にする。
- 初期実装は固定戦略 1 本とし、ルーターは Phase 3 以降の拡張とする。
- **戦略の良し悪しは合成ベンチマークだけでなく、実際のタスク分布（実セッションログのリプレイ）で測る**。評価指標: 圧縮後の判断一致率、再調査発生回数、トークン削減率、圧縮コスト。

### 4.5 統合トークン・コスト計測

- Supervisor 自身の `input` / `output` / `cacheRead` / `cacheWrite` と、配下 Worker（Hancho `usage` またはローカル Worker の `stream-json`）のトークン・コストを `usage` エントリとして統一記録する。
- UI 上に「Supervisor 消費」「Worker 消費」「キャッシュヒット率」「コンテキスト残量」を常時表示し、浪費にすぐ気づけるようにする。

### 4.6 RAG による履歴・Worker 出力の取り出し

- 全履歴をコンテキスト窓に入れるのではなく、**関連する断片だけを検索して渡す**。
- **Supervisor の窓には要約だけを置き、Worker の生出力は外部ストア（`<data-dir>/logs/` ＋検索インデックス）に退避**し、必要時に `memory_query`（または専用 `recall`）で引き出す。
- インデックスは当初は軽量なキーワード／BM25 で始め、埋め込み検索（ローカル埋め込みモデル）は差し替え可能な拡張とする。

---

## 5. セッション管理設計（`pi` 参考・自由度重視）

### 5.1 ツリー型 JSONL フォーマット

セッションは 1 ファイル = 1 ツリーの **Append-only JSONL** として保存する。すべてのエントリが `id` と `parentId` を持つため、ファイル分割なしでインプレース分岐（Branch）が可能。

```json
{"type":"session","version":1,"id":"sess_01J...","projectId":"P-3","title":"Auth Refactor Supervision","cwd":"D:/wsgit/Proj","createdAt":"2026-12-10T01:20:00Z"}
{"type":"message","id":"e001","parentId":null,"ts":"...","role":"user","content":"Auth リファクタリングを進めて"}
{"type":"task_link","id":"e002","parentId":"e001","ts":"...","action":"attach","taskId":"T-12"}
{"type":"message","id":"e003","parentId":"e002","ts":"...","role":"assistant","model":"claude-sonnet-4-5","content":[...],"usage":{...}}
{"type":"context_edit","id":"e004","parentId":"e003","ts":"...","targetId":"e003","replacement":"[toolResult compacted -> logs/j44.log]"}
{"type":"compaction","id":"e005","parentId":"e004","ts":"...","firstKeptEntryId":"e003","tokensBefore":64200,"summary":"..."}
```

### 5.2 主なエントリ種別

| `type` | 役割 | コンテキスト再構築時の扱い |
| :--- | :--- | :--- |
| `session` | ヘッダ（ID、タイトル、`cwd`、初期 `projectId` / `parentSessionId`、タグ） | メタデータ（ツリー外）。現在の所属の正は `graph.json`（§6.0.6） |
| `message` | `user` / `assistant` / `toolResult` / `system_patch` | アクティブブランチ上で再生 |
| `model_change` | モデル・推論強度の切替記録 | 以降のデフォルトモデルを更新 |
| `compaction` | 履歴圧縮境界と要約 | これ以前を `summary` に置換し `firstKeptEntryId` から保持 |
| `branch_summary` | 別ブランチからの要約合流 | 知識ブロックとして注入 |
| `project_move` | Session の所属 Project の変更記録（移動元・移動先・操作者） | モデル入力には含めず、UI・監査に使用 |
| `parent_change` | 親 Session の付け替え記録（旧親・新親・操作者） | モデル入力には含めず、UI・監査に使用 |
| `session_input` | 上流 Session の Output（選択部分）の受け取り（§6.0.1） | 知識ブロックとして注入 |
| `session_output` | この Session の Output（版付き、`publish_output` ごとに追記） | モデル入力には含めず、下流への受け渡しに使用 |
| `context_edit` | 過去エントリの非破壊除外/置換 | 対象エントリのモデル送信内容のみ上書き |
| `task_link` | Task との紐付け・解除・参照 | ダイジェスト生成対象 Task の決定 |
| `usage` | Worker 消費・Compaction 消費等の付随コスト | モデル入力には含めず、集計のみ反映 |
| `label` | 任意ノードへのブックマーク・メモ | UI ナビゲーション・分岐起点の目印 |

### 5.3 セッション操作の自由度

- **インプレース分岐（Branch）**: 任意の過去ノードを選んで別方針を試す。失敗しても元の枝へ 1 クリックで戻れる。
- **Fork / Clone**: 現在のアクティブブランチだけを新ファイルへ切り出し、別タスクや別モデルの実験へ転用。
- **マルチセッション並列管理**: ワークスペースごとに複数セッションを保持し、GUI サイドバーから即座に切替・検索・タグ付け・アーカイブ。
- **手動コンテキスト剪定**: UI 上で任意の過去メッセージ／ツール出力を選び「今後のコンテキストから除外（`context_edit`）」を 1 クリックで実行可能。

### 5.4 LLM によるセッション操作（`session_manage`）

セッションの作成・分岐・Fork をユーザー操作だけでなく、Supervisor LLM 自身にも行わせる。

- **アクション**: `plan`（ゴール付き Project からの Session 分割、§6.0）/ `create`（動的追加、`projectId` 省略で Workspace 直下、`parentSessionId` 指定で子 Session）/ `move`（親の付け替え・Project 間・Workspace 直下への移動、子孫ごと、§6.0.4）/ `send`（親から子への指示）/ `connect` / `disconnect`（接続の張り替え、§6.0.1）/ `publish_output`（版付き出力、§6.0.1）/ `fork` / `branch` / `switch` / `archive`。
  - Project 区画の操作（`project_create` / `project_update` / `project_merge` / `project_archive`）も同じツールに含める。
  - タイトル・タグ・紐付け Task の決定も LLM に任せられる（例: ユーザーの最初の一言から `create` を判断）。
- **一手ずつとの整合**: セッション操作も 1 ターン 1 アクションの一手として扱う（例:「新セッションを作成し T-15 を紐付ける」で一手）。
- **初期化はハーネスが行う**: LLM が指定するのは `purpose`（1 行）と `taskIds` などの最小引数のみ。新しいセッションの初期コンテキスト（親セッションの要約、`task_link`、目的）はコード側で組み立てる。
  - LLM に任せるのは判断だけで、組み立てはコードが担う。
- **ハーネスによる強制**:
  - **Session 数は制限しない**: 作成数・保持数とも無制限（`idle` / `dormant` の Session は何個あってもよい）。分岐深さと、LLM が作る親子階層の深さ（既定 3、§6.0.4）のみ上限を設け、超過時は Escalation する。
  - 子 Session から親へは `publish_output` による出力（随時・版付き）のみを戻し、会話履歴は渡さない（親子関係の詳細は §6.0.4）。Session は明示的に終わらない前提のため、`idle` 移行時にハーネスが publish を促す（§6.0.2）。
  - `archive` / 削除は §3.3 のポリシーで既定 `confirm`。
- **並行度は資源側で制御する**: Session 数ではなく、ハーネスが次の 2 つを制御する。
  - **LLM 同時リクエスト数（Provider ごと）**: 既定 2。超えた Session のターンは順番待ちになる（HTTP 同時実行数・レート制限対策）。
  - **Worker 同時実行ジョブ数**: 既定 4。超えた `dispatch` はキューに入る。
- **増やしすぎへの対処**: 上限で止めず、`SUPERVISOR BRIEF` に「active Session N 個／順番待ち M 件」を載せて LLM の判断材料にする。
- **自動作成のトリガー提案**: 次の状況でハーネスが `SUPERVISOR BRIEF` にセッション作成の提案を載せ、実行するかどうかは LLM が判断する。
  - Compaction が短期間に繰り返されている
  - 無関係な Task が同一セッションに混在している
  - 調査ブランチのトークン消費が閾値を超えた
- **監査**: LLM が行ったセッション操作は `actor: "supervisor"` と `rationale` を付けて記録し、ユーザー操作と区別して UI に表示する。

---

## 6. タスク管理設計（自由度重視・Session 疎結合）

### 6.0 作業単位の階層と Session Planning

Kantoku の Task は Hancho の task（ジョブ投入単位）より粒度が大きく、同じ「タスク」と呼ぶと混乱する。そのため、Kantoku は **Workspace を起点**とし、その中に任意で **Project（区画）** を切って Session をまとめる。

| 単位 | 粒度 | 誰が作るか | 例 |
| :--- | :--- | :--- | :--- |
| **Workspace** | 作業ディレクトリ（`<workspace>/.kantoku/`） | ユーザー | `D:\wsgit\Proj` |
| **Project** | Workspace 内の任意の区画（`P-3`）。ゴールは任意 | ユーザーまたは Supervisor LLM | 「認証まわりを刷新し CLI テストを整備する」 |
| **Session** | 1 つの文脈で監督する作業の流れ。Project に属しても、Workspace 直下に置いてもよい | ユーザーまたは Supervisor LLM（Session Planning） | 「Auth リファクタ監督」「CLI テスト整備」 |
| **Task / Card** | 検証条件付きの作業単位。Hancho task / job に対応 | 各 Session の Supervisor | `T-12.1`「verifier 分離」 |

- **Workspace 起点**: `kantoku-cli`（GUI / TUI も同じ）は Workspace を開いた状態で始まる。Project を作らなくても、Workspace 直下で Session をすぐ始められる。
- **Project は区画**: Project は Session をまとめる入れ物で、ゴールは任意。ゴールを持つ Project だけが Session Planning と完了判定（§6.0.2）の対象になる。Project の作成・名前変更・統合・アーカイブはいつでもできる。
- **自由な移動**: Session は Project 間、および Workspace 直下との間を自由に移動できる（`session_manage move`）。移動しても Session の履歴・出力・接続（`edges`）はそのまま保たれ、Session 履歴には `project_move` エントリが残る。
- **自由な接続**: Session 間の接続（§6.0.1）は Workspace 単位で持つため、Project の境界をまたいでつなげる。ユーザーも Supervisor も `connect` / `disconnect` で後から張り替えられる。
- **Session Planning**: ゴール付きの Project を与えられた Supervisor は、**最初の一手として Project をセッションに分割する**（`session_manage` の `plan`）。分割基準は「文脈を共有すべき作業かどうか」（Context Partitioning）とし、各 Session には `purpose` と担当範囲を 1 行で付ける。
- 分割後、各 Session の中で Task / Card への分解と Hancho への投入を行う（§6.1 以降）。
- **動的な Session 追加**: 最初に全部を分割しきる必要はない。最初の Plan は粗くてよく、作業が進んで新しい作業の流れが必要になった時点で `session_manage create`（`projectId`（省略で Workspace 直下）と `ports` 付き）で Session を追加する。初期 Plan と動的追加はいずれも `graph.json` の `nodes` に記録される（`addedBy: "plan" | "dynamic"`）。
- **ハーネスによる強制**: Session Plan は構造化出力（`sessions[]: {purpose, scope, ports?}` と `edges[]`）として厳格にパースし、空の `purpose`・重複した `scope`・循環する `edges` は再プロンプトする。Plan 自体はユーザーが GUI/TUI で確認・修正でき、`plan` を `confirm` ポリシーにする設定も選べる。
- **再計画**: 各 Session の `publish_output` や `idle` 移行を受けて、Project の Supervisor は Session Plan を見直せる（追加・統合・休眠）。

#### 6.0.1 Session 間の出力接続（Session Output → Input）

Session は孤立させず、ある Session の出力を別の Session の入力としてつなげる。

- **Session Output**: Session は区切りごとに `publish_output` で構造化出力の**新しい版**（v1, v2, …）を出す。終了時に一度だけ出すものではない。`summarize_back` は「最後の publish」の別名として残す。
  - `summary`（結論）、`decisions[]`（決定事項と理由）、`artifacts[]`（生成ファイル・ログのパス）、`openIssues[]`（未解決課題）
  - 生出力は外部ストアに残し、出力には参照パスだけを入れる（§4.6）。
- **接続の宣言**: 接続は Workspace の `edges[]`（`<data-dir>/graph.json`、Project をまたいでよい）（`from`: 上流 Session の出力ポート、`to`: 下流 Session の入力ポート、`when`: 受け取り条件）で宣言する（ポートは §6.0.3）。上流の**完了**は待たず、上流が条件を満たす出力を出した時点で下流に渡す。
  - ポートを定義していない Session では、`from` に `select`（`summary` / `decisions` / `artifacts` / `openIssues`）を書いて出力の一部を直接渡せる。
  - `when` の例: `every_publish`（毎回の publish。初回は全量、以降は差分）、`decision:<key>`（特定の決定事項が入った）、`artifact:<glob>`（特定ファイルが出た）、`manual`（Supervisor が明示的に渡す）。旧 `first_publish` は `every_publish` の互換 alias。
- **ハーネスによる受け渡し**: 上流の出力が `when` を満たすと、ハーネスが選択された部分だけを下流 Session に `session_input` エントリとして注入し、下流を起床させる。下流の LLM は上流の会話履歴を一切読まない。
- **版の更新**: 上流が新しい版を出したら、ハーネスは下流に差分（変わった `decisions` / 追加 `artifacts` 等）だけを通知して起床させる。取り込むか無視するかは下流の LLM が判断し、どの版を使ったかを `session_input` に記録する。
- **構造**: Project 内の Session は出力でつながった DAG になる（Hancho の BT ほど複雑な制御は持たず、依存と受け渡しだけ）。

#### 6.0.2 Session は終わらない（ライフサイクル）

Session は「完了する作業」ではなく「出力を出し続ける文脈」として扱う。実際の使い方では Session ははっきり終わらず、なんとなく使われなくなる。

- **状態**: `done` を持たない。`active` → `idle`（一定時間・一定ターン動きがない）→ `dormant`（休眠）。いずれの状態からでも、ユーザーの入力・`session_input` の到着・Supervisor の `switch` で `active` に戻れる。`archive` だけはユーザーが明示的に行う操作として残す（§3.3 で `confirm`）。
- **idle 移行時の処理**: 前回の publish 以降に進展があれば、ハーネスは Session に publish を促す（またはハーネスが要約を作って publish する）。出力が古いまま放置されないようにする。
- **Project の完了判定**: 「全 Session が終わったら」ではなく、**ゴールの達成条件**で判定する（紐付く Task の `success` 条件＋Supervisor の判断）。達成時点で残っている Session はまとめて `dormant` にする。

- **状態インジケーター（点）**: Session 一覧では Session 名の横に色付きの点で状態を示す（GUI / TUI / CLI の一覧で共通）。

| 表示 | 意味 | 条件 |
| :--- | :--- | :--- |
| ● 緑 | 実行中 | `active` で LLM ターン中、または配下ジョブが実行中 |
| ● 橙 | 要対応 | 承認待ち（`confirm`）・Escalation・必須入力の待機タイムアウトなど、ユーザーの操作が必要 |
| ● 青 | 未読 | ユーザーが最後に見た後に新しい `publish_output` の版や重要イベントが出た |
| ○ 灰 | 待機 | `idle`（中抜きの点） |
| （なし） | 休眠 | `dormant` |

  - 優先順位は 橙 > 緑 > 青 > 灰（複数該当時は最も優先度の高い 1 つを表示。青は他の点の右肩に小さく重ねてもよい）。
  - 未読は Session ごとに `lastSeenOutputVersion`（ユーザーが最後に開いた時点の出力版）を記録して判定し、Session を開くと消える。
  - 色だけに頼らず、ツールチップ／TUI では記号（`●` `!` `*` `○`）でも区別できるようにする。

#### 6.0.3 Session ノードと入出力ポート

Session をノードとして扱い、**入力ポートと出力ポート**で他の Session とつなぐ。Session 間でやり取りする情報は、すべてポートを通る（親子の受け渡し、`edges`、ユーザーの手入力も同じ仕組みに載せる）。

**(1) 組み込みポート（すべての Session が最初から持つ）**

| ポート | 向き | `kind` | 用途 |
| :--- | :--- | :--- | :--- |
| `out.summary` | 出力 | `summary` | 結論。ポートを定義しない Session の出力はここに入る |
| `out.decisions` | 出力 | `decisions` | 決定事項と理由 |
| `out.artifacts` | 出力 | `artifact`（複数） | 生成ファイル・ログのパス |
| `out.openIssues` | 出力 | `text`（複数） | 未解決課題 |
| `in.instructions` | 入力 | `text` | ユーザーや親（`send`）からの指示 |
| `in.children` | 入力 | `summary`（複数受け） | 子 Session からの上向き出力（§6.0.4） |

- これまでの `select`（`summary` / `decisions` / `artifacts` / `openIssues`）は、組み込み出力ポートの指定と同じ意味になる。
- 親子の暗黙の接続は「子の `out.summary` / `out.openIssues` → 親の `in.children`」、`send` は「親 → 子の `in.instructions`」として表す。

**(2) カスタムポートの定義**

- `ports.in[]` / `ports.out[]` に `name`、`kind`、補足を書く。
  - `kind`: `text` / `summary` / `decisions` / `artifact` / `json`
  - 補足: `required`（入力のみ）、`accept`（入力のみ。`one` = 最新 1 件／`many` = 送り元ごとに並べる。既定 `one`）、`glob`（`artifact` のみ）、`schema`（`json` のみ）、`description`（1 行。LLM に見せる説明）
- 定義するのは、`plan` / `create` 時の LLM の提案か、ユーザーの GUI/TUI 操作。LLM による実行中の追加・変更は自分の Session に限り、他の Session のポート変更は `confirm`。
- ポートを消したり `kind` を変えたりして既存の `edges` が合わなくなった場合、その接続は「切断状態」としてグラフ上に残し、BRIEF と状態インジケーター（橙）で知らせる。勝手には消さない。

**(3) 出力ポートへの書き込み**

- `publish_output` は `{"ports": {"<name>": <値>, ...}}` で、**変わったポートだけ**を書けばよい（部分更新）。
- **版はポート単位**で持つ（`auth_api@v3`）。下流の `when` や差分通知はポートの更新で発火する。
- **`artifact` ポートはハーネスが自動で埋める**: Worker の実行後、`glob` に合うファイルが作成・更新されていれば、ハーネスがパス・サイズ・ハッシュを書き込んで新しい版にする。LLM のターンを使わない。
- `idle` 移行時に組み込み `out.summary` が古ければ、publish を促す（§6.0.2）。

**(4) 検証（ハーネスが行う）**

| `kind` | 検証内容 | 不合格時 |
| :--- | :--- | :--- |
| `text` | 空でない、上限バイト以内 | 再プロンプト |
| `summary` | 上限トークン以内（既定 400） | 再プロンプト（要約し直し） |
| `decisions` | 各項目に `key` と `rationale` がある | 再プロンプト |
| `artifact` | ファイルが実在し、`glob` に合う | 再プロンプト（自動書き込み時は書き込まない） |
| `json` | JSON として正しく、`schema` があれば適合 | 再プロンプト |

- 再プロンプトは §3.6 と同じく最大 2 回。超えたら、そのポートだけ書き込まずに Escalation する（他のポートの更新は生かす）。

**(5) 接続時の型の合わせ方**

- 同じ `kind` 同士は常に接続できる。
- 変換して接続できる組み合わせ: `summary` → `text`、`decisions` → `text` / `summary`（箇条書きに整形）、`json` → `text`（整形表示）。
- `artifact` は `artifact` にしかつながない（中身を勝手に読み込まない）。
- `json` 同士で `schema` がある場合は、受け側の必須フィールドが送り側にあるかを接続時に確認し、なければ警告する。
- 合わない接続は `connect` 時に拒否する。

**(6) エッジによる出力の受け渡し（配信仕様）**

- エッジは、上流 Session の出力ポートから下流 Session の入力ポートへ、**版付き出力（`publish_output`）**を受け渡す。**リアルタイムのトークンストリームではない**（生成途中のトークンを逐次流すのではなく、`publish_output` で確定・版付けされた出力単位で配信する）。
- 受け渡しはエッジの `when` 条件でゲートされる:
  - `every_publish`: 毎回の `publish_output` で配信し、初回は全量、以降は差分を渡す（MVP では差分通知を省略し、新しい版を丸ごと再注入する、§1.4）。旧 `first_publish` は互換 alias。
  - `manual`: 自動配信せず、Supervisor またはユーザーが明示的に渡したときのみ配信する。
  - `decision:<key>`: 出力に指定キー（`<key>`）の決定事項（`decisions`）が含まれたときに配信する。
  - `artifact:<glob>`: `glob` に一致する成果物（`artifacts`）が出力されたときに配信する。

**(7) 入力ポートでの受け取り**

- 値は `session_input` エントリとして注入する。注入の形は `kind` ごとに決める:
  - `text` / `summary` / `decisions`: 本文を入れる（上限を超える分は切り詰め、全文の参照先を付ける）。
  - `artifact`: パス・サイズ・更新時刻だけを入れる。中身が必要なら Session 自身が `read` する。
  - `json`: 小さければ本文、大きければパスと先頭部分。
- `accept: one` は新しい値で置き換え、`accept: many` は送り元ごとに最新値を並べる。
- **`required` 入力**: すべてそろうまで、その Session は LLM ターンを始めない。待機が既定時間（例: 30 分）を超えたら状態インジケーターを橙にして Escalation する。ユーザーは `port set` でその入力に値を手入力して待機を解除できる。
- どの送り元のどの版を使ったかを `session_input` に記録する（後から「どの情報で判断したか」を追える）。

**(8) その他**

- **ポートは省略可能**: カスタムポートがない Session は、組み込みポートだけで動く。
- **ノードモデルの共通化**: §9.4.2 の差し替え可能コンポーネント（圧縮・ルーター・評価）と同じ「ノード＋エッジ」のデータモデルに載せる。Workspace の Session グラフ（Project ごとに囲んで表示、親子は入れ子、切断状態の接続は赤）は、GUI（Tasks タブ横の Graph 表示）では**基本的な編集ができるグラフエディタ**（ノードの配置・移動やポート間の接続／切断など）として提供し、TUI では `/graph` で表示する。Sessions タブのドラッグ＆ドロップ（GUI）やコマンド（TUI / CLI）からの移動・接続も引き続き行える。
- **MVP**: 組み込みポートのみ（カスタムポート・型変換・自動 `artifact` 書き込みは後回し）。

#### 6.0.4 Session の親子関係

Session の中に**子 Session** を作れるようにする。子 Session は親の仕事の一部を別の文脈に切り出したもので、親はその子を監督する立場になる。

**他の関係との違い**

| 関係 | 意味 | 文脈 |
| :--- | :--- | :--- |
| 分岐（Branch / Fork, §5.3） | 同じ Session の別の履歴を試す | 分岐点までの履歴を共有 |
| 接続（edges, §6.0.1） | 対等な Session 間で出力を流す | 共有しない |
| **親子** | 親が子に仕事を任せ、子の結果を受けて監督する | 共有しない（出力だけが上下に流れる） |

**作成**

- `session_manage create`（`parentSessionId` 付き）で作る。LLM が自分の子を作る場合は `spawn` と記録する（`addedBy: spawn`）。
- 子の初期コンテキストはハーネスが組み立てる: 親の `purpose`、親が渡す指示 1 行、親の最新出力から選んだ部分、子の `scope`。親の会話履歴は渡さない。
- 子の `scope` は親の `scope` の範囲内に制限する（範囲外は再プロンプト）。承認ポリシーは親から継承する。

**親子間の情報の流れ**

- **上向き（子 → 親）**: 子の `publish_output` は暗黙の接続（子の `out.summary` / `out.openIssues` → 親の `in.children`、§6.0.3）で親へ `session_input` として届き、親を起床させる。明示の `edges` を張れば他の部分も渡せる。
- **下向き（親 → 子）**: 親は `session_manage send`（子の `in.instructions` への書き込み）で子に追加指示や方針変更を送れる。子は起床してそれを最新のユーザー入力として扱う。
- **兄弟間**: 暗黙の接続はない。必要なら親またはユーザーが `connect` で明示的につなぐ。
- 親の `SUPERVISOR BRIEF` には子の一覧（状態・最新出力の版・要対応の有無）を 1 行ずつ載せる。

**状態とライフサイクル**

- 親子でも Session は終わらない（§6.0.2）。親が `idle` / `dormant` になっても子は動き続け、子の出力が届けば親は起床する。
- **状態インジケーターの集約**: 子が「要対応（橙）」や「未読（青）」なら、親の点の右肩に小さく同じ色を重ねて示す。折りたたんだ親から子の問題に気づけるようにする。
- **Project の完了判定**（ゴール付き Project のみ）は子孫を含めて判定し、達成時は子孫もまとめて `dormant` にする。
- **アーカイブ**: 親を `archive` するときは、子孫もまとめてアーカイブするか、子を祖父母（または Project 直下）へ付け替えるかをユーザーに確認する（`confirm`）。
- 並行度は親子でも共通の上限（LLM 同時リクエスト数・Worker 同時実行数、§5.4）を使い、親子専用の上限は設けない。LLM が作る階層の深さのみ既定 3 までとし、ユーザーが作る分には制限しない。

**移動（付け替え）**

- `session_manage move` で、Session を別の親の子にする／親から外して Project 直下や Workspace 直下に置く／別の Project へ移す、を行える。**子孫はまとめて一緒に移動する**。
- 自分の子孫の下へは移動できない（循環禁止）。
- 移動時のふるまい:
  - 旧親: 子が外れたことを `session_input` で通知し、BRIEF の子一覧から外す。
  - 新親: 移ってきた子の最新出力を `session_input` として渡し（追いつき）、以降は暗黙の上向き接続が新親へ向く。
  - 子本人: 履歴に `parent_change` エントリを記録する。履歴・出力・明示の `edges` はそのまま保たれる。`scope` が新親の範囲外になる場合は警告し、ユーザーに確認する。
- 操作できる範囲: ユーザーはどの Session でも移動できる。Supervisor LLM は自分の子孫の付け替えのみ `allow`、それ以外への移動は `confirm` とする。

**表示**

- GUI の Sessions タブは「Project → ルート Session → 子 Session」のツリーで表示し、折りたためる。Session を別の Session の上へドラッグすると子に、Project 見出しへドラッグするとその Project のルートになる。
- TUI / CLI は `/move <session> --parent <session>` / `--project <project>` / `--root` で同じ操作を行う。

#### 6.0.5 ピン止め

よく見る Workspace・Project・Session を一覧の上に固定できるようにする。

- **Workspace のピン止め**: 最近開いた Workspace の一覧（Workspace 切替メニュー、起動時の選択画面、`kantoku-cli workspace list`）で、ピン止めした Workspace を先頭にまとめて表示する。ピン止めした Workspace は、しばらく開かなくても一覧から消えない（最近使った一覧は既定 20 件まで、ピン止めは数えない）。Workspace は複数のディレクトリにまたがるため、この情報は Workspace の `.kantoku/` ではなくユーザー共通設定の `workspaces.json` に保存する。
- **Project のピン止め**: Workspace の Project 一覧で、ピン止めした Project を先頭にまとめて表示する。
- **Project 内のピン止め**: Project の中で、ピン止めした Session をその Project 内の先頭にまとめて表示する。Workspace 直下（「未分類」）と、子 Session の並び（親の下）でも同じようにピン止めできる。
- **並び順**: ピン止めした項目どうしの順番はドラッグ（GUI）または `pin --order` で並べ替えられる。ピン止めしていない項目は最終更新順。
- **ピン止めは表示だけに効く**: 状態（`active` / `idle` / `dormant`）、並行度、Supervisor の判断には影響しない。休眠中の Session をピン止めしても起床しない。
- **移動したとき**: Session を別の Project や親へ移動しても、ピン止めは保ったまま移動先のピン止めグループの末尾に入る。Project を統合したときも同様。アーカイブするとピン止めは外れる。
- **誰が操作するか**: ピン止めはユーザーの表示設定なので、ユーザーだけが操作する（Supervisor LLM のツールには含めない）。
- **操作**: GUI は一覧の項目のピンアイコンまたは右クリック、TUI は `/pin`、CLI は `kantoku-cli workspace pin <path>` / `kantoku-cli project pin <id>` / `kantoku-cli session pin <id>`（`--off` で解除）。
- **保存先**: Workspace はユーザー共通設定の `workspaces.json`（`path` / `pinned` / `pinOrder` / `lastOpenedAt`）、Project は `projects/<id>.json` の `pinned` / `pinOrder`、Session は `graph.json` のノードの `pinned` / `pinOrder`（並び順はそのノードが属する Project・Workspace 直下・親の中で数える）。

#### 6.0.6 データモデル（`graph.json` / `projects/<id>.json`）

Session のノード情報（ポート）と接続は Workspace 単位の `<data-dir>/graph.json` に、Project の区画情報は `<data-dir>/projects/<project-id>.json` に保存する。Session が「どこに属するか」は、ルート Session の `projectId`（`null` で Workspace 直下）と、子 Session の `parentSessionId` を正とする。子 Session は `projectId` を持たず、親から継承する。移動はこの 2 つの値の書き換えだけで済む。なお、Task と Project の紐付けは Task 側（`tasks/<task-id>.json` の `projectId`）を正とし、`projects/<project-id>.json` の `tasks` は参照用インデックスとして同期する。

```json
// graph.json（Workspace 単位）
{
  "nodes": [
    { "sessionId": "sess_01J", "projectId": "P-3", "pinned": true, "pinOrder": 0, "purpose": "Auth リファクタ監督", "scope": ["src/auth/**"], "addedBy": "plan",
      "ports": { "in": [],
                 "out": [{ "name": "auth_api", "kind": "summary" },
                         { "name": "verifier_src", "kind": "artifact", "glob": "src/auth/verifier.*" }] } },
    { "sessionId": "sess_01K", "projectId": "P-3", "purpose": "CLI テスト整備", "scope": ["tests/cli/**"], "addedBy": "plan",
      "ports": { "in":  [{ "name": "auth_api", "kind": "summary", "required": true }],
                 "out": [{ "name": "test_report", "kind": "artifact", "glob": "build/test-report.*" }] } },
    { "sessionId": "sess_01M", "projectId": null, "purpose": "LNK2019 原因調査", "scope": ["build/**"], "addedBy": "user" },
    { "sessionId": "sess_01N", "parentSessionId": "sess_01J", "purpose": "verifier の境界整理", "scope": ["src/auth/verifier*"], "addedBy": "spawn" }
  ],
  "edges": [
    { "from": "sess_01J.out.auth_api", "to": "sess_01K.in.auth_api", "when": "artifact:src/auth/verifier.*" },
    { "from": { "session": "sess_01J", "select": ["openIssues"] }, "to": "sess_01M.in.instructions", "when": "every_publish" }
  ]
}
```

```json
// projects/P-3.json（区画）
{ "id": "P-3", "title": "Auth 刷新", "pinned": true, "pinOrder": 0, "goal": "認証まわりを刷新し CLI テストを整備する", "status": "running", "tasks": ["T-12", "T-15"] }
```

### 6.1 Session と Task の分離モデル

チャット履歴（Session）と仕事の状態（Task）を分離することで、**コンテキスト圧縮やセッション切替を行っても仕事の進捗・依存・成果物検証が一切失われない**。

```text
Session A (設計・方針決定) ──┐
                             ├──(M:N task_link)──▶ Task T-12 (親タスク)
Session B (実装監督・監視) ──┘                        ├─ Card T-12.1 [done]
                                                      ├─ Card T-12.2 [running] (dependsOn: T-12.1)
Session C (別件の障害調査) ────(task_link)────────▶ Task T-15 (独立タスク)
```

### 6.2 Task データモデル

Task は `<data-dir>/tasks/<task-id>.json`（および状態遷移ログ `events.jsonl`）で管理する。

```json
{
  "id": "T-12",
  "projectId": "P-3",
  "parentId": null,
  "title": "Auth module refactor",
  "status": "running",
  "priority": 10,
  "dependsOn": ["T-10"],
  "labels": ["backend", "p1"],
  "linkedSessions": ["sess_01J..."],
  "backend": { "type": "hancho", "taskId": "task_12", "queue": "main" },
  "spec": {
    "summary": "Split token verifier from session store",
    "instructionsFile": "doc/cards/T-12.md",
    "allowedPaths": ["src/auth/**"]
  },
  "success": {
    "exitCode": 0,
    "filesNewer": ["build/Release/app.exe"],
    "outputRegex": "100% tests passed",
    "outputSchema": null
  },
  "execution": {
    "engine": "opencode",
    "model": "deepseek-v4.1-flash",
    "timeoutSec": 900,
    "maxAttempts": 2
  },
  "artifacts": {
    "logFile": "logs/proc_44.log",
    "streamFile": "logs/proc_44.stream.jsonl",
    "resultSummary": "Refactored verifier, 18/18 tests passed"
  },
  "notes": []
}
```

### 6.3 状態遷移と自由なタスク操作

- **状態**: `draft` → `ready` → `queued` → `running` → `verifying` → `done`
  - 異常・制御系: `blocked`（依存未達/失敗）、`waiting_decision`（Escalation 待ち）、`paused`、`failed`、`cancelled`
- **自由な操作（人間・Supervisor 双方から実行可能）**:
  - 作成・編集・階層化（親タスク ↔ サブタスク / カード分割）・統合
  - `dependsOn` の動的追加・解除（DAG 循環検出つき）
  - 優先度・担当エンジン/モデルの変更
  - 一時停止（Pause）/ 再開（Resume）/ リトライ（条件パッチ付 Re-run）
  - **Takeover（引き取り）**: Worker が詰まったタスクを人間または別 Session が引き取り、手動完了（`complete --reason`）して後続の `blocked` を自動解除
  - **Markdown カード一括インポート / エクスポート**: Hancho の `direction import` 形式（`## <id> <title>`, `Depends on:`）と互換性を持たせ、設計フェーズからそのまま投入可能にする

### 6.4 Escalation と Triage のファーストクラス化

- **Escalation パケット**: `question`, `guidance`, `expect[]`（選択肢）, 最小限の抜粋ログ/変数を構造化保持。回答時は必ず `rationale`（判断理由）を必須記録し、将来のメモリ・監査ログとする。
- **Triage カード**: 失敗原因の分類（`timeout`, `rate_limit`, `build_error`, `test_failure`, `fast_exit` 等）と推奨アクション候補（`retry`, `retry_raise_timeout`, `switch_model`, `takeover`, `cancel`）を提示し、人間または Supervisor が 1 アクションで裁けるようにする。

---

## 7. UI 設計（OS 標準 WebView + TUI）

### 7.1 OS 標準 WebView を採用する理由と構成

当初 `litehtml` での描画も検討したが、チャットログやエラー断片の**マウスドラッグ選択・コピー**、**チェックボックス・フィルタ・インライン編集**、**日本語 IME・CJK 折り返し**、および **Windows / Linux / macOS での UI 共通化** を実用レベルで満たすため、**OS 標準 WebView** を採用する。

- **Electron との違い（ミニマム性の維持）**:
  - Chromium や Node.js をバイナリに同梱せず、OS 組み込みエンジン（Windows 11 標準の **WebView2**、macOS の **WKWebView**、Linux の **WebKitGTK**）を C++ から直接ホストするため、**実行ファイルは数 MB に収まる**。
  - フロントエンドは巨大な SPA フレームワークや Node.js ビルドに依存せず、**素の HTML / CSS / ES Modules（Vanilla JS）** をバイナリ内へ埋め込み、軽量・高速に動作させる。
- **ネイティブブリッジ（JSON-RPC 統一）**:
  - WebView ↔ C++ コア間はローカル HTTP ポートを開かず、インプロセスのメッセージブリッジ（WebView2 `PostWebMessageAsJson` / WKWebView `WKScriptMessageHandler` / WebKitGTK）で直結する。
  - ブリッジ上でやり取りするメッセージスキーマは `kantoku-cli --mode rpc`（JSONL RPC）と共通化し、プロトコル二重管理を防ぐ。

### 7.2 画面レイアウト（3ペイン・タブ切替構成）

オーソドックスで迷いにくい **3ペイン＋左右タブ切替** を基本構成とする。各ペインはスプリッタで幅調整および折りたたみ可能。

```text
+---------------------------------------------------------------------------------+
| [Kantoku] Workspace: D:\wsgit\Proj | Model: claude-sonnet-4-5 | Mode: Supervise  |
| Usage: Sup 18.4k (84% cache) | Workers 142.0k | Total $0.23 | Context [====  ] |
+---------------------+---------------------------------------+-------------------+
| [Sessions*] [Tasks] | CHAT (Conversation & Event Timeline)  | [Resources*] [PTY]|
|                     |                                       |                   |
| [+] New Session     | [User] Auth リファクタリングを進めて  | [WORKERS (1)]     |
| > Auth Refactor *   |                                       | ● J-44 opencode   |
|   ├─ e001 root      | [Supervisor] 4カードに分割して投入... |   02:14 | 18k tok |
|   ├─ e003 plan      |   ▸ Tool: dispatch (4 jobs) [folded]  |   [Log] [PTY ↗]   |
|   │  └─ [branch]    |                                       |                   |
|   └─ e005 compact   | +-----------------------------------+ | [TRIAGE (1)]      |
|                     | | ! ESCALATION E-03 (T-12.3)        | | ! TR-08 timeout   |
| > Bug Triage        | | Build failed twice (LNK2019).     | |   [retry x2]      |
|                     | | [pin-dep] [revert] [stop] [Log ↗] | |                   |
| (Tasks タブ切替時)  | +-----------------------------------+ | [USAGE / FILES]   |
| [x] T-12 Auth [2/4] |                                       | Cache: 84%        |
|   [x] T-12.1 Done   |                                       | Logs: proc_44.log |
|   [ ] T-12.2 Run    +---------------------------------------+ Memory: 3 hits    |
|   [!] T-12.3 Esc    | [Textarea (IME / Multi-line)]         |                   |
|   [ ] T-12.4 Wait   | > /compact  /branch   [Send] [Steer]  | (PTY タブ切替時)  |
|                     |                                       | $ ConPTY / Shell  |
+---------------------+---------------------------------------+-------------------+
```

| ペイン | タブ構成 | 主な役割 |
| :--- | :--- | :--- |
| **左ペイン（管理）** | `Sessions` / `Tasks` | セッション一覧（Project 区画ごとにグループ表示、Workspace 直下は「未分類」、ピン止めした Project・Session を各グループの先頭に表示、親子 Session はツリー表示で折りたたみ可、名前横の状態インジケーター §6.0.2、ドラッグ＆ドロップで Project 間移動・親の付け替え・Session 間接続）・ツリー分岐管理と、タスク／カード DAG・チェックボックス・依存・状態の管理をタブで切替（未処理バッジ件数をタブに表示） |
| **中央ペイン（主作業）** | `Chat`（固定） | 会話タイムライン（自由な選択コピー・コードコピー対応）、折りたたまれたツール結果、Escalation / 承認カード、および複数行入力欄 |
| **右ペイン（観測・介入）** | `Resources` / `PTY` | `Resources` で稼働中 Worker・Triage・ログ・関連ファイル・メモリ・トークン内訳を一覧。`PTY` で内蔵 ConPTY / POSIX PTY 端末へ即座に切替・介入 |

#### 7.2.1 ナビゲーション（Workspace / Project / Session）

§6.0 の Workspace 起点・Project 区画・親子 Session・ピン止めは、GUI の基本操作として**必須**とする（Phase 2 の GUI MVP に含める）。

| 要素 | 場所 | 必須の機能 |
| :--- | :--- | :--- |
| Workspace 切替 | 上部ヘッダ左端のメニュー／起動時の選択画面 | 最近開いた一覧、ピン止め（先頭固定）、フォルダから開く、新しい Workspace |
| Project 区画 | 左ペイン `Sessions` タブの見出し | 作成・名前変更・統合・アーカイブ、ピン止め、折りたたみ、ゴールの有無と達成状況の表示 |
| Session ツリー | 各 Project 見出しの下／「未分類」 | 親子の入れ子表示と折りたたみ、Project 内・親の下でのピン止め、状態インジケーター（子の要対応／未読を親に集約） |
| 移動・接続 | Session ツリー上のドラッグ＆ドロップ、右クリックメニュー | Project 間移動、親の付け替え（子孫ごと）、ルートへ戻す、Session 間の接続（ポートを選ぶ） |
| Graph 表示 | `Tasks` タブ横 | Workspace 全体の Session グラフの基本エディタ（Project で囲む、親子は入れ子、切断状態の接続は赤。ノードの移動やエッジの接続／切断など基本操作に対応） |

- 一覧の並びは「ピン止め（手動順）→ それ以外（最終更新順）」で統一する。
- ヘッダには要対応・未読の Session 数を出し、クリックで該当 Session へジャンプできる。
- TUI でも同じ操作を `/workspace`・`/project`・`/move`・`/connect`・`/pin`・`/graph` で行える。

### 7.3 WebView UI 実装のポイント

- **ストリーミング描画と長履歴対策**:
  - ストリーミング中のトークン出力は末尾メッセージ DOM ノードのみを差分更新し、再描画コストを抑える。
  - 長大なセッションでも重くならないよう、ツール出力や過去ログは既定で `<details>` 折りたたみ（1行サマリ表示）とし、必要時のみ展開・全文ログ参照する。
- **Supervisor 操作の即応性**:
  - チェックボックスによるタスク一括操作・フィルタ、各メッセージ横の `[Branch here]` `[Prune from context]`（`context_edit`）ボタン、Escalation カードのワンクリック回答＋理由入力を標準装備する。
- **セキュリティ**:
  - 外部ネットワーク URL の直接読み込みを禁止し、バイナリ埋め込みアセットのみ配信する（CSP 適用）。Markdown 描画時はサニタイズし、Worker 出力や外部テキスト由来の XSS を防止する。

### 7.4 TUI 設計（`kantoku-cli tui`）

SSH 越し・リモート Linux/macOS・ターミナル作業中の主力フロントエンドとして、`kantoku-cli` に軽量な TUI モードを内蔵する。

- **依存ゼロの VT 差分レンダラ**: `ncurses` 等の外部ライブラリを使わず、Windows 10/11 の Virtual Terminal Processing と POSIX 端末の両方で動く ANSI/VT シーケンス＋差分更新で実装する。
- **画面構成（単一端末・オーバーレイ切替）**:
  - **上部ヘッダ（1〜2行）**: ワークスペース・Project・モデル・モード（Supervise）・Supervisor/Worker 合算トークン・キャッシュ率・コンテキスト残量バー・要対応／未読 Session 数。
  - **メイン領域**: 会話＆イベントタイムライン（折りたたみツール結果、Escalation / Triage ブロックを強調表示）。
  - **下部フッタ＋入力欄**: 稼働中 Task / Worker の 1 行サマリとプロンプト入力（Steering / Follow-up 対応）。
  - **モーダル / オーバーレイ**: `/workspace`（Workspace 切替・ピン止め）、`/tree`（Session Tree 分岐選択）、`/project`（区画の作成・切替）、`/move`（Session の移動・親の付け替え）、`/connect`（Session 間接続）、`/pin`（Project・Session のピン止め）、`/graph`（Session グラフ表示）、`/tasks`（Task DAG 一覧・操作）、`/triage`（Triage / Escalation 処理）、`/mcp`（MCP サーバー接続状態・有効ツール確認）、`/prune`（過去ツール出力の `context_edit` 除外）。
- **`pi` 流のキーボード操作**: `/compact`、`/branch`、`/resume`、`/model`、`/tasks` 等のスラッシュコマンドでマウスなしに全操作を完結できる。

---

## 8. プロセス実行と ConPTY 内蔵方針

### 8.1 コアの原則：Pipe + 構造化ストリーム + Job Object

Hancho での実戦知見（`20261209-core.md`）に基づき、**コアの自動実行・Worker 実行は 100% Pipe ベース**とする。

- **プロセスツリー終了保証**: Windows の **Job Object（`JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE`）** をすべての起動プロセスに紐づけ、タイムアウトやキャンセル時に孫プロセス（`cmd` / `node` / `cl.exe` 等）のゾンビ化を完全に防ぐ。
- **EOF 対策**: `opencode run` 等の非対話 Worker CLI は標準入力を即座に閉じる（`close_stdin = true` 既定）。
- **文字コード統一**: Windows 環境での文字化け・JSON パースエラーを防ぐため、UTF-8（BOM なし）を前提とし、子プロセス出力読み取り時は BOM 検出＋LF 正規化を行う。シェル実行時は PowerShell 7 (`pwsh`) を優先し、JSON 引数はコマンドライン引用符崩れを避けて標準入力または一時ファイル経由で渡す。
- **ストリーム正規化**: `claude` / `opencode` / `codex` / `agy` 等の `stream-json` 出力を共通イベント形式（`text`, `tool_call`, `tool_result`, `usage`, `error`, `done`）へ正規化し、UI 進捗表示とコスト集計に流す。

### 8.2 オプショナル内蔵 PTY モジュール（`kantoku_pty`）

「必要なら ConPTY を内蔵する」要件を満たしつつ、コアの単純さと将来の Linux / macOS 移植性を守るため、以下の方針をとる。

1. **ビルド時・実行時の完全分離**:
   - CMake オプション `KANTOKU_ENABLE_PTY=ON/OFF`（Windows では ConPTY、Linux/macOS では `openpty`/`forkpty`）で着脱可能にする。
   - コア（`kantoku_core`）のヘッダ・データ構造に ConPTY / POSIX PTY の型を一切露出させない。インターフェース `ITerminalHost` 経由でのみ接続する。
2. **起動条件（遅延起動）**:
   - 通常の自動化ジョブ・Worker 実行では PTY を一切使わない。
   - ユーザーが明示的に「対話シェルを開く」「TUI エージェントを対話起動する」「既存セッションに介入する」操作を行った場合のみ、`kantoku_pty` を起動する。
3. **内部実装（OS 別バックエンド＋共通 VT バッファ）**:
   - **Windows バックエンド（Hancho `ConPtySession` の知見を流用）**: `CreatePseudoConsole` + `PROC_THREAD_ATTRIBUTE_PSEUDOCONSOLE` + Job Object。**単一 I/O スレッド＋OVERLAPPED Named Pipe**（無名パイプは `FILE_FLAG_OVERLAPPED` 非対応のため Named Pipe を使用）で読み書きを直列化し、デッドロックを防ぐ。
   - **Linux / macOS バックエンド（将来）**: `openpty` / `forkpty` + `poll` + Process Group kill。
   - **共通部**: 必要最小限の VT パーサ＋リングバッファ（スクロールバック）を OS 非依存で実装し、デタッチ後もプロセスを生存させられる。
   - 表示方式は 2 段階:
     - **Phase A（ミニマム）**: PTY 出力を WebView ネイティブブリッジ経由で右ペイン `PTY` タブへストリーム送信し、軽量 VT ビューまたは埋め込み `xterm.js` で対話表示。
     - **Phase B（必要時）**: 外部端末（`HanchoTerm` / `WinConsoleServer`）へのデタッチ・アタッチ連携を追加。

### 8.3 隔離（サンドボックス）方針と Supervisor の Worker 化防止

エージェントハーネスの隔離設計には「最小ツールで制御を渡し、隔離は利用者が外で用意する（PI 系）」と「Docker / マイクロ VM / OS サンドボックスやスマート承認を標準装備する（OpenClaw / Hermes / Claude Code / Codex CLI 系）」の 2 つの立場がある。

Kantoku は **Supervisor と Worker が分離している** 特性を活かし、**役割ごとに立ち位置を分けるハイブリッド方針**をとる。

#### (1) Supervisor 側：Worker LLM 化を防ぐ構造的歯止め

Supervisor に汎用シェル（`bash` / `exec`）を無制限に渡すと、誤った破壊コマンド（`rm -rf` 等）のリスクだけでなく、Supervisor 自身がコード編集やビルド・テストを回し始めて **Worker LLM 化してしまう**。これをプロンプト頼みにせず、ハーネスのコード側で以下を強制する（§3.6）。

- **ファイル編集ツールを持たない**: `write` / `edit` / `patch` 系の組み込みツールを提供しない（`read` のみ）。
- **`exec` の厳格な制限（読み取り・軽量調査専用）**:
  - **短いタイムアウト上限**（既定 15 秒・最大 30 秒）を強制し、ビルド・テスト等の長時間処理は物理的に `exec` では実行できないようにする。
  - **書き込み・破壊・ビルド系コマンドの拒否**: リダイレクト（`>` / `>>`）、削除・上書き系（`rm` / `Remove-Item` / `Set-Content` 等）、`git commit` / `git reset` / `git checkout`、ビルド・パッケージ導入コマンド等を検出し、`exec` では拒否して `error_class: "supervisor_boundary_violation"`（`next_actions: ["use dispatch instead"]`）を返す。
  - **連続 `read` / `exec` 回数上限**: 既定 3〜5 ターンを超えて読み取りや調査を連打した場合、ハーネスが介入して Worker への `dispatch` または Escalation を促す。

#### (2) Worker 側：外付けサンドボックスを差し込める 3 段階の隔離レベル

実作業（コード編集・ビルド・任意コマンド実行）を担う Worker 側が破壊リスクの本丸だが、Kantoku 本体のミニマム性（数 MB・Windows 11 ネイティブ）を守るため、Docker やマイクロ VM 制御をコアへ重厚に内蔵しない。代わりに `IProcessRunner` の外側に薄い **隔離ラッパー境界（`SandboxProfile`）** を標準装備し、設定で以下の 3 段階を切り替えられるようにする。

| レベル | 方式 | 内容 | 主な用途 |
| :--- | :--- | :--- | :--- |
| **L0: `host-guarded`**（MVP 既定） | ホスト直実行＋最小ガード | Job Object ツリー kill ＋ 作業ディレクトリ固定 ＋ **環境変数フィルタ**（Supervisor の API キー等不要な環境変数を子プロセスへ継承しない）＋ 危険コマンド／ワークスペース外パスのルール検査 | 信頼済みローカルリポジトリ・手軽さ優先 |
| **L1: `external-sandbox`**（推奨） | 外付け CLI ラッパー | `sbx`（Docker Sandboxes のマイクロ VM）、`docker run`、`bwrap`（Linux）、`sandbox-exec`（macOS）等の外付け隔離 CLI で Worker コマンドを包んで起動する設定プロファイル | 長時間の自律 `supervise`・未知のリポジトリ・強隔離 |
| **L2: `worker-native`** | Worker 自前隔離への委譲 | `codex` のサンドボックスモードや `claude` の隔離オプションを明示フラグ付きで起動 | Worker CLI 側の隔離をそのまま使う場合 |

- **隔離状態の可視化**: 現在の隔離レベル（`host-guarded` / `sbx` / `worker-native` 等）を UI ヘッダと `SUPERVISOR BRIEF` に常に明示し、無隔離で走っていることにすぐ気づけるようにする。
- **環境変数の最小継承**: L0 を含め、親プロセスの環境変数を丸ごと Worker へ渡さず、許可リストとタスクに必要な変数だけを明示的に渡す（§9.1.1 と連動）。
- **スマート承認（Hermes 型の拡張余地）**: MVP は決定的なルール（危険パターン＋ワークスペース外判定）で十分とし、必要時は Phase 3 の `IEvaluator`（§9.4.1）として「`confirm` 前に小型 LLM がコマンドの危険度を判定する」拡張を差し込める構造にする。

---

## 9. データ配置・設定・プロトコル

### 9.1 ワークスペース単位の固定 `data-dir`

Hancho の教訓（呼び出しごとに `data-dir` がズレると状態が迷子になる）に従い、ワークスペースルート（作業ディレクトリ）配下に `.kantoku/` を固定し、UI ヘッダにも常に解決済みパスを表示する。

```text
<workspace>/.kantoku/
├── config.json              # ワークスペース固有設定（モデル、Hancho連携、ポリシー）
├── mcp.json                 # ワークスペース固有の MCP サーバー設定（信頼済みのみ読込）
├── graph.json               # Session ノード（ポート）と接続 edges（Workspace 単位）
├── projects/
│   └── <project-id>.json    # Project 区画（タイトル・任意のゴール・紐付く Task）
├── sessions/
│   └── <ts>_<session-id>.jsonl
├── tasks/
│   ├── index.json           # 高速一覧用インデックス
│   ├── <task-id>.json       # タスク定義・最新状態
│   └── events.jsonl         # タスク状態遷移ログ
├── logs/
│   ├── proc_<id>.log        # 生出力全文
│   └── proc_<id>.stream.jsonl
├── memory/
│   └── notes.jsonl          # 失敗知見・決定理由の蓄積
└── skills/                  # ワークスペース固有のオンデマンドスキル（信頼済みのみ読込）
```

ユーザー共通設定（プロバイダ定義、API キーの環境変数名／`api_keys.json` の `key:<provider>` 参照／旧資格情報ストアキー名の参照、共通 MCP 設定の `mcp.json`、テーマ CSS、最近開いた Workspace とピン止めの `workspaces.json`）は OS 標準ディレクトリ（Windows: `%LOCALAPPDATA%\Kantoku\`、Linux: `$XDG_CONFIG_HOME/kantoku/` または `~/.config/kantoku/`、macOS: `~/Library/Application Support/Kantoku/`）に配置する。API キー本体は `%USERPROFILE%\.kantoku\private\api_keys.json`（POSIX: `$HOME/.kantoku/private/api_keys.json`）に置く。

#### 9.1.1 セキュリティと機密情報の扱い（Kantoku フォルダ配下への保存禁止）

- **Kantoku フォルダ配下に機密情報を置かない**: `<workspace>/.kantoku/` および OS 標準ディレクトリの `Kantoku/`（`%LOCALAPPDATA%\Kantoku\`、`~/.config/kantoku/`、`~/Library/Application Support/Kantoku/`）のいずれの配下にも、**API キー・アクセストークン・認証情報・その他プライベートな機密データを平文で保存しない**。唯一の例外はユーザー決定による `%USERPROFILE%\.kantoku\private\api_keys.json`（POSIX: `$HOME/.kantoku/private/api_keys.json`）で、エージェントツールからは常に拒否される。
- **参照のみを記述する**: API キー等の認証情報は **環境変数**、`api_keys.json` の `key:<provider>` 参照、または旧設定の **OS 標準の資格情報ストア**（Windows Credential Manager / macOS Keychain / Linux Secret Service）から実行時に取得する。`config.json` や `mcp.json` には環境変数参照（例: `${OPENAI_API_KEY}`）、`key:<provider>`、資格情報キー名のみを記載し、平文のキーらしき値を検出した場合は警告または読み込み拒否とする。
- **ログ・履歴からの自動マスク**: `logs/`・`sessions/`・`memory/` およびエラー出力へ書き出す前に、読み込み済みの環境変数／資格情報値や既知のトークン形式（`Authorization: Bearer ...` 等）を自動マスク（レダクション）し、機密情報の漏洩・混入を防ぐ。
- **信頼済み Workspace 境界**: Workspace 配下の `.kantoku/mcp.json` や `.kantoku/skills/` は、ユーザーが明示的に信頼済みとした Workspace でのみ読み込む。

### 9.2 4つのインターフェース

| インターフェース | バイナリ | 用途 | 起動例 |
| :--- | :--- | :--- | :--- |
| **GUI** | `kantoku` | ローカル PC での常用監督・3ペイン視覚把握・マウス操作 | `kantoku.exe [--dir <workspace>] [--session <id>]` |
| **TUI** | `kantoku-cli` | ターミナル・SSH・Linux/macOS での対話監督（依存ゼロ） | `kantoku-cli tui [--dir <workspace>] [--session <id>]` |
| **CLI** | `kantoku-cli` | 単発実行・常駐監督・スクリプト連携 | `kantoku-cli -p "..."` / `kantoku-cli supervise --task T-12` |
| **JSONL RPC** | `kantoku-cli` | 外部ハーネス・自動化からの制御 | `kantoku-cli --mode rpc`（stdin/stdout で JSONL 送受信） |

### 9.3 MCP サポートと Hancho 連携

Kantoku は MCP を **クライアントとサーバーの両方**でサポートする。

**MCP クライアント（外部の MCP サーバーを Supervisor のツールとして使う）**

- **設定**: ユーザー共通（`<user-config>/mcp.json`）と Workspace（`.kantoku/mcp.json`）の 2 段。形式は一般的な `mcpServers` 形式（`command` / `args` / `env`、または `url`）に合わせ、他ツールの設定をそのまま流用できるようにする。ただし `env` やヘッダに平文の API キー・認証情報を直書きせず、環境変数参照（`${VAR}`）を用いる（§9.1.1）。Workspace 側の設定は、ユーザーが信頼済みにした Workspace でのみ読み込む。
- **トランスポート**: stdio（MVP）、Streamable HTTP、Windows Named Pipe（`\\.\pipe\kantoku-...`）による常駐接続。Windows で毎回サーバーを起動するオーバーヘッドを避けるため、stdio 子プロセスは Session をまたいで 1 本維持し、Job Object 配下で管理する。
- **トークン節約（オンデマンド展開）**: MCP サーバーのツールを全件 LLM に渡さない。Static Prefix にはサーバー名と 1 行説明だけを載せ、Supervisor が `mcp_enable <server>` で必要なサーバーだけを有効化した時点でツール定義を展開する（Prefix を変えないよう、展開したツール定義は履歴側に追記する）。Session ごとに「常に有効」のサーバーをプロファイルで指定することもできる。
- **安全**: MCP ツールにも §3.3 の `allow` / `confirm` / `deny` ポリシーをツール単位で適用する。既定は、読み取り系とみなせる注釈（`readOnlyHint`）があるものは `allow`、それ以外は `confirm`。
- **結果の扱い**: MCP ツールの結果も §4.3 の出力射影（フィールド射影・末尾優先トリミング・上限バイト＋全文保存）を通してから LLM に返す。エラーは §3.4 の正規化形式に変換する。
- **待機系タイムアウト**: `taskqueue_wait` / `bt_wait` / `run_worker` 等の長時間待機ツールは 120 秒固定にせず、ツール単位のタイムアウト設定（最大 86400 秒）と `progressToken` / `notifications/cancelled` に対応する。
- **キャッシュ**: ツール一覧は `notifications/tools/list_changed` を受けるまでキャッシュする。
- **UI**: 右ペイン `Resources` に MCP サーバーの接続状態（接続中／失敗／無効）と有効化中のツール数を表示する。TUI / CLI は `/mcp`・`kantoku-cli mcp list` で同じ情報を出す。

**MCP サーバー（Kantoku を外部から使う）**

- `kantoku-cli mcp serve`（stdio）で、Kantoku の Workspace・Project・Session・ポートの操作を MCP ツールとして公開する。Claude Code など他のエージェントから、Kantoku に Project を作らせたり、Session の出力を読んだり、`in.instructions` に指示を書き込んだりできる。
- 公開するツールは JSONL RPC（§9.2）と同じコマンドの一部（`workspace_status` / `project_*` / `session_list` / `session_read_output` / `session_send` / `port_set` など）とし、プロトコルを二重に持たない。
- 外部からの書き込み系操作にも §3.3 の承認ポリシーを適用する。

**Hancho ブリッジ**

- ワークスペースに `.hancho/` が存在する場合、Hancho の `task` / `taskqueue` / `bt` / `triage` / `usage` / `memory` を専用アダプタ（Hancho の MCP サーバーまたは CLI 経由）で統合し、Kantoku の Task パネルと `SUPERVISOR BRIEF` に自動反映する。

### 9.4 層構成と拡張構造

#### 9.4.1 最小構成と層の上限

- **最小構成は「ループ＋ルーター＋圧縮」の 3 要素**（ループ = §3.1/§3.6、ルーター = モデル／戦略の振り分け、圧縮 = §4.4）。
- **評価 LLM（Evaluator）はオプション**。足すと「監督・ワーカー・評価」の 3 層になるが、検証コストが跳ねるため、実運用では **2〜3 層で止める**。評価は既定では機械的な成功検証（`success` 条件, §6.2）で代替し、LLM 評価は重要タスクのみ明示的に有効化する。

#### 9.4.2 差し替え可能なコンポーネント（プラグイン / ノード構造）

圧縮・ルーター・評価は固定実装にせず、インターフェース（`ICompactor` / `IRouter` / `IEvaluator`）として定義し、設定で差し替え可能にする。将来的には ComfyUI 的なノードベースの組み合わせ（パイプライン定義を JSON で記述）へ拡張できる構造を保つ。ただし初期実装はコード内の固定パイプラインとし、ノードエディタ UI は非ゴールとする。Project 内の Session も同じノード＋エッジのモデルで表す（§6.0.3）。

#### 9.4.3 参考 OSS ハーネス

- OSS ハーネスは種の爆発状態（LangGraph、CrewAI、OpenClaw、Hermes、PI など）。
- **PI（Earendil / Mario Zechner）を主な参考とする**: 最小ツール、圧縮機能、ローカルモデル対応、読みやすいコード規模。ただし PI はコーディングエージェント（デフォルト承認なしで `bash` / `write` / `edit` を叩き、隔離は自前前提）であるため、Kantoku では Supervisor に `write` / `edit` を持たせず `exec` も読み取り・短時間に制限する（§8.3）。
- **サンドボックスの立ち位置**: OpenClaw（Docker＋コマンド承認）・Hermes（Docker/Modal＋スマート承認）・Claude Code（Seatbelt/bubblewrap）・Codex CLI（標準サンドボックス）のように隔離を重視しつつ、Kantoku 本体のミニマム性を保つため、ランタイムは同梱せず **`sbx`（Docker Sandboxes のマイクロ VM）等の外付け型を差し込めるラッパー境界**を標準装備する（§8.3）。
- **方針**: 最初はミニマム（Supervisor 向け最小ツール＋一手ずつの監督＋L0 ガード／外付け隔離境界）から始め、圧縮戦略・ルーター・評価は後から足す。

---

## 10. 段階的実装ロードマップ

まず §1.4 の MVP を最短で動かし（タスクカードの「MVP トラック」）、その後に以下の 5 フェーズで MVP で後回しにした機能を足していく。

| Phase | 目標 | 主な成果物 | 完了条件（受入基準） |
| :--- | :--- | :--- | :--- |
| **Phase 0** | ビルド基盤とコア骨格 | CMake + MSVC(C++20) ビルド基盤、`platform/` 抽象境界、JSONL Session Store（Tree / Branch / `context_edit` / `compaction`）、基本 LLM Provider（Streaming SSE + Usage 計測） | CLI で会話・分岐・Compaction・トークン集計が動く |
| **Phase 1** | Supervisor コア・Task 管理 & 最小 TUI | Task Store（DAG / 状態遷移 / 検証条件）、Local Pipe Runner（Job Object 付）、圧縮ダイジェスト注入、出力射影、イベント駆動 `supervise` ループ、RAG Recall、Project Store & Session Planning（ポート・親子・ピン止め）、`kantoku-cli tui`（依存ゼロ VT レンダラ） | CLI / TUI で「ゴール → Session 分割 → Task 作成 → 並列投入 → 待機 → 失敗検知 → リトライ → 完了」と `/tree`・`/compact` が自律・対話両方で動く |
| **Phase 2** | OS 標準 WebView GUI（MVP） | JSONL RPC モード（`kantoku-cli --mode rpc`）＋共通ディスパッチャ、Win32 + WebView2 シェル、ネイティブブリッジ（JSON-RPC 共通）、3ペイン・タブ切替構成（左: Sessions/Tasks、中央: Chat、右: Resources/PTY）、折りたたみツール結果、Escalation / Triage カード、トークン＆キャッシュメーター | GUI 上で監督・承認・分岐・コンテキスト剪定・選択コピーが完結し、RPC モードでも同じ操作が行える |
| **Phase 3** | Hancho 連携 & MCP・圧縮拡張 | Hancho ブリッジ（Task/Queue/BT/Triage/Usage/Memory 同期）、MCP クライアント拡張（Named Pipe 常駐 / Streamable HTTP / 長期タイムアウト / ツールキャッシュ）、Kantoku の MCP サーバー公開（`kantoku-cli mcp serve`）、圧縮戦略ルーター・リプレイ評価 | Hancho 配下の Worker 群を Kantoku から低トークンで統括でき、圧縮戦略を実ログで評価できる |
| **Phase 4** | Optional PTY 内蔵 & マルチプラットフォーム展開 | `kantoku_pty` モジュール（`KANTOKU_ENABLE_PTY`：まず Windows ConPTY）＋右ペイン `PTY` タブ連携、POSIX 実装（`platform_posix.cpp` + POSIX PTY + WKWebView / WebKitGTK） | コアの PTY ゼロを維持したまま、必要時のみ対話端末を内蔵でき、Linux/macOS へも展開できる |

---

## 11. 決定済み事項と今後の確認事項

### 11.1 MVP 向けに確定済みの事項（§1.4 / 本文の既定値）

- **HTTP クライアント**: Windows は依存ゼロの WinHTTP とし、`IHttpClient` の裏に隠す（Linux / macOS 移植時に `libcurl` 等を追加）。
- **最初に対応する LLM Provider**: OpenAI 互換 API 1 本（ローカル Ollama とクラウドの両方をこれで扱う）。Anthropic Messages API は Phase 0 拡張で追加。
- **既定の圧縮エンドポイント**: メインと同じエンドポイント（別モデル指定のみ可、`ICompactor` は Phase 3 で差し替え拡張）。
- **「一手ずつ」の厳格度**: 1 ターン 1 アクションを常に強制。
- **RAG インデックス方式**: 当初は軽量なキーワード／BM25 で開始し、ローカル埋め込みは差し替え可能な拡張とする（§4.6）。
- **圧縮戦略の評価基盤**: Phase 3（`103-3`）で実セッションログのリプレイ評価を用意する（§4.4.2）。
- **Session Planning の承認**: `plan` は既定で自動実行（`allow`）、設定で `confirm` にも切替可能。
- **並行度と階層深さの既定値**: LLM 同時リクエスト数 2（Provider ごと）、Worker 同時実行ジョブ数 4、LLM が作る親子階層の深さ 3（§5.4 / §6.0.4）。
- **隔離と役割境界の基本方針**: Supervisor は `write`/`edit` 非搭載・`exec` は短時間かつ読み取り専用に制限して Worker 化を防止。Worker 側はランタイム非同梱とし、MVP 既定 L0（`host-guarded`＋環境変数フィルタ）と外付け隔離 CLI（`sbx` 等）を差し込める `SandboxProfile` 境界を採用（§8.3）。

### 11.2 詳細設計・Phase 2 以降に向けた未決定事項

1. **WebView フロントエンド構成**: ビルド不要の Vanilla HTML/CSS/ES Modules で進めるか、軽量な単一ファイル系ライブラリ（Preact 等）のみ許可するか。
2. **Hancho 連携の既定動作**: `.hancho` を自動検出したら自動で Hancho 連携モードに入るか、明示フラグ／設定で有効化するか。
3. **WebView 内 PTY タブの端末レンダラ**: 埋め込み `xterm.js`（1ファイルバンドル）でフル対話 TUI まで一気に対応するか、超軽量な自前 ANSI レンダラに留めるか。
4. **分岐深さと自動 `create` の既定値**: Session のインプレース分岐深さの上限値と、ユーザーの最初の一言から LLM が自動で `create` することを既定で許可するか。
5. **Session ポートの既定値**: `summary` の上限トークン（仮 400）、`required` 入力の待機タイムアウト（仮 30 分）、`json` の本文埋め込みとパス参照の境目バイト数。
6. **Supervisor `exec` 制限と L1 外付け隔離の既定プロファイル**: `exec` のタイムアウト上限（仮 15 秒）／連続 `read`・`exec` 回数上限（仮 3〜5 回）と、L1（`sbx` 等）の標準プリセット定義。
