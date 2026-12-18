# Kantoku ツールプラグイン

Kantoku のエージェントツールは、コアの組み込みツール（`read` / `write` / `edit` / `bash` / `progress` など）と、**プラグイン**から登録されるツールに分かれています。

プラグインは **「フォルダ + `plugin.json` + 実装ファイル」** の形式です。`PluginHost`（`src/core/plugins/plugin_host.cpp`）がプラグインフォルダを検索し、`plugin.json`（プラグイン情報）を読み込んで、次の実装をプラグインとして登録します。

| 実装 | 形式 | 実行方式 |
| :--- | :--- | :--- |
| 共有ライブラリ | `.dll`（Windows）/ `.so`（Linux）/ `.dylib`（macOS） | ホストプロセス内に読み込み、C ABI で呼び出し |
| 実行ファイル | `.exe` など | ツール呼び出しごとにサブプロセスとして直接起動（stdio JSON） |
| スクリプト | `.py` / `.js` / `.mjs` / `.cjs` / `.ps1` / `.sh` / `.bash` / `.rb` / `.pl` / `.lua` / `.bat` / `.cmd` | インタプリタ経由でサブプロセス起動（stdio JSON） |

ComfyUI ツールは共有ライブラリプラグインとして [`src/plugins/comfyui/`](../src/plugins/comfyui/)（`plugin.json` + `comfyui_plugin.cpp` → `comfyui.dll`）に実装されています。

---

## 1. プラグインフォルダの検索

`PluginHost` は次のルートを優先順に検索します（後者が同じ ID を上書き）。

| 優先度 | ルート | `PluginInfo.source` |
| :--- | :--- | :--- |
| 1（低） | 実行ファイル隣の `plugins/`（例: `kantoku.exe` と同じ場所の `plugins/`） | `"bundled"` |
| 2 | `<config-dir>/plugins/`（Windows: `%LOCALAPPDATA%\Kantoku\plugins`、Linux: `~/.config/Kantoku/plugins` など） | `"config"` |
| 3（高） | `<data-dir>/plugins/`（通常 `<workspace>/.kantoku/plugins`） | `"data"` |

各ルート配下は再帰的に検索され、`plugin.json` を持つフォルダが 1 プラグインとして読み込まれます。

```
plugins/
  comfyui/
    plugin.json
    comfyui.dll        （または comfyui.so / comfyui.dylib）
  weather/
    plugin.json
    weather.dll
  translator/
    plugin.json
    translator.py
```

同じ ID のプラグインは後ろのルートのものに置き換わります。登録時点で既存ツール（コアツールや先に登録されたプラグインのツール）と名前が衝突するツールは登録されず、警告が記録されます。

---

## 2. `plugin.json`（プラグイン情報）

例（DLL プラグイン）:

```json
{
  "schema_version": 1,
  "id": "weather",
  "name": "Weather",
  "description": "Look up weather forecasts",
  "version": "1.0.0",
  "enabled": true,
  "entry": "weather.dll",
  "tools": [
    {
      "name": "weather_forecast",
      "description": "Get the current forecast for a city.",
      "parameters": {
        "type": "object",
        "properties": {
          "city": { "type": "string", "description": "City name" }
        },
        "required": ["city"],
        "additionalProperties": false
      },
      "writesFiles": false,
      "sideEffects": false
    }
  ]
}
```

例（Python スクリプトプラグイン）:

```json
{
  "schema_version": 1,
  "id": "translator",
  "name": "Translator",
  "version": "1.0.0",
  "enabled": true,
  "entry": "translator.py",
  "interpreter": ["python", "-u"],
  "args": ["--strict"],
  "env": { "TRANSLATOR_API_KEY": "${TRANSLATOR_API_KEY}" },
  "cwd": ".",
  "timeoutMs": 30000,
  "tools": [
    {
      "name": "translate",
      "description": "Translate text.",
      "parameters": {
        "type": "object",
        "properties": { "text": { "type": "string" } },
        "required": ["text"]
      }
    }
  ]
}
```

### フィールド

