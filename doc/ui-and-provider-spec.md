# Kantoku GUI・Provider・セッション仕様書

本書は `kantoku.exe`（Windows GUI）および LLM Provider 設定・セッション管理・チャット送信・開発ログの確定仕様を定義する。

---

## 1. 対応 Provider と既定値

`src/core/agent/agent_config.cpp` により、以下の 4 種類の Provider をサポートする。

| `providerKind` | 通信プロトコル | 既定 Base URL | 既定 Model | 既定 `apiKeySpec` |
| :--- | :--- | :--- | :--- | :--- |
| `opencode` | OpenAI 互換 (`/chat/completions`) | `https://opencode.ai/zen/v1` | `subq-savant-1.4-free` | `opencode` |
| `opencode-go` | OpenAI 互換 (`/chat/completions`) | `https://opencode.ai/zen/go/v1` | `deepseek-v4.1-flash` | `opencode:opencode-go` |
| `openai` | OpenAI 互換 (`/chat/completions`) | `https://api.openai.com/v1` | `gpt-4o-mini` | `env:OPENAI_API_KEY` |
| `anthropic` | Anthropic Messages (`/messages`) | `https://api.anthropic.com/v1` | `claude-sonnet-4-5` | `env:ANTHROPIC_API_KEY` |

- `opencode.ai` 系 URL へリクエストする場合、`opencode/` または `opencode-go/` プレフィックス付きのモデル名は自動的にプレフィックスを除去して送信する（`openai_provider.cpp`）。
- `opencode.ai` 系 URL へリクエストする場合、`x-opencode-session` ヘッダー（現在セッションの `session_id`、未指定時は `"kantoku-default"`）を自動付与する（`openai_provider.cpp`）。
- HTTP エラー時はアクセスしたメソッドと完全 URL、ステータスコード、レスポンス先頭 400 バイトを含める（`provider.cpp` / `model_catalog.cpp`）：
  - ステータスエラー: `HTTP <status> (<METHOD> <URL>): <body_snippet>`
  - 通信エラー: `<METHOD> <URL>: <transport_error>`

---

## 2. API Key 保存と解決仕様

1. **設定画面（左上 `⚙` ボタン）からの保存（`gui.config.save`）**
   - 生の API Key が入力された場合（`cred:` / `env:` / `key:` / `opencode` 等で始まらない文字列）：
     - `%USERPROFILE%\.kantoku\private\api_keys.json`（POSIX: `$HOME/.kantoku/private/api_keys.json`）に `<providerKind>` をキーとして平文 JSON で保存する。このフォルダは全エージェントツールから常に拒否される。
     - `<data-dir>/config.json` の `provider.apiKeySpec` には生キーではなく **`key:<providerKind>`** のみを書き込む。
     - Windows 資格情報マネージャーへは書き込まない。
   - 参照指定（`key:...`, `env:...`, `cred:...`, `file:...`, `opencode`, `opencode:opencode-go`）が入力された場合：
     - そのまま `provider.apiKeySpec` に保存する。`opencode` / `opencode-go` の既定認証（`opencode:` 仕様）は変更しない。
   - 空欄のまま保存した場合：
     - 既存の `apiKeySpec` を維持する（キーは上書きしない）。
   - 旧設定の `cred:NAME` は引き続き読み取り専用で解決する。`cred:kantoku-<id>` が残っている場合は、GUI 起動時に `api_keys.json` へコピーし、`key:<id>` に切り替えた後で資格情報を削除するワンタイム移行を行う（`secrets.migrate_credentials`）。

2. **シークレット解決順序**
   - `key:<providerId>`：`api_keys.json` から取得（`%USERPROFILE%\.kantoku\private`）。
   - `cred:<name>`：Windows 資格情報マネージャーから取得（旧設定の互換のみ）。
   - `env:<VAR>`：環境変数から取得。
   - `opencode` / `opencode:opencode`：`OPENCODE_API_KEY` 環境変数 → OpenCode の `auth.json` の `"opencode"` エントリ。
   - `opencode:opencode-go`：`OPENCODE_GO_API_KEY` / `OPENCODE_API_KEY` 環境変数 → OpenCode の `auth.json` の `"opencode-go"` / `"opencode"` エントリ。

---

## 3. 設定ファイルと画面仕様

