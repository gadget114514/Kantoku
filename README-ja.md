# Kantoku

[English](README.md) | [日本語](README-ja.md)

**Kantoku** は、ネイティブ Win32 + WebView2 3 ペインデスクトップ GUI（`kantoku.exe`）と、CLI / TUI / JSON-RPC / MCP サーバーを統合した C++20 製コーディング＆監督エージェントハーネス（`kantoku-cli.exe`）です。

[![Kantoku メイン画面](doc/images/appmain.jpg)](doc/images/appmain.jpg)

## 主な機能

- **ネイティブ GUI（Win32 + WebView2）**：Web アセットをバイナリに埋め込んだ単体実行ファイル（`kantoku.exe`）で、**Providers / Sessions / Files**・**Chat**・**Resources / Graph / Docs / Viewer / PTY** の 3 ペイン構成と、ウィンドウ位置・サイズの自動保存／復元を提供します。
- **セッショングループ**：セッションはプロジェクトではなく「グループ」としてまとめます（`＋ 新規グループ`）。ドラッグ＆ドロップまたはセッションメニューでグループ間を移動でき、グループメニューからピン留め・名前変更・統合・アーカイブ・グループ単位のファイル権限設定を利用できます。
- **セッションの命名とコンテキスト要約**：セッションメニューから、そのセッション自身の Provider / Model と最初のメッセージを使って LLM に名前を付けさせたり、会話コンテキストを任意のタイミングで要約させたりできます。要約後はコンテキスト使用量表示も即時更新されます。
- **ファイルツリー・Viewer・Docs**：遅延読み込みのファイルツリーで階層インデント表示、エクスプローラで表示／パスをコピーに対応し、テキスト・画像は右ペインの Viewer でプレビューできます。Docs タブでは Markdown ファイルを名前・更新日時・サイズ・フルパスのコンパクトな行で一覧表示します。
- **セッションごとの独立実行・バックグラウンド・中断**：エージェント実行をセッション単位で管理し、複数セッションを並行実行できます。修正・中断は選択中セッションを対象にし、中断は次の LLM ターンを予約せず即座に停止します。実行中に積んだフォローアップは入力欄上のキュー一覧から項目単位でキャンセルでき、中断時は全項目をキャンセル済みとして保持します。**バックグラウンド** ボタン（`agent.background`）で実行中の処理を裏側へ切り離してセッションを即座に操作可能にし、完了時には親セッションへ `session_input` の結果レポートとして返します。
- **ワークスペース PTY**：右ペインの **PTY** タブで、**xterm.js**（`web/vendor/xterm`）で描画するワークスペース単位の常設ターミナルを利用できます。バックエンドは PTY の生バイト列を JSON-RPC で送るだけで、ANSI/VT 解析・色・SGR 属性・代替画面・スクロールバック・IME／貼り付け・端末応答はブラウザ側の xterm.js が処理します。シェルは設定 → **PTY** から **PowerShell** / **bash**（Windows では Git Bash を自動検出）またはカスタムのシェル起動コマンドラインを指定できます。PTY はセッション単位ではなくワークスペースに 1 つだけ保持します。
- **多言語化とバージョン情報**：設定画面・右ペインのタブ・主要ナビゲーションを日本語／英語／スペイン語で表示します。テーマ切替は設定 → 表示に配置され、バージョンタブでアプリバージョンとサードパーティの著作権表示を確認できます。設定 → 表示では、チャット文字サイズ・行間、USER（既定 0px）・SUPERVISOR（既定 10px）・`🛠️`/`⚡`（ツール／アクティビティ、既定 10px）のインデント量、繰り返しの SUPERVISOR・`[Chat]`・プロバイダ／モデル名を変更があるまで非表示にするオプション（既定 ON）、チャット翻訳の翻訳先言語、承認リクエストの表示方法（既定はチャット内のインライン表示、ダイアログウィンドウも選択可）も設定できます。設定 → **コンテキスト** タブではコンテキストサイズ（トークン数、既定 200k）を設定でき、`config.json` の `compaction.contextWindow` に保存してトップバー／Resources の使用量 / 上限表示と自動コンテキスト圧縮へ反映します。LLM の各返信には **翻訳** と **パラフレーズ** ボタンがあり、そのセッションの LLM で非同期に翻訳／翻訳込みの分かりやすい言い換えを同じメッセージボックス内に追加表示します。入力欄には **プロンプト校正** ボタンがあり、現在のプロンプトを LLM で校正して入力欄へ反映します。
- **マルチプロバイダ対応 & 統合カタログ**：
  - `opencode`・`opencode-go`・`openai`・`anthropic` の組み込み定義（`predefined-ai-apis` / `config/builtin-providers.json`）に加え、外部の無料 AI プロバイダカタログ取り込みやモデル疎通確認に対応。
  - API キーはユーザーのプライベートフォルダ（`%USERPROFILE%\.kantoku\private\api_keys.json`）に保存して `key:<provider>` で参照します（`env:` / `cred:` 参照も利用可能）。このフォルダへのアクセスは全エージェントツールから常に拒否されます。
  - 左ペインの **Providers** タブから折りたたみ可能な一覧でプロバイダ・モデルを選択でき、選択状態は上部にも固定表示されます。
