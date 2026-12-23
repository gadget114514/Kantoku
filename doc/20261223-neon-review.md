# Kantoku UI レビュー & 実装タスクカード（2026-12-23）

本ドキュメントは、`HEAD`（`c2f26a1`：`feat: add chat background bar and isolated background sessions in resources pane`）時点のコードベースを対象に、以下の 3 観点で実施した UI / フロントエンド・RPC 連携のレビュー結果と、そのまま実装に着手できる粒度のタスクカードをまとめたものです。

- **観点 1**: 最近のバックグラウンドまわりの取り扱いの UI（チャット下部バックグラウンドバー、Resources ペインの `BACKGROUND SESSIONS`、完了通知・プレビュー・停止導線）
- **観点 2**: セッション分岐の UI（インプレース分岐 `Branch here` / `session.branch`、セッション複製 `Fork` / `session.fork`、ブランチ可視化・切替）
- **観点 3**: 子セッションの UI（子セッション作成、親子ツリー・Graph 表示、親子間ナビゲーション、親アーカイブ時の子孫扱い、トピックシフト・出力連携）

> ベースライン確認（2026-12-23 時点）: `node --test tests/test_web_gui.mjs` は **38 / 38 パス**。

---

## 1. レビュー結果サマリ

| 重要度 | 領域 | 概要 | 対応カード |
| :--- | :--- | :--- | :--- |
| **Critical** | セッション分岐 | `SessionHeader` が `activeLeaf` を永続化しておらず `Session::load()` で末尾へ巻き戻る上、`SessionManager::branch()` が古いメモリコピーを保存して最新メッセージを破壊する | `300-4` |
| **Critical** | セッション分岐 | メッセージ単位の `Fork` で渡した `entryId` を `SessionManager::fork()` が完全無視し、かつ古いメモリコピーからフォークされる（worktree `cwd` も未リセット） | `300-4` |
| **High** | バックグラウンド | バックグラウンド完了結果（`session_input`）がチャットタイムライン上で2重折りたたみ（`⚡` → `📥`）の奥に埋没して見えない | `300-3` |
| **High** | バックグラウンド | 別セッションで動いている `backgroundRuns` がチャットバー・Resources・左ツリーのどこにも表示されず、停止・監視できなくなる | `300-2` |
| **High** | バックグラウンド | `renderBackgroundBar()` が 1 トークン毎に DOM を全破棄・再構築するため、プレビューの選択解除・スクロール先頭戻し・`Stop` ボタン連打解放が起きる | `300-1` |
| **High** | バックグラウンド | バックグラウンド化時にフォローアップキューが未整理のまま乖離し、遅延通知や危険コマンド承認（`background_safe = false`）でハング／欠落が起きる | `300-2` |
| **High** | セッション分岐 | `session.read` が全ブランチをフラット返却し、現在ブランチ表示・ブランチ切替 UI（`/tree` 等）・分岐点インジケータが存在しない | `300-4`, `300-5` |
| **High** | 子セッション | メニューの `New child session` がダイアログ無しで `"Child session"` を即生成し、親の provider/model/harness/folders を引き継がない（`header().parentSessionId` も未保存） | `300-7` |
| **High** | 子セッション | チャット画面に親子パンくず・親へ戻る・子セッション一覧スイッチャーがなく、左ペイン頼みで現在位置を見失う | `300-8` |
| **High** | 子セッション | 親セッションのアーカイブ時に子孫が一括アーカイブされる警告も「子を昇格させて残す」選択もなく、アクティブセッションの退避も行われない | `300-9` |
| **High** | 子セッション | `graph-view.js` が永続ステータス `"active"` を常に `"running"` と描画し左ツリーと矛盾。また左ツリー D&D で循環ドロップが事前抑止されない | `300-10` |
| **Medium** | セッション分岐 | 左メニューに無意味な `Branch at active leaf` が並び、分岐系トースト/モーダルが英語ハードコード。`Fork` 時に設定・名前・worktree を選べない | `300-5`, `300-6` |
| **Medium** | 子セッション | 子セッションからの `in.children` 報告が2重折りたたみに埋没し、Topic Shift 提案カードは未翻訳かつ承認実行中の `sendingSessions` 対象が親のままズレる | `300-3`, `300-10` |

---

## 2. 観点別詳細レビュー

### 2.1 最近のバックグラウンドまわりの取り扱いの UI (`c2f26a1` 周辺)

