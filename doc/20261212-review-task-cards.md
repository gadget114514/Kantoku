# Kantoku レビュー反映・フリーズ解消タスクカード（2026-12-12）

出典: [20261212-review.md](./20261212-review.md)

- 形式: Hancho `direction import` / `task.import` 互換（`## <番号> <タイトル>` + `Depends on:`）

## 200-1 パス正規化とセキュリティ境界の強化

- **目的**: シンボリックリンク / ジャンクション経由の境界脱出と GUI/PTY 経路の未検証パスアクセスを塞ぐ。
- **作業**:
  - `src/core/tools/builtin_tools.cpp` (`resolve_workspace_path`, `path_in_any`, `is_path_allowed`) で `lexically_normal()` ではなく `platform::canonicalize_for_security()` を用いてワークスペース境界・`denied_dirs`・`allowed_*_dirs` を判定する。
  - `src/gui/main_windows.cpp` の `gui.claude_md.read` で `path_is_in_private_dir()` とワークスペース境界チェックを行う。
  - `src/gui/main_windows.cpp` の `gui.dir.list` 列挙結果から `path_is_in_private_dir()` に該当するエントリを除外する。
  - `src/core/rpc/rpc_dispatcher.cpp` の `pty_spawn` で `cwd` が `path_is_in_private_dir()` の場合は拒否する。
- **完了条件**: シンボリックリンク/ジャンクション、非許可フォルダ、`private_dir` へのアクセスがすべて拒否され、リグレッションテストで検証されている。

## 200-2 Role 分担（Supervisor Exec 境界）の強化

- **Depends on**: `200-1`
- **目的**: `supervisor` ハーネスで `permissions.exec: "none"` が指定されている場合、ツール定義だけでなく `PolicyEngine` 側でも `exec` を明示拒否する。
- **作業**:
  - `src/core/supervisor/supervisor_loop.cpp` のコンストラクタで `options_.harness->permissions.exec == harness::ExecPermission::None` のときに `policy_.set("exec", PolicyDecision::Deny, ...)` を設定する。
- **完了条件**: `supervisor` ハーネス適用時の `PolicyEngine` が `exec` を `deny` することをテストで確認する。

## 200-3 原子書き込みによるデータ永続化の信頼性向上

- **Depends on**: `200-1`
- **目的**: セッション履歴や設定・GUI 状態の保存時に書き込み途中クラッシュによるファイル破損・消失を防ぐ。
- **作業**:
  - `src/platform/platform.h` / `src/platform/private_paths.cpp` に `write_file_atomic()` ヘルパーを追加し、`KeyStore` (`src/core/secrets/key_store.cpp`) と同等の `.tmp` 書き出し＋原子リネーム（Windows: `MoveFileExW`, POSIX: `rename`）を共通化する。
  - `Session::save()` (`src/core/session/session.cpp`)、`gui.config.save` / `gui.state.save` (`src/gui/main_windows.cpp`) を `write_file_atomic()` に置き換える。
- **完了条件**: `Session::save()` と GUI 設定/状態保存が原子書き込みで行われ、既存テストがすべて通過する。

## 200-4 GUI / UI スレッドのフリーズ完全解消（非同期化）

- **Depends on**: `200-1, 200-3`
- **目的**: UI スレッド上の同期データロード・ネットワーク待機・終了時ブロッキングをすべて排除する。
- **作業**:
  - `src/gui/main_windows.cpp` の `handle_gui_message` から、モーダルダイアログ（`gui.folder.pick`, `gui.file.pick`, `gui.workspace.open`）以外の全データロード・保存・HTTP 通信（`gui.dir.list`, `gui.models.list`, `gui.claude_md.read`, `gui.config.get`, `gui.config.save`, `gui.state.get`, `gui.state.save`, `gui.context.prune`, `gui.session.label`）を `NativeBridge` ワーカースレッドでの非同期処理へ移行する。
  - `src/core/rpc/rpc_dispatcher.h` の `request_stop()` で `approval_cv_.notify_all()` を呼び、`NativeBridge::stop()` (`src/gui/native_bridge.cpp`) で `dispatcher_.request_stop()` と `agent_service()->cancel()` を呼んで終了時の `worker.join()` フリーズを解消する。
- **完了条件**: UI スレッドでファイル I/O・ディレクトリ走査・HTTP 通信・長時間 `join()` 待機が発生せず、ビルドとテストが通過する。

## 200-5 セキュリティ・Role 分担・永続化・フリーズ解消のテスト検証

- **Depends on**: `200-2, 200-3, 200-4`
- **目的**: 反映した修正事項をユニットテストおよびリグレッションテストで自動検証する。
- **作業**:
  - `tests/regression/probe_main.cpp` と `tests/regression/cases/security_and_roles_probe.json` に、シンボリックリンク/ジャンクション境界や `SupervisorLoop` `exec: none` ポリシーの検証を追加する。
  - `kantoku.exe`（GUI）、`kantoku-cli.exe`、`kantoku_regress_probe.exe` をビルドし、リグレッションおよび関連 CTest を実行して全件パスを確認する。
- **完了条件**: ビルドエラーがなく、リグレッションテストおよび関連 CTest が 100% パスする。
