# 外部プロバイダカタログ取り込みと自動ルーティング仕様

対象: 無料 API リスト（例: RitOnchain/awesome-free-ai-apis の `data/providers.json`）のような
サードパーティ製プロバイダ一覧を取り込み、セッション内でプロバイダ／モデルを自動で切り替えても
会話が自然に継続する仕組み。

## 0. 目標と非目標

- 目標
  - 任意の外部リストを宣言的 Adapter で取り込める（C++ 変更不要）。
  - ユーザ操作は「鍵を貼る」「プールを選ぶ」だけ。
  - レート制限・クォータ枯渇・障害時に自動フェイルオーバーし、会話・ツール履歴が壊れない。
- 非目標
  - CAPTCHA・電話認証などサインアップ処理の自動化（`key_url` を開くまで）。
  - 外部リスト記述文をプロンプトに流し込むこと（注入対策として禁止）。

## 1. カタログ層

### 1.1 データフロー

```
catalog_loaders.json ──(設定ダイアログで名前選択 / 全部読み込み)──► 読み込み用プログラム実行
   ──► 正規化 JSON（stdout or --out）──► 検証 ──► catalog/<name>.json 更新
   ──► 全 catalog/*.json をマージした内部カタログを再読込 ──► ユーザ上書き ──► 実効 Provider 集合
```

本体には外部リストの形式を一切ハードコードしない。「どのカタログを、どのプログラムで読むか」自体を定義データにする。

### 1.2 カタログ読み込み定義 `~/.kantoku/catalog_loaders.json`

名前と読み込み用プログラムの対のリスト。

```jsonc
{ "schema_version": 1,
  "loaders": [
    { "name": "awesome-free-ai-apis",
      "program": "awesome-free-ai-apis.exe",          // 相対パスは定義ファイルのフォルダ基準、PATH も探索
      "args": ["fetch",
               "--url", "https://raw.githubusercontent.com/RitOnchain/awesome-free-ai-apis/main/data/providers.json"],
      "timeout_sec": 120,
      "enabled": true },
    { "name": "my-local-list",
      "program": "python",
      "args": ["C:/tools/my_list_to_kantoku.py"],
      "enabled": true }
  ] }
```

- `name` は一意。出力先 `catalog/<name>.json` のファイル名にもなる。
- 読み込み用プログラムは独立した別プログラム（本体とは別プロセス・別リポジトリ可、言語自由）。
  同梱の読み込み用プログラム `awesome-free-ai-apis` は RitOnchain/awesome-free-ai-apis 専用の一実装に過ぎない。別のリストには、そのリスト名を付けた別の読み込み用プログラムを用意して定義に追加する。

### 1.2a 読み込み用プログラムの契約

- 起動: `program args... --out <一時ファイル>`（本体が `--out` を付与）。stdin は閉じる。
  環境変数 `KANTOKU_CATALOG_NAME=<name>`。API キーは渡さない。
- 出力: `--out` に正規化スキーマ（§1.3）の JSON を書く。`--out` を無視して stdout に JSON を書いた場合もそれを採用。
- 終了コード: 0 成功 / 0 以外は失敗（既存の `catalog/<name>.json` はそのまま保持）。stderr は設定ダイアログに表示。
- タイムアウト超過はプロセスツリーごと終了し失敗扱い。

### 1.2b 設定ダイアログ「カタログ」タブ

- `catalog_loaders.json` を読み、`name` の一覧（最終更新日時・件数・最終結果）を表示。
- 操作: 「選択したものを読み込み」「全部読み込み」（`enabled` のもののみ、順次実行）、「定義ファイルを開く」「再読込」。
- 各読み込みの流れ: プログラム実行 → スキーマ検証 → 前回との差分（追加／削除／limit 変更）を表示 →
  確定で `catalog/<name>.json` を原子的に置換 → 全カタログを再マージして内部カタログを再読込（再起動不要）。
- 複数カタログに同じ provider `id` がある場合は `catalog_loaders.json` の並び順で先勝ち、`providers.override.json` が最優先。

### 1.3 正規化スキーマ（`.kantoku/catalog/<source>.json`）