- **ローカル LLM エンドポイント機能**：`127.0.0.1` のローカルポートで、設定したプロバイダ／モデルをバックエンドにした OpenAI / Anthropic 互換の LLM エンドポイントを提供します。エラー時は他の利用可能な無料プロバイダへ自動フォールバックします。
- **シンプルなコアツール構成とプラグイン機構**：`read`・`write`・`edit`・`bash`（UTF-8 変換・生ログ保存・末尾優先投影対応）・`suggest`（ユーザー実行用のコマンド提案カードを表示）・`session`（構造化サマリをセッショングラフへ `publish`）・`mcp`（`list` / `enable` / `disable` / `register`）・`memory`（`query` サブコマンドで過去のログ・セッション履歴を検索）・`progress`（`set_plan` / `update_step` でユーザー向けの意図とライブのステップ計画をスーパーバイザー待機枠内に表示）を搭載。`plugins/` フォルダを検索して `plugin.json` を読み込み、`.dll` / `.exe` / スクリプトファイル（`.py` / `.js` / `.ps1` / `.sh` など）をツールプラグインとして登録できます。`comfyui`（ローカル画像生成）も DLL プラグインとして同梱しています。
- **コマンド提案と危険コマンド承認**：エージェントが危険な `bash` コマンドを実行しようとすると自動実行せず、chat 上にコマンドカードを表示します。**許可して実行**・**常に許可**・**拒否**・**コピー** を選べ、**常に許可** は `<data_dir>/command-allowlist.json` に保存されます。`suggest` ツールで AI が推薦したコマンドも同じカードから **実行** / **コピー** でき、実行結果はカード内に表示されます。
- **ハーネス切替とトピック切替提案**：
  - セッションごとにハーネス（`supervisor` / `design` / `coding`）を選び、システムプロンプト・ツール集合・権限・圧縮方針・ループ上限を JSON の定義データで切り替えます（組み込み定義＋`<data_dir>/harnesses/` で上書き）。セッション内で切り替えても同じ会話履歴を継続でき、RPC および GUI のハーネス切替から利用可能です。
  - トピック切替検知（`session.topic_shift_proposed`）時はチャット上に **TOPIC SHIFT SUGGESTED** カードを表示し、現セッションで続行（`Continue here`）または新規子セッション作成（`New session`）を選べます。
- **多段折りたたみチャットタイムライン**：
  - 送信内容（`Prompt`）・返信（`Reply`）、`[Session folders]` / `[Session info]` / `[CLAUDE.md]` などの自動付与コンテキスト、本文中の URL 一覧（コピーボタン付き）、ツール呼び出し・結果、システムメッセージを階層的に折りたたんで整理表示します。
- **セッショングラフ & 自動タイトル**：
  - グラフエディタ上でのドラッグ配置保存、親子関係の編集・解除（unparent）、ポート接続編集、実線の3次ベジェ曲線とノードの箱を避けるルーティングによるエッジ描画、および LLM によるセッションタイトル自動生成に対応。
- **階層的なファイルアクセス制御**：
  - **全体設定（Global Settings）**：組込カタログ・カタログ・表示（言語切替：英語 / 日本語 / スペイン語）・自動送信テキスト（自動タイトル含む）・グローバル権限・ローカル LLM 設定
  - **プロジェクト設定（Project Settings）**：プロジェクト単位のタイトルとフォルダ Read/Write/Deny 権限
  - **セッション権限と承認**：マルチフォルダ、`Build`/`Plan` モード（`writableDir`）、遅延ロード式 `🔒 Permissions` ツリー、`ApprovalGate`（`Approve (Session)` / `Always Allow Folder`）。承認リクエストは既定でチャット内にインライン表示され、設定 → 表示からダイアログ表示にも切り替え可能です。
  - **ワークスペースの信頼状態**：トップバーに現在のワークスペースが信頼済みか未信頼かを示すバッジを常時表示します。ワークスペースボタンまたはバッジを右クリックすると信頼メニューが開き、信頼／解除を切り替えられます。信頼変更は `.kantoku/mcp.json` に即時反映され、未信頼でワークスペース設定が無視される場合は理由が表示されます。