| フィールド | 必須 | 説明 |
| :--- | :--- | :--- |
| `schema_version` | 任意 | 指定する場合は `1`。 |
| `id` | 必須 | プラグイン ID（`[A-Za-z0-9_-]+`）。プラグイン間で一意。 |
| `name` | 任意 | 表示名（省略時は `id`）。 |
| `description` | 任意 | 説明。 |
| `version` | 任意 | バージョン文字列（既定 `1.0.0`）。 |
| `enabled` | 任意 | 既定の有効状態（既定 `true`）。`config.json` の `plugins.<id>.enabled` で上書き可能。 |
| `entry` | 任意 | 実装ファイル。`plugin.json` からの相対パス（`.dll` / `.so` / `.dylib` / `.exe` / スクリプト）。省略時は同じフォルダにある候補ファイル 1 個を自動採用。 |
| `type` | 任意 | `"dll"` / `"executable"` / `"script"`。省略時は `entry` の拡張子から推論（`.dll/.so/.dylib` → DLL、`.exe` → 実行ファイル、既知のスクリプト拡張子 → スクリプト）。 |
| `interpreter` | 任意 | スクリプト用のインタプリタ。文字列または文字列配列（例: `["python", "-u"]`）。省略時は拡張子に応じた既定値（`.py` → `python` / `python3`、`.js` → `node`、`.ps1` → `powershell.exe -NoProfile -ExecutionPolicy Bypass -File` など）。 |
| `args` | 任意 | 実行ファイル／スクリプトへ追加する引数（文字列配列）。スクリプトではインタプリタ・スクリプトパスの後ろに付きます。 |
| `env` | 任意 | 追加の環境変数（文字列値のオブジェクト）。 |
| `cwd` / `workingDirectory` | 任意 | 作業ディレクトリ（既定は `plugin.json` のあるフォルダ）。相対パスはそのフォルダ基準。 |
| `timeoutMs` | 任意 | 1 回の実行のタイムアウト（ミリ秒、既定 60000、1000〜3600000）。プロセス型プラグインで使用。 |
| `tools` | 必須 | 公開するツール定義の配列（1 件以上）。DLL プラグインでもツール定義はここに記述します。 |

`entry` 省略時の自動採用候補は、フォルダ内の `.dll` / `.so` / `.dylib` / `.exe` / 既知のスクリプト拡張子を持つファイル（`plugin.json` を除く）です。複数ある場合や拡張子から種別を判定できない場合は、`entry`（と必要なら `type`）を明示してください。

### ツール定義

| フィールド | 必須 | 説明 |
| :--- | :--- | :--- |
| `name` | 必須 | LLM に公開するツール名（`[A-Za-z0-9_.:-]+`）。 |
| `description` | 任意 | ツールの説明。 |
| `parameters` | 任意 | JSON Schema オブジェクト（OpenAI/Anthropic の tools スキーマ）。 |
| `writesFiles` / `writes_files` | 任意 | `true` の場合はファイル書き込みを伴うツールとして扱われ、`readonly` モードや書き込み禁止時に除去されます（既定 `false`）。 |
| `sideEffects` / `side_effects` | 任意 | `true` の場合は副作用ツールとして扱われ、`readonly` と `plan` モードで除去されます。既定値は安全側の `true` です。読み取り専用 API などは明示的に `false` にしてください。 |
| `allowInPlan` / `allow_in_plan` | 任意 | `true` の場合は `sideEffects: true` や `writesFiles: true` のツールでも `plan` モードに残します（`readonly` では引き続き除去）。ファイル／フォルダを作成するプラグインツールは `writesFiles: true` と `allowInPlan: true` を指定し、`context` の `allowedWriteDirs` / `deniedDirs` に従って書き込んでください。組み込みの `write` / `edit` は `allowInPlan` を持たないため `plan` では利用できません。組み込みの `session` は `true` で、`plan` モードでも `publish`（出力ポート書き込み）ができます。 |
| `allowInReadonly` / `allow_in_readonly` | 任意 | `true` の場合は `readonly` モードの明示許可リストに残します（既定 `false`）。ただし `writesFiles: true` のツールは `readonly` では常に除去されます。組み込みでは `read` / `progress` / `suggest` / `bash`（読み取り専用コマンドホワイトリスト適用）が `true` です。 |

### 変数展開

