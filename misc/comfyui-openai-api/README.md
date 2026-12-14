# ComfyUI OpenAI-compatible API

ComfyUI 本体に **OpenAI 互換の画像生成エンドポイント** を追加するカスタムノードです。
キャンバス上のノードは増えず、ComfyUI の HTTP サーバー（通常 `127.0.0.1:8188`）に `/v1/*` を足すだけです。

- 追加パッケージ不要（aiohttp は ComfyUI に同梱）
- Open WebUI / SillyTavern / LibreChat / `openai` Python SDK などの
  「OpenAI API の画像生成」に対応したクライアントからそのまま使える

## エンドポイント

| メソッド | パス | 内容 |
|---|---|---|
| GET | `/v1/models` | 利用できるモデル一覧 |
| GET | `/v1/models/{id}` | モデル1件 |
| POST | `/v1/images/generations` | 画像生成 |

対応フィールド（`/v1/images/generations`）:

| フィールド | 既定 | 説明 |
|---|---|---|
| `prompt` | （必須） | プロンプト |
| `model` | `default_model` | `config.json` の `models` のキー |
| `n` | 1 | 枚数（`max_batch` まで） |
| `size` | モデルの `default_size` | `"1024x1024"` 形式。16 の倍数に丸め |
| `response_format` | `b64_json` | `b64_json` または `url` |
| `seed` | ランダム | 再現用 |
| `negative_prompt` | なし | 拡張（ネガティブ対応モデルのみ） |
| `steps` / `cfg` / `sampler` / `scheduler` / `denoise` | モデル設定 | 拡張（上書き） |

返り値は OpenAI 形式です（`created`, `data[].b64_json` または `data[].url`、`model`、`seed`、`size`）。

## 使い方

### curl

```bash
curl -s http://127.0.0.1:8188/v1/models

curl -s -X POST http://127.0.0.1:8188/v1/images/generations \
  -H "Content-Type: application/json" \
  -d '{"model":"z-image-turbo","prompt":"a red apple on a wooden table, soft light","size":"1024x1024","n":1}' \
  | python -c "import sys,json,base64;d=json.load(sys.stdin)['data'][0]['b64_json'];open('out.png','wb').write(base64.b64decode(d))"
```

### openai Python SDK

```python
from openai import OpenAI

client = OpenAI(base_url="http://127.0.0.1:8188/v1", api_key="not-needed")
result = client.images.generate(
    model="z-image-turbo",
    prompt="a red apple on a wooden table, soft light",
    size="1024x1024",
    n=1,
)
print(result.data[0].b64_json[:40])
```

`api_key` は `config.json` の `api_key` が空なら何でも構いません（認証なし）。

### Open WebUI から使う場合

設定 → 画像生成 → エンジンを「OpenAI」にして

- Base URL: `http://127.0.0.1:8188/v1`
- API Key: `not-needed`
- モデル: `z-image-turbo` など

## 設定（`config.json`）

```json
{
  "default_model": "z-image-turbo",
  "max_batch": 4,
  "timeout_seconds": 600,
  "poll_interval_seconds": 0.25,
  "api_key": "",
  "comfyui_base_url": "",
  "models": {
    "z-image-turbo": {
      "workflow": "z_image_turbo.json",
      "default_size": "1024x1024",
      "steps": 8, "cfg": 1.0,
      "sampler": "res_multistep", "scheduler": "simple"
    }
  }
}
```

- `api_key`: 空なら認証なし。値を入れると `Authorization: Bearer <key>` が必須になります。
- `comfyui_base_url`: 内部で `/prompt` を叩く URL。空なら自動（`127.0.0.1:<port>`）。
- 設定はリクエスト毎に読み直すので、`config.json` の編集は **再起動不要**。
  workflow JSON の差し替えも同様。ただしノード自体を追加/削除したときは再起動が必要。

### モデルを増やす

1. ComfyUI でワークフローを組む → 「API 形式で保存」（または `workflows/` の既存 JSON をコピーして編集）
2. `workflows/my_model.json` として保存
3. `config.json` の `models` に追記:

```json
"my-model": {
  "workflow": "my_model.json",
  "default_size": "1024x1024",
  "steps": 20, "cfg": 7.0
}
```

ワークフロー側の自動判定:

- サンプラー（`KSampler` / `KSamplerAdvanced`）の `positive` / `negative` に繋がった
  `CLIPTextEncode` にプロンプトを差し込みます
- `latent_image` に繋がった `Empty*LatentImage` の `width` / `height` / `batch_size` を差し替えます
- `seed` も差し替えます

それ以外（LoRA の切替、ControlNet 等）は JSON 側で固定してください。

## 注意

- ComfyUI のキューをそのまま使うため、**同時リクエストは1件ずつ直列実行**されます
- 生成待ちの上限は `timeout_seconds`（既定 600 秒）
- サイズは 16 の倍数に丸められます
- 外部公開する場合は `api_key` を設定し、ComfyUI 側も `--listen` と認証を検討してください

## 同梱モデル

| モデル ID | ベース | 既定サイズ | 目安 |
|---|---|---|---|
| `z-image-turbo` | Z-Image Turbo (qwen_3_4b + ae.safetensors) | 1024x1024 | 8 steps / cfg 1.0 |
| `dreamshaper-xl-lightning` | DreamShaper XL Lightning | 1024x1024 | 6 steps / cfg 2.0 |
| `sd15` | SD 1.5 pruned emaonly | 512x512 | 25 steps / cfg 7.0 |

RTX 2060 (6GB) 実測: 512x512 で SD1.5 約6秒、SDXL Lightning 約16秒、Z-Image Turbo 約31秒。