- **操作性と状態復元**：
  - スラッシュコマンド（`/help`, `/new`, `/attach`, `/folder`, `/permissions`, `/mode`, `/model`, `/models`, `/provider`, `/mcp`, `/skill`, `/settings`, `/clear`, `/cancel`）
  - ファイル添付（`📎 Attach`）、入力ヒストリー（`🕘 History`）、`.kantoku/gui-state.json` による再起動時のセッション・画面状態復元
- **CLI / TUI / MCP 連携**：
  - `kantoku-cli` で TUI、ワンショット実行（`-p`）、`supervise`、`--mode rpc`、`mcp <serve|list|enable|register>`、`skill <list|load>` を利用可能。

## Git Worktree 連携

Git リポジトリ内のフォルダからセッションを作成するとき、新規セッション画面の **「Git worktree を使う」** を有効にします（既定では OFF。Git リポジトリでないフォルダでは通常セッションへフォールバックします）。

- **ブランチと worktree の自動作成**：セッションごとに `<repo_root>/.worktrees/<session_id>` と一意な `wt/<session_id>` ブランチを作成します（衝突時はタイムスタンプ接尾辞を付与）。開始地点はリポジトリの現在のブランチ／HEAD です。
- **親チェックアウトを汚さない**：`.worktrees/` を `.git/info/exclude` に追記し、メインの作業ツリーに未追跡ディレクトリが出ないようにします。
- **セッションデータへの永続化**：セッションヘッダー JSON の `worktree` に `session_id`・`mode`（`worktree` / `standard`）・`repo_root`・`active_cwd`・`worktree_path`・`branch_name`・`base_branch`・`status`・`created_at` を保存します。
- **作業ディレクトリの透過性**：エージェントのツール実行と PTY シェルは、セッションの `cwd`（worktree モードでは worktree パス、standard モードでは親リポジトリ）を使用します。
- **状態表示**：チャットヘッダーに紐づくブランチ名と Dirty / Clean 状態を表示します。セッションメニューから worktree パス・ブランチ名のコピー、エクスプローラで表示、途中からの worktree 切り替え、通常リポジトリへの復帰、worktree の終了・クリーンアップを実行できます。
- **セッション途中の切り替え**：standard → worktree では、親リポジトリの未コミット変更を stash して新しい worktree へ引き継ぎます。worktree → standard では、ベースブランチへのマージ、変更を親作業ツリーへ引き継ぐ、ブランチを残す、破棄から選択できます。セッション終了時は未コミット変更の扱い（コミット / stash / 破棄）を確認します。
- **Windows を考慮した削除順序**：worktree ディレクトリを削除する前に、セッションの `cwd` と実行中の PTY を親リポジトリへ戻します。
- **孤立 worktree の回収**：起動時に `.worktrees/` 配下でどのアクティブセッションにも紐づかない worktree を検出し、削除確認を表示します。
- **RPC メソッド**：`worktree.detect`・`worktree.status`・`worktree.attach`・`worktree.detach`・`worktree.close`・`worktree.orphans`・`worktree.prune`。
- Unity の `Library/` や `node_modules/` などをジャンクション共有／コピーする初期化フックは、現時点では意図的に未実装です。

## ソースからのビルド（Windows）

```powershell
cmake -S . -B build
cmake --build build --config Release
```

## Windows インストーラの作成（Inno Setup 6）

```powershell
powershell -ExecutionPolicy Bypass -File scripts\package-windows.ps1 -Version 0.0.7
```

または `dist\win64\` へバイナリを配置した状態で `ISCC.exe` を直接実行します：

```powershell
ISCC.exe installer\Kantoku.iss
```

インストーラはセットアップアイコンに `images\appicon2.ico`、実行ファイルに `images\appicon.ico` を使用し、英語 / 日本語 / スペイン語および `PATH` 環境変数への追加オプションを備えています。

## ドキュメント

- [UI・Provider・セッション仕様書](doc/ui-and-provider-spec.md)
- [基本設計書](doc/basic-design.md)
- [JSON-RPC プロトコル仕様](doc/rpc-protocol.md)
- [タスクカード](doc/task-cards.md)
- [ハーネス切替仕様](doc/harness-switching-spec.md)
- [無料プロバイダのカタログ取り込みと自動ルーティング仕様](doc/free-provider-routing-spec.md)
- [ローカル LLM プロバイダの追加](doc/local-llm-provider.md)
- [ツールプラグイン（.dll / .exe / スクリプト）](doc/plugins.md)

## ライセンス

[LICENSE](LICENSE) を参照してください。
