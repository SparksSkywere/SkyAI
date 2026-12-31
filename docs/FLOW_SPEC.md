# SkyAI Flow Specification

Status: original flow design, plus the implemented editor and runner in sections 9 and 10 (v0.8.0). `schema_version` exists so old flows can be migrated.

## 1. Overview

A **flow** is a directed graph of nodes that turns an input into an output. Flows are edited visually in the **Studio -> Flow Canvas** (native `imgui-node-editor`) and saved as JSON in `flows/*.json`.

The **Daily Driver / Chat** tab runs one designated default flow (for example `flows/daily_driver.json`) without showing the graph.

Design rules:

- **Deterministic routing.** The router must output a valid route every time, enforced by a GBNF grammar.
- **Bounded work.** Every node has token caps and timeouts; flows cannot loop forever.
- **Local only.** No node can access the network. Tool nodes only call allowlisted local tools.
- **Explicit handoff.** What one node passes to the next is defined, trimmed and capped.

## 2. Node types

| Type | Purpose | Key settings |
| --- | --- | --- |
| `input` | Entry point: user message from Chat, or test input in Studio | `max_input_tokens` |
| `router` | Chooses the next specialist. Small model or shared base + router LoRA, **GBNF grammar-constrained** to a fixed set of routes | `model`, `lora`, `routes`, `grammar`, `fallback_route`, `max_output_tokens` |
| `specialist` | LLM node for one role: base model + optional role LoRA, system prompt, sampling | `model`, `lora`, `lora_scale`, `system_prompt`, `template`, `context_tokens`, `max_output_tokens`, `temperature`, `top_p` |
| `rag` | Local Memory/RAG: embeds the query with a local embedding model, retrieves top-k chunks from a local index, attaches them as context | `embedding_model`, `index`, `top_k`, `max_context_tokens` |
| `guardrail` | Filter/validator: checks format (JSON schema, regex, length), strips unwanted artefacts, can reroute on failure | `checks`, `on_fail` (`pass`, `retry`, `route`, `block`) |
| `tool` | Local Tool: calls one allowlisted tool with validated arguments | `tool`, `args_schema`, `timeout_ms` |
| `output` | Exit point: final text to Chat or Studio result panel | `format` |

Pins: each node has typed input/output pins (`text`, `route`, `context`, `json`). Connections must match types; the editor rejects invalid links.

## 3. Execution model

1. Start at the `input` node.
2. Execute nodes in graph order along the active path. A router activates exactly one outgoing route.
3. Each node receives a **handoff envelope** (section 6), builds its prompt, runs, and produces an envelope for the next node.
4. Stop at an `output` node, on error, on cancel, or when a flow-level limit is hit.

All execution happens on the inference worker thread (see [ARCHITECTURE.md](ARCHITECTURE.md)); the UI shows progress and the route taken.

Limits per flow run:

| Limit | Default |
| --- | --- |
| Max node executions per run | 16 |
| Max router decisions per run | 3 |
| Max guardrail retries per node | 1 |
| Wall-clock timeout per run | 120 s (configurable) |

Cycles are allowed only through an explicit guardrail retry/route edge, and still count against the execution limit.

## 4. Flow JSON schema

Saved as UTF-8 JSON. Paths are relative to the SkyAI root and must stay inside it.

