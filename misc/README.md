# misc

## `comfyui-workflows`

ComfyUI の native API（`POST /prompt` → `/history/{id}` → `/view`）で使う
API 形式のワークフロー JSON です。

- `z_image_turbo.json` — `z-image-turbo`（既定）
- `sdxl_lightning.json` — `dreamshaper-xl-lightning`
- `sd15.json` — `sd15`

Kantoku の `comfyui` ツールは、`prompt` / `negativePrompt` / `size` / `n` /
`seed` / `steps` / `cfg` / `sampler` / `scheduler` をワークフローの
`CLIPTextEncode`・`Empty*LatentImage`・`KSampler` に差し替えて実行します。

```json
{ "action": "generate", "prompt": "a red apple", "workflow": "z-image-turbo" }
```

接続先は `comfyui` ツールで変更できます（`config.json` の `comfyuiBaseUrl` に保存）。

```json
{ "action": "config", "baseUrl": "http://127.0.0.1:8188" }
```

生成画像は `out/comfyui/` に保存されます。`action: "workflows"` で利用できる
ワークフロー一覧を確認できます。

ワークフローを追加する場合は、ComfyUI で「API 形式で保存」した JSON を
`misc/comfyui-workflows/` に置いてください。ワークフロー名はファイル名
（拡張子なし）です。