```jsonc
{ "id": "groq",
  "name": "Groq",
  "endpoints": { "openai": "https://api.groq.com/openai/v1", "anthropic": null },
  "auth": { "type": "bearer", "env": "GROQ_API_KEY", "key_url": "...",
            "signup": "email", "card": false, "phone": false, "anonymous": false },
  "url_params": [],                       // 例: Cloudflare は ["account_id"]
  "limits": { "rpm": 30, "rpd": 1000, "tpd": 200000, "raw": "30 RPM; ..." },
  "models": [{ "id": "llama-3.3-70b-versatile", "ctx": 131072,
               "tools": true, "vision": false, "tier": "strong" }],
  "trust": { "source": "awesome-free-ai-apis", "verified": "2026-12-10",
             "flags": ["models-unconfirmed"] } }
```

- 数値 limit は読めた範囲のみ。読めなければ `raw` のみ保持し、実測で学習（§3.2）。
- `env` 名は `id` を大文字化して `_API_KEY` を付与（Adapter で上書き可）。
- `auth.key_prefix`（任意）は鍵入力欄の形式ヒント（例 `"sk-"`）。
- `pricing`（任意、USD / 100万トークン）: `{ "input": 0.5, "output": 1.5,
  "free_tier": true, "credit_trial": false, "expires": false, "raw": "..." }`。
  `models[].pricing` と provider / model 単位の明示 `free` も書ける。
- `free` 分類（provider と model ごと）: `"full"` / `"trial"` / `"limited"` /
  `"unknown"`。規則（`catalog::classify_free`）:
  1. 明示 `free`（model → provider → pricing.free の順）が最優先。
  2. 期限付き・一回限りの無料クレジット（`credit_trial` / `expires`）→ `trial`。
  3. サインアップにカードまたは電話が必要 → `limited`。
  4. 有料価格が無い（全価格が 0 か未指定。`free_tier` があれば有料枠があっても可）、
     モデルが 1 つ以上、期限/クレジット無し → `full`。
  5. それ以外 → `unknown`。
  構造化フィールドが無く raw テキストだけの場合は、
  "trial" / "credit" / "expire" を含めば `trial`、"card" / "phone" を含めば
  `limited` とするヒントを使う。

### 1.4 ユーザ上書き `~/.kantoku/providers.override.json`

`enabled`, `priority`, `api_key_spec`（既存のキー解決仕様に準拠）, `url_params`, `models.allow/deny`,
`tier` 上書き。カタログ更新で消えない。

### 1.5 更新と安全性

- 更新は差分（追加／終了／limit 変更）を表示し承認で反映。自動承認は opt-in。
- `https` のみ。`base_url` のホストが前回から変わったプロバイダは鍵を送る前に再承認。
- 記述フィールド（notes 等）は UI 表示専用。LLM に渡さない。
- API キーは `%USERPROFILE%\.kantoku\private\api_keys.json`（POSIX: `$HOME/.kantoku/private/api_keys.json`、`{"schema_version":1,"keys":{"<providerId>":"<key>"}}`）に保存し、設定では `key:<providerId>` で参照する。このフォルダは全エージェントツールが常に拒否する（権限ツリーにも locked で表示され、解除できない）。

## 2. オンボーディング UX

- 一覧フィルタ: カード不要 / 電話不要 / Anthropic 互換 / ツール対応 / 匿名可。
- 各行: `key_url` を開く、鍵入力、環境変数検出済み表示。
- 鍵投入後に能力プローブ: `/models`、1 トークン応答、ツール呼び出し 1 回、ストリーミング。
  結果は `capability_cache.json` に保存し、カタログ自己申告より優先。
- 匿名可プロバイダは鍵なしで既定有効。
- ユーザが選ぶのはプール: `free-strong` / `free-fast` / `free-vision` / `local-only` / カスタム。

### 2.1 統一プロバイダリスト `provider.list`

GUI / RPC のプロバイダリストは `provider.list` 1 本に統合する（`catalog.providers`
は設定ダイアログの Catalog タブ専用として残す）。

- 組み込み（`opencode` / `opencode-go` / `openai` / `anthropic`）とカタログ取り込みを
  同じ形のエントリで返す: `{id, label, kind: "openai"|"anthropic", baseUrl,
  models[], apiKeySpec, origin: "builtin"|"catalog:<name>", catalogId,
  auth: {kind: "opencode"|"key"|"cred"|"env"|"anonymous", status, keyUrl, setupHint},
  free, usable, unusableReason?}`。