### 3.1 トップバー左上の `⚙` 設定ボタン（`#settings-button`）
- ウィンドウ左上のツールバーに配置し、クリックで 3 タブ構成の Settings モーダルを開く。
- **タブ 1：Provider Setting**
  1. `Provider` (`opencode` / `opencode-go` / `openai` / `anthropic`)
  2. `Base URL`（空欄時は Provider の既定 URL）
  3. `Default model`
  4. `API Key`（パスワード入力または `key:...` / `env:...` / `cred:...` / `opencode` 参照。現在の解決状態 `apiKeyResolved` を表示）
  - 保存時は `config.json` 更新に加え、稼働中の `SessionAgentService` および `RpcDispatcher` の既定モデルへ即時反映する（再起動不要）。
- **タブ 2：Session Auto-Send**
  - チャット送信時にセッションへ自動付与するコンテキストを、種別ごとのチェックボックス＋カスタム固定テキストで設定し、`gui-state.json`（`autoContext`）へ保存する：
    - `Session folders` / `Session mode` / `Attached files` / `Session info` / `Timestamp` / `CLAUDE.md` / `Custom auto-sent text`
- **タブ 3：File Permissions（全体設定）**
  - ワークスペース全体に対する読み取り・書き込み・拒否フォルダを遅延ロード式ツリービューで設定し、`gui-state.json`（`globalPermissions`）へ保存する。
- **Display タブ**
  - UI 言語、チャット表示、ComfyUI プラグイン（ツール）の有効化を設定する。
- **Context タブ**
  - コンテキストサイズ（トークン数、既定 200,000、範囲 1,024〜10,000,000）を設定する。値は `config.json` の `compaction.contextWindow` に保存され、トップバーと Resources の `使用量 / 上限` 表示および自動コンテキスト圧縮の閾値へ即時反映される。
- **ワークスペース単位の信頼**
  - トップバーに現在のワークスペースの信頼状態バッジ（🔓 信頼済み / 🔒 未信頼）を常時表示する。ワークスペースボタンまたはバッジを右クリックすると信頼メニューが開き、「このワークスペースを信頼」／「信頼を解除」を切り替えられる（左クリックのワークスペース一覧メニュー先頭にも切替項目を表示）。
  - 信頼状態はユーザー設定ディレクトリの `workspace-trust.json` に保存され、信頼したワークスペースのみ `.kantoku/mcp.json` と `.kantoku/harnesses/*.json` を読み込む。MCP 設定は信頼変更時に即時再読込され、ハーネス設定はワークスペース切替または再起動で反映される。`mcp_register` でサーバーを登録したワークスペースは信頼済みとして保存される。
- **プロジェクト設定（Project Settings…）**
  - 左ペインのプロジェクトメニューから `Project Settings…` を開き、プロジェクト単位のタイトルとフォルダ単位 Read/Write/Deny 権限を `gui-state.json`（`projectSettings`）へ保存する。

### 3.2 `+ New Session` ダイアログとマルチフォルダ対応
クリックで以下を設定するモーダルを開き、`Start Session` でセッションを作成する。

1. **Title**：セッション名（空欄時は `"New session"`）。
2. **Folders**：セッションが扱う複数の作業フォルダ。`Add` または `Browse…`（`gui.folder.pick`）で追加し、`×` で削除できる（先頭フォルダが主 `cwd`）。
3. **Mode**：コンボボックスで `Build` / `Plan` を選択。
4. **Writable folder (Plan mode)**：`Mode` が `Plan` の場合のみ表示。Plan モードで書き込みを許可するフォルダを `Browse…` 付きで指定する。
5. **Provider**：`opencode` / `opencode-go` / `openai` / `anthropic` から選択。
6. **Model**：このセッションで使用するモデル名。

セッション作成後も、チャットヘッダーのメタデータ表示（`#chat-meta`）のクリックまたは `/folder` コマンドで **Session Folders** モーダルを開き、フォルダの追加・削除が可能。複数フォルダ設定時は `#chat-meta` に `<主フォルダ名> (+N)` と表示し、送信時に `[Session folders]` としてプロンプトへ付与する。