`entry` / `interpreter` / `args` / `env` / `cwd` では次を展開できます。

- `${pluginDir}`: `plugin.json` のあるフォルダ
- `${dataDir}`: データディレクトリ（通常 `<workspace>/.kantoku`）
- `${workspace}`: ワークスペースルート
- `${configDir}`: ユーザー設定ディレクトリ
- `${ENV_NAME}`: 環境変数（例: `"${TRANSLATOR_API_KEY}"`。シークレットの直書きは避けてください）

---

## 3. DLL プラグイン（共有ライブラリ）

### ABI ヘッダー

[`src/core/plugins/plugin_abi.h`](../src/core/plugins/plugin_abi.h) が C ABI を定義します。Windows では `.dll`、Linux では `.so`、macOS では `.dylib` としてビルドします。

エクスポート必須シンボル（`extern "C"`、`KANTOKU_PLUGIN_EXPORT`）:

```c
uint32_t kantoku_plugin_abi_version(void);   // KANTOKU_PLUGIN_ABI_VERSION を返す
void*    kantoku_plugin_create(const kantoku_host_api* host); // 失敗時 NULL
void     kantoku_plugin_destroy(void* instance);
int32_t  kantoku_plugin_invoke(void* instance, const char* tool_name,
                               const char* arguments_json,
                               const char* context_json,
                               char** response_json); // 成功時 0
void     kantoku_plugin_free_string(char* text);
```

- `kantoku_plugin_create` は `kantoku_host_api` を**コピー**して保持してください（ホスト側の構造体ポインタは呼び出し中のみ有効です）。
- `kantoku_plugin_invoke` は `arguments_json`（JSON オブジェクト）と `context_json` を受け取り、`response_json` に `new[]` 等で確保した JSON 文字列を返します。返却文字列はホストが `kantoku_plugin_free_string` で解放します。
- ABI バージョン不一致・シンボル欠落・`create` 失敗の DLL は警告を出してスキップされます。

### ホストサービス API

`kantoku_host_api.call(host_ctx, method, params_json, out_buf, out_cap, out_len)` でホストのサービスを利用できます。2 回呼び出し方式です：

1. `out_buf = NULL, out_cap = 0` で呼ぶと、必要なバイト数（終端 NUL 含む）が `out_len` に入り `1` が返る。
2. そのサイズのバッファを用意して再度呼ぶと、JSON 結果が書き込まれ `0` が返る。

利用可能なメソッド:

| method | params | result |
| :--- | :--- | :--- |
| `http.send` | `method`, `url`, `headers: [[name, value], ...]`, `bodyBase64`, `timeoutMs` | `{ok, status, bodyBase64, error}` |
| `config.get` | `dataDir` | `{ok, document}`（`config.json` の中身） |
| `config.update` | `dataDir`, `patch`（オブジェクト） | `{ok, error?}`（`config.json` をロック付きでマージ保存） |
| `path.canonicalize` | `path` | `{ok, path, error?}`（セキュリティ判定用正規化パス） |

`PluginHostOptions.http` に HTTP クライアントが渡されている場合、`http.send` はそれを使用します（ComfyUI プラグインが利用）。

### DLL プラグインの戻り値

`kantoku_plugin_invoke` が返す JSON 文字列は、プロセス型プラグインの標準出力と同じ形式です：

成功:
```json
{ "ok": true, "content": "Tokyo: sunny, 22C" }
```

失敗:
```json
{ "ok": false, "error": "rate limited", "errorClass": "io_error", "nextActions": ["retry"] }
```

- `ok` は必須の真偽値。
- `ok: true` のとき `content` は文字列または任意の JSON。
- `ok: false` のとき `error` / `errorClass`（既定 `plugin_error`）/ `nextActions`（文字列配列）を返せます。
- JSON 不正や `ok` 欠落は `plugin_invalid_response`、`invoke` が非 0 を返した場合は `plugin_error` になります。

---

## 4. `.exe` / スクリプトプラグイン（プロセス型）

`.exe` およびスクリプトプラグインは、ツール呼び出しのたびにサブプロセスとして実行されます（シェルは介しません）。

- `.exe`: `argv = [entry, args...]`
- スクリプト: `argv = [interpreter..., entry, args...]`