- 組み込み provider の定義は C++ に直書きせず `config/builtin-providers.json`
  から読み込む（ビルド時に埋め込み、`<config_dir>/builtin-providers.json` が
  あればそちらを優先）。`headers` オブジェクトで provider 固有のリクエスト
  ヘッダを宣言でき、値の `{session_id}` は送信時にセッション ID へ置換される
  （OpenCode の `x-opencode-session` など）。
- 組み込みの認証: `opencode` / `opencode-go` は既定で `opencode:` 仕様のまま。
  生キーを貼り付けた場合のみ `api_keys.json`（`key:<id>`）へ保存する。`openai` /
  `anthropic` も貼り付けキーは `key:<id>` へ保存し、`env:` / 旧 `cred:` は
  引き続き解決する（`cred:kantoku-<id>` は起動時に一度だけ移行）。
  取り込み側は `key:<id>` または匿名。
- 衝突時: 組み込み id が勝ち、カタログ側は `<id>~<source>` の接尾辞付き別エントリ。
- usable の定義（ユーザ決定、これ以外は無い）: カタログが「API キー不要（匿名）」
  と言っている、または `api_keys.json` にそのキーがある。組み込みは認証が解決
  できること（opencode 仕様が解決可能、または cred/env/key が存在）。
  **環境変数と probe 結果は usable に影響しない**（probe はバッジ表示のみ、
  env 変数検出はヒント表示のみ）。
- 新規セッションダイアログは既定で usable のみを「Built-in / Free (catalog)」で
  グループ表示し、`fully free` バッジを付ける。"show all" で使えないものも
  理由付き（"API key needed" + Catalog タブへ飛ぶボタン）で表示する。
- エージェント実行: セッションの provider/model は `agent.prompt` に渡り、
  カタログのプロバイダ id は kind / baseUrl / キーへ解決される
  （`provider.resolve` と同じ規則）。

### 2.1 「完全無料」判定と使える provider

`catalog::classify_free()`（`src/core/catalog/catalog.h`）が provider / model ごとに 4 段階で返す:

- `full`（完全無料 / fully free）: 支払い方法・有料 tier 不要で、記載モデルに有料価格がなく、無料枠に期限もクレジット trial もない（匿名または鍵のみで登録可）。
- `trial`: 期限付き / 一度きりの無料クレジット。
- `limited`: 日次・RPM 制限付きでカードまたは電話が必要な無料 tier。
- `unknown`: 情報不足。

規則: カタログの明示 `free`（provider / model / pricing.free）が最優先。次に期限付き・一度きりクレジット → `trial`、カード/電話必須 → `limited`、記載モデルが全て無料（価格ゼロ/未記載）で 1 つ以上モデルがあり期限なし → `full`、それ以外は `unknown`。UI は `full` に緑の「完全無料 / Fully free」バッジを出す（カタログタブ・New Session の両方）。

**使える（usable）の規則**（ユーザ決定、これ以外は無い）:

`usable = カタログが鍵不要（匿名）と言っている || api_keys.json に鍵がある`

環境変数の検出と能力プローブの結果は usable を変えない（表示バッジ・ヒントのみ）。組み込み provider（opencode / opencode-go / openai / anthropic）は既存の認証（OpenCode 認証、`cred:`、`env:`、`key:`）が解決できれば usable。`provider.list` が両者を共通の entry 形（`origin`, `auth{kind,status,setupHint}`, `free`, `usable`, `unusableReason`）で返し、New Session ダイアログ・`/provider`・`/models`・カタログタブは同じ形を使う。New Session は既定で usable のみを「Built-in / Free (catalog)」にグループ表示し、「すべて表示」で使えないものを理由付き無効表示にする。モデル選択は選択 provider のモデル（プローブ済み優先）に追従する。

## 3. ルーター

### 3.1 候補の絞り込み（ハード条件）

ツール必須・必要コンテキスト長（現在履歴 + max_tokens）・画像の有無・プールの最低ティア。

### 3.2 動的状態