### 3.3 セッション表示と常時メタデータバー
- 左ペインのセッション行にはタイトルとステータスバッジを表示する（`null` 等の未設定文字は表示しない）。
- チャットヘッダー（`#chat-meta`）には選択中セッションの以下を常時表示する（クリックでフォルダ管理を開く）：
  - **Folders**：カレントフォルダ名（複数時は `(+N)`、ツールチップに全一覧）
  - **Mode**：`build` / `plan`（`plan` 時は書き込み許可フォルダも表示）
  - **Provider / Model**：使用中のプロバイダとモデル名

### 3.4 再起動時・セッション切替時の状態復元
- **セーブファイルの保存先**：`<data-dir>/gui-state.json`（例：`D:\wsgit\Kantoku\.kantoku\gui-state.json`）に JSON として保存する（WebView2 の `localStorage` と同期）。
- **最後にアクティブだったセッションの復元**：ワークスペース単位で `lastActiveSessions` に保存し、再起動時に該当セッションが存在すれば自動でアクティブ化（`session.use` 送信含む）する。
- **セッションごとの画面状態復元**：`sessions` マップへセッション単位で以下を保存し、セッション切替および再起動時に復元する：
  - 入力欄の下書き（`draft`）
  - 添付ファイル一覧（`attachments`）
  - 左右ペインの選択タブ（`leftTab` / `rightTab`）
  - チャットタイムラインのスクロール位置（`scrollTop` / `atBottom`）
- **入力ヒストリー**：送信したプロンプト／コマンド履歴（`inputHistory`、最大 50 件）を `gui-state.json` に保存し、コンポーザ下部の `🕘 History` ボタンから呼び出して入力欄へ再挿入できる。

---

## 4. 添付ファイル・`/` コマンド・チャット送信・エラー表示

1. **添付ファイル（`📎 Attach` / `gui.file.pick`）**
   - コンポーザ下部の `📎 Attach` ボタン（または `/attach`）から Windows ネイティブの複数ファイル選択ダイアログを開き、選択したファイルをチップ表示する（`×` で個別削除可能）。
   - 送信時、`[Attached files]` セクションとしてファイルパス一覧をプロンプトへ自動付与して送信し、送信後に添付リストをクリアする。
2. **`/` コマンド（スラッシュコマンド）**
   - 入力欄の先頭に `/` を入力すると候補メニュー（`#slash-menu`）が表示され、`↑`/`↓`/`Tab`/`Enter`/クリックで選択・実行できる。
   - 対応コマンド：`/help`, `/new`, `/attach`, `/folder`（`/folder add <path>` 可）, `/mode`（`build`/`plan`）, `/model <name>`, `/models`, `/provider <kind>`, `/mcp <list|enable|disable|register>`, `/skill <list|load <name>>`, `/settings`, `/clear`, `/cancel`。
3. **送信中インジケータ（`chat.showPending`）**
   - `Send` 押下直後にタイムラインへ `waiting…` と 3 ドットバウンスアニメーションを表示する。
   - 最初の `agent.text_delta` 受信、完了、またはエラー発生時に待機表示を解除する。
2. **結果・エラー表示（`app.js` `submitComposer`）**
   - `agent.prompt` は失敗時も JSON-RPC の `result` 内に `status: "error"`, `error: "..."` を返すため、GUI 側では例外だけでなく `result.status === "error"` もエラーとして扱う。
   - `finally` の `reloadActiveSessionEntries()` 完了後にエラーバブルをタイムラインへ描画し、送信結果や HTTP エラー（URL・ステータス・レスポンス抜粋）が履歴再読込で消えないようにする。

---

## 5. 開発用ログ仕様（`kantoku-gui.log`）

- 出力先：`<data-dir>/logs/kantoku-gui.log`（例：`D:\wsgit\Kantoku\.kantoku\logs\kantoku-gui.log`）
- 記録対象：
  - `[startup]`：workspace / data_dir パス
  - `[config]`：provider / base_url / model / api_key_spec / agent_ready
  - `[rpc.in]` / `[rpc.out]`：GUI ⇔ C++ コア間の JSON-RPC メッセージ
- 秘匿処理：`gui.config.save` の `apiKeyInput` 等に含まれる生 API Key はログ出力前に `"[REDACTED]"` へ置換し、平文キーは一切書き込まない。

---

## 6. エージェント組み込みツールと MCP 接続

