# Kantoku

[English](README.md) | [日本語](README-ja.md)

**Kantoku** は、ネイティブ Win32 + WebView2 3 ペインデスクトップ GUI（`kantoku.exe`）と、CLI / TUI / JSON-RPC / MCP サーバーを統合した C++20 製コーディング＆監督エージェントハーネス（`kantoku-cli.exe`）です。

[![Kantoku メイン画面](doc/images/appmain.jpg)](doc/images/appmain.jpg)

## 主な機能

- **ネイティブ GUI（Win32 + WebView2）**：Web アセットをバイナリに埋め込んだ単体実行ファイル（`kantoku.exe`）で、**Providers / Sessions / Tasks**・**Chat**・**Resources / Graph / PTY** の 3 ペイン構成と、ウィンドウ位置・サイズの自動保存／復元を提供します。
- **マルチプロバイダ対応 & 統合カタログ**：
  - `opencode`・`opencode-go`・`openai`・`anthropic` の組み込み定義（`predefined-ai-apis` / `config/builtin-providers.json`）に加え、外部の無料 AI プロバイダカタログ取り込みやモデル疎通確認に対応。
  - API キーはユーザーのプライベートフォルダ（`%USERPROFILE%\.kantoku\private\api_keys.json`）に保存して `key:<provider>` で参照します（`env:` / `cred:` 参照も利用可能）。このフォルダへのアクセスは全エージェントツールから常に拒否されます。
  - 左ペインの **Providers** タブから折りたたみ可能な一覧でプロバイダ・モデルを選択でき、選択状態は上部にも固定表示されます。
- **ローカル LLM エンドポイント機能**：`127.0.0.1` のローカルポートで、設定したプロバイダ／モデルをバックエンドにした OpenAI / Anthropic 互換の LLM エンドポイントを提供します。エラー時は他の利用可能な無料プロバイダへ自動フォールバックします。
- **シンプルなコアツール構成**：`read`・`write`・`edit`・`bash`（UTF-8 変換・生ログ保存・末尾優先投影対応）・`session`（構造化サマリをセッショングラフへ `publish`）・`comfyui`（ローカル画像生成）・`mcp`（`list` / `enable` / `disable` / `register`）・`memory_query` を搭載。
- **ハーネス切替とトピック切替提案**：
  - セッションごとにハーネス（`supervisor` / `design` / `coding`）を選び、システムプロンプト・ツール集合・権限・圧縮方針・ループ上限を JSON の定義データで切り替えます（組み込み定義＋`<data_dir>/harnesses/` で上書き）。セッション内で切り替えても同じ会話履歴を継続でき、RPC および GUI のハーネス切替から利用可能です。
  - トピック切替検知（`session.topic_shift_proposed`）時はチャット上に **TOPIC SHIFT SUGGESTED** カードを表示し、現セッションで続行（`Continue here`）または新規子セッション作成（`New session`）を選べます。
- **多段折りたたみチャットタイムライン**：
  - 送信内容（`Prompt`）・返信（`Reply`）、`[Session folders]` / `[Session info]` / `[CLAUDE.md]` などの自動付与コンテキスト、本文中の URL 一覧（コピーボタン付き）、ツール呼び出し・結果、システムメッセージを階層的に折りたたんで整理表示します。
- **セッショングラフ & 自動タイトル**：
  - グラフエディタ上でのドラッグ配置保存、親子関係の編集・解除（unparent）、ポート接続編集、および LLM によるセッションタイトル自動生成に対応。
- **階層的なファイルアクセス制御**：
  - **全体設定（Global Settings）**：組込カタログ・カタログ・表示（言語切替：英語 / 日本語 / スペイン語）・自動送信テキスト（自動タイトル含む）・グローバル権限・ローカル LLM 設定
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
powershell -ExecutionPolicy Bypass -File scripts\package-windows.ps1 -Version 0.0.3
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

## ライセンス

[LICENSE](LICENSE) を参照してください。
