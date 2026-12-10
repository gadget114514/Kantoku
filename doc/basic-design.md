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

- **既定 `confirm`（人間承認待ち）**: `kill_process`, `task_cancel`, `bt_cancel`, `power_suspend`, `session_manage` の `archive` / 削除, ワークスペース外ファイル書き込み、承認外モデル変更。
- **既定 `allow`（自動許可）**: 読み取り系、タスク作成・更新・依存追加、ジョブ投入、待機、`memory_search`、`session_manage` の `create` / `fork` / `branch` / `switch` / `publish_output`（§5.4 の上限内に限る）。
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
| ループ制御 | 起床・スリープ（§3.1）、最大ターン数・連続同一アクション・予算上限で停止 |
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
    - 最小ツール定義（常駐 6〜8 ツール以内）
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
| 軽量調査 | `exec`（短時間 Pipe 実行） | 長時間処理は禁止（`task_dispatch` へ誘導） |
| タスク制御 | `task_manage`（作成/分割/更新/依存/状態遷移） | 1ツールにアクション集約しスキーマ消費を削減 |
| 実行委譲 | `dispatch`（ジョブ/Worker/Hancho 投入・待機） | 並列投入＋単一 wait を標準サポート |
| 判断応答 | `resolve`（Escalation 回答 / Triage 決定） | `rationale` 必須 |
| 知識参照 | `skill_load` / `memory_query` | 必要時のみ詳細ドキュメントをロード |
| セッション操作 | `session_manage`（作成/Fork/分岐/切替/要約持ち帰り/アーカイブ） | 初期コンテキストはハーネスが組み立てる（§5.4） |

- MCP サーバーのツールも全件を無条件に LLM へ渡さず、**プロファイルまたはオンデマンド展開**（ツール一覧の要約のみ見せ、必要なサーバーだけ有効化）を可能にする。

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
| `session` | ヘッダ（ID、タイトル、`cwd`、`parentSession`、タグ） | メタデータ（ツリー外） |
| `message` | `user` / `assistant` / `toolResult` / `system_patch` | アクティブブランチ上で再生 |
| `model_change` | モデル・推論強度の切替記録 | 以降のデフォルトモデルを更新 |
| `compaction` | 履歴圧縮境界と要約 | これ以前を `summary` に置換し `firstKeptEntryId` から保持 |
| `branch_summary` | 別ブランチからの要約合流 | 知識ブロックとして注入 |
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

- **アクション**: `plan`（Project ゴールからの Session 分割、§6.0）/ `create`（動的追加、`inputs` 指定可）/ `publish_output`（版付き出力、§6.0.1）/ `fork` / `branch` / `switch` / `archive`。
  - タイトル・タグ・紐付け Task の決定も LLM に任せられる（例: ユーザーの最初の一言から `create` を判断）。
- **一手ずつとの整合**: セッション操作も 1 ターン 1 アクションの一手として扱う（例:「新セッションを作成し T-15 を紐付ける」で一手）。
- **初期化はハーネスが行う**: LLM が指定するのは `purpose`（1 行）と `taskIds` などの最小引数のみ。新しいセッションの初期コンテキスト（親セッションの要約、`task_link`、目的）はコード側で組み立てる。
  - LLM に任せるのは判断だけで、組み立てはコードが担う。
- **ハーネスによる強制**:
  - 上限: 同時オープンセッション数、分岐深さ、1 Task あたりのセッション数。超過時は実行せず Escalation する。
  - 子セッションから親へは `publish_output` による出力（随時・版付き）のみを戻し、会話履歴は渡さない。Session は明示的に終わらない前提のため、`idle` 移行時にハーネスが publish を促す（§6.0.2）。
  - `archive` / 削除は §3.3 のポリシーで既定 `confirm`。
- **自動作成のトリガー提案**: 次の状況でハーネスが `SUPERVISOR BRIEF` にセッション作成の提案を載せ、実行するかどうかは LLM が判断する。
  - Compaction が短期間に繰り返されている
  - 無関係な Task が同一セッションに混在している
  - 調査ブランチのトークン消費が閾値を超えた
- **監査**: LLM が行ったセッション操作は `actor: "supervisor"` と `rationale` を付けて記録し、ユーザー操作と区別して UI に表示する。

