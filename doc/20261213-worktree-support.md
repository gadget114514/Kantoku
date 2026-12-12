# git worktree サポート 設計メモ

- 日付: 2026-12-13
- 状態: 未着手（設計のみ）

## 背景

coding の子セッションを並列で動かす方針になった。同じリポジトリを複数の子が同時に編集すると、ファイル編集・ビルド成果物・`git checkout` が衝突する。子ごとに git worktree を割り当てて隔離する。

## 現状の問題（前提として解決が必要）

ツールの作業ディレクトリ（`workspace`）がプロセス全体で 1 つしかない。

- 起動時に `options_.workspace` として各所へ配られる
  - `src/core/agent/agent_loop.cpp:413`
  - `src/core/supervisor/supervisor_loop.cpp:767`
  - `src/core/rpc/rpc_dispatcher.cpp:3181`
  - `src/core/rpc/rpc_agent.cpp:281`, `:340`
- セッションのヘッダーには `cwd` が保存されている（`src/core/session/session.h:39`）が、ツールの実行場所はこれを参照していない。

このままでは worktree を作っても、子セッションの読み書き・シェル実行は元のリポジトリで行われる。

## 実装ステップ

### 1. セッションごとの作業ディレクトリ

- ツールに渡す `ToolContext.workspace` を、プロセス全体の値ではなくセッションの `cwd` から取る（未設定なら従来どおり `options_.workspace`）。
- パス境界チェック（`builtin_tools.cpp` の `resolve_workspace_path` / `is_path_allowed`）もセッションの workspace を基準にする。
- worktree に限らず、並列化そのものに必要な変更。

### 2. worktree 管理部品の新設

`src/core/git/worktree.{h,cpp}` に作成・削除・掃除をまとめる。

- 作成: `git worktree add <repo>/.kantoku/wt/<短いid> -b kantoku/<id>`
  - Windows のパス長対策として、パスを短く保つ。
  - private dir 配下は `rpc_dispatcher.cpp:2952` で拒否されるため、リポジトリ内に置く。
  - `.kantoku/` は `.git/info/exclude` に追記する（`.gitignore` は汚さない）。
- 終了時:
  - 変更なし → worktree とブランチを削除する。
  - 変更あり → ブランチを残し、ブランチ名をユーザー（supervisor）へ通知する。
- 起動時: `git worktree prune` で孤児を掃除する。

### 3. 子セッション生成への組み込み

- coding の子セッションを並列で作るときだけ worktree を作り、その子の `cwd` に設定する。
- 設定で on/off できるようにする。既定は「並列時のみ on」。
- 逐次実行や、ユーザーが自分の作業ツリーで変更を見たいケースでは使わない。

### 4. テスト

- Python 回帰テストに「並列の子 2 つが同じファイルを編集しても衝突しない」ケースを追加する。
- 終了時の削除・保持の分岐と、prune による孤児の掃除も確認する。

## 注意点

- worktree ごとに依存関係のインストールやビルドが必要になる（ディスクと時間のコスト）。
- サブモジュールがあるリポジトリは扱いが面倒になる。初期版では未対応でよい。
- 対象が git リポジトリでない場合は、worktree を使わずに従来動作にフォールバックする。
- ステップ 1 は `rpc_dispatcher.cpp` / `supervisor_loop.cpp` など、未コミットの変更がある場所に触れる。着手前にそれらをコミットしておく。
