# ハーネス切替仕様（Supervisor / Design / Coding）

対象: Kantoku のエージェント実行で、「システムプロンプト・ツール集合・権限・コンテキスト組み立て・
圧縮方針・ループ制御」の組（= ハーネス）をセッション単位、必要ならセッション内で切り替える仕組み。
関連: `basic-design.md` §3.5〜3.6（ハーネスの責務）、§4.1（Prefix Stability）、§4.4（圧縮）、
`free-provider-routing-spec.md`（セッション内モデル切替とブロック形式の履歴）。

## 0. 目標と非目標

- 目標
  - ハーネスを **定義データ（JSON）＋コード側の少数の差し替え点** で表す。新ハーネス追加・調整は原則 JSON のみ。
  - 組み込み 3 種: `supervisor` / `design` / `coding`。
  - セッション単位で既定ハーネスを持ち、セッション内でも切替可能。切替後も同じ会話履歴（`message_codec` のブロック形式）で継続する。
  - 「プロンプトがルール、コードが警察官」（§3.6）を維持: ツール集合・権限はコードで強制し、プロンプトだけに頼らない。
- 非目標
  - ハーネス定義からの任意コード実行（スクリプトフック等）。
  - 権限の拡大。ハーネスはセッション権限ツリーを **狭めるだけ**（§3）。
  - 1 リクエスト内でのハーネス混在（切替はターン境界のみ）。

## 0.1 用語

- **core harness**: read / write / edit / bash / mcp だけを道具とするハーネス。`AgentLoop` で動く通常のチャット／コーディング用エージェント（`agent.prompt` 経由）が現在使っている基本の道具立て。coding harness とは別の概念として扱う（coding harness は coding harness として定義する）。
  - 現状のコードは core harness で動く LLM のモデルを `Role::Supervisor` から取っており（`agent_loop.cpp` の `model_for(Role::Supervisor)`、GUI の既定モデル）、本物の Supervisor（`SupervisorLoop`）と名前が混同している。ハーネス導入時に `model_role` で選ぶ形へ直し、core harness 用の役割名を分ける。
- **supervisor harness**: `SupervisorLoop` で動き、作業を分解・投入・監視するハーネス。ツールは別系統（§2.3）。
- ツールを決めるのはハーネスであり、モデルではない。同じモデルをどのハーネスにも載せられる。

## 1. 現状の構造（調査結果）

| 要素 | 現在の場所 | 現状 |
| :--- | :--- | :--- |
| システムプロンプト | `agent::build_static_system_prefix()`（`agent_config.cpp`） | 単一固定文。read/write/edit/bash/mcp/memory_query + Skills 索引 |
| Supervisor プロンプト | `SupervisorLoop::build_system_prompt()` | ループ内で別途生成。1 手ずつプロトコル |
| ツール | `ToolRegistry`（`register_builtin_tools` / `register_mcp_tools` / `register_memory_query` / `register_supervisor_tools`） | GUI 起動時に 1 つのレジストリを作り `SessionAgentService` に丸ごと渡す |
| 権限 | `AgentRunOptions` / `ToolContext` の `allowed_*_dirs` / `denied_dirs` | GUI の権限ツリー（セッション設定 `readDirs/writeDirs/denyDirs`）→ `agent.prompt` パラメタ |
| GUI の「モード」 | `web/app.js` セッション設定 `mode: "build" | "plan"` + `writableDir` | plan は書込先を 1 フォルダに絞るだけ。プロンプト・ツールは同一 |
| ループ | `AgentLoop::run`（max_turns）、`SupervisorLoop::run`（`SupervisorLimits`） | 別系統 |
| 圧縮 | `HybridCompactor` + `CompactionSettings` | 全体で 1 設定 |
| 役割→モデル | `RoleModels`（design / supervisor / compaction） | ハーネスとは未連携 |

→ 実質的に「coding ハーネス 1 本＋別系統の supervisor ループ」。plan モードは権限だけの弱い design ハーネス。

## 2. ハーネス定義（データ）

### 2.1 配置と優先順位

1. 組み込み定義（バイナリに埋め込み、`src/core/harness/builtin_harnesses.json` 相当）
2. `<data_dir>/harnesses/*.json`（ユーザ、同 id は上書き・新 id は追加）
3. `<workspace>/.kantoku/harnesses/*.json`（ワークスペース。trusted workspace のみ読む）

