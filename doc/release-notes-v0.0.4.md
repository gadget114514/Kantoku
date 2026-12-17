# Kantoku v0.0.4 リリースノート

> このリリースは初回 v0.0.4 を置き換えたビルドです。コードレビュー指摘の修正を含みます。

## ハイライト
- **セッション × Git worktree の 1:1 自動連携**
- **「プロジェクト」を「グループ」UI に統一**
- **セッション自身の LLM による名前生成とコンテキスト要約**

## 主な変更

### セッション × Git Worktree
- 新規セッションパネルに「Git worktree を使う」チェックボックスを追加（既定 OFF、非 Git フォルダは通常セッションへフォールバック）。
- セッション作成時に `<repo_root>/.worktrees/<session_id>` と `wt/<session_id>` ブランチを自動作成（衝突時はサフィックス付与、detached HEAD ではベースコミット SHA を記録）。
- `.worktrees/` を `.git/info/exclude` に追記し、親チェックアウトを汚さない。
- セッションヘッダー JSON の `worktree` に `session_id` / `mode` / `repo_root` / `active_cwd` / `worktree_path` / `branch_name` / `base_branch` / `status` / `created_at` を永続化。
- エージェントのツール実行と PTY シェルの作業ディレクトリをセッションの `cwd` に追従。
- チャットヘッダーにブランチ名と Dirty / Clean 状態を表示。
- セッションのコンテキストメニューから以下を実行可能:
  - Worktree パス／ブランチ名のコピー、エクスプローラで表示
  - 通常リポジトリから worktree への途中切り替え（未コミット変更を stash して引き継ぎ）
  - worktree から通常リポジトリへの復帰（ベースブランチへマージ／変更を親へ引き継ぐ／ブランチを残す／破棄）
  - Worktree の終了・クリーンアップ（未コミット変更をコミット／stash／破棄）
- Windows でのディレクトリロック回避のため、worktree 削除前にセッションの `cwd` と PTY を親リポジトリへ戻す。
- 起動時に孤立 worktree を検出し、削除確認を表示。
- 追加 RPC: `worktree.detect`, `worktree.status`, `worktree.attach`, `worktree.detach`, `worktree.close`, `worktree.orphans`, `worktree.prune`。

### レビュー指摘修正（v0.0.4 replacement）
- detached HEAD をベースにした worktree の transfer で、コミット済み変更が失われないようベースコミット SHA を基準に diff を取得。
- `worktree.prune` のクライアント指定 orphan に対しても `<repo_root>/.worktrees/` 配下であることを必須検証。
- `SessionManager::create()` でポート定義検証を worktree 作成前に実行し、セッション保存失敗時は作成済み worktree／ブランチをロールバック。
- PTY の cwd 同期をバックエンドに一本化し、明示コマンド起動の PTY にはコマンドを送信しないようガード。シェル種別に応じた安全なパス指定へ変更。
- コンテキスト要約中は対象セッションの並行 `agent.prompt` を拒否し、セッションファイルの競合上書きを防止。
- `worktree.detach` / `worktree.close` の共通処理をヘルパーへ整理。

### UI・セッション機能
- 「新規プロジェクト」を「新規グループ」に変更し、グループのピン留め・名前変更・統合・アーカイブ・権限設定に対応。
- セッションの名づけを、そのセッション自身の Provider / Model と先頭メッセージ要約を使う方式へ変更。
- 「コンテキストの要約をする」をセッションメニューに追加し、要約後のコンテキスト使用量表示を即時更新。
- 複数セッションの並行実行、セッション単位の中断・修正、即時停止に対応。
- ファイルツリー（階層インデント、エクスプローラで表示／パスをコピー）、Viewer プレビュー、Docs のコンパクト表示を追加。
- 設定画面・右ペインタブ・主要ナビゲーションの多言語化（日本語／英語／スペイン語）、テーマ設定の移動、バージョンタブの追加。
- 設定 → 表示 にチャット表示オプションを追加:
  - USER のインデント量（既定 0px）
  - SUPERVISOR のインデント量（既定 10px）
  - [TOOL] / [ACTIVITY] のインデント量（既定 10px）
  - 繰り返し表示される SUPERVISOR・[Chat]・プロバイダ／モデル名を、変更があるまで非表示にするオプション（既定 ON）
  - チャット翻訳の翻訳先言語（日本語 / English / Español / 中文 / 한국어 / Français / Deutsch、既定 日本語）
