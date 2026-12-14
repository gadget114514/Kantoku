# publish / graph が機能していない件（調査メモ）

> 注: 当時 `first_publish` と呼んでいた条件は、現在 `every_publish` に改名済みです（旧名は互換 alias）。本メモの「first_publish が一度きりのイベント」という記述は当時の誤解です。

- 日付: 2026-12-14
- 対象: `D:\temp\ktktest`、Session `sess_3fd939be05e3b1_0`(A) → `sess_3fd9857e106bfc_1`(Main2)
- 結論: **グラフは UI 上は開いているが、データフローが一度も発火していない。** 原因は「口が用意されているのに誰も開けていない」状態。

---

## 1. 症状

GUI の `rightTab` は両セッションとも `graph` になっている（`.kantoku/gui-state.json`）。
しかし `.kantoku/graph.json` のエッジは 1 本だけで、`outputVersion` は双方 0 のまま。

```json
{
  "edges": [
    {
      "from": "sess_3fd939be05e3b1_0.out.summary",
      "to": "sess_3fd9857e106bfc_1.in.instructions",
      "when": "first_publish"
    }
  ]
}
```

→ `first_publish` が発生しない限りエッジは動かない。そして **`first_publish` は一度も発生していない**。

---

## 2. 実測（ログによる裏取り）

`kantoku-core-rpc` のメソッド一覧には publish 系が存在する（`.kantoku/logs/kantoku-gui.log:3`）。
にもかかわらず、実際の呼び出し回数は以下のとおり **すべて 0**。

| RPC | 呼び出し回数 |
| --- | --- |
| `session.publish` | 0 |
| `port.publish` | 0 |
| `port.connect` | 0 |
| `port.list` | 0 |
| `workspace.graph` | 0 |

計測方法: `kantoku-gui.log` を `"method":"<name>"` の完全一致で検索（methods 列挙行は除外）。

---

## 3. 原因

### 3.1 エージェント側に publish 手段が無い（本質）

このセッションに渡されているツールは以下の 6 つのみ。

- `read` / `write` / `edit` / `bash` / `mcp` / `memory_query`

publish 系のツールは **1 つも無い**。したがって、指示されない限りエージェントは `first_publish` を起こせない。
RPC としては実装済みなのに、ハーネスのツール面に露出していないのが根本。

### 3.2 公開すべきサマリが実在しない

Session A の末尾で `SUMMARY.md` への write が発行されている。

- 記録: `.kantoku/sessions/20261213T154235Z_sess_3fd939be05e3b1_0.jsonl:93`（`[TOOL CALL write] ... "path":"SUMMARY.md"`）
- しかし **直後に TOOL RESULT が無い**（次がユーザー発話 `e93`、その次が `Get-ChildItem SUMMARY.md`）
- 実ファイルも存在しない
  - `Test-Path SUMMARY.md` → `False`
  - ワークスペース再帰検索 → 0 件
- さらに、書き込もうとした content 自体が既に文字化けしている
  - 例: `# 繝ｯ繝ｼ繧ｯ繧ｹ繝壹・繧ｹ 繧ｵ繝槭Μ`

一方 `hello.c` / `hello.exe` / `list_dir.py` は正常に作成されている。
→ write 基盤全体の故障ではなく、**この 1 回の write が結果を返さないまま握り潰された**。

### 3.3 ノードのポート定義が空で、エッジが不整合

```text
sess_3fd939be05e3b1_0 | ports.in=[] ports.out=[] | outputVersion=0 lastSeenOutputVersion=0 pinned=False
sess_3fd9857e106bfc_1 | ports.in=[] ports.out=[] | outputVersion=0 lastSeenOutputVersion=0 pinned=False
```

エッジは `out.summary` / `in.instructions` を参照しているが、**どちらのノードにも該当ポートが定義されていない**。
この状態では、仮に publish が走ってもルーティング先を解決できない。

---

## 4. 修正方針（優先順）

1. **publish をハーネスのツールとして露出する**
   - `port.publish`（または `publish_summary`）をツールに追加する。
   - これが無い限り `first_publish` は永久に来ない。
2. **write の失敗を握り潰さない**
   - TOOL RESULT が返らないケースを異常として表面化させる（今回の直接原因）。
   - 併せて、出力の文字コード（UTF-8）を write 経路で担保する。
3. **`graph.json` の ports を実体に合わせて populate する**
   - 存在しないポートを参照するエッジを許容しない、または自動生成する。
4. **SUMMARY.md の規約を明文化する**
   - ファイル名だけでなく「これを publish とみなす」トリガを定義する。
   - 現状は受信側セッションにサマリが一切届いていない。

---

## 5. 補足

- 本ドキュメント作成時点で、受信側（Main2）にはサマリが届いていない。
  「受け取るサマリのファイル名」を問われても、受信物が存在しないため答えられない状態だった。
- 原因 3.3 の ports 空定義は、`first_publish` を実装した直後に踏む可能性が高い。1 と 3 はセットで対応するのが望ましい。