上書きはフィールド単位マージ（`extends: "coding"` で継承も可）。不正な定義は読み込み時に拒否し、ログとエラー一覧（`harness.list` の `errors`）に出す。組み込みは常に有効。

### 2.2 スキーマ（`schema_version: 1`）

```jsonc
{
  "schema_version": 1,
  "id": "design",                     // [a-z0-9_-]+
  "label": "Design",                  // UI 表示名（i18n キー可: "@harness.design"）
  "extends": null,
  "driver": "agent",                  // "agent" = AgentLoop, "supervisor" = SupervisorLoop
  "model_role": "design",             // RoleModels のどのモデルを既定に使うか
  "prompt": {
    "template": "design.md",          // 組み込みテンプレート名 or 相対パス
    "include_skills_index": true,
    "include_tool_summary": true      // 実効ツール一覧から自動生成（手書き一覧と実ツールの乖離を防ぐ）
  },
  "tools": {
    "allow": ["read", "memory_query", "skill_load", "write", "edit", "mcp:*", "bash"],  // glob。省略時は全部
    "deny":  []                       // allow の後に適用
  },
  "permissions": {
    "write": "scoped",                // "none" | "scoped" | "session"
    "write_scope": ["doc/", "${plan_dir}"],  // scoped 時の書込許可（ワークスペース相対 / 変数）
    "exec": "full"                    // "none" | "read_only" | "full"
  },
  "context": {
    "brief": false,                   // SUPERVISOR BRIEF を ephemeral 注入するか
    "foreign_tool_blocks": "keep"     // §5.3。"keep" | "summarize"
  },
  "compaction": {
    "trigger_ratio": 0.75,
    "keep_recent_messages": 6,
    "summary_focus": "decisions"      // "decisions" | "code_changes" | "progress"（要約指示文の切替）
  },
  "loop": {
    "max_turns": 12,
    "one_action_per_turn": false,
    "max_consecutive_same_action": 0  // 0 = 無効
  },
  "ui": { "color": "violet", "icon": "compass", "order": 20 }
}
```

### 2.3 組み込み 3 種

| | supervisor | design | coding |
| :--- | :--- | :--- | :--- |
| driver | `supervisor`（`SupervisorLoop`） | `agent` | `agent` |
| model_role | supervisor | design | default |
| 目的 | ゴール分解・委譲・監視。自分では書かない | 調査・設計・仕様書作成 | 実装・ビルド・テスト |
| ツール | read, memory_query, skill_load, supervisor 系（dispatch/session/hancho）, exec(read_only) | read, memory_query, skill_load, mcp, bash, write/edit（scoped）, comfyui | 全 builtin + mcp |
| write | none | scoped（`doc/` と plan 用フォルダ） | session（権限ツリーどおり） |
| exec | read_only（既存 BoundaryGuard） | full | full |
| brief | あり | なし | なし |
| 圧縮 focus | progress | decisions | code_changes |
| loop | 1 手ずつ、`SupervisorLimits` | max_turns 12 | max_turns 12（設定値） |

既存 GUI の `mode: "plan"` → `design`、`mode: "build"` → `coding` に移行（§6.3）。

## 3. 権限の合成規則

実効権限 = **セッション権限ツリー ∩ ハーネス制限**。ハーネスは拡大できない。

- read: セッションの `readDirs`（ハーネスは read を絞れるが既定では絞らない）。
- write:
  - `none` → `allowed_write_dirs` を空にし、write/edit ツールも登録しない（二重防御）。
  - `scoped` → `write_scope` を絶対パス化し、セッション `writeDirs` との共通部分のみ許可。共通部分が空なら UI で警告。
  - `session` → セッション設定そのまま。
- deny: セッション `denyDirs` は常に優先。
- **Secrets**: `%USERPROFILE%\.kantoku\private`（POSIX: `$HOME/.kantoku/private`）は、ハーネス・セッション権限に関係なく常に deny に追加される。`approve_outside_path` でも解除できない。read/write/edit は `..`・symlink/junction・大文字小文字・8.3 短縮名を正規化した上で拒否し、bash/exec はコマンド文字列に当該パス（絶対パス、`%USERPROFILE%`、`~`、`$HOME`、`${HOME}` 形式）を含む場合に拒否する（変数展開や glob を挟む指定は検出できないため best-effort）。
- exec: `none` は bash を登録しない。`read_only` は既存 `SupervisorBoundaryGuard` のコマンド判定を流用。
- 「範囲外パス承認」（`approve_outside_path`）は write が `none` のハーネスでは常に拒否。

