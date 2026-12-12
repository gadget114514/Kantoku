# Kantoku

[English](README.md) | [日本語](README-ja.md)

**Kantoku** は、ローカル HTTP サーバー不要のネイティブ Win32 + WebView2 3 ペインデスクトップ GUI（`kantoku.exe`）と、CLI / TUI / JSON-RPC / MCP サーバーを統合した C++20 製コーディング＆監督エージェントハーネス（`kantoku-cli.exe`）です。

## 主な機能

- **ネイティブ GUI（Win32 + WebView2）**：Web アセットをバイナリに埋め込んだ単体実行ファイル（`kantoku.exe`）で、Sessions/Tasks・Chat・Resources/Graph/PTY の 3 ペイン構成を提供します。
- **マルチプロバイダ対応**：`opencode`・`opencode-go`・`openai`・`anthropic` に対応。API キーはユーザーのプライベートフォルダ（`%USERPROFILE%\.kantoku\private\api_keys.json`）に平文 JSON で保存し、`key:<provider>` で参照します（`env:` / `cred:` 参照も引き続き利用可能）。このフォルダへは全エージェントツールが常に拒否されます。
- **シンプルなコアツール構成**：`read`・`write`・`edit`・`bash`（UTF-8 変換・生ログ保存・末尾優先投影対応）・`mcp`（`list` / `enable` / `disable` / `register`）・`memory_query` を搭載。
- **ハーネス切替**：セッションごとにハーネス（`supervisor` / `design` / `coding`）を選び、システムプロンプト・ツール集合・権限・圧縮方針・ループ上限を JSON の定義データで切り替えます（組み込み定義＋`<data_dir>/harnesses/` で上書き）。ハーネスはセッション権限を狭めるだけで、セッション内で切り替えても同じ会話履歴で続きます。RPC（`harness.list`、`session.harness.get` / `set`）で利用でき、GUI の切替ボタンは実装中です。
- **階層的なファイルアクセス制御**：
  - **全体設定（Global Settings）**：`Provider Setting`・`Session Auto-Send`（`CLAUDE.md` 読込チェック等）・`Global File Permissions`・UI 言語切替（英語 / 日本語 / スペイン語）
  - **プロジェクト設定（Project Settings）**：プロジェクト単位のタイトルとフォルダ Read/Write/Deny 権限
  - **セッション権限と承認**：マルチフォルダ、`Build`/`Plan` モード（`writableDir`）、遅延ロード式 `🔒 Permissions` ツリー、`ApprovalGate`（`Approve (Session)` / `Always Allow Folder`）
- **操作性と状態復元**：
  - スラッシュコマンド（`/help`, `/new`, `/attach`, `/folder`, `/permissions`, `/mode`, `/model`, `/models`, `/provider`, `/mcp`, `/skill`, `/settings`, `/clear`, `/cancel`）
  - ファイル添付（`📎 Attach`）、入力ヒストリー（`🕘 History`）、`.kantoku/gui-state.json` による再起動時のセッション・画面状態復元
- **CLI / TUI / MCP 連携**：
  - `kantoku-cli` で TUI、ワンショット実行（`-p`）、`supervise`、`--mode rpc`、`mcp <serve|list|enable|register>`、`skill <list|load>` を利用可能。

## ソースからのビルド（Windows）

```powershell
cmake -S . -B build
cmake --build build --config Release
```

## Windows インストーラの作成（Inno Setup 6）

```powershell
powershell -ExecutionPolicy Bypass -File scripts\package-windows.ps1
```

または `installer\dist\win64\` へバイナリを配置した状態で `ISCC.exe` を直接実行します：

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

## ライセンス

[LICENSE](LICENSE) を参照してください。
