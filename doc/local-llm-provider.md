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

## 2. 同梱の `local-llm-apis` カタログを使う

Kantoku には `local-llm-apis` カタログが同梱されています。

- `ollama` — `http://127.0.0.1:11434/v1`
- `comfyui` — `http://127.0.0.1:8188/v1`（**OpenAI 互換拡張が必要**）

1. **Settings → Catalog** を開く
2. `local-llm-apis` を **Load / Reload**
3. **New Session** で provider `Ollama (local)` または
   `ComfyUI (local, OpenAI-compatible)` を選択

ComfyUI の標準 API は `/prompt` などのワークフロー API で、OpenAI の
`/v1/chat/completions` ではありません。同梱の ComfyUI 定義は OpenAI 互換拡張
`comfyui-openai-api` を前提にしています。

- 拡張本体は `{app}\misc\comfyui-openai-api` に同梱されています。
- ComfyUI 側の `custom_nodes` にコピーして ComfyUI を再起動してください。
- この拡張が提供するのは `/v1/models` と `/v1/images/generations`（画像生成）で、
  チャット用の `/v1/chat/completions` ではありません。Kantoku の現在の provider
  実行層はチャット専用のため、ComfyUI をチャットモデルとして選ぶと失敗します。
  画像生成として使うには、ComfyUI 用の専用ツール（`/v1/images/generations` を呼ぶ）
  が必要です。

## 3. 手動でカタログ provider を作る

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

## 4. 読み込む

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