## 4. コード側の差し替え点

新モジュール `src/core/harness/`:

```cpp
namespace kantoku::harness {
struct HarnessDefinition { /* §2.2 を素直に構造体化 */ };
class HarnessRegistry {               // 組み込み + data_dir + workspace をマージ
  static HarnessRegistry load(const LoadOptions&, std::vector<std::string>* errors);
  const HarnessDefinition* find(std::string_view id) const;
  std::vector<const HarnessDefinition*> list() const;   // ui.order 順
};
struct ResolvedHarness {              // 1 ターン分の実効設定（純粋関数で作る）
  std::string id;
  std::string system_prefix;          // ハーネスごとに安定（Prefix Stability）
  tools::ToolRegistry tools;          // 全ツールから allow/deny で絞ったもの
  PermissionSet permissions;          // §3 の合成結果
  agent::CompactionSettings compaction;
  LoopSettings loop;
  std::string model_role;
};
ResolvedHarness resolve(const HarnessDefinition&, const ResolveInputs&);
}
```

差し替えは次の 4 点だけ:

1. **プロンプト**: `build_static_system_prefix()` を `harness::render_system_prefix(def, workspace, skills, effective_tools)` に置換。coding の出力は現行文と同等にする（既存テスト維持）。
2. **ツール**: GUI/CLI は従来どおり「全ツールのレジストリ」を作り、`SessionAgentService::prompt()` が `resolve()` で絞り込んだものを `AgentLoop` に渡す。
3. **権限**: `AgentRunOptions` の `allowed_*` / `denied_dirs` を `ResolvedHarness::permissions` から設定。
4. **ドライバ**: `driver == "supervisor"` のときは `SupervisorLoop` を起動（同じ `ResolvedHarness` からプロンプト・ツール・制限を渡す）。`SupervisorLoop::build_system_prompt()` はテンプレート化して定義に移す。

`ContextAssembler` はインタフェース不変（system と tools を受け取るだけ）。BRIEF 注入可否は `context.brief` で切替。

## 5. セッション内切替と履歴

### 5.1 記録

- `session::EntryType` に `HarnessChange` を追加: `{ "type": "harness_change", "harness": "coding", "previous": "design", "reason": "user" | "supervisor" | "auto" }`。既存の `ModelChange` と同様に履歴ツリー上のノードとし、ブランチごとに実効ハーネスが決まる。
- セッションの実効ハーネス = leaf から遡って最初の `HarnessChange`、無ければセッションヘッダ既定（`header.harness`、無ければ `coding`）。

### 5.2 切替のタイミング

- ターン境界のみ。実行中に要求された場合は「次のターンから」としてキューし、steer と同じ扱いで現ターン完了後に適用。
- モデル切替（`free-provider-routing-spec.md` の自動フェイルオーバー）とは独立。ハーネス切替時に `model_role` の既定モデルへ変えるかは、セッションでモデルを明示固定していなければ変える。

### 5.3 履歴の扱い

- 会話履歴は **一切書き換えない**。`message_codec` のプロバイダ非依存ブロック形式のまま継続。
- 切替直後のターンで、ContextAssembler が ephemeral な通知を 1 回だけ差し込む:
  `[harness: design → coding] 以降は実装ハーネス。使えるツール: ...`（履歴には保存しない、`kEphemeralBriefMarker` と同じ仕組み）。
- **新ハーネスに無いツールの過去 tool_use / tool_result ブロック**（例: coding で使った bash を design で見る）:
  - `keep`（既定）: そのまま送る。Anthropic / OpenAI とも過去のツール呼び出しにツール定義は不要。
  - プロバイダが拒否する場合／`summarize` 指定時: `message_codec` の劣化変換でテキストブロック（`[tool bash called: ...] → 結果要約`）に落とす。これはモデル切替時の互換処理と同じ経路を使う。
- Prefix cache: system prefix はハーネスごとに固定なので、切替直後 1 回だけキャッシュミス。同じハーネスに戻れば再ヒットする。
- 圧縮: 切替は圧縮をトリガしない。次回圧縮時に新ハーネスの `summary_focus` を使う。

### 5.4 Supervisor ↔ agent ハーネス

- supervisor ハーネスは自分の BRIEF 付き履歴で動く。agent 系ハーネスへ切り替えた場合も同じセッション履歴を使うが、BRIEF は ephemeral なので残らない。
- Supervisor が Worker セッションを作るときは、作成時にハーネス（既定 `coding`）を指定できる（`session.create` の `harness`）。

