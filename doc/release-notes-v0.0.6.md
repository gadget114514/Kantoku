# Kantoku v0.0.6 リリースノート

> このリリースは初回 v0.0.6 を置き換えたビルドです。フォローアップキューの個別キャンセル、`.dll` / `.exe` / スクリプト対応のツールプラグイン機構、Plan / Readonly モードの読み取り専用コマンドホワイトリスト、`suggest` ツール改名、Sessions バッジの総数表示を含みます。

## ハイライト
- **危険なコマンドを chat のカードから承認・実行できるように**
- **AI が推薦したコマンドも同じカードのボタンから実行可能に**
- **フォローアップキューを項目ごとにキャンセル可能に（中断時もキャンセル済みとして保持）**
- **ComfyUI を DLL プラグイン化し、`.dll` / `.exe` / スクリプトをプラグインとして登録可能に**

## 主な変更

### コマンド提案カード
- エージェントが `bash` ツールで危険なコマンド（`rm` / `del` / `Remove-Item`、`git reset --hard`、`git clean -f`、force push、`git restore`、`shutdown`、`chmod -R`、`DROP TABLE`、`curl ... | sh` など）を実行しようとすると、自動実行せず chat 欄に **COMMAND SUGGESTION** カードを表示するようにしました。
- カードにはコマンド本体・作業ディレクトリ・危険と判定した理由・タイムスタンプを表示します。
- コマンドはセッションに `command_suggestion` エントリとして保存されるため、再読み込み後も表示されます。
- 安全なコマンドは従来どおり自動実行されます。

### 危険コマンドの承認
- 危険コマンドのカードに以下の操作を追加しました。
  - **許可して実行**: AI に実行を許可し、結果を受け取って会話を続行
  - **常に許可**: 同じコマンドを今後も許可し、`<data_dir>/command-allowlist.json` に保存
  - **拒否**: 実行を拒否し、AI には `approval_denied` を返す
  - **コピー**: コマンドをクリップボードへコピー
- AI は承認待ちの間待機し、中断ボタンまたは 10 分のタイムアウトでもキャンセルできます。
- 承認・拒否の結果は `command_decision` エントリとして保存され、再読み込み後もカードに反映されます。
- 追加 RPC: `session.command.decide`、イベント: `command.decided`、`agent.command_suggestion` の `requiresApproval` フィールド。

### AI 推薦コマンドの実行
- 組み込みツール **`suggest`** を追加しました（coding / design ハーネスで利用可能）。
  - 引数: `command`（必須）、`reason`、`workdir`
  - コマンドを実行せず、ユーザー向けのコマンド提案カードを chat に表示します。
- AI が推薦したコマンドは **実行** / **コピー** ボタンで操作でき、**実行** は `session.command.run` を通じてワークスペース上で実行し、終了コードと出力をカード内に表示します。
- 追加 RPC: `session.command.run`。

### UI・ローカライズ
- 日本語 / 英語 / スペイン語のロケールにコマンド提案カード用の文言を追加しました。
- コマンド提案カードのスタイル（等幅コマンドブロック、出力欄、承認ボタン）を追加しました。

### フォローアップキューのキャンセル
- 入力欄の上にセッションごとのキュー一覧（`#composer-queue`）を追加し、待機中の各メッセージに **キャンセル** ボタンを追加しました。
- 追加 RPC: `agent.follow_up_cancel`（`followUpId` 指定）。`agent.follow_up` は `followUpId` を返し、`agent.status` の `activeRuns[].followUps` に待機中キューを含めます。
- **中断**（`agent.cancel`）時は待機中の全項目をキャンセル済みにしますが、一覧からは削除せず「キャンセル済み」表示で保持します（手動の × でのみ削除）。エージェントの `agent.notice`（`name: "follow_up"`）には消費した `followUpId` を付与し、消費済み項目だけを一覧から外します。

### Plan モードの書き込み制限
- Plan モードでは `write` / `edit` を含むファイル書き込みツール（`writesFiles`）を無効化し、`doc` フォルダ等の書き込み許可例外と `planDir` による書き込み先指定を廃止しました。
- 代わりに `session` ツール（`allow_in_plan`）は Plan モードでも利用でき、出力ポートへの `publish`（`session` コマンド）は引き続き可能です。`readonly` モードでは従来どおり `session` も無効です。