---

## 6. タスク管理設計（自由度重視・Session 疎結合）

### 6.0 作業単位の階層と Session Planning

Kantoku の Task は Hancho の task（ジョブ投入単位）より粒度が大きく、同じ「タスク」と呼ぶと混乱する。そのため、ユーザーが与える最上位の仕事の単位を **Project** と呼び、次の 4 段で扱う。

| 単位 | 粒度 | 誰が作るか | 例 |
| :--- | :--- | :--- | :--- |
| **Workspace** | 作業ディレクトリ（`<workspace>/.kantoku/`） | ユーザー | `D:\wsgit\Proj` |
| **Project** | ゴールを持つ仕事のまとまり（`P-3`） | ユーザーがゴールを与える | 「認証まわりを刷新し CLI テストを整備する」 |
| **Session** | 1 つの文脈で監督する作業の流れ | Supervisor LLM（Session Planning） | 「Auth リファクタ監督」「CLI テスト整備」 |
| **Task / Card** | 検証条件付きの作業単位。Hancho task / job に対応 | 各 Session の Supervisor | `T-12.1`「verifier 分離」 |

- **Session Planning**: Project のゴールを与えられた Supervisor は、**最初の一手として Project をセッションに分割する**（`session_manage` の `plan`）。分割基準は「文脈を共有すべき作業かどうか」（Context Partitioning）とし、各 Session には `purpose` と担当範囲を 1 行で付ける。
- 分割後、各 Session の中で Task / Card への分解と Hancho への投入を行う（§6.1 以降）。
- **動的な Session 追加**: 最初に全部を分割しきる必要はない。最初の Plan は粗くてよく、作業が進んで新しい作業の流れが必要になった時点で `session_manage create`（`projectId` と `inputs` 付き）で Session を追加する。初期 Plan と動的追加は同じ `sessionPlan` に記録される。
- **ハーネスによる強制**: Session Plan は構造化出力（`sessions[]: {purpose, scope, dependsOn}`）として厳格にパースし、上限数（§5.4）を超える分割や空の `purpose` は再プロンプトする。Plan 自体はユーザーが GUI/TUI で確認・修正でき、`plan` を `confirm` ポリシーにする設定も選べる。
- **再計画**: 各 Session の `publish_output` や `idle` 移行を受けて、Project の Supervisor は Session Plan を見直せる（追加・統合・休眠）。

#### 6.0.1 Session 間の出力接続（Session Output → Input）

Session は孤立させず、ある Session の出力を別の Session の入力としてつなげる。

- **Session Output**: Session は区切りごとに `publish_output` で構造化出力の**新しい版**（v1, v2, …）を出す。終了時に一度だけ出すものではない。`summarize_back` は「最後の publish」の別名として残す。
  - `summary`（結論）、`decisions[]`（決定事項と理由）、`artifacts[]`（生成ファイル・ログのパス）、`openIssues[]`（未解決課題）
  - 生出力は外部ストアに残し、出力には参照パスだけを入れる（§4.6）。
- **接続の宣言**: `sessionPlan` の各 Session に `inputs[]`（`from`: 上流 Session、`select`: `summary` / `decisions` / `artifacts` / `openIssues` のどれを渡すか）を持たせる。加えて `when`（受け取り条件）を持たせる。上流の**完了**は待たず、上流が条件を満たす出力を出した時点で下流を開始する。
  - `when` の例: `first_publish`（最初の出力）、`decision:<key>`（特定の決定事項が入った）、`artifact:<glob>`（特定ファイルが出た）、`manual`（Supervisor が明示的に渡す）
- **ハーネスによる受け渡し**: 上流の出力が `when` を満たすと、ハーネスが選択された部分だけを下流 Session に `session_input` エントリとして注入し、下流を起床させる。下流の LLM は上流の会話履歴を一切読まない。
- **版の更新**: 上流が新しい版を出したら、ハーネスは下流に差分（変わった `decisions` / 追加 `artifacts` 等）だけを通知して起床させる。取り込むか無視するかは下流の LLM が判断し、どの版を使ったかを `session_input` に記録する。
- **構造**: Project 内の Session は出力でつながった DAG になる（Hancho の BT ほど複雑な制御は持たず、依存と受け渡しだけ）。