### 5.5 作業の投入先の抽象化（supervisor harness、Step 4）

supervisor harness のツールは `read` / `write` / `edit` / `dispatch` / `wait` / `status` / `resolve` に絞る（厳選案）。
`hancho_wait` / `hancho_query` / `session_manage` / `task_manage` は投入先を抽象化して `dispatch` / `wait` / `status` に統合する。

```cpp
namespace kantoku::supervisor {
struct WorkRef { std::string backend; std::string id; };       // "session" | "hancho"
struct WorkStatus { std::string state; std::string summary;     // queued/running/succeeded/failed/escalated
                    std::string report_status; };               // 報告 1 行目の DONE/BLOCKED/FAILED
class IWorkBackend {
 public:
  virtual ~IWorkBackend() = default;
  virtual std::string name() const = 0;
  virtual bool available() const = 0;
  virtual WorkRef dispatch(const DispatchRequest&, std::string* error) = 0;
  virtual std::vector<SupervisorEvent> wait(const std::vector<WorkRef>&, int timeout_ms) = 0;
  virtual WorkStatus status(const WorkRef&) const = 0;           // 要約のみ。生ログは返さない
};
}
```

- `SessionWorkBackend`: 常に有効。worker を子セッション（coding harness）として作り、`SessionManager` / `SupervisorConcurrency` で実行・監視。成否は終了状態と報告 1 行目で判定。
- `HanchoWorkBackend`: `.hancho` がある（`HanchoMode`）ときだけ有効。既存 `HanchoBridge`（`hancho-cli` 経由）で task 作成＋BT 投入／`wait_for_*`／`query`。
- `dispatch` の `backend` 引数は省略可。省略時は設定の既定（Hancho 有効なら hancho、無ければ session）。無効な投入先を指定したらエラーで有効な候補を返す。
- `write` の範囲は Hancho 有効時のみ `.hancho/instructions/` を含む。

## 6. UI / RPC

### 6.1 RPC

| メソッド | 内容 |
| :--- | :--- |
| `harness.list` | `{harnesses:[{id,label,driver,tools,permissions,ui}], errors:[...]}` |
| `session.harness.get` | 実効ハーネスと由来（header / change entry） |
| `session.harness.set` | `{sessionId, harness, reason}` → `HarnessChange` を追加。実行中なら `pending: true` |
| `agent.prompt` | 任意 `harness` パラメタ（そのターンだけでなく `session.harness.set` と同義として記録） |
| `session.create` | 任意 `harness`（ヘッダ既定に保存） |

イベント `session.harness_changed` を発行し、GUI が表示を更新する。

### 6.2 GUI

- セッションヘッダの入力欄左に **ハーネス切替ピル**（`Supervisor / Design / Coding`、色付き）。クリックでドロップダウン、`Ctrl+Shift+H` で巡回。
- 実行中に切り替えると「次のターンから」と表示。
- 新規セッションダイアログの `mode` 欄をハーネス選択に置換。design 選択時は従来の「Writable folder」をそのまま `${plan_dir}` として使う。
- 権限ダイアログには「ハーネスにより制限中」の注記と実効権限（∩ 結果）を表示。
- 会話ログに切替点を区切り線（`— Design → Coding —`）で表示。

### 6.3 移行

- セッション設定の `mode: "plan"` → `harness: "design"`（`writableDir` → `planDir`）、`"build"` → `"coding"`。GUI 読み込み時に一度だけ変換して保存。
- RPC で `harness` 未指定なら従来動作（coding）。

## 6.4 話題転換時の子セッション提案

ユーザ入力が現セッションの作業と別の話題（別タスク・別ハーネス向き）だと判定されたら、
「新しいセッションに切り替えますか？」を尋ね、Yes なら **現セッションの子セッション**（`parentSessionId` = 現セッション）を作ってそこで入力を処理する。

- 判定（2 段）
  1. 安価な事前フィルタ（コード）: 入力長・直前ターンからの経過・明示語（「別件」「ところで」等、i18n 辞書）・セッションの実行中有無。明らかに継続なら LLM を呼ばない。
  2. 分類 LLM（`model_role: "router"`、無ければ compaction モデル）: 入力＋セッションタイトル＋直近要約（圧縮サマリ or 最終数メッセージ）を渡し、
     `{"decision":"continue"|"new_session","harness":"design"|"coding"|"supervisor","title":"...","confidence":0-1}` を JSON で返させる。
     `confidence` が閾値（既定 0.7）以上で `new_session` のときだけ提案。
  - 判定はハーネス定義の `context.topic_shift: "off" | "suggest"` で有効化（既定: design/coding = suggest、supervisor = off。Supervisor は自分で Worker を作るため）。
