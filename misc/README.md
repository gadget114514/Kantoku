# misc

## `comfyui-openai-api`

ComfyUI 用の OpenAI 互換 **画像生成** API 拡張です。

- ComfyUI の `custom_nodes/comfyui-openai-api` にコピーして ComfyUI を再起動します。
- `http://127.0.0.1:8188/v1/models` と
  `http://127.0.0.1:8188/v1/images/generations` を提供します。
- チャット用の `/v1/chat/completions` は提供しません。

Kantoku の `local-llm-apis` カタログでは ComfyUI を OpenAI 互換 provider として
定義していますが、現在の Kantoku の provider 実行層はチャット専用です。画像生成には
専用ツールが必要です。
