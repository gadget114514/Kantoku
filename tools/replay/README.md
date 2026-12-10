# Replay evaluation, compression router and pluggable components

This directory implements design §4.4.2 / §9.4: compression, routing and
evaluation are interfaces that can be swapped through a JSON pipeline
definition (no node editor UI), and the quality of each strategy is measured by
replaying real session logs.

## Components

| Directory | Contents |
| --- | --- |
| `src/core/compaction` | `ICompactor` strategies and the `CompactionPipeline` that wires router + strategy + evaluator from configuration. |
| `src/core/router` | `TaskKind`, `IRouter`, `TaskKindRouter` (task-class routing with near-full escalation) and `ThresholdRouter` (context-pressure routing). |
| `src/core/eval` | `IEvaluator`, the default `MechanicalSuccessEvaluator`, an optional `LlmEvaluator`, and `LayeredEvaluator` (capped at 3 layers). |
| `tools/replay` | `kantoku-replay`, the replay evaluation CLI, and its report/metrics library. |

All strategies implement the existing `kantoku::agent::ICompactor` interface,
so they are drop-in replacements for `HybridCompactor`; `PipelineCompactor`
adapts a routed pipeline back to that interface.

## Strategies

| Name | Design label | Behaviour |
| --- | --- | --- |
| `mechanical` | A | Deterministic digest only: boilerplate stripping, duplicate-line folding, tail truncation. Never calls an LLM. |
| `structured_summary` | B | Sectioned summary (`OBJECTIVE`, `DECISIONS`, `OPEN ISSUES`, `FILES`, `TASK IDS`). Uses the LLM summarizer when one is available, otherwise a deterministic sectioning pass. |
| `task_unit_rag` | C | Splits the compressed history into task units, summarizes each unit, then pulls the most relevant dropped fragments back with the keyword RAG fallback. |

## Router

`TaskKindRouter` maps the task class to a strategy:

- `investigation` → `task_unit_rag`
- `implementation_supervision` → `structured_summary`
- `incident_response` → `mechanical`
- anything else → `default_strategy`

Every mapping is overridable in JSON. When context usage reaches
`escalateRatio` (default 0.9) the router escalates to `deepStrategy`. The
router also decides which evaluator to use: `mechanical` by default,
`layered` for important tasks. LLM evaluation is only allowed for important
tasks when `allowLlmEvaluationForImportant` is set.

## Evaluator

`MechanicalSuccessEvaluator` is the default: it checks non-empty output, exit
code, required facts and an optional token-reduction target. `LlmEvaluator`
wraps an injectable `ILlmJudge` and refuses to run unless the task is marked
important (when `llmImportantOnly` is set). `LayeredEvaluator` runs mechanical
first and short-circuits on failure. Layer lists are truncated to at most 3
layers.

## Pipeline JSON

See `pipeline.example.json`. The document has three sections, all optional:

```json
{
  "router": { "kind": "task_kind", "strategyByTask": { ... } },
  "compaction": {
    "mechanical": { ... },
    "structuredSummary": { ... },
    "taskUnitRag": { ... }
  },
  "evaluator": { "kind": "layered", "layers": ["mechanical", "llm"] }
}
```

Changing only this document changes which strategy the router selects, which
compactor runs and which evaluator is used. Unknown strategy names fall back to
`structured_summary`; unknown router kinds fall back to `task_kind`.

## Replay metrics

`kantoku-replay` walks a session log and, for each strategy, simulates live
compaction: when the context crosses the trigger, the strategy compacts, the
prefix is replaced by its summary, and replay continues.

| Metric | Definition |
| --- | --- |
| Decision agreement (`agree%`) | Fraction of the next assistant decisions (tool names / salient tokens) that are still represented in the compressed summary. |
| Re-investigations | Tool results after a compaction that repeat a tool result seen before it (the agent had to look the same thing up again). |
| Token reduction (`reduce%`) | `1 - tokensAfter / tokensBefore`, aggregated over compaction events. |
| Compression cost (`cost(tok)`) | LLM input+output tokens consumed by the strategy's summarizer (0 for mechanical). |
| Evaluator pass/fail | Verdicts from the configured evaluator for each compaction event. |

The replay summarizer is a deterministic extractive heuristic, so cost is an
estimate in offline runs; plug a real `ILlmSummarizer` into `StrategyOptions`
to measure actual endpoint cost.

## Usage

```powershell
# Replay every session log in a data directory with all three strategies
kantoku-replay --data-dir D:\path\to\.kantoku --window 8000

# Replay one log, show which strategy the router would pick, emit JSON
kantoku-replay --session session.jsonl --config pipeline.example.json `
  --task-kind investigation --route --json --out report.json
```

Exit codes: `0` success, `1` replay/config error, `2` invalid arguments.