1. **組み込みツール（`src/core/tools/builtin_tools.cpp` / `src/core/tools/session_tools.cpp` / `src/core/mcp/mcp_tools.cpp`）とプラグイン（`src/core/plugins/`）**
   - `read` / `write` / `edit` / `bash` / `session` / `mcp` のコアツール（＋ Recall 連携用 `memory`、進捗共有用 `progress`）に加え、`PluginHost` がプラグインフォルダを検索して `plugin.json` を読み込み、`.dll`（共有ライブラリ）/ `.exe`（実行ファイル）/ スクリプトファイル（`.py` / `.js` / `.ps1` / `.sh` など）をプラグインとして登録する。同梱の ComfyUI プラグインは `src/plugins/comfyui` の共有ライブラリ（`comfyui.dll` など）としてステージされる。プラグインの追加方法・マニフェスト・DLL ABI・プロトコル・有効化設定は [`doc/plugins.md`](plugins.md) を参照：
     - `read` / `write` / `edit` / `bash` のアクセス制御は「ツリービュー設定」「手動エディット設定」「ApprovalGate 承認」の 3 系統からなり、次の優先順位（安全側優先）で評価する：
       1. **明示拒否（最優先）**：ツリービュー（`🔒 Permissions` / `/permissions`）または JSON で `deniedDirs` に指定されたフォルダは常に拒否する（`permission_denied`）
       2. **ツリービューでの設定データ**：`gui-state.json` の `allowedReadDirs` / `allowedWriteDirs` が指定されている場合はそれを適用する
       3. **手動エディットでの設定データ**：ツリー側の個別指定が無い場合、`config.json`・`workspace`・セッションのマルチフォルダ `allowedDirs`・Plan モード `writableDir` を適用する
       4. **ApprovalGate による都度承認・恒久的承認データ**：上記 2・3 のいずれにも含まれないパスへのアクセス時は `approval.requested`（GUI 承認モーダル）を表示し、**`Approve (Session)`**（同一セッション内キャッシュ）または **`Always Allow Folder`**（`readDirs` / `writeDirs` へ永続保存して恒久的承認）を選択できる。
     - `read`：ワークスペース内（および `skillsDir` 内）テキストファイルの行範囲読み取り。スキル一覧とパスはシステムプロンプトへ注入し、必要時に `read` で参照する
     - `write`：ワークスペース内ファイルの新規作成・上書き（親ディレクトリ自動作成）
     - `edit`：ワークスペース内ファイルの一意一致テキスト置換（`oldText` → `newText`）
     - `bash`：ワークスペース内でのシェルコマンド実行（Windows は `powershell.exe -NoProfile -NonInteractive -Command` + UTF-8 出力変換、POSIX は `/bin/sh -c`、生ログ保存＋末尾優先投影）
     - `session`：`action: "publish"` で自セッションの構造化出力（`summary` / `decisions` / `artifacts` / `openIssues`、または `output.ports`）をセッショングラフへ publish し、接続先セッションへ配送・必要なら wake する。ポート検証・バージョン更新・差分配送は `SessionManager` の `publish_output` を再利用する
     - `comfyui`（組み込みプラグイン）：`action: "config"` で接続先 URL の取得／変更（`config.json` の `comfyuiBaseUrl`）、`action: "workflows"` で `misc/comfyui-workflows/` の workflow 一覧、`action: "generate"` で native ComfyUI API（`POST /prompt` → `/history/{id}` → `/view`）を実行し、生成画像を `out/comfyui/` に保存する（loopback URL のみ）。有効化は `config.json` の `plugins.comfyui.enabled`（または従来の `comfyuiEnabled`）による
     - `mcp`：`action`（`list` / `enable` / `disable` / `register`）で MCP サーバーの登録・有効化・無効化・一覧取得を行う
2. **MCP ツール登録（`src/gui/main_windows.cpp`）**
   - GUI 起動時に `McpManager` を初期化し、`kantoku::mcp::register_mcp_tools(tool_registry, mcp_manager)` により `mcp` ツールおよび設定済み MCP サーバーの展開ツール群をエージェントへ登録する。`McpManager` は `WorkspaceTrustStore` を動的に参照し、`reload_config()` でユーザー設定と信頼済みワークスペースの `.kantoku/mcp.json` を再読込する。