#### 6.0.2 Session は終わらない（ライフサイクル）

Session は「完了する作業」ではなく「出力を出し続ける文脈」として扱う。実際の使い方では Session ははっきり終わらず、なんとなく使われなくなる。

- **状態**: `done` を持たない。`active` → `idle`（一定時間・一定ターン動きがない）→ `dormant`（休眠）。いずれの状態からでも、ユーザーの入力・`session_input` の到着・Supervisor の `switch` で `active` に戻れる。`archive` だけはユーザーが明示的に行う操作として残す（§3.3 で `confirm`）。
- **idle 移行時の処理**: 前回の publish 以降に進展があれば、ハーネスは Session に publish を促す（またはハーネスが要約を作って publish する）。出力が古いまま放置されないようにする。
- **Project の完了判定**: 「全 Session が終わったら」ではなく、**ゴールの達成条件**で判定する（紐付く Task の `success` 条件＋Supervisor の判断）。達成時点で残っている Session はまとめて `dormant` にする。

Project は `<data-dir>/projects/<project-id>.json` に保存する。

```json
{
  "id": "P-3",
  "goal": "認証まわりを刷新し CLI テストを整備する",
  "status": "running",
  "sessionPlan": [
    { "sessionId": "sess_01J...", "purpose": "Auth リファクタ監督", "scope": ["src/auth/**"], "inputs": [], "addedBy": "plan" },
    { "sessionId": "sess_01K...", "purpose": "CLI テスト整備", "scope": ["tests/cli/**"],
      "inputs": [{ "from": "sess_01J...", "select": ["summary", "artifacts"], "when": "artifact:src/auth/verifier.*" }], "addedBy": "plan" },
    { "sessionId": "sess_01M...", "purpose": "LNK2019 原因調査", "scope": ["build/**"],
      "inputs": [{ "from": "sess_01J...", "select": ["openIssues"], "when": "first_publish" }], "addedBy": "dynamic" }
  ],
  "tasks": ["T-12", "T-15"]
}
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
| **左ペイン（管理）** | `Sessions` / `Tasks` | セッション一覧・ツリー分岐管理と、タスク／カード DAG・チェックボックス・依存・状態の管理をタブで切替（未処理バッジ件数をタブに表示） |
| **中央ペイン（主作業）** | `Chat`（固定） | 会話タイムライン（自由な選択コピー・コードコピー対応）、折りたたまれたツール結果、Escalation / 承認カード、および複数行入力欄 |
| **右ペイン（観測・介入）** | `Resources` / `PTY` | `Resources` で稼働中 Worker・Triage・ログ・関連ファイル・メモリ・トークン内訳を一覧。`PTY` で内蔵 ConPTY / POSIX PTY 端末へ即座に切替・介入 |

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
  - **上部ヘッダ（1〜2行）**: ワークスペース・Project・モデル・モード（Supervise）・Supervisor/Worker 合算トークン・キャッシュ率・コンテキスト残量バー。
  - **メイン領域**: 会話＆イベントタイムライン（折りたたみツール結果、Escalation / Triage ブロックを強調表示）。
  - **下部フッタ＋入力欄**: 稼働中 Task / Worker の 1 行サマリとプロンプト入力（Steering / Follow-up 対応）。
  - **モーダル / オーバーレイ**: `/tree`（Session Tree 分岐選択）、`/tasks`（Task DAG 一覧・操作）、`/triage`（Triage / Escalation 処理）、`/prune`（過去ツール出力の `context_edit` 除外）。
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

---

## 9. データ配置・設定・プロトコル

### 9.1 ワークスペース単位の固定 `data-dir`

Hancho の教訓（呼び出しごとに `data-dir` がズレると状態が迷子になる）に従い、ワークスペースルート（作業ディレクトリ）配下に `.kantoku/` を固定し、UI ヘッダにも常に解決済みパスを表示する。

```text
<workspace>/.kantoku/
├── config.json              # ワークスペース固有設定（モデル、Hancho連携、ポリシー）
├── projects/
│   └── <project-id>.json    # Project（ゴール・Session Plan・紐付く Session / Task）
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