- LLM のチャットメッセージのヘッダーに **翻訳** ボタンを追加:
  - 履歴から読み込んだメッセージだけでなく、ライブ実行で `completed` バッジが付いたストリーミング完了メッセージにも翻訳ボタンを表示
  - そのセッションの Provider / Model を使って非同期に翻訳し、元のメッセージと同じボックス内に翻訳ブロックを追加表示
  - `session.translate_text` は開始時に `translationId` を即時返却し、完了時に `session.translation_done` / `session.translation_failed` イベントで通知
- `memory_query` ツールを `memory` ツールに改名し、`action: "query"` サブコマンドに変更（README 更新）
- 組み込みツール `progress` を追加（`action: "set_plan"` / `"update_step"`）:
  - LLM がユーザー向けの意図・番号付きステップ計画・現在の理由を宣言
  - ランタイムが `agent.progress` イベントとして配信し、チャットのスーパーバイザー待機枠（Waiting for …）内に意図・計画・現在ステップを表示
  - 待機枠の進捗表示が枠の拡張時に画面外へ見切れないよう、進捗更新時は最下部へ追従
- [TOOL] / [ACTIVITY] のヘッダーを最小フォント（9px）に統一し、右側に commands / thoughts / tools / reads / writes / edits の件数を表示（ツール詳細と稼働中コマンドはツールチップに表示）。
- 仮想親の [TOOL] / [ACTIVITY] ボックスに `.fold.tool-group` の margin が上書きされてインデント設定が効かなかった問題を修正。
- [TOOL] / [ACTIVITY] ヘッダー右側の件数サマリー（commands / thoughts / reads / edits / writes / tools）が表示されない問題を修正（空の hint 要素が生成されていなかった）。
- 仮想親ヘッダーの `[TOOL]` / `[ACTIVITY]` 表記を、それぞれ `🛠️` / `⚡` の絵文字アイコンに変更。
- コンテキスト使用量の表示を「使用量 / 上限」（例: `12.3k / 200k`）形式に統一し、画面上部に加えて右ペイン Resources にも専用のコンテキストバーと使用率を表示。
- 右ペイン「使用量」のセッション数のラベルを「セッション数」に変更し、使用量集計対象のセッションファイル件数（アーカイブ済みを含む）であることをツールチップに明記。
- 右ペイン WORKERS の実行中エージェント行に、セッションIDだけでなくセッション名・意図/現在ステップ・現在のフェーズ（ツール実行名と引数要約、応答生成中、LLM 応答待ちなど）を表示し、クリックで該当セッションを開けるように改善（`agent.status` の `activeRuns` に `phase` / `lastTool` / `lastArguments` / `progress` を追加）。
- 新規セッション画面の「Git worktree を使う」チェックボックスの既定値を ON から OFF に変更。
- セッションの LLM 命名が失敗する問題を修正: 推論モデル（`iceman-contributor-free` 等）が `reasoning_content` に出力枠を使い切り表題本文が空になっていたため、タイトル生成の `max_tokens` を 60 から 2048 に増加し、ストリームエラー内容も返すよう修正。
- 完了済みのバックグラウンド実行／翻訳スレッドを適時回収し、終了時には実行中の翻訳リクエストをキャンセルしてデストラクタの長時間ブロックを防止。
- コンテキスト要約中に完了したバックグラウンド処理の結果を、要約完了時に保留解除してセッション履歴へ反映するよう修正。
- 実行中の処理を裏側へ切り離す **バックグラウンド** ボタンを追加（`agent.background`）:
  - メインセッションを即座に操作可能にし、同じセッションで別の指示を送信可能
  - バックグラウンド処理は継続し、完了時に親セッションへ `session_input`（port: `background`）として結果レポートを保存して完了通知を表示
  - `agent.status` に `backgroundRuns` を追加
- ツール／アクティビティ要約で MCP の対象や bash コマンドを表示。

## テスト
- Node GUI テスト: 28 / 28 パス
- CTest: 18 / 18 スイートパス

## インストール
- Windows インストーラ: `Kantoku-0.0.4-x64-setup.exe`
- 既存の v0.0.4 がインストールされている場合は、そのまま上書きインストールできます。
