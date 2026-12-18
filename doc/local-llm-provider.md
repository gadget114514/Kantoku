# ローカル LLM プロバイダの追加

Kantoku は OpenAI 互換 API を話すローカル LLM を **カタログ provider** として追加できます。
loopback（`127.0.0.1` / `localhost` / `[::1]`）に限り `http://` を許可します。

## 1. ローカルサーバーを起動する

| ツール | 既定の OpenAI 互換 URL | モデル例 |
| --- | --- | --- |
| Ollama | `http://127.0.0.1:11434/v1` | `llama3.1` |
| LM Studio | `http://127.0.0.1:1234/v1` | LM Studio のモデル ID |
| vLLM | `http://127.0.0.1:8000/v1` | サーバーにロードしたモデル |

Ollama の例:

```powershell
ollama serve
ollama pull llama3.1
```

## 2. 同梱の `local-llm-apis` カタログを使う（Ollama）

Kantoku には `local-llm-apis` カタログが同梱されています。

- `ollama` — `http://127.0.0.1:11434/v1`

1. **Settings → Catalog** を開く
2. `local-llm-apis` を **Load / Reload**
3. **New Session** で provider `Ollama (local)` を選択

## 3. ComfyUI（組み込みプラグイン）

ComfyUI は LLM provider ではなく、組み込みプラグイン `comfyui` が公開する
`comfyui` ツールで native API（`POST /prompt` → `/history/{id}` → `/view`）を
呼び出します。プラグイン機構の詳細は [`doc/plugins.md`](plugins.md) を参照してください。

1. ComfyUI を起動（既定 `http://127.0.0.1:8188`）
2. **Settings → Display** で **Enable ComfyUI plugin** をオン、または `config.json` に
   `"plugins": { "comfyui": { "enabled": true } }`（従来の `"comfyuiEnabled": true` も可）を設定（既定はオフ）
3. `misc/comfyui-workflows/` に API 形式の workflow JSON を置く
   - `z_image_turbo.json` / `sdxl_lightning.json` / `sd15.json` を同梱
4. セッションで `comfyui` ツールを呼ぶ

```json
{ "action": "workflows" }
```

```json
{ "action": "config" }
```

```json
{ "action": "config", "baseUrl": "http://127.0.0.1:8188" }
```

`action: "config"` で接続先を取得／変更できます（`config.json` の
`comfyuiBaseUrl` に保存）。

```json
{
  "action": "generate",
  "prompt": "a red apple on a wooden table",
  "workflow": "z-image-turbo",
  "size": "1024x1024"
}
```

生成画像は `out/comfyui/` に保存されます。workflow の `CLIPTextEncode`、
`Empty*LatentImage`、`KSampler` にプロンプト・サイズ・seed などが差し替えられます。

## 4. 手動でカタログ provider を作る

`%LOCALAPPDATA%\Kantoku\catalog\local.json` を作成します（`LOCALAPPDATA` が無い環境では
`~/.kantoku/catalog/local.json` など、Kantoku の config dir 配下）。

```json
{
  "schema_version": 1,
  "providers": [
    {
      "id": "ollama",
      "name": "Ollama (local)",
      "endpoints": {
        "openai": "http://127.0.0.1:11434/v1",
        "anthropic": null
      },
      "auth": {
        "type": "bearer",
        "anonymous": true,
        "env": "",
        "key_url": "",
        "signup": "local",
        "card": false,
        "phone": false
      },
      "models": [
        { "id": "llama3.1", "tools": true, "vision": false }
      ],
      "trust": { "source": "local", "flags": [] }
    }
  ]
}
```

- `auth.anonymous: true` で API キー不要。
- モデルを増やす場合は `models` に `{ "id": "...", "tools": true, "vision": false }` を追加。
- カスタムポートは `endpoints.openai` を変更。

## 5. 読み込む

1. Kantoku の **Settings → Catalog** を開く
2. **Reload**（または Kantoku を再起動）
3. **New Session** で provider `Ollama (local)`、model `llama3.1` を選択

## 注意

- 組み込みの `openai` preset は、セッション実行時に base URL を
  `https://api.openai.com/v1` に戻すことがあります。ローカル LLM は
  **カタログ provider** として追加してください。
- `http://` は loopback のみ許可されます。LAN 上の別マシンやリモートは `https://` が必要です。
- ツール呼び出し（function calling）への対応はモデル依存です。`tools: true` は
  そのモデルが対応している場合に設定してください。