#### 優れている点 (Strengths)
- **フォアグラウンド即時解放**: `agent.background` 実行時にセッションのフォアグラウンドスロットを即座に空け、作業セッションを継続操作可能にした設計（[`src/core/rpc/rpc_agent.cpp#L1035-L1088`](file:///D:/wsgit/kantoku/src/core/rpc/rpc_agent.cpp#L1035-L1088)）は実用的。
- **独立したバックグラウンド停止 API**: `agent.cancel({ backgroundId })` → `SessionAgentService::cancel_background()`（[`rpc_agent.cpp#L1393-L1417`](file:///D:/wsgit/kantoku/src/core/rpc/rpc_agent.cpp#L1393-L1417)）がフォアグラウンド実行とは独立して停止できる。
- **i18n の 3 言語整備**: `en.js` / `ja.js` / `es.js` に新規キーが揃えて追加されている。

#### 課題・改善提案 (Findings)

| 重要度 | 対象箇所 | 内容とリスク | 推奨対応 |
| :--- | :--- | :--- | :--- |
| **High** | [`web/js/chat.js#L457-L485, L1364-L1386`](file:///D:/wsgit/kantoku/web/js/chat.js#L457-L485)<br>[`web/js/chat-model.js#L211-L220`](file:///D:/wsgit/kantoku/web/js/chat-model.js#L211-L220)<br>[`src/core/rpc/rpc_agent.cpp#L1142-L1168`](file:///D:/wsgit/kantoku/src/core/rpc/rpc_agent.cpp#L1142-L1168) | **バックグラウンド完了結果がチャット上で2重折りたたみに埋没する**: `append_background_notification()` は結果を `session_input`（`port: "background"`）で追記するが、`chat.js` の `isNonConversationEntry()` が `kind === "input"` を非会話扱いするため折りたたみ済み `virtualParent`（`⚡`）に収容され、さらに `renderInput()` が `open: false` の `📥` fold で包む。結果、完了トーストは出るのにタイムライン上で本文が見当たらず2回クリックしないと読めない。また開始通知 `chat.appendNoticeEvent`（[`web/app.js#L3242-L3250`](file:///D:/wsgit/kantoku/web/app.js#L3242-L3250)）は DOM 限定のためセッション切替で消える。 | `chat-model.js` で `port === "background"` の `session_input` を専用モデル（`backgroundId`, `status`, `error` 付き）として解釈し、`chat.js` では `virtualParent` に入れず会話タイムライン直下に展開済みの専用カードとして描画する（`300-3`）。 |
| **High** | [`web/app.js#L2948-L3025, L3084-L3090`](file:///D:/wsgit/kantoku/web/app.js#L2948-L3025)<br>[`web/js/resources.js#L168-L291`](file:///D:/wsgit/kantoku/web/js/resources.js#L168-L291) | **別セッションの `backgroundRuns` が全 UI から消失する**: `renderBackgroundBar()` は `item.sessionId === activeSessionId` のみ表示する一方、Resources ペインの `BACKGROUND SESSIONS` は `agentStatus.activeRuns`（別セッションのフォアグラウンド実行）のみを表示し `agentStatus.backgroundRuns` を一切描画しない。左ツリーの `activeRunningSessionIds()` も `activeRuns` しか見ないため、バックグラウンド実行中のセッションから別セッションへ移ると、タスクが動いていること自体が UI のどこからも見えなくなり停止もできない。 | Resources の `BACKGROUND SESSIONS` に `backgroundRuns`（分離バックグラウンドタスク）も明示表示し、`Open` / `Stop` を提供。左セッションツリーにも `backgroundCount` に応じたインジケータ（例: `⤵1`）を表示する（`300-2`）。 |
| **High** | [`web/app.js#L2859-L3025`](file:///D:/wsgit/kantoku/web/app.js#L2859-L3025) | **トークン毎の全 DOM 再構築によるプレビュー破綻と `Stop` ボタン状態リセット**: `updateBackgroundRunFromEvent()` が `agent.text_delta` 受信のたびに `renderBackgroundBar()` を同期実行し `bar.replaceChildren(...nodes)` で全 DOM を破棄するため、① ライブプレビューのテキスト選択が毎トークン解除される、② スクロール位置が常に先頭へ戻る、③ `Stop` 押下直後に `disabled = true` が吹き飛び連打可能になる、④ `<think>` タグが `streamDisplayText()` を通らず生表示され、`summarizeToolInput()` も `run.progress` も未反映。 | `web/js/background-bar.js` に切り出し、`backgroundId` 単位の DOM 差分更新＋`requestAnimationFrame` スロットリング、末尾自動追従（ユーザーが上へスクロールしたら追従停止）、`cancellingBackgroundIds` 状態保持、`streamDisplayText` / `summarizeToolInput` / `progress` 反映を実装する（`300-1`）。 |
| **High** | [`web/app.js#L3197-L3259, L10328-L10359`](file:///D:/wsgit/kantoku/web/app.js#L3197-L3259)<br>[`src/core/rpc/rpc_agent.cpp#L780-L790, L971-L985, L1090-L1107`](file:///D:/wsgit/kantoku/src/core/rpc/rpc_agent.cpp#L971-L985)<br>[`src/gui/native_bridge.cpp#L53-L73`](file:///D:/wsgit/kantoku/src/gui/native_bridge.cpp#L53-L73) | **キュー・遅延通知・危険コマンド承認・終了時のライフサイクル不整合**: ① `backgroundActiveRun()` が `followUpQueues` を整理せず、`AgentLoop` 側もキューを保持したまま裏で消化してしまう。② 同じセッションでフォアグラウンドラン中にバックグラウンドが完了すると `deliver_background_result` が `defer = true` でファイル追記を保留するが、`agent.background_done` イベントは先に飛ぶため UI がリロードしても結果が存在しない。③ `CommandSuggestion` が `background_safe = false` のため裏で危険コマンド承認が出ると UI にカードが届かずタイムアウトまで無言で停止する。④ `NativeBridge::stop()` は `activeRuns` しかキャンセルしていない。 | バックグラウンド化時に `AgentLoop` と UI の未消化フォローアップをキャンセル統一。遅延通知時はイベントに `deferred: true` を含めフォアグラウンド完了時に再読込・通知。バックグラウンド実行中の危険コマンド承認は自動拒否または承認イベントを `background_safe = true` にしてバー上に承認バッジを出す。`NativeBridge::stop()` で `backgroundRuns` もキャンセルする（`300-2`）。 |
| **Medium** | [`web/js/resources.js#L140-L166, L244-L253`](file:///D:/wsgit/kantoku/web/js/resources.js#L140-L166) | **Resources ペインの頻繁な全再描画で `<details>` 開閉状態と `Stop` 無効化が失われる**: `ResourcesView.render()` が `this.container.replaceChildren()` で全セクションを作り直すため、エージェント実行中は 120ms ごとにユーザーが手動で開閉したセクション（`LOGS`, `BACKGROUND SESSIONS` 等）がリセットされ、`Stop` ボタンの `disabled = true` も即座にリセットされる。 | セクション単位の開閉状態を `ResourcesView` 内部の `Map` で記憶して再描画時に復元し、`cancellingSessionIds` / `cancellingBackgroundIds` を状態として渡す（`300-2`）。 |

---

### 2.2 セッション分岐の UI (`session.branch` / `session.fork` / ブランチ切替)

#### 優れている点 (Strengths)
- **コアのツリー構造データモデル**: [`src/core/session/session.cpp#L510-L590`](file:///D:/wsgit/kantoku/src/core/session/session.cpp#L510-L590) はすでに `parentId` ベースの DAG/ツリー（`path_to`, `children`, `leaves`, `is_ancestor`, `build_context(leaf)`, `aggregate_branch_usage(leaf)`, `fork_branch(leaf)`）を備えており、非破壊分岐の土台は完成している。
- **メッセージ単位のアクション配置**: [`web/js/chat.js#L1189-L1225`](file:///D:/wsgit/kantoku/web/js/chat.js#L1189-L1225) で各メッセージヘッダーに `Branch here` / `Fork` / `Label` / `Prune` の導線が用意されている。

#### 課題・改善提案 (Findings)

| 重要度 | 対象箇所 | 内容とリスク | 推奨対応 |
| :--- | :--- | :--- | :--- |
| **Critical** | [`src/core/session/session.h#L56-L70`](file:///D:/wsgit/kantoku/src/core/session/session.h#L56-L70)<br>[`src/core/session/session.cpp#L204-L220, L449-L460`](file:///D:/wsgit/kantoku/src/core/session/session.cpp#L449-L460)<br>[`src/core/supervisor/session_manager.cpp#L967-L994`](file:///D:/wsgit/kantoku/src/core/supervisor/session_manager.cpp#L967-L994) | **`Branch here` (`session.branch`) が永続化されず機能不全＋最新メッセージ消失バグ**: ① `SessionHeader` に `activeLeaf` が保存されず、`Session::load()` が毎回 `entries_.back().id()` へ強制リセットするため、`session.branch` 直後の `session.get` / `session.read` / 次の `agent.prompt` で分岐が元に戻る。② `SessionManager::branch()` が `reload_session_from_disk()` を呼ばずに古いインメモリ `sessions_.at(target_id)` を検索・`save()` するため、直近ターンのメッセージを指定すると `entry_not_found` で失敗し、古いメッセージを指定すると **エージェントがディスクへ書いた最新ターンを丸ごと上書き消去** する。 | `SessionHeader` に `activeLeaf` を永続化し、`Session::load()` で有効 ID なら復元する。`SessionManager::branch()` は必ず `reload_session_from_disk()` を先に実行し、実行中ランがある場合は `Conflict` で拒否する（`300-4`）。 |
| **Critical** | [`src/core/supervisor/session_manager.cpp#L890-L945`](file:///D:/wsgit/kantoku/src/core/supervisor/session_manager.cpp#L890-L945)<br>[`src/core/session/session.cpp#L1030-L1060`](file:///D:/wsgit/kantoku/src/core/session/session.cpp#L1030-L1060)<br>[`web/app.js#L8626-L8638`](file:///D:/wsgit/kantoku/web/app.js#L8626-L8638) | **メッセージ単位の `Fork` が `entryId` を完全無視 & 古いコピーから複製・worktree `cwd` 破損**: UI は `session.fork({ sessionId, entryId })` を送っているが、`SessionManager::fork()` は `request.entry_id` を使わず常に `active_leaf()` からフォークしている。また `reload_session_from_disk()` を呼ばないため最新会話が抜けたまま複製される。さらに `fork_branch()` は `worktree.reset()` するのに `header_.cwd` を worktree パスのまま残すため、元セッションの worktree 閉鎖後にフォーク側が壊れた `cwd` を指す。 | `SessionManager::fork()` で `reload_session_from_disk()` 後に `request.entry_id` を検証して `fork_branch(target_leaf)` へ渡す。元が worktree だった場合は `header_.cwd` を `repo_root`（未設定なら `options_.workspace`）へ戻し、`header_.title` と `graph_node.purpose` を統一する（`300-4`）。 |
| **High** | [`src/core/rpc/rpc_dispatcher.cpp#L1773-L1827`](file:///D:/wsgit/kantoku/src/core/rpc/rpc_dispatcher.cpp#L1773-L1827)<br>[`web/js/chat.js`](file:///D:/wsgit/kantoku/web/js/chat.js)<br>[`web/app.js#L9288-L9305`](file:///D:/wsgit/kantoku/web/app.js#L9288-L9305) | **アクティブブランチの表示・切替 UI と `session.read` のブランチ分離が完全に欠如**: `session_read()` が全エントリをフラットに返しており、別ブランチのメッセージが現在ブランチと混ざる。一方 UI には「現在どのリーフにいるか」「他に何本ブランチがあるか」「別ブランチへ戻る」手段が一切ない（TUI にある `/tree` も Web GUI に未実装）。 | `session.read` に `branchOnly`（既定 `true`）とブランチ構造メタ（`leaves`, `branchPoints`）を追加し、チャットヘッダー直下にブランチバー＆ブランチスイッチャーモーダル（`/tree`）、メッセージ上にインライン分岐切替チップ（`⑂ 1/2`）を実装する（`300-4`, `300-5`）。 |
| **Medium** | [`web/app.js#L4269-L4285, L8613-L8678`](file:///D:/wsgit/kantoku/web/app.js#L4269-L4285)<br>[`web/js/chat.js#L1189-L1206`](file:///D:/wsgit/kantoku/web/js/chat.js#L1189-L1206) | **無意味なメニュー項目・i18n 漏れ・`Fork` の設定非継承**: ① 左セッションメニューの `Branch at active leaf` は現在地への自己分岐（No-op）でユーザーを混乱させる。② `branchSession` / `forkSession` / `labelEntry` / `pruneEntry` の文言が英語ハードコード。③ `Fork` はタイトル確認や worktree 選択もできず、元セッションの `sessionPrefs`（provider / model / harness / folders）も新セッションへ引き継がれない。 | `Branch at active leaf` を「ブランチ一覧・切替…（`/tree`）」へ置換し、分岐系 UI 文言を全面 i18n 化。`Fork` に軽量確認モーダルと `sessionPrefs` 継承を追加する（`300-5`, `300-6`）。 |

---

### 2.3 子セッションの UI (`New child session`, Tree, Graph, Navigation, Lifecycle)

#### 優れている点 (Strengths)
- **集約ステータス計算の純粋関数化**: [`web/js/session-tree.js`](file:///D:/wsgit/kantoku/web/js/session-tree.js) が `subtreeAttention` / `subtreeApproval` / `subtreeRunning` / `subtreeUnread` を純粋関数で算出してテスト可能に保っている。
- **Graph ビューのルーティングと操作性**: [`web/js/graph-view.js`](file:///D:/wsgit/kantoku/web/js/graph-view.js) は A* 障害物回避ルーティング、ポート接続ピッカー、循環検出 `isDescendantSession`、`session.layout` 永続化まで整っている。

#### 課題・改善提案 (Findings)

| 重要度 | 対象箇所 | 内容とリスク | 推奨対応 |
| :--- | :--- | :--- | :--- |
| **High** | [`web/app.js#L4251-L4258, L4750-L4820, L4881-L5055`](file:///D:/wsgit/kantoku/web/app.js#L4251-L4258)<br>[`src/core/supervisor/session_manager.cpp#L747-L760`](file:///D:/wsgit/kantoku/src/core/supervisor/session_manager.cpp#L747-L760) | **子セッション作成が設定不可＆親設定を破棄し、`header().parentSessionId` も未保存**: ① 左メニューの `New child session` が `openNewSessionDialog` を呼ばず `"Child session"` で即作成する（`openNewSessionDialog({ parentSessionId })` は実装済みだが呼び出し元ゼロで死蔵）。② `createSession()` が `provider: provider || "opencode"` を既定にするため、親の provider / model / harness / folders を引き継がない。③ `SessionManager::create()` が `created.header().parentSessionId` を書き込まないため、ファイル単体ロード時に親子関係が失われる。 | `SessionManager::create()` で `header().parentSessionId` を必ず設定する。`New child session` から親情報プリフィル済みの `openNewSessionDialog({ parentSessionId })` を開き、タイトル・初期指示・worktree・provider/model/harness を指定可能にする（`300-7`）。 |
| **High** | [`web/index.html#L195-L212`](file:///D:/wsgit/kantoku/web/index.html#L195-L212)<br>[`web/app.js#L2044-L2145`](file:///D:/wsgit/kantoku/web/app.js#L2044-L2145) | **チャット画面に親子関係の表示・ナビゲーションが一切ない**: 子セッションを開いてもヘッダーに親の名前も戻るリンクもなく、親セッションを開いても配下に何個の子セッションがあるか・どれが実行中かが見えない。左ペインを閉じたり `Files` タブを見ている間は階層構造が完全に不可視になる。 | チャットヘッダー直下に親子コンテキストバー（祖先パンくず＋親へ戻るボタン＋子セッション数バッジ＆クイック切替ポップオーバー）を新設する（`300-8`）。 |
| **High** | [`web/app.js#L4312-L4336, L4694-L4701`](file:///D:/wsgit/kantoku/web/app.js#L4312-L4336)<br>[`src/core/supervisor/session_manager.cpp#L1180-L1240`](file:///D:/wsgit/kantoku/src/core/supervisor/session_manager.cpp#L1180-L1240) | **親アーカイブ時の子孫道連れに警告・救済 UI がなく、アクティブセッションも退避しない**: バックエンドは `parentSessionId` 指定による子セッション昇格（`reparent`）に対応済みだが、UI は常に `approved: true` のみ送り子孫ごと消してしまう上、確認モーダルに子孫件数すら表示しない。また開いているセッション（またはその親）をアーカイブしてもチャット画面が残留する。 | アーカイブ確認モーダルに子孫件数・実行中子の警告と「子もまとめてアーカイブ / 子を昇格させて残す」ラジオ選択を追加。現在アクティブなセッションがアーカイブ対象（または子孫）なら親または次のセッションへ自動遷移する（`300-9`）。 |
| **High** | [`web/js/graph-view.js#L50-L58, L1043-L1060`](file:///D:/wsgit/kantoku/web/js/graph-view.js#L50-L58)<br>[`web/js/sessions.js#L276-L345, L406-L438`](file:///D:/wsgit/kantoku/web/js/sessions.js#L276-L345) | **Graph ビューの誤った `"running"` 表示と左ツリー D&D 循環未ガード・階層視認性不足**: ① `graph-view.js` の `statusKind()` が永続ステータス `"active"` をすべて `"running"` 表示しており、左ツリー（`session-tree.js`）と矛盾している。② `sessions.js` の `dragover` が自分の子孫へのドロップ（循環）を弾かずハイライトしてしまう。③ リーフ行に `aria-expanded="true"` が誤付与され、インデント線や折りたたみ親の子件数バッジもない。 | `GraphView.render()` に `runningSessionIds` / `approvalSessionIds` / `backgroundSessionIds` を渡して `session-tree.js` と定義を統一。`sessions.js` に循環ドロップ抑止・ツリーガイド線・子件数＆配下状態チップ・正しい `aria-expanded` を実装する（`300-10`）。 |
| **Medium** | [`web/js/chat.js#L2490-L2560`](file:///D:/wsgit/kantoku/web/js/chat.js#L2490-L2560)<br>[`web/app.js#L10122-L10166`](file:///D:/wsgit/kantoku/web/app.js#L10122-L10166) | **子セッション出力カード埋没 & トピックシフト承認時の状態ズレ・未翻訳**: ① 子セッションから親へ自動配信される `in.children` の `session_input` が 2 重折りたたみに埋もれ、元の子セッションへ飛ぶリンクもない。② Topic Shift 提案カードが英語ハードコードで「子セッションとして作成」の明示がなく、承認して子セッションを走らせる間 `sendingSessions` に親 ID を入れているためステータスとストリーム先がズレる。 | `in.children` / `parent_summary` をチャット上の専用カード＋元セッション遷移リンクで表示（`300-3`）。Topic Shift カードを i18n 化し、承認時の実行状態管理を整理する（`300-10`）。 |

---

## 3. 実装タスクカード（Hancho 互換形式）

- 形式: Hancho `direction import` / `task.import` 互換（`## <番号> <タイトル>` + `- **Depends on**: ...`）
- 依存関係:

```mermaid
flowchart LR
  T1["300-1 BGバー差分更新"] --> T2["300-2 BG横断可視化とキュー整合"]
  T2 --> T3["300-3 BG結果・子出力カード化"]
  T4["300-4 activeLeaf永続化とfork/branch修正"] --> T5["300-5 ブランチ可視化と切替UI"]
  T4 --> T6["300-6 Forkダイアログと設定継承"]
  T7["300-7 子作成ダイアログ統合と親継承"] --> T8["300-8 親子パンくず・子スイッチャー"]
  T7 --> T9["300-9 親アーカイブ子孫選択と退避"]
  T3 --> T10["300-10 ツリー・Graph・TopicShift整合"]
  T7 --> T10
```

---

## 300-1 バックグラウンドバーの差分更新・ライブプレビュー改善・停止状態保持

- **目的**: チャット下部のバックグラウンドバー（`#chat-background-bar`）で起きている毎トークン全 DOM 再構築を解消し、ライブ出力プレビューのスクロール維持・テキスト選択維持・`<think>` 除去・ツール要約・進捗表示・停止中状態保持を実現する。
- **対象ファイル**:
  - 新規: `web/js/background-bar.js`
  - 変更: `web/app.js`（`L290-L295`, `L2859-L3025`, `L10328-L10359`）
  - 変更: `web/styles.css`（`.chat-background-bar`, `.bg-bar-*` 周辺 `L1357-L1440`）
  - 変更: `web/locales/en.js`, `web/locales/ja.js`, `web/locales/es.js`
  - 変更: `tests/test_web_gui.mjs`
- **実装手順**:
  1. `web/js/background-bar.js` に純粋ヘルパとコントローラ `BackgroundBarView` を切り出す:
     - `describeBackgroundRun(run)`:
       - `run.progress` に `intent` または `in_progress` ステップがある場合は `resources.js` と同等の進捗テキストを生成する（共通ヘルパ化または同形式）。
       - `phase === "tool"` のときは `chat-model.js` の `summarizeToolInput(run.lastArguments, run.lastTool)` を使って生の JSON 文字列ではなく要約を表示する。
       - `phase === "streaming"` のときは `streamDisplayText(run.partialText)` で `<think>...</think>` を除去する。
     - `formatBackgroundPreview(run)`:
       - `streamDisplayText(run.partialText).trim()` を優先表示し、空のときは `lastTool` 要約または `chat.background.preview.empty` を返す。
     - `BackgroundBarView` クラス:
       - `this.items = new Map()`（`backgroundId -> { root, statusEl, previewBtn, stopBtn, previewEl }`）で DOM ノードを再利用し、`replaceChildren()` による全破棄を行わない。
       - 更新は `scheduleRender()` で `requestAnimationFrame` に合流（1 フレーム最大 1 回）。
       - 既存ノード更新時は `statusEl.textContent` と `previewEl.textContent` のみ差し替える。`previewEl` 更新前に `const stick = previewEl.scrollHeight - previewEl.scrollTop - previewEl.clientHeight < 24;` を判定し、`stick` が `true` のときのみ末尾へ自動スクロールする（ユーザーが上へスクロールして読んでいる最中は位置を動かさない）。
       - `cancellingIds`（`Set<string>`）を受け取り、`cancellingIds.has(bgId)` の間は `stopBtn.disabled = true` かつラベルを `chat.background.stopping`（`Stopping…` / `停止中…`）に維持する。
  2. `web/app.js` の状態と配線更新:
     - `const cancellingBackgroundIds = new Set();` を追加。
     - `Stop` クリック時に `cancellingBackgroundIds.add(bgId)` をセットして `agent.cancel({ backgroundId: bgId })` を呼び、失敗時のみ `delete(bgId)`。完了イベント `agent.background_done` と `removeBackgroundRun()` で `cancellingBackgroundIds.delete(bgId)` する。
     - `renderBackgroundBar()` を `backgroundBarView.render(...)` 呼び出しに差し替える。
  3. 3 ロケール（`en.js` / `ja.js` / `es.js`）に `chat.background.stopping` を追加する。
- **テスト・検証**:
  - `tests/test_web_gui.mjs` にテストを追加:
    - `describeBackgroundRun` が `bash` の JSON 引数を要約すること、`progress` を優先表示すること、`formatBackgroundPreview` が `<think>` ブロックを除去すること。
    - DOM モックまたは状態検証で `cancellingIds` に含まれる `backgroundId` が再更新後も `disabled` を維持すること。
  - `node --test tests/test_web_gui.mjs` が全件パスすること。
- **完了条件**: トークン連続到着中でもプレビュー内のテキスト選択とスクロール位置が維持され、`<think>` が漏れず、`Stop` ボタン押下後に連打不能な「停止中…」表示が維持される。

---

## 300-2 バックグラウンドタスクの横断可視化（Resources / 左ツリー）とキュー・ライフサイクル整合

- **Depends on**: `300-1`
- **目的**: 別セッションで稼働中の `backgroundRuns` を Resources ペイン・左ツリーから監視／移動／停止できるようにし、バックグラウンド化時のフォローアップキュー・遅延完了通知・危険コマンド承認・アプリ終了時キャンセルの不整合を解消する。
- **対象ファイル**:
  - 変更: `src/core/agent/agent_loop.cpp`（`apply_background_detach_if_requested`, `L283-L310`）
  - 変更: `src/core/rpc/rpc_agent.cpp`（`CommandSuggestion` イベント `L780-L790`, バックグラウンド完了 `L971-L995`, `background()` `L1035-L1088`, `deliver_background_result` `L1090-L1107`）
  - 変更: `src/gui/native_bridge.cpp`（`stop()`, `L44-L82`）
  - 変更: `web/js/resources.js`（`ResourcesView`, `L125-L295`）
  - 変更: `web/js/session-tree.js`（`buildSessionTree`, `L95-L170`）
  - 変更: `web/js/sessions.js`（`appendSessionNode`, `L270-L355`）
  - 変更: `web/app.js`（`backgroundActiveRun`, `handleAgentEvent`, `rebuildSessionTree`, `renderResources`, `resourcesView` 配線）
  - 変更: `web/styles.css`, `web/locales/{en,ja,es}.js`
  - 変更: `tests/test_web_gui.mjs`, `tests/test_rpc.cpp`
- **実装手順**:
  1. **バックエンドのライフサイクル整合**:
     - `src/core/agent/agent_loop.cpp`: `apply_background_detach_if_requested()` 実行時に `queue_mutex_` 下で `steering_.clear(); followups_.clear();` を呼び、バックグラウンド分離されたランが元のフォアグラウンド用キューを勝手に消化しないようにする。
     - `src/core/rpc/rpc_agent.cpp`:
       - `deliver_background_result()` が `bool`（遅延されたかどうか `deferred`）を返すようにし、`agent.background_done` イベントに `"deferred": deferred` を付与する。またフォアグラウンド完了時の `drain_pending_background_notifications_locked()` で保留通知を書き出した後、`sink` があれば `agent.background_delivered`（`sessionId`, `backgroundIds`）を通知する。
       - `AgentLoop` 実行中に `control->backgrounded.load()` が `true` の状態で危険コマンド承認（`CommandSuggestion` with `requires_approval == true`）が発生した場合、`background_safe = true` にしてイベントへ `backgroundId` を付与し（UI が承認カードを表示または該当セッションへ誘導可能にする）、あるいは `AgentLoop` 側でバックグラウンド時は承認待ちタイムアウトを待たずに安全側拒否＋通知できるようにする（※推奨は `background_safe = true` で通知し、UI がバックグラウンドバーに「承認待ち」バッジ＋クリックで承認カード表示を行う方式）。
     - `src/gui/native_bridge.cpp`: `NativeBridge::stop()` で `status["activeRuns"]` に加えて `status["backgroundRuns"]` もループし、`agent->cancel_background(bg_id, &cancel_error)` を呼ぶ。
  2. **Resources ペインの統合表示と `<details>` 状態保持**:
     - `web/js/resources.js`:
       - コンストラクタに `onCancelBackground = null` を追加。
       - `this.sectionOpenState = new Map()` を持ち、各 `<details>` の `toggle` イベントでユーザーの手動開閉状態を記憶し、再描画時にデフォルト開閉より優先して復元する。
       - `renderBackgroundSessions()` で ① `agentStatus.activeRuns`（別セッションで実行中のフォアグラウンドラン）と ② `agentStatus.backgroundRuns`（全セッションの分離バックグラウンドタスク、アクティブセッション含む）の両方を表示する。② の行には `bgId` チップ・親セッション名・フェーズ/進捗詳細・`Open`（別セッション時）・`Stop`（`onCancelBackground(bgId)`、`cancellingBackgroundIds` 反映）を配置する。
       - セクション件数バッジは両方の合計とし、セクション見出し・空文言も実態に合わせる。
  3. **左ツリーへのバックグラウンド実行バッジ追加**:
     - `web/js/session-tree.js`: `buildSessionTree()` の引数に `backgroundRunCounts = null`（`Map<sessionId, number>` または配列）を追加し、各ノードに `backgroundCount` と `subtreeBackgroundCount` を算出する。
     - `web/js/sessions.js`: `session.backgroundCount > 0`（または折りたたみ時に `session.subtreeBackgroundCount > 0`）の場合、セッション行に `bg-count-chip`（例: `⤵1`、ツールチップにバックグラウンド実行件数）を表示する。
  4. **`web/app.js` 側の配線**:
     - `backgroundActiveRun()` 成功時に `cancelAllFollowUps(followUpQueues, sessionId)` を呼んで `renderComposerQueue()` を更新し、UI とバックエンドのキュー状態を一致させる。
     - `handleAgentEvent()` で `agent.background_done` の `params.deferred === true` のときは「現在の処理が完了次第、結果がセッションに追記されます」旨のトーストを出し、`agent.background_delivered` 受信時に `activeSessionId === sessionId` なら `reloadActiveSessionEntries(sessionId)` を呼ぶ。
     - `resourcesView` に `onCancelBackground` と `cancellingSessionIds` / `cancellingBackgroundIds` を渡す。
- **テスト・検証**:
  - `tests/test_web_gui.mjs`: `buildSessionTree` の `backgroundCount` / `subtreeBackgroundCount` 集計テスト、および `ResourcesView` が `backgroundRuns` と `activeRuns` の両方を描画するテストを追加。
  - `tests/test_rpc.cpp`: バックグラウンド分離時に保留フォローアップがクリアされるテスト、および遅延通知時に `deferred: true` と後続配送が行われるテストを追加。
  - `node --test tests/test_web_gui.mjs` および `ctest --test-dir build -C Debug -R kantoku_rpc_tests --output-on-failure` がパスすること。
- **完了条件**: 別セッションへ移動しても左ツリーと Resources ペインの両方から全バックグラウンドタスクの状態確認・移動・停止ができ、キュー乖離や遅延結果欠落が起きない。

---

## 300-3 バックグラウンド完了結果と子セッション出力（`session_input`）のチャットカード化

- **Depends on**: `300-2`
- **目的**: バックグラウンド完了結果（`port === "background"`）および子セッションからの自動報告（`port === "in.children"` / `parent_summary`）が `⚡` → `📥` の 2 重折りたたみに埋没する問題を解消し、タイムライン直下に分かりやすい専用カードとして表示する。
- **対象ファイル**:
  - 変更: `web/js/chat-model.js`（`entryToModel` の `session_input` 分岐 `L211-L220`）
  - 変更: `web/js/chat.js`（`constructor`, `loadSession` の `isNonConversationEntry` `L457-L485`, `appendModel` `L654-L695`, `renderInput` `L1364-L1386`, 新設 `renderBackgroundResultCard` / `renderChildReportCard`）
  - 変更: `web/app.js`（`new ChatView({ ..., onOpenSession: (id) => selectSession(id) })`）
  - 変更: `web/styles.css`（`.card.background-result`, `.card.child-report`）
  - 変更: `web/locales/{en,ja,es}.js`
  - 変更: `tests/test_web_gui.mjs`
- **実装手順**:
  1. `web/js/chat-model.js` の `session_input` マッピング拡張:
     - `entry.port === "background"` のとき:
       - `kind: "background_result"` を返し、`id`, `ts`, `backgroundId: entry.backgroundId || fromSession.replace(/^background:/, "")`, `status: entry.status || "completed"`, `error: entry.error || ""`, `text: entry.text || parsedBodyFromContent` を保持する（`extra` フィールドがない旧ログは `[BACKGROUND TASK COMPLETED]` 本文からフォールバック抽出）。
     - `entry.port === "in.children"` または `entry.port === "children"` または `entry.port === "parent_summary"` のとき:
       - `kind: "session_relay"`（`direction: port === "parent_summary" ? "from_parent" : "from_child"`, `fromSession`, `port`, `version`, `text`, `ts`, `id`）を返す。
     - それ以外の `session_input` は従来どおり `kind: "input"`。
  2. `web/js/chat.js` のレンダリング変更:
     - `ChatView` コンストラクタに `onOpenSession = null` を追加。
     - `loadSession()` の `isNonConversationEntry()` と `appendModel()` で `model.kind === "background_result"` および `model.kind === "session_relay"` を **トップレベル会話ノード** として扱い、`virtualParent`（`⚡`）に吸い込まない。
     - `renderBackgroundResultCard(model)`:
       - ヘッダーにアイコン（成功 `✓` / エラー `!` / キャンセル `■`）、タイトル（`Background task completed` 等）、`bg-N` チップ、ステータスチップ、時刻、本文コピーボタンを配置。
       - 本文は Markdown レンダリングで **デフォルト展開**（非常に長い場合のみ先頭プレビュー＋展開ボタン、または `max-height` 付きスクロール／折りたたみトグル）。エラー時は `.tone-error` スタイルと `model.error` を明示表示。
     - `renderChildReportCard(model)`:
       - ヘッダーに `from <セッション名またはID>` チップ（`onOpenSession` があればクリックで対象セッションへジャンプできるボタン）、ポート・バージョンチップ、時刻を配置。
       - 本文は先頭要約が見え、1 クリックで展開／デフォルト展開（`in.children` の `[CHILD LEFT]` 等短い通知は 1 行表示、報告本体は展開表示）にする。
  3. `web/app.js` で `new ChatView({ ..., onOpenSession: (id) => selectSession(id) })` とセッション名解決コールバック `sessionLabel: (id) => ...` を渡す。
- **テスト・検証**:
  - `tests/test_web_gui.mjs` に `entryToModel` のテストを追加:
    - `port: "background"` の `session_input` が `kind: "background_result"` に変換され `backgroundId` / `status` / `error` / `text` が正しく抽出されること。
    - `port: "in.children"` / `"parent_summary"` が `kind: "session_relay"` に変換されること。
    - 通常の `session_input` は互換維持で `kind: "input"` のままであること。
  - `node --test tests/test_web_gui.mjs` 全件パス。
- **完了条件**: バックグラウンド完了結果と子セッションからの自動報告がチャットタイムライン直下に直接読めるカードとして表示され、子セッション報告カードから元セッションへ 1 クリックで移動できる。

---

## 300-4 セッション `activeLeaf` 永続化と `SessionManager::branch` / `fork` の整合性修正

- **目的**: インプレース分岐（`session.branch`）とメッセージ指定フォーク（`session.fork`）の致命的バグ（`activeLeaf` 非永続化、`SessionManager` 古いメモリコピー保存によるデータ消失、`entryId` 無視、worktree `cwd` 残留）をバックエンドで根本修正し、フロントエンド向けブランチ一覧データを提供する。
- **対象ファイル**:
  - 変更: `src/core/session/session.h`（`SessionHeader` `L56-L70`）
  - 変更: `src/core/session/session.cpp`（`SessionHeader::to_json` / `from_json` `L204-L255`, `Session::load` `L449-L460`, `Session::save` `L469-L484`, `Session::set_active_leaf` `L593-L600`, `Session::append_entry` `L630-L640`, `Session::fork_branch` `L1030-L1060`）
  - 変更: `src/core/supervisor/session_manager.cpp`（`SessionManager::fork` `L890-L965`, `SessionManager::branch` `L967-L994`）
  - 変更: `src/core/rpc/rpc_dispatcher.cpp`（`session_read` `L1773-L1827`, `session_get` `L1715-L1755`, `session_manage` の実行中ランガード `L3068-L3115`, 新設 `session.tree` または `session.branches` RPC）
  - 変更: `tests/test_session.cpp`, `tests/test_supervisor.cpp`, `tests/test_rpc.cpp`
- **実装手順**:
  1. **`SessionHeader` への `activeLeaf` 永続化（後方互換）**:
     - `SessionHeader` に `std::string activeLeaf;` を追加。
     - `SessionHeader::to_json()` で `!activeLeaf.empty()` のとき `"activeLeaf": activeLeaf` を出力。`SessionHeader::from_json()` で `"activeLeaf"` を読み込む。
     - `Session::set_active_leaf(id)` と `Session::append_entry()` で `activeLeaf_` と同時に `header_.activeLeaf = activeLeaf_;` を同期する。
     - `Session::load()` では `entries_` 読込後、`!session.header_.activeLeaf.empty() && session.find(session.header_.activeLeaf) != nullptr` の場合は `session.activeLeaf_ = session.header_.activeLeaf;` を優先し、未設定または無効な場合のみ従来どおり `entries_.back().id()` へフォールバックする。
     - 注意: `append_entry()` がファイル末尾へ追記する際、1 行目ヘッダーの `activeLeaf` が古い別ブランチ ID のままだと次回 `load()` で古いブランチへ戻ってしまうため、**新しいブランチへ追記する初回（`header_.activeLeaf != previous_last_id` 等）または `activeLeaf_` と末尾エントリが一致していない状態から追記する際は `save()` でヘッダーを更新する**（または `active_leaf_change` エントリ種別を追加して append-only で最新 `activeLeaf` を復元する設計の方が追記コスト O(1) でさらに安全。実装前に以下どちらかに確定すること：**推奨は `EntryType::Branch` / `active_leaf` をヘッダー保存＋`load()` 時に「最後に追記されたエントリの ID vs ヘッダー `activeLeaf`」の整合を取るため、`EntryType::ActiveLeaf` または `header_.activeLeaf` 更新を `save()` で確実に反映する方式**。既存テスト互換を保ちつつ最小差分にするなら `SessionHeader::activeLeaf` を追加し、`append_entry()` で「`entries_` の直前末尾と新エントリの `parentId` が異なる（分岐発生）か `header_.activeLeaf` が明示設定されている」場合は `save()` でヘッダーごと原子保存し、通常の一本道追記では `header_.activeLeaf` を空にクリアして `append_to_file()` のまま維持する）。
  2. **`SessionManager::branch()` の修正**:
     - 先頭で必ず `reload_session_from_disk(target_id, &reload_error)` を呼ぶ。
     - `it->second.find(request.entry_id)` を検証し、見つかれば `set_active_leaf(request.entry_id)` して `save()`。
     - レスポンス `data` に `activeLeaf`, `leafCount`, `branchEntries` 件数を含める。
  3. **`SessionManager::fork()` の修正**:
     - 先頭で必ず `reload_session_from_disk(source_id, &reload_error)` を呼ぶ。
     - `const std::string target_leaf = request.entry_id.empty() ? source_session.active_leaf() : request.entry_id;` とし、`!target_leaf.empty() && source_session.find(target_leaf) == nullptr` なら `entry_not_found` を返す。
     - `source_session.fork_branch(target_leaf)` を呼ぶ。
     - `Session::fork_branch()` 内で、元セッションに `header_.worktree.has_value()` がある場合は `fork.header_.cwd = header_.worktree->repo_root;`（空ならクリアして `SessionManager::fork` で `options_.workspace` を補完）にリセットしてから `fork.header_.worktree.reset()` する。
     - `forked.header().title = info.purpose;` を設定してセッションファイルと `graph_node.purpose` のタイトル表記を一致させる。
  4. **実行中セッション保護 & `session.read` のブランチ対応**:
     - `RpcDispatcher::session_manage()` で `action == "branch"` のとき、`agent_ != nullptr` かつ対象セッションにアクティブなフォアグラウンドランがある場合は `ErrorCode::Conflict`（`"cannot switch branch while an agent run is active in this session"`）で拒否する。
     - `RpcDispatcher::session_read()` にオプション `branchOnly`（bool、既定 `false` で既存テスト互換を保ちつつ GUI からは `branchOnly: true` を渡す）を追加。`branchOnly: true` のときは `loaded->path_to(loaded->active_leaf())` 上のエントリのみ返す。
     - さらに `session_read` のレスポンスに以下を追加する（既存フィールドは維持）：
       - `leaves`: `[{ entryId, isActive, parentId, ts, role, preview, label, messageCount }]`
       - `branchPoints`: アクティブパス上で `children(id).size() > 1` となるエントリのマップ `{ [entryId]: { children: [childId, ...], activeChildIndex: number } }`
- **テスト・検証**:
  - `tests/test_session.cpp`: `set_active_leaf` → `save` → `load` で `active_leaf()` が維持されること、そこから `append_message` → `save` → `load` で新ブランチ側が `active_leaf()` になること、worktree 付きセッションの `fork_branch` で `cwd` が `repo_root` へ戻ることを検証。
  - `tests/test_supervisor.cpp` / `tests/test_rpc.cpp`:
    - ディスクへ追記された最新エントリに対して `session.branch` が成功し既存エントリを消さないこと。
    - `session.fork({ sessionId, entryId })` が指定 `entryId` までの履歴のみを複製すること。
    - `session.read({ sessionId, branchOnly: true })` がアクティブブランチのみ＋`leaves`＋`branchPoints` を返すこと。
    - 実行中セッションへの `session.branch` が `Conflict` を返すこと。
  - `cmake --build build --config Debug` と `ctest --test-dir build -C Debug -R "kantoku_session_tests|kantoku_supervisor_tests|kantoku_rpc_tests" --output-on-failure` が全件パスすること。
- **完了条件**: `session.branch` / `session.fork` がリロードやエージェント実行を挟んでもデータ破壊せず期待どおり動作し、UI がブランチ構造を正確に取得できる。

---

## 300-5 セッション内ブランチ可視化・ブランチスイッチャー UI と分岐導線の整理

- **Depends on**: `300-4`
- **目的**: ユーザーが「現在どのブランチにいるか」「他にどんなブランチがあるか」「どのメッセージから分岐したか」を一目で把握し、別ブランチへ自在に行き来できる UI を実装する。また無意味なメニュー項目と i18n 漏れを解消する。
- **対象ファイル**:
  - 新規: `web/js/branch-ui.js`（純粋ヘルパ：ブランチ一覧整形、分岐点ナビゲーション計算）
  - 変更: `web/index.html`（チャットヘッダー直下に `#chat-branch-bar` コンテナ追加）
  - 変更: `web/app.js`（`loadActiveSession` / `reloadActiveSessionEntries` で `branchOnly: true` 送信・`state.activeBranchInfo` 保持、`renderBranchBar()`, `openBranchSwitcherModal()`, `sessionMenu` の `Branch at active leaf` 置換、`SLASH_COMMANDS` に `/tree`, `/branch`, `/fork` 追加、`branchSession`/`labelEntry`/`pruneEntry` の i18n 化）
  - 変更: `web/js/chat.js`（`loadSession` で `activeLeaf` / `branchPoints` を受け取り、分岐点メッセージにインライン `⑂ 1/2 ‹ ›` スイッチャーとアクティブリーフ印を付与）
  - 変更: `web/styles.css`（`.chat-branch-bar`, `.branch-switcher-*`, `.msg-branch-nav`）
  - 変更: `web/locales/{en,ja,es}.js`
  - 変更: `tests/test_web_gui.mjs`
- **実装手順**:
  1. `web/app.js` のデータ取得更新:
     - `loadActiveSession()` / `reloadActiveSessionEntries()` の `session.read` 呼び出しに `branchOnly: true` を渡す。
     - 返却された `activeLeaf`, `leaves`, `branchPoints` を `state.activeBranchInfo` に保持する。
  2. **チャット上部ブランチバー (`#chat-branch-bar`)**:
     - `leaves.length > 1` または `activeLeaf` が最新エントリでない場合のみ表示（通常の一本道会話では非表示にして画面を圧迫しない）。
     - 表示内容: `⑂ Branch <現在インデックス>/<総数>`、アクティブリーフのラベルまたは短縮 ID、現在ブランチのメッセージ数、「ブランチ切替… (`/tree`)」ボタン。
  3. **ブランチスイッチャーモーダル (`openBranchSwitcherModal()`)**:
     - `leaves` 一覧を最新順で表示（現在アクティブなブランチに `Active` バッジ、ラベルがあれば表示、末尾メッセージの役割・時刻・冒頭プレビュー、メッセージ数）。
     - クリックで `branchSession(leaf.entryId)` を実行してモーダルを閉じる。
     - エージェント実行中は切替ボタンを disabled にし理由ツールチップを表示する。
  4. **メッセージ上のインライン分岐点スイッチャー (`web/js/chat.js`)**:
     - `branchPoints[model.id]` が存在するメッセージ（＝その直後から複数の子に分かれているメッセージ）のフッターまたはヘッダーに `⑂ <activeIdx+1>/<children.length>` と `‹` / `›` ボタンを表示。
     - `‹` / `›` クリック時は、選択した子ブランチ配下の最新リーフ（`web/js/branch-ui.js` で計算）へ `onBranch(targetLeafId)` する。
     - 現在の `activeLeaf` に該当するメッセージには控えめな `● active leaf` マーカー（複数ブランチ時のみ）を付与。
  5. **メニュー・スラッシュコマンド・i18n 整理**:
     - `web/app.js#L4269-L4285`: 無意味だった `Branch at active leaf` を `session.menu.branches`（「ブランチを切り替え… (`N`)」）に置換し、`openBranchSwitcherModal()` を開く。
     - `SLASH_COMMANDS` に `/tree`（ブランチスイッチャーを開く）、`/branch <entryId>`（指定エントリへ分岐）、`/fork [title]`（フォークダイアログを開く）を追加。
     - `branchSession`, `forkSession`, `labelEntry`, `pruneEntry` の英語ハードコード文字列をすべて `t(...)` 化し `en.js` / `ja.js` / `es.js` に登録する。
- **テスト・検証**:
  - `tests/test_web_gui.mjs` に `web/js/branch-ui.js` のユニットテストを追加（複数ブランチのインデックス算出、分岐点 `‹`/`›` 切替時のターゲットリーフ決定、単一ブランチ時のバー非表示判定）。
  - `node --test tests/test_web_gui.mjs` 全件パス。
- **完了条件**: 複数ブランチが存在するときに現在地・分岐点・他ブランチ一覧が明確に表示され、`‹`/`›`・ブランチバー・`/tree` のいずれからも安全にブランチを行き来できる。

---

## 300-6 `Fork` ダイアログ化と元セッション設定（provider / model / harness / folders）の継承

- **Depends on**: `300-4`
- **目的**: `Fork`（別セッションとして履歴を複製）操作時にユーザーが意図せず即作成されるのを防ぎ、名前・分岐元メッセージ確認・worktree 利用の有無を指定でき、元セッションの `sessionPrefs` を確実に引き継げるようにする。
- **対象ファイル**:
  - 変更: `web/app.js`（`forkSession` `L8626-L8638`, `sessionMenu` の `Fork session` `L4260-L4267`, 新設 `openForkSessionDialog`）
  - 変更: `src/core/supervisor/session_manager.cpp`（`SessionManager::fork` で `request.use_worktree` 対応・`request.harness` 継承確認）
  - 変更: `web/locales/{en,ja,es}.js`
  - 変更: `tests/test_web_gui.mjs`, `tests/test_supervisor.cpp`
- **実装手順**:
  1. `openForkSessionDialog({ sessionId, entryId = "", entryPreview = "" })` を `web/app.js` に実装:
     - タイトル: `t("session.fork.dialogTitle", "Fork session")`
     - サブタイトル: フォーク元セッション名と対象地点（`entryId` 指定時は `From message <entryId>: <preview>`、未指定時は `From active leaf`）。
     - フィールド:
       - `purpose`（テキスト入力、初期値: `<元セッション名> (fork)`）
       - `useWorktree`（チェックボックス、既定 `false`、ヒント: フォーク用に新しい Git worktree を作成する）
     - 送信時に `call("session.fork", { sessionId, ...(entryId ? { entryId } : {}), purpose, useWorktree })` を実行。
  2. 元セッションの `sessionPrefs` 継承:
     - フォーク成功後、`state.sessionPrefs[sourceSessionId]` から `provider`, `model`, `harness`, `apiKeySpec`, `writableDir`, `readDirs`, `writeDirs`, `denyDirs` をコピーして新セッション `result.sessionId` へ `saveSessionPref()` する。
     - `folders` / `cwd` は新セッションに worktree が作られていれば `[worktree.worktree_path]`、そうでなければ元セッションが通常フォルダなら元 `folders`、元が worktree だった場合は `[result.data.cwd || state.workspace.workspace]` を設定する（元セッションの worktree を誤って共有しない）。
  3. `SessionManager::fork()` 側で `request.use_worktree` が `true` の場合に `SessionManager::create()` と同様に `git::create_worktree()` を実行して `forked.header().worktree` / `cwd` に反映し、`result.data["worktree"]` と `result.data["cwd"]` を返す。
  4. 親ノードが折りたたまれている場合は `state.collapsedSessions.delete(sourceSessionId)` して左ツリーで新フォークが見える状態にしてから `selectSession(result.sessionId)` する。
- **テスト・検証**:
  - `tests/test_supervisor.cpp`: `fork` 時に `purpose` と `entryId` が反映されること、元 worktree パスを引き継がないことを検証。
  - `tests/test_web_gui.mjs`: フォーク時の `sessionPrefs` 継承純粋ヘルパ（worktree 非共有ルール含む）をテスト。
- **完了条件**: `Fork` 時に意図した名前・分岐点・worktree でフォークセッションが作られ、元セッションの provider/model/harness/権限設定が失われず即座に作業継続できる。

---

## 300-7 子セッション作成ダイアログの統合・親設定継承と `header().parentSessionId` 永続化

- **目的**: 左メニューの「New child session」が `"Child session"` で即作成される問題を解消し、死蔵されていた `openNewSessionDialog({ parentSessionId })` を親設定プリフィル付きで統合するとともに、バックエンドの `SessionManager::create()` で `header().parentSessionId` を永続化する。
- **対象ファイル**:
  - 変更: `src/core/supervisor/session_manager.cpp`（`SessionManager::create` `L747-L760`）
  - 変更: `web/app.js`（`sessionMenu` `L4251-L4258`, `createSession` `L4750-L4825`, `openNewSessionDialog` `L4881-L5065`）
  - 変更: `web/locales/{en,ja,es}.js`
  - 変更: `tests/test_supervisor.cpp`, `tests/test_web_gui.mjs`
- **実装手順**:
  1. **バックエンド修正 (`src/core/supervisor/session_manager.cpp`)**:
     - `SessionManager::create()` L747-L753 で `parent != nullptr` の場合、`created.header().parentSessionId = parent->id;` を必ず設定してから `created.save(&error)` する。
  2. **親セッション設定のプリフィル (`web/app.js`)**:
     - 純粋ヘルパ `inheritParentSessionDefaults(parentId, { sessionPrefs, sessions, graphNodes, workspace, fallback })` を作成（テスト可能に `web/js/` へ配置してもよい）:
       - 親の `sessionPrefs[parentId]` から `provider`, `model`, `harness`, `writableDir`, `folders`（ただし親が worktree を使っている場合は worktree パスではなくワークスペースルートを既定にして意図しない共有を防ぐ）を抽出。
     - `openNewSessionDialog({ parentSessionId = "", projectId } = {})` を拡張:
       - `parentSessionId` が指定されているとき:
         - モーダルタイトルを `t("newChildSession.title", "New Child Session")`、サブタイトルに親セッション名（`Parent: <title>`）を表示。
         - `purpose` のプレースホルダを子セッション向け文言にし、`folders` / `harness` / `writableDir` / `provider` / `model` を親の継承値で初期化。
         - 任意の「初期指示メッセージ（`message`, textarea, 任意）」フィールドを追加し、`createSession` 経由で `session.create` の `message` パラメータへ渡す（`SessionManager::create` L788 はすでに `request.message` を `[INSTRUCTION] ...` として記録する仕組みを持っている）。
     - `sessionMenu`（`L4251-L4258`）の `New child session` を `openNewSessionDialog({ parentSessionId: session.id })` 呼び出しに変更する。
  3. **作成後の UX 仕上げ**:
     - `createSession()` で `parentSessionId` がある場合は `state.collapsedSessions.delete(parentSessionId); saveCollapsed();` を行って親を展開し、左ツリーで作成した子が即座に見えるようにする。
     - `createSession()` の `saveSessionPref` で `provider: provider || defaultProvider`（`"opencode"` ハードコード廃止）とする。
- **テスト・検証**:
  - `tests/test_supervisor.cpp`: `SessionManager::create` で `parentSessionId` を指定したとき、生成された `.jsonl` ファイルを `Session::load()` で再読込しても `header().parentSessionId` が親 ID と一致することを確認。
  - `tests/test_web_gui.mjs`: `inheritParentSessionDefaults` が親の provider/model/harness/folders を継承し、親が worktree のときは worktree パスを共有しないことをテスト。
- **完了条件**: 「New child session」から親の文脈と設定を引き継いだ子セッションを名前・初期指示・worktree 付きで作成でき、再起動後も `.jsonl` ヘッダーとグラフの親子関係が一致する。

---

## 300-8 チャットヘッダーの親子パンくずナビゲーションと子セッションクイックスイッチャー

- **Depends on**: `300-7`
- **目的**: チャット画面だけで「現在のセッションがどの親の子か」「配下にどんな子セッションがあるか」を常時把握でき、左ペインを操作せずに親・祖先・子セッション間を 1 クリックで行き来できるようにする。
- **対象ファイル**:
  - 新規: `web/js/session-lineage.js`（純粋ヘルパ：祖先パンくず列算出、直下の子セッション一覧・状態集計）
  - 変更: `web/index.html`（`.chat-head` 直下に `#chat-lineage-bar` を追加）
  - 変更: `web/app.js`（`renderLineageBar()`, `renderHeader()` / `renderAll()` からの呼び出し、子セッションポップオーバー開閉）
  - 変更: `web/styles.css`（`.chat-lineage-bar`, `.lineage-crumb`, `.lineage-children-btn`, `.lineage-popover`）
  - 変更: `web/locales/{en,ja,es}.js`
  - 変更: `tests/test_web_gui.mjs`
- **実装手順**:
  1. `web/js/session-lineage.js` に純粋関数 `buildSessionLineage(sessionId, treeById)` を実装:
     - 戻り値: `{ ancestors: [{ id, title, kind }], current: { id, title, kind } | null, parent: { id, title, kind } | null, children: [{ id, title, kind, running, attention, approval, unread, backgroundCount }], runningChildCount, attentionChildCount, visible: boolean }`。
     - 循環防御（`visited` Set）を入れ、`ancestors.length > 0 || children.length > 0` のときのみ `visible: true`（親子関係を持たない単独セッションではバーを非表示にして縦幅を節約）。
  2. `#chat-lineage-bar` の UI 実装（`web/app.js`）:
     - **左領域（パンくず）**:
       - `parent` がある場合、「↑ 親へ」ボタン（ショートカットまたはクリックで `selectSession(parent.id)`）と祖先チェーン（`Root › Parent › Current`、各祖先はクリック可能なボタン、長いタイトルは `truncate(..., 24)`＋フルタイトル `title`）。
     - **右領域（子セッション操作）**:
       - `children.length > 0` の場合、`Children (<count>)` ボタン（実行中があれば緑ドット＋件数、要承認/要確認があれば警告バッジを表示）。クリックで `openMenu` または専用ポップオーバーを開き、各子セッション（ステータスドット・タイトル・最終更新）を 1 クリックで開けるようにする。
       - 末尾に `+ Child` の小ボタンを置き、`openNewSessionDialog({ parentSessionId: state.activeSessionId })` を直接起動できるようにする。
  3. `renderHeader()` および `renderSessions()` / `renderAll()` のタイミングで `renderLineageBar()` を呼ぶ（ステータス変化・子追加・移動時に即時反映）。
- **テスト・検証**:
  - `tests/test_web_gui.mjs`: `buildSessionLineage` のテスト（単独セッションで `visible: false`、3 階層ツリーでの祖先順、子セッションの実行中/要確認集計、万一の循環データでも無限ループしないこと）。
  - `node --test tests/test_web_gui.mjs` 全件パス。
- **完了条件**: 左ペインが閉じていても、チャット上部から祖先パンくず・親への復帰・子セッションの状態確認と切替・新規子セッション作成が完結する。

---

## 300-9 親セッションアーカイブ時の子孫確認・昇格（Reparent）選択とアクティブセッション退避

- **Depends on**: `300-7`
- **目的**: 親セッションをアーカイブする際に配下の子孫セッションが黙って一括アーカイブされる事故を防ぎ、ユーザーが「子孫もまとめてアーカイブ」か「子を親／グループルートへ昇格させて残す」かを選べるようにする。またアクティブセッションのアーカイブ後残留バグを直す。
- **対象ファイル**:
  - 変更: `web/app.js`（`sessionMenu` の `Archive session` `L4312-L4336`、新設 `archiveSessionWithConfirmation(session)`）
  - 変更: `web/js/modal.js`（ラジオ選択肢または複数ボタン選択が必要であれば確認・活用）
  - 変更: `web/locales/{en,ja,es}.js`
  - 変更: `tests/test_web_gui.mjs`
- **実装手順**:
  1. 配下子孫の収集ヘルパ（`web/js/session-lineage.js` へ追加推奨）:
     - `collectDescendants(sessionId, treeById)` で全子孫ノード配列と、その中に含まれる `running` / `backgroundCount > 0` のセッション一覧を返す。
  2. `archiveSessionWithConfirmation(session)` を `web/app.js` に実装:
     - **子が 0 件のとき**: 従来の `confirmDialog` を使用（対象が実行中の場合は「実行中のエージェントを停止してからアーカイブすることを推奨」警告文を追加）。
     - **子が 1 件以上あるとき**: `formModal`（または確認ダイアログ拡張）を表示し、以下を明示:
       - 配下の子孫セッション件数（および最大 5 件のタイトル一覧、実行中がある場合は警告バナー）。
       - 扱い選択（`select` またはラジオ）:
         - `reparent`（**推奨デフォルト**）: 「子セッション（N 件）を親（またはグループルート）へ昇格させ、このセッションのみアーカイブする」→ `call("session.archive", { sessionId: session.id, approved: true, parentSessionId: session.parentId || "" })`
         - `subtree`: 「このセッションと配下の全子孫（N 件）をまとめてアーカイブする」→ `call("session.archive", { sessionId: session.id, approved: true })`
  3. **アーカイブ後のアクティブセッション安全退避**:
     - アーカイブ対象集合 `removedIds`（`mode === "subtree"` なら対象＋全子孫、`mode === "reparent"` なら対象のみ）に `state.activeSessionId` が含まれる場合:
       - `refreshSessionsNow()` 後に、退避先候補（① 元の親セッション、② 同じグループの残存先頭セッション、③ 全体の残存先頭セッション）を探して `selectSession(nextId)` する。
       - 残存セッションが 0 件なら `state.activeSessionId = ""`, `state.activeSession = null`, `chat.clear()`, `renderAll()` でクリーンに初期状態へ戻す。
- **テスト・検証**:
  - `tests/test_web_gui.mjs`: `collectDescendants` と退避先選択純粋ヘルパ `pickNextActiveSessionAfterArchive(...)` のユニットテストを追加（子孫アーカイブ時にアクティブだった子が退避対象になるケース、reparent 時にアクティブだった子がそのまま残るケース）。
  - `node --test tests/test_web_gui.mjs` 全件パス。
- **完了条件**: 親アーカイブ時に子孫への影響が必ず明示され、誤って子孫を失わずに親だけ整理でき、アーカイブ後も壊れたチャット画面が残らない。

---

## 300-10 左ツリー・Graph ビュー・トピックシフトの子セッション視認性と操作整合性の改善

- **Depends on**: `300-3`, `300-7`
- **目的**: Graph ビューと左ツリーのステータス矛盾を解消し、左ツリーの親子階層視認性・D&D 循環抑止・アクセシビリティを改善するとともに、Topic Shift 提案カードの子セッション説明・i18n・実行中セッション状態ズレを修正する。
- **対象ファイル**:
  - 変更: `web/js/graph-view.js`（`statusKind` `L50-L58`, `layoutSessionGraph` `L110-L155`, `GraphView.render` `L945-L960`, ノード描画 `L1060-L1140`）
  - 変更: `web/js/sessions.js`（`appendSessionNode` `L270-L445`, `dragover` / `drop` 循環・深度チェック）
  - 変更: `web/js/chat.js`（`addTopicShiftProposal` `L2475-L2575`）
  - 変更: `web/app.js`（`renderGraph` `L2488-L2496`, `resolveTopicShiftProposal` `L10122-L10166`）
  - 変更: `web/styles.css`（`.session-row` の階層ガイド線、子件数チップ、Graph の running アニメーション／BG バッジ）
  - 変更: `web/locales/{en,ja,es}.js`
  - 変更: `tests/test_web_gui.mjs`
- **実装手順**:
  1. **Graph ビューのステータス定義を左ツリーと統一 (`web/js/graph-view.js`, `web/app.js`)**:
     - `layoutSessionGraph` と `GraphView.render` に `runningSessionIds = []`, `approvalSessionIds = []`, `backgroundRunCounts = null` オプションを追加。
     - `statusKind(node)` を `session-tree.js` と同じ優先順に変更：`approval` → `attention` → `running`（`runningSessionIds` に含まれるときのみ）→ `unread` → `archived` / `dormant` → `idle`（※永続ステータス `"active"` は `"idle"` 扱いとし、待機中ノードが全部緑点になるバグを解消）。
     - `backgroundCount > 0` のノードには SVG 上に小さな `⤵N` バッジを描画する。
     - `web/app.js` の `renderGraph()` で `activeRunningSessionIds()`, `approvalSessionIds`, `backgroundRunCounts` を渡す。
  2. **左ツリーの階層視認性・D&D 循環抑止・a11y 修正 (`web/js/sessions.js`, `web/styles.css`)**:
     - `appendSessionNode()` で `aria-expanded` は `session.childCount > 0` の行にのみ付与する（リーフ行からは削除）。
     - 親セッションが折りたたまれているとき（`session.childCount > 0 && session.collapsed`）、タイトル右側に子孫件数チップ（例: `+2`、配下に実行中/要確認がある場合は色強調とツールチップ）を表示する。
     - `depth > 0` の `.session-row` に CSS で左インデントガイド線（`background-image` の `repeating-linear-gradient` または擬似要素）を追加し、深い親子階層を視認しやすくする。
     - `dragover` / `drop` で `this.byId`（`tree.byId`）を参照し、`isDescendantSession(this.byId, session.id, draggingSessionId)` が `true` の場合はドロップを許可しない（`dropEffect = "none"`, `.drop-target` を付けず `.drop-invalid` を表示）。
  3. **Topic Shift 提案カードの i18n 化と実行状態修正 (`web/js/chat.js`, `web/app.js`)**:
     - `chat.js` の `addTopicShiftProposal()` のハードコード文字列（`"Continue here"`, `"New session"`, `"Started new session: ..."`, `"Continuing in this session"`, 説明文）をすべて `t(...)` 化し、「現在のセッションの**子セッション**として新規開始する」ことが分かる文言にする。
     - `web/app.js` の `resolveTopicShiftProposal(proposalId, accept)` で `accept === true` のときは親セッションを「子セッションを作成・起動中」状態として扱い、子セッションのストリームが親のチャット DOM へ混入しないよう、`sendingSessions` への親 ID 登録を `accept === false` のみに限定する（`accept === true` 時は専用の軽量「子セッションを作成しています…」インジケータ表示にし、作成・応答完了後に `selectSession(result.childSessionId)` へ遷移する）。さらに可能であれば `session.created` イベント受信時に即座に子セッションへ遷移してライブストリームを子画面で受信できるようにする。
- **テスト・検証**:
  - `tests/test_web_gui.mjs`:
    - `layoutSessionGraph` で `status: "active"` のノードが `runningSessionIds` に含まれない限り `kind: "idle"` になり、含まれるときのみ `kind: "running"` になるテストを追加（既存テストの期待値があれば整合確認して更新）。
    - `isDescendantSession` を利用した左ツリー循環ドロップ判定ヘルパのテストを追加。
  - `node --test tests/test_web_gui.mjs` 全件パス。
- **完了条件**: 左ツリーと Graph ビューの実行中・待機中表示が完全一致し、深い親子階層が見やすく循環ドロップが事前抑止され、Topic Shift 承認時の子セッション遷移・翻訳・状態管理に齟齬がなくなる。