```json
{
  "$schema": "https://skyai.local/schemas/flow-1.json",
  "schema_version": 1,
  "id": "daily_driver",
  "name": "Daily Driver",
  "description": "Router picks a specialist role on the shared base.",
  "defaults": {
    "base_model": "models/base/qwen3-1.7b-q4_k_m.gguf",
    "template": "chatml",
    "kv_cache_type": "q8_0",
    "flash_attention": true
  },
  "limits": {
    "max_node_executions": 16,
    "max_router_decisions": 3,
    "timeout_ms": 120000
  },
  "nodes": [
    {
      "id": "n_input",
      "type": "input",
      "title": "User",
      "position": [40, 200],
      "params": { "max_input_tokens": 2048 }
    },
    {
      "id": "n_router",
      "type": "router",
      "title": "Router",
      "position": [280, 200],
      "params": {
        "model": "models/base/qwen3-0.6b-q4_k_m.gguf",
        "lora": null,
        "routes": ["general", "code", "summarise", "write"],
        "grammar": "router_v1",
        "fallback_route": "general",
        "max_output_tokens": 16,
        "temperature": 0.0
      }
    },
    {
      "id": "n_code",
      "type": "specialist",
      "title": "Code",
      "position": [560, 80],
      "params": {
        "model": "models/base/qwen3-1.7b-q4_k_m.gguf",
        "lora": "models/loras/role-code-r16.gguf",
        "lora_scale": 1.0,
        "system_prompt": "You are SkyAI's code specialist. Answer concisely with correct code.",
        "context_tokens": 8192,
        "max_output_tokens": 1024,
        "temperature": 0.2,
        "top_p": 0.9
      }
    },
    {
      "id": "n_general",
      "type": "specialist",
      "title": "General",
      "position": [560, 320],
      "params": {
        "model": "models/base/qwen3-1.7b-q4_k_m.gguf",
        "lora": "models/loras/role-general-r16.gguf",
        "lora_scale": 1.0,
        "system_prompt": "You are SkyAI, a helpful local assistant.",
        "context_tokens": 8192,
        "max_output_tokens": 1024,
        "temperature": 0.7,
        "top_p": 0.9
      }
    },
    {
      "id": "n_guard",
      "type": "guardrail",
      "title": "Checks",
      "position": [840, 200],
      "params": {
        "checks": [
          { "kind": "max_chars", "value": 16000 },
          { "kind": "strip_thinking", "value": true }
        ],
        "on_fail": "pass"
      }
    },
    {
      "id": "n_output",
      "type": "output",
      "title": "Answer",
      "position": [1080, 200],
      "params": { "format": "markdown" }
    }
  ],
  "links": [
    { "id": "l1", "from": { "node": "n_input", "pin": "out" }, "to": { "node": "n_router", "pin": "in" } },
    { "id": "l2", "from": { "node": "n_router", "pin": "route:code" }, "to": { "node": "n_code", "pin": "in" } },
    { "id": "l3", "from": { "node": "n_router", "pin": "route:general" }, "to": { "node": "n_general", "pin": "in" } },
    { "id": "l4", "from": { "node": "n_router", "pin": "route:summarise" }, "to": { "node": "n_general", "pin": "in" } },
    { "id": "l5", "from": { "node": "n_router", "pin": "route:write" }, "to": { "node": "n_general", "pin": "in" } },
    { "id": "l6", "from": { "node": "n_code", "pin": "out" }, "to": { "node": "n_guard", "pin": "in" } },
    { "id": "l7", "from": { "node": "n_general", "pin": "out" }, "to": { "node": "n_guard", "pin": "in" } },
    { "id": "l8", "from": { "node": "n_guard", "pin": "out" }, "to": { "node": "n_output", "pin": "in" } }
  ]
}
```

Notes:

- The example roles are placeholders until the real role list is decided.
- `position` is editor layout only and does not affect execution.
- Router outputs use pins named `route:<name>`, one per route.
- `grammar` names a built-in grammar or a grammar stored in the flow (section 5).
- Unknown fields are preserved on save but ignored on load, so newer versions don't destroy older data.

### Validation on load

- `schema_version` supported.
- Unique node ids and link ids; links reference existing nodes and pins.
- Exactly one `input` node and at least one `output` node.
- Every router route has an outgoing link or uses `fallback_route`.
- Model and LoRA paths are relative, inside `models/`, and exist (missing files are shown as warnings in Studio, not crashes).
- Tool nodes reference allowlisted tools only.
- No unbounded cycles.

## 5. Deterministic routing with GBNF

Small models are unreliable at "reply with just the category name". A GBNF grammar makes invalid output impossible: the sampler masks tokens that would break the grammar, so the router can only emit one of the allowed JSON objects.

Router grammar `router_v1`:

```gbnf
root   ::= "{" ws "\"route\"" ws ":" ws route ws "}"
route  ::= "\"general\"" | "\"code\"" | "\"summarise\"" | "\"write\""
ws     ::= [ \t\n]*
```

Allowed outputs are exactly:

```json
{"route": "general"}
{"route": "code"}
{"route": "summarise"}
{"route": "write"}
```

Router prompt (built with the built-in template, thinking disabled where the model supports it):

```
System: You are a router. Choose the single best route for the user's request.
Routes:
- general: everyday questions and conversation
- code: programming, scripts, commands, debugging
- summarise: condensing text
- write: drafting or rewriting prose
Reply only with JSON.
User: Can you fix this PowerShell script that fails on line 12?
```

Expected constrained output: `{"route": "code"}`

Router rules:

- `temperature: 0.0` (greedy) for repeatable routing.
- `max_output_tokens` small (16), since the output is tiny.
- If generation stops early or hits the token cap without a complete valid object (should not happen with the grammar, but handle it), use `fallback_route` and log it.
- The parsed route must be in the node's `routes` list; otherwise use `fallback_route`.
- Grammar is generated from the `routes` list so adding a route updates the grammar automatically.
- The router sees the current user message and, optionally, a short summary of recent turns, never the full history, to keep it fast.

## 6. Context handoff and token caps

Each edge carries a **handoff envelope**:

```json
{
  "user_input": "original user message",
  "route": "code",
  "history": [{ "role": "user", "content": "..." }, { "role": "assistant", "content": "..." }],
  "retrieved": [{ "source": "memory/notes.md", "text": "..." }],
  "previous_output": "text from the previous node, if passed on",
  "meta": { "flow_id": "daily_driver", "run_id": "...", "hops": 1 }
}
```

Prompt assembly for a specialist:

1. Role system prompt (cached as a KV prefix, see [VRAM_BUDGET.md](VRAM_BUDGET.md)).
2. Retrieved context, if a RAG node ran (capped by `max_context_tokens`).
3. Conversation history, newest first in priority, trimmed from the oldest.
4. Previous node output, if the flow passes it on.
5. Current user input.

Budget for a node:

```
context_tokens >= system + retrieved + history + previous_output + user_input + max_output_tokens + template overhead
```

Trimming order when over budget:

1. Drop oldest history turns.
2. Drop lowest-ranked retrieved chunks.
3. Truncate `previous_output` from the middle, keeping start and end.
4. Never truncate the current user input silently: if it alone exceeds `max_input_tokens`, reject with a clear message.

Default caps (8 GB preset):

| Setting | Default |
| --- | --- |
| `input.max_input_tokens` | 2048 |
| Router context | 2048 |
| Specialist `context_tokens` | 8192 |
| Specialist `max_output_tokens` | 1024 |
| RAG `top_k` | 4 |
| RAG `max_context_tokens` | 1024 |

Caps are per node so a cheap router never pays for a large context.

## 7. Guardrails

Guardrail checks are deterministic and local:

- `max_chars`, `min_chars`
- `valid_json` with optional required keys
- `regex_must_match`, `regex_must_not_match`
- `strip_thinking` removes `<think>...</think>` blocks from models that emit reasoning
- `strip_template_tokens` removes stray chat template markers from output

Guardrails never execute content and never call the network.

## 8. Observability

Studio shows, per run: route chosen, nodes executed, adapter swaps, prefix cache hits, tokens in/out, time to first token, tokens/sec, and VRAM at each step. Daily Driver shows only the specialist label unless expanded.


## 9. Implemented in v0.8.0

Studio > Flows is a native node editor (custom ImGui canvas, no extra library).

- Nodes: **Input**, **Router**, **Model** (type `specialist`, a model or a bot, optional LoRA and scale, system prompt, temperature, token cap), **Guardrail** (strip `<think>` blocks, optional max chars), **Output**.
- Not implemented: RAG nodes and tool nodes. They are rejected as unsupported rather than shown as placeholders. No tool runs inside a flow, so the tool permission and approval rules are not bypassed.
- Edit: Add node, drag to move, click an output pin then an input pin to connect (a pin keeps one link), Delete key or Delete node, Unlink, middle-drag to pan. The inspector edits the selected node. Save writes `flows/<name>.json` (schema_version 1, same layout as section 4). Load picks any JSON in `flows/`.
- Run: type an input, press Run. Each node shows idle, running, done, error or skipped, with its output. Stop cancels the current generation.
- Chat: the Flow dropdown above the message box sends the message through the chosen flow and puts the result in the chat as the assistant reply. Stop cancels it.
- Safety: validation rejects cycles, duplicate ids, missing Input/Output, bad pins and more than one link per pin. A missing model or LoRA stops the run with an error on that node. Node executions are capped by `limits.max_node_executions` (default 16). An unconnected route falls back to the fallback route.
- Router: GBNF `router_v1`, temperature 0, seed 42, thinking disabled. For routes `general` and `code` the prompt includes two short examples, because Qwen3-0.6B otherwise tends to pick whichever route is listed first.
- Models are loaded into the shared resident pool on demand (context 4096) and switched per node.
- Headless check: `SkyAI.exe --test-flow flows/router_example.json "your input"` prints per-node status, the route and the result.
- Example: `flows/router_example.json` (Input -> Router on Qwen3-0.6B -> Code or General on Qwen3-1.7B -> Output).

## 10. Router routes (follow-up)

- The hardcoded few-shot for routes named `general` and `code` is removed. Routing no longer depends on route names.
- Each route can have an optional description (`params.route_descriptions`, object of route name to text) and optional examples (`params.route_examples`, array of `{"text": ..., "route": ...}`). Both are editable in the router inspector. Routes may also be written as objects `{"name", "description", "examples"}`.
- The router prompt lists each route with its description, asks for a classification, and replays the examples as prior turns. The Qwen3 no-think prefill and the `router_v1` grammar stay in place.
- The chosen route is read by parsing the JSON reply, so one route name that is a prefix of another is not confused.
- `flows/router_example.json` includes descriptions and two examples.
- Headless Stop check: `SkyAI.exe --test-flow-stop <flow.json> "<input>" <ms>` calls Stop after the given delay.