標準入力へ次の JSON を書き込んで閉じ、標準出力に JSON を書いて終了します（標準エラーは失敗時の詳細として利用されます）。

### 入力（stdin）

```json
{
  "protocol": "kantoku-tool-plugin",
  "protocolVersion": 1,
  "plugin": "translator",
  "tool": "translate",
  "arguments": { "text": "hello" },
  "context": {
    "workspace": "D:\\work\\project",
    "dataDir": "D:\\work\\project\\.kantoku",
    "sessionId": "sess_...",
    "pluginDir": "D:\\work\\project\\.kantoku\\plugins\\translator",
    "allowedDirs": [],
    "allowedReadDirs": [],
    "allowedWriteDirs": [],
    "deniedDirs": []
  }
}
```

### 出力（stdout）

DLL プラグインと同じ形式（`{ "ok": true, "content": "..." }` / `{ "ok": false, "error": "...", "errorClass": "...", "nextActions": [...] }`）。

起動失敗・タイムアウト・非 0 終了・不正な JSON はそれぞれ `plugin_unavailable` / `plugin_timeout` / `plugin_error` / `plugin_invalid_response` としてモデルへ返されます。

---

## 5. 有効・無効の設定

`config.json` の `plugins` オブジェクトでプラグイン単位に有効・無効を切り替えられます。

```json
{
  "plugins": {
    "comfyui": { "enabled": true },
    "weather": { "enabled": false }
  }
}
```

- `plugins.<id>.enabled` が最優先。記載がなければ `plugin.json` の `enabled`（既定 `true`）に従います。
- 簡略化として `"plugins": { "weather": false }` のような真偽値も受け付けます。
- 切り替えは `agent.prompt` 実行ごとに有効なツール一覧へ反映されます。プラグインフォルダの追加・`plugin.json` の変更・DLL の差し替えは、GUI のワークスペース切替／再起動、または CLI の再起動時に再読み込みされます。

### ComfyUI プラグイン

`src/plugins/comfyui/` が組み込み（同梱）プラグイン `comfyui` です。

- `src/plugins/comfyui/plugin.json` にプラグイン情報と `comfyui` ツールのスキーマ・`sideEffects: true` を定義。
- `src/plugins/comfyui/comfyui_plugin.cpp` を共有ライブラリ `comfyui.dll`（POSIX では `comfyui.so` / `comfyui.dylib`）としてビルドし、実行ファイル隣の `plugins/comfyui/` へステージします。
- 既定は無効（`enabled: false`）。**Settings → Display → Enable ComfyUI plugin** または `config.json` の `"plugins": { "comfyui": { "enabled": true } }` で有効化します。従来の `"comfyuiEnabled": true` もエイリアスとして動作します。
- 使い方は [`doc/local-llm-provider.md`](local-llm-provider.md) を参照してください。

---

## 6. 安全上の注意

- DLL プラグインはホストプロセス内で任意コードを実行します。`.exe` / スクリプトプラグインはユーザー権限でサブプロセスを起動します。信頼できるプラグインだけを配置してください。
- プラグイン読み込み時の問題（JSON 不正、entry 不在、DLL ロード失敗、ABI 不一致、ツール名衝突など）は警告として GUI ではログ（`kantoku-gui.log`）、CLI では標準エラーへ出力され、そのプラグイン／ツールはスキップされます。
- `writesFiles` / `sideEffects` により、`readonly` モードでは `allowInReadonly` の付いた非書き込みツールのみが残り、`plan` モードでは書き込み・副作用ツールが `allowInPlan: true` の明示オプトインがない限り除去されます。プロセス型プラグインは既定で `sideEffects: true` です。`plan` モードではコアの `write` / `edit` は使えませんが、`allowInPlan: true` を付けたプラグインツールは `context` の書き込み許可フォルダ範囲でフォルダ／ファイルを作成できます。組み込みでは `session` のポート書き込みと `bash` の読み取り専用コマンドホワイトリスト（`ls`, `cat`, `rg`, `git status/diff` など）が許可されます。`readonly` モードでは `read` / `progress` / `suggest` / `bash`（読み取り専用コマンドのみ）だけが使えます。
