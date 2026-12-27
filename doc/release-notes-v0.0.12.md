# Kantoku v0.0.12 リリースノート

> このリリースは v0.0.11 の後継ビルドです。起動時のデータ保存先を直します。

## 修正
- **読み取り専用のフォルダから起動しても動くようにしました。** v0.0.11 では、`--dir` を付けずに起動すると、カレントディレクトリに `.kantoku` を作っていました。Visual Studio のフォルダ（`C:\Program Files\...`）から起動すると、WebView2 のデータを書けず、起動に失敗していました。
- `--dir` も `--data-dir` も指定しない起動では、作業フォルダを `%USERPROFILE%\.kantoku\workspace` にします。データは `%USERPROFILE%\.kantoku\workspace\.kantoku` に入ります。
- `--dir` や `--data-dir` を指定した起動は、これまでどおりです。

## 注意
- 作業フォルダが変わるので、カレントディレクトリで以前使っていた `.kantoku` のセッションは、この起動では表示されません。必要なら `--dir <そのフォルダ>` で起動してください。

## テスト
- GUI（Release）: ビルド成功。`C:\Program Files` を作業フォルダにした `--smoke-test` が終了コード 0 で完了し、データが `%USERPROFILE%\.kantoku\workspace\.kantoku` に作られることを確認。
- RPC・recall・Web のテストは、v0.0.11 から変えていません。