ユーザー共通設定（API キー参照、プロバイダ定義、テーマ CSS）は OS 標準ディレクトリ（Windows: `%LOCALAPPDATA%\Kantoku\`、Linux: `$XDG_CONFIG_HOME/kantoku/` または `~/.config/kantoku/`、macOS: `~/Library/Application Support/Kantoku/`）に配置する。

### 9.2 4つのインターフェース

| インターフェース | バイナリ | 用途 | 起動例 |
| :--- | :--- | :--- | :--- |
| **GUI** | `kantoku` | ローカル PC での常用監督・3ペイン視覚把握・マウス操作 | `kantoku.exe [--dir <workspace>] [--session <id>]` |
| **TUI** | `kantoku-cli` | ターミナル・SSH・Linux/macOS での対話監督（依存ゼロ） | `kantoku-cli tui [--dir <workspace>] [--session <id>]` |
| **CLI** | `kantoku-cli` | 単発実行・常駐監督・スクリプト連携 | `kantoku-cli -p "..."` / `kantoku-cli supervise --task T-12` |
| **JSONL RPC** | `kantoku-cli` | 外部ハーネス・自動化からの制御 | `kantoku-cli --mode rpc`（stdin/stdout で JSONL 送受信） |

### 9.3 MCP クライアントと Hancho 連携

- **常駐トランスポート**: Windows で毎回 MCP サーバーを起動するオーバーヘッドを避けるため、セッション中は stdio 子プロセスを 1 本維持するか、Named Pipe（`\\.\pipe\kantoku-...`）で常駐接続する。
- **待機系タイムアウト**: `taskqueue_wait` / `bt_wait` / `run_worker` 等の長時間待機ツールは 120 秒固定にせず、ツール単位のタイムアウト設定（最大 86400 秒）と `progressToken` / `notifications/cancelled` に対応する。
- **Hancho ブリッジ**: ワークスペースに `.hancho/` が存在する場合、Hancho の `task` / `taskqueue` / `bt` / `triage` / `usage` / `memory` を専用アダプタで統合し、Kantoku の Task パネルと `SUPERVISOR BRIEF` に自動反映する。

### 9.4 層構成と拡張構造

#### 9.4.1 最小構成と層の上限

- **最小構成は「ループ＋ルーター＋圧縮」の 3 要素**（ループ = §3.1/§3.6、ルーター = モデル／戦略の振り分け、圧縮 = §4.4）。
- **評価 LLM（Evaluator）はオプション**。足すと「監督・ワーカー・評価」の 3 層になるが、検証コストが跳ねるため、実運用では **2〜3 層で止める**。評価は既定では機械的な成功検証（`success` 条件, §6.2）で代替し、LLM 評価は重要タスクのみ明示的に有効化する。

#### 9.4.2 差し替え可能なコンポーネント（プラグイン / ノード構造）

圧縮・ルーター・評価は固定実装にせず、インターフェース（`ICompactor` / `IRouter` / `IEvaluator`）として定義し、設定で差し替え可能にする。将来的には ComfyUI 的なノードベースの組み合わせ（パイプライン定義を JSON で記述）へ拡張できる構造を保つ。ただし初期実装はコード内の固定パイプラインとし、ノードエディタ UI は非ゴールとする。

#### 9.4.3 参考 OSS ハーネス

- OSS ハーネスは種の爆発状態（LangGraph、CrewAI、OpenClaw、Hermes、PI など）。
- **PI（Earendil / Mario Zechner）を主な参考とする**: 最小ツール（`read` / `write` / `edit` / `bash`）、圧縮機能、ローカルモデル対応、読みやすいコード規模。
- **サンドボックスはハーネス間の差が大きい**。OpenClaw / Hermes は比較的しっかりしているため、Worker 実行の隔離設計（§8）の参考にする。
- **方針**: 最初はミニマム（PI 的な 4 ツール相当＋一手ずつの監督）から始め、圧縮戦略・ルーター・評価は後から足す。

---

## 10. 段階的実装ロードマップ

ミニマムに動かしながら実用性を確認するため、以下の 5 フェーズで進める。

| Phase | 目標 | 主な成果物 | 完了条件（受入基準） |
| :--- | :--- | :--- | :--- |
| **Phase 0** | ビルド基盤とコア骨格 | CMake + MSVC(C++20) ビルド基盤、`platform/` 抽象境界、JSONL Session Store（Tree / Branch / `context_edit` / `compaction`）、基本 LLM Provider（Streaming SSE + Usage 計測） | CLI で会話・分岐・Compaction・トークン集計が動く |
| **Phase 1** | Supervisor コア・Task 管理 & 最小 TUI | Task Store（DAG / 状態遷移 / 検証条件）、Local Pipe Runner（Job Object 付）、圧縮ダイジェスト注入、出力射影、イベント駆動 `supervise` ループ、`kantoku-cli tui`（依存ゼロ VT レンダラ） | CLI / TUI で「Task 作成 → 並列投入 → 待機 → 失敗検知 → リトライ → 完了」と `/tree`・`/compact` が自律・対話両方で動く |
| **Phase 2** | OS 標準 WebView GUI（MVP） | Win32 + WebView2 シェル、ネイティブブリッジ（JSON-RPC 共通）、3ペイン・タブ切替構成（左: Sessions/Tasks、中央: Chat、右: Resources/PTY）、折りたたみツール結果、Escalation / Triage カード、トークン＆キャッシュメーター | GUI 上で監督・承認・分岐・コンテキスト剪定・選択コピーが完結する |
| **Phase 3** | Hancho 連携 & MCP 常駐 | Hancho ブリッジ（Task/Queue/BT/Triage/Usage/Memory 同期）、常駐 MCP クライアント（Named Pipe / 長期タイムアウト / ツールキャッシュ）、承認ポリシー | Hancho 配下の Worker 群を Kantoku から低トークンで統括できる |
| **Phase 4** | Optional PTY 内蔵 & マルチプラットフォーム展開 | `kantoku_pty` モジュール（`KANTOKU_ENABLE_PTY`：まず Windows ConPTY）＋右ペイン `PTY` タブ連携、JSONL RPC モード、POSIX 実装（`platform_posix.cpp` + WKWebView / WebKitGTK） | コアの PTY ゼロを維持したまま、必要時のみ対話端末を内蔵でき、Linux/macOS へも展開できる |

---

## 11. 今後の確認・決定事項

詳細設計に進む前に、以下を確定する。

1. **WebView フロントエンド構成**: ビルド不要の Vanilla HTML/CSS/ES Modules で進めるか、軽量な単一ファイル系ライブラリ（Preact 等）のみ許可するか。
2. **HTTP クライアント**: Windows は依存ゼロの WinHTTP にして `IHttpClient` で抽象化するか、将来の Linux / macOS を見据えて最初から `libcurl` に統一するか。
3. **最初に対応する LLM Provider**: OpenAI 互換 API（OpenCode Go / ローカル LLM 等）と Anthropic Messages API のどちらを Phase 0 の最優先にするか（両方同時に薄いアダプタで作ることも可能）。
4. **Hancho 連携の既定動作**: `.hancho` を自動検出したら自動で Hancho 連携モードに入るか、明示フラグ／設定で有効化するか。
5. **WebView 内 PTY タブの端末レンダラ**: 埋め込み `xterm.js`（1ファイルバンドル）でフル対話 TUI まで一気に対応するか、超軽量な自前 ANSI レンダラに留めるか。
6. **既定の圧縮エンドポイント**: ローカル LLM（Ollama + Qwen 系）を既定にするか、安価なクラウドモデルを既定にするか。
7. **「一手ずつ」の厳格度**: 1 ターン 1 アクションを常に強制するか、読み取り系ツールのみ複数呼び出しを許可するか。
8. **RAG インデックス方式**: BM25 のみで開始するか、最初からローカル埋め込みを併用するか。
9. **圧縮戦略の評価基盤**: 実セッションログのリプレイ評価をどのフェーズで用意するか。
10. **Session Planning の承認**: Project ゴールからの Session 分割（`plan`）を既定で自動実行するか、ユーザー確認を挟むか。
11. **`session_manage` の上限値**: 同時オープンセッション数・分岐深さの既定値と、ユーザーの最初の一言から LLM が自動で `create` することを既定で許可するか。