- 予算: RPM/RPD/TPD のトークンバケット。`x-ratelimit-*` / `retry-after` で上書き学習。
- ヘルス: 連続失敗数、p50 レイテンシ、サーキットブレーカー（open 60s → half-open）。

### 3.3 選択

`score = tier_weight × fit × budget_ratio × health / latency`。
**スティッキー**: 現担当が使える限り継続（prompt cache と文体の一貫性のため）。

### 3.4 エラー分類と動作

| error_class | 動作 |
|---|---|
| rate_limit | retry-after まで当該候補を除外、次候補へ |
| quota_exhausted | 当日（UTC 日替わり or 学習値）除外 |
| auth | 除外しユーザ通知 |
| context_overflow | 再適合（§4.3）後、同候補 or 大窓候補 |
| server / network | ブレーカー加算、次候補 |
| bad_tool_format | 1 段上のティア or テキストツールモードで再試行 |

ストリーミング途中の失敗: テキストのみなら部分応答を保持し「続きから」で次候補へ。
ツール呼び出し途中なら当該ターンを破棄して再試行。

## 4. セッション継続性

### 4.1 正規形メッセージ（実装済み: §6 Step 1）

`LlmMessage` は `content`（後方互換）に加えて `blocks` を持つ。
ブロック種別: `text`, `tool_use{id,name,input}`, `tool_result{tool_use_id,content,is_error}`,
`image{media_type,data}`, `thinking{text}`。
正本は内部形式で、送信時に方言へ変換する（`message_codec`）。

### 4.2 方言変換規則

- ツール呼び出し ID: 内部 ID → `[A-Za-z0-9_-]{1,64}` に正規化（必要時ハッシュ）。
  同一リクエスト内で tool_use / tool_result の対応を保つ。
- `thinking` は他社へは送らない（Anthropic 同士でも署名がないため送らない）。
- OpenAI: assistant の `tool_use` → `tool_calls[]`、`tool_result` → `role:"tool"` メッセージ。
- Anthropic: `tool_result` は `role:"user"` の `content[]` に集約、連続同一ロールは結合、
  先頭は user で始まるよう補正。
- ネイティブツール非対応モデル: `tool_use`/`tool_result` を `[tool_call name=...]` 形式テキストに展開
  （`flatten_tools` オプション）。
- 孤立した `tool_use`（対応する result が無い）は合成エラー result を補う。

### 4.3 コンテキスト再適合

セッションは「状態メモ」（目的・決定事項・作業中ファイル・TODO）を常時更新し、
切替先の窓が小さければ古いターンを状態メモ + ローリング要約に置換。

### 4.4 引き継ぎ注入

モデル非依存のシステムプロンプトとし、切替時に一行だけ追加:
`(note: a different model continues from here; rely on the state memo above)`

### 4.5 UI

メタデータバーに現担当、チャットに `⇄ groq/llama-3.3 → cerebras/qwen3 (429)` 区切り線。
ピン留めで固定可能。

### 4.6 品質ガード

空応答・ツール JSON 不正・反復を検出したら上位ティアで再試行。
書き込み系ツールを含むターンにはプールの最低ティアを設定可能。

## 5. 永続化ファイル

| ファイル | 内容 |
|---|---|
| `catalog_loaders.json` | カタログ名と読み込み用プログラムの対リスト |
| `catalog/<source>.json` | 正規化キャッシュ |
| `providers.override.json` | ユーザ上書き |
| `capability_cache.json` | プローブ実測 |
| `router_state.json` | 予算・ヘルス（再起動跨ぎ） |
| `%USERPROFILE%\.kantoku\private\api_keys.json` | API キー（`key:<providerId>` 参照）。全エージェントツールから常に拒否 |

## 6. 実装ステップ

1. **正規形メッセージと方言コーデック**（`src/core/llm/message_codec.*`）— 完了
2. `catalog_loaders.json` による読み込み実行器・検証・マージ・再読込（本体）と設定ダイアログ「カタログ」タブ、読み込み用プログラム `awesome-free-ai-apis`（別プログラム）
3. オンボーディング UI と能力プローブ
4. ルーター（プール・予算・ヘルス・エラー分類・スティッキー）。`provider.cpp` のリトライを吸収
5. 状態メモ・ローリング要約・切替注入・UI 表示