### Plan / Readonly モードの調査ツールとコマンドホワイトリスト
- **Plan モード** で `bash` を調査に使えるようにし、読み取り専用コマンドのホワイトリスト（`ls` / `cat` / `rg` / `grep` / `find` / `head` / `tail` / `wc` / `git status`・`log`・`diff` など）に含まれるコマンドだけ実行を許可しました。リダイレクト（`>`）、削除・ビルド・インストール・未知コマンドは `permission_denied` で拒否します。`write` / `edit` などのファイル書き込みツールは引き続き利用できません。
- Plan モードの MCP は `readOnlyHint` 付きの展開ツールと `mcp action="list"` のみ許可し、サーバーの有効化・登録などの状態変更は拒否します。
- **Readonly モード** は `read` / `progress` / `suggest` / `bash`（読み取り専用コマンドホワイトリストのみ）の 4 ツールに限定しました。`session` / `mcp` / `memory` / プラグインなどは除外されます（`allowInReadonly` は非書き込みツールのみ有効で、`writesFiles: true` は常に除去）。
- **`allowInPlan: true` を付けたプラグインツールは `writesFiles: true` でも Plan モードに残り**、プラグイン側が `context.allowedWriteDirs` / `deniedDirs` の範囲でフォルダ・ファイルを作成できます。コアの `write` / `edit` は `allowInPlan` を持たないため Plan では利用できません。
- `ToolContext` に `read_only_shell`、`ToolDefinition` に `allow_in_readonly` を追加し、モード制御を汎用化しました。

### ツール名 `suggest_command` → `suggest`
- 組み込みツール `suggest_command` を **`suggest`** に改名しました。ハーネスの allow リスト・ツール説明・AgentLoop の特別処理・チャットカード・ドキュメントを更新しています（フロントのカード表示は旧 `suggest_command` も後方互換で認識）。

### Sessions タブのバッジをセッション総数に変更
- 左ペイン Sessions タブのバッジが「要対応 + 未読」件数ではなく、**セッション総数**（`totals.sessions`）を表示するようにしました。
- ツールチップに「セッション N 件 · 要対応 X 件 · 未読 Y 件」を表示します（日本語 / 英語 / スペイン語）。

### セッショングラフのポート値アイコン
- 出力ポートに公開値がある、または入力ポートに受信データがあるセッションノードに **◈** アイコンを表示するようにしました。
- アイコンのツールチップとノード詳細に「ポートに値あり（入力 x / 出力 y）」を表示し、グラフ凡例にも `◈ = ポートに値あり` を追加しました。

### ツールプラグイン機構（.dll / .exe / スクリプト）
- `PluginHost`（`src/core/plugins/`）がプラグインフォルダを再帰検索して `plugin.json`（プラグイン情報・ツール定義）を取得し、実装をプラグインとして登録する仕組みを追加しました。
  - 検索ルート（優先順）: `<exe-dir>/plugins/` → `<config-dir>/plugins/` → `<data-dir>/plugins/`
  - 実装形式: 共有ライブラリ（`.dll` / `.so` / `.dylib`、C ABI `plugin_abi.h` でホスト内呼び出し）、`.exe`（stdio サブプロセス）、スクリプト（`.py` / `.js` / `.ps1` / `.sh` など。`interpreter` 指定または拡張子から既定インタプリタを推測）
  - プロセス型プラグインは stdin に JSON リクエスト、stdout に JSON レスポンスを返す共通プロトコル。DLL プラグインはホストサービス（`http.send` / `config.get` / `config.update` / `path.canonicalize`）を 2 回呼び出しバッファ方式で利用可能
  - ツール定義の `writesFiles` / `sideEffects` に応じて `readonly` / `plan` モードのツール除外を汎用化
  - `config.json` の `plugins.<id>.enabled` でプラグイン単位に有効・無効を切り替え可能（`comfyuiEnabled` は後方互換エイリアス）
- **ComfyUI を組み込みプラグインから共有ライブラリプラグインへ移設**しました（`src/plugins/comfyui/`）。`comfyui.dll`（POSIX では `.so` / `.dylib`）と `plugin.json` を実行ファイル隣の `plugins/comfyui/` にステージし、起動時にフォルダ検索で読み込みます。
- 設定画面のラベルを「Enable ComfyUI plugin」系に更新し、詳細仕様を `doc/plugins.md` に追加しました。
- テストを追加: `kantoku_plugin_tests`（フォルダ検索、DLL ABI 呼び出し、ホストサービス、`.exe` / スクリプト実行、優先順位・衝突・エラー処理、実行時トグル、モード別ツール制御）、`kantoku_test_plugin` DLL。

## テスト
- Node GUI テスト: 38 / 38 パス
- CTest: 20 / 20 スイートパス

## インストール
- Windows インストーラ: `Kantoku-0.0.6-x64-setup.exe`
- 既存の v0.0.5 がインストールされている場合は、そのまま上書きインストールできます。