- フロー
  - `agent.prompt` 受信 → 判定 → 提案時は実行せず `{"status":"topic_shift_proposed","proposal":{...}}` を返し、イベント `session.topic_shift_proposed` を発行。
  - GUI は入力欄上にカード「別の話題のようです: “<title>” を <harness> の子セッションで始めますか？ [新しいセッション] [ここで続ける]」。
  - Yes → `session.create`（`parentSessionId`・`harness`・`title`・`cwd`/権限は親から継承）→ 子セッションへ表示切替 → 元の入力をそのまま子で `agent.prompt`（`skipTopicCheck: true`）。
  - No → 同じ入力を現セッションで `skipTopicCheck: true` で実行。同セッションでは直後 N ターン（既定 3）提案を抑止。
- 子セッションへの文脈引き継ぎ: 親の直近要約（圧縮サマリ）を子の最初の ephemeral ブロックとして 1 回だけ渡す（子の履歴には親参照のみ保存）。親には `SessionOutput` 相当の「子セッション作成」エントリを残す。
- 設定: `topic_shift.enabled`、`threshold`、`cooldown_turns`。GUI 設定とセッション単位で OFF 可。
- RPC 追加: `agent.prompt` の `skipTopicCheck`、`session.topic_shift.resolve {proposalId, accept}`（GUI が create+prompt を自前で行っても良いが、サーバ側でまとめると CLI/TUI も同じ挙動になる）。

## 7. 実装ステップ（Hancho worker 投入単位）

1. **harness コア**: `src/core/harness/`（定義構造体・JSON パース・`extends` マージ・組み込み 3 種・レジストリ読込・`resolve()` のツール絞り込みと権限合成・プロンプト描画）。単体テスト `tests/test_harness.cpp`。既存コードへの配線なし。
2. **agent 経路への配線**: `SessionAgentService` で `resolve()` を使用、`HarnessChange` エントリ、`agent.prompt`/`session.harness.*`/`harness.list` RPC、ephemeral 切替通知。
3. **GUI**: ピル・新規セッションダイアログ・移行・区切り線・i18n。
4. **supervisor ドライバ統合**: `SupervisorLoop` のプロンプト/ツール/制限を定義経由に。Worker セッション作成時のハーネス指定。
5. **話題転換→子セッション提案**（§6.4）: 事前フィルタ＋分類 LLM（コア、テスト付き）、RPC、GUI カード。
6. **履歴互換**: `foreign_tool_blocks: summarize` と codec 劣化変換の接続（モデル切替側の実装と合わせる）。

各ステップの完了条件: `cmake --build build --config Debug` と `ctest --test-dir build -C Debug` が通ること。

## 8. 決定事項（2026-12-12）

- design の既定 write_scope は `doc/` と plan フォルダの両方。
- ハーネス切替時のモデル追従は設定で選べる（`harness_switch.follow_model_role`、既定 true。セッションでモデルを明示固定していれば追従しない）。
- 話題転換判定の LLM コストは受け入れる（事前フィルタ＋無料プロバイダプール優先は維持）。
- supervisor harness のツールは `read` / `write` / `edit` / `dispatch` / `wait` / `status` / `resolve` の 7 個で確定。`write`/`edit` は `doc/`・plan フォルダ（Hancho 有効時は `.hancho/instructions/` も）に限定。bash・exec・mcp・memory_query・skill_load は持たない。投入先は §5.5 の `IWorkBackend` で抽象化。§2.3 の supervisor 列はこれで置き換える（組み込み定義の更新は Step 4）。
- workspace 側定義（§8 旧 1）は未回答のため案どおり trusted workspace のみで進める。

## 8.1 旧・未決事項

1. 組み込み以外に workspace 側（`.kantoku/harnesses`）の定義を許すか（注入リスク vs 利便性）。案: trusted workspace のみ。
2. design の既定 write_scope を `doc/` + plan フォルダにするか、plan フォルダのみにするか。
3. ハーネス切替時にモデルも `model_role` に合わせて自動で切り替えるか（案: 明示固定していなければ切替）。
4. 話題転換判定に毎回 LLM を使うコストを許容するか（案: 事前フィルタで大半をスキップ、無料プロバイダプール優先）。
