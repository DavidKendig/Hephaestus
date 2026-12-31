# Hephaestus HTTP API

The admin screen and any other client talk to `http://127.0.0.1:<port>` (default 7860). The server listens on this
computer only. Requests with a body must send `Content-Type: application/json`.

Errors always look like this, with a 4xx or 5xx status. `message` is written for the administrator.

```json
{"error": {"code": "mode_not_available", "message": "Image generation is not built yet."}}
```

All sizes are bytes unless the name ends in `_mib`. All times are Unix milliseconds unless the name says otherwise.
A value that cannot be measured on this machine is `null`.

## State

### GET /api/state

Everything the admin screen shows, except the live meters. The UI polls this once a second while it is visible.

```json
{
  "version": "0.1.0",
  "hardware": {
    "cpu": "AMD Ryzen AI 9 HX 370", "cpu_cores": 12, "cpu_threads": 24,
    "ram_total": 85489201152,
    "gpu": "NVIDIA GeForce RTX 5070", "vram_total": 12820938752,
    "disk_free": 110681362432, "models_dir": "D:/Hephaestus/data/models"
  },
  "engine": {"ok": true, "name": "llama.cpp b13726", "dir": "D:/Hephaestus/engine", "error": null},
  "media_engine": {"ok": true, "name": "stable-diffusion.cpp master-1352-400a530", "dir": "D:/Hephaestus/engine-media", "error": null},
  "mode": "chat",
  "modes": [
    {"id": "chat",  "name": "Chat",  "kind": "chat",  "available": true,  "note": null, "default_model_id": "unsloth/Qwen4-35B-A3B-GGUF:UD-Q4_K_XL", "context_id": "general.md", "effort": "low",  "temperature": null, "max_tokens": 4096},
    {"id": "code",  "name": "Code",  "kind": "chat",  "available": true,  "note": null, "default_model_id": "unsloth/Qwen4-35B-A3B-GGUF:UD-Q4_K_XL", "context_id": "coding.md",  "effort": "high", "temperature": null, "max_tokens": 16384},
    {"id": "image", "name": "Image", "kind": "image", "available": true,  "note": null, "default_model_id": null},
    {"id": "video", "name": "Video", "kind": "video", "available": true,  "note": null, "default_model_id": null},
    {"id": "music", "name": "Music", "kind": null,    "available": false, "note": "Planned: ACE-Step 1.5.", "default_model_id": null}
  ],
  "worker": {
    "state": "ready",
    "asleep": false,
    "model_id": "unsloth/Qwen4-35B-A3B-GGUF:UD-Q4_K_XL",
    "kind": "chat",
    "progress": null,
    "error": null,
    "active": 0, "queued": 0,
    "loaded_at": 1798340000000,
    "reload_required": false,
    "info": {
      "description": "qwen4exp 35B.A3B Q4_K - Medium", "architecture": "qwen4exp",
      "ctx": 16384, "load_ms": 14200,
      "vram_bytes": 9700000000, "expert_cache_bytes": 7100000000,
      "draft_tokens": 0, "threads": 2, "memory": "light", "gpu": "NVIDIA GeForce RTX 5070", "gpu_error": null
    }
  },
  "settings": {"ctx": 16384, "memory": "light", "vram_reserve_mib": 1024, "draft_tokens": -1, "threads": 0, "idle_unload_min": 0},
  "models": [],
  "downloads": [],
  "media": [],
  "loras": [],
  "approvals": [],
  "contexts": {
    "dir": "D:/Hephaestus/contexts", "error": null,
    "items": [{"id": "general.md", "title": "General assistant", "bytes": 1200, "modified_ms": 1798330000000}]
  },
  "bench": {"running": false, "progress": null, "error": null, "results": []}
}
```

- `worker.state`: `stopped`, `loading` (`progress` 0 to 1), `ready`, `busy` (generating or benchmarking), `failed` (`error` is `{code, message}`).
  `info` is `null` unless `ready` or `busy`. `reload_required`: the settings changed after the model was loaded.
  When `asleep` is true, the idle timer unloaded the worker. Its `model_id` and `kind` remain available. Only a request of the same kind wakes it, including after a failed wake attempt. An explicit unload clears both fields.
- Each mode's `default_model_id` is the installed model that `POST /api/model/load` with an empty object would select in that mode, or `null` if none is installed.
- `worker.kind`: `chat`, `image` or `video`, `null` when `model_id` is. For an image or video AI `info` is
  `{"description", "load_ms", "vram_bytes", "memory", "threads", "gpu", "gpu_error"}`, and `reload_required` looks only at `memory`, `vram_reserve_mib` and `threads`.
- `media_engine` is the second engine, for images and video. Everything else works without it.
- `engine.error`, `media_engine.error` and `contexts.error` are a text or `null`. `worker.error` and `bench.error` are `{"code": "...", "message": "..."}` or `null`.
- `modes[].effort`: `off`, `low`, `high`, `xhigh`. How long the model thinks before it answers.
- `modes[].temperature`: `null` uses the value the model's publisher recommends.
- `modes[].context_id`: the selected master context, or `null` for none.

`models[]`, the installed packs:

```json
{"id": "unsloth/Qwen4-35B-A3B-GGUF:UD-Q4_K_XL", "repo": "unsloth/Qwen4-35B-A3B-GGUF", "pack": "UD-Q4_K_XL",
 "kind": "chat", "name": null, "bytes": 36239364384, "files": 2, "license": "apache-2.0", "revision": "3260a77d...", "installed_ms": 1798340000000}
```

`name` is only set for image and video AIs.

`media[]`, the image and video AIs this version offers. They are fixed sets of files from several repositories, so they are
not found through `/api/hf/repo`. `POST /api/downloads` with this `id` fetches one:

```json
{"id": "leejet/Z-Image-Turbo-GGUF:image-Q8_0", "kind": "image", "name": "Z-Image Turbo", "about": "Makes pictures from ...",
 "license": "Apache-2.0", "license_url": "https://www.apache.org/licenses/LICENSE-2.0", "terms": null,
 "bytes": 11193149796, "download_bytes": 11193149796, "installed": false, "sizes": ["1024x1024", "1280x720"], "max_seconds": 0,
 "edits": false, "takes_loras": true}
```

`terms`: conditions of the licence that a business must know before using it, or `null`. `sizes`: the first is the default.
`max_seconds`: the longest video, 0 for images. `edits`: it can change a picture that comes with the request.

`loras[]`, the installed LoRAs, small additions for the image AIs:

```json
{"id": "tarn59/pixel_art_style_lora_z_image_turbo:lora-pixel_art_style_z_image_turbo", "repo": "tarn59/pixel_art_style_lora_z_image_turbo",
 "name": "pixel_art_style_z_image_turbo", "trigger": "Pixel art style.", "fits": ["leejet/Z-Image-Turbo-GGUF:image-Q8_0"],
 "bytes": 170128328, "license": "apache-2.0", "revision": "0a5092d1...", "installed_ms": 1798604121007}
```

`fits`: the image AIs it was made for, found out from the names and sizes of its parts. `trigger`: words that the publisher wants in the
description, or `null`.

`approvals[]` are questions of other AIs that wait for a person, see [Hephaestus as an MCP server](#hephaestus-as-an-mcp-server).

`downloads[]`, everything started and not yet installed:

```json
{"id": "unsloth/Qwen4-35B-A3B-GGUF:UD-Q4_K_XL", "state": "downloading",
 "bytes_done": 1200000000, "bytes_total": 36239364384, "bytes_per_s": 91000000, "eta_s": 385,
 "file": "Qwen4-35B-A3B-UD-Q4_K_XL-00001-of-00002.gguf", "error": null}
```

`state`: `starting`, `downloading`, `verifying` (checking SHA-256, `bytes_done` counts verified bytes), `paused`, `failed`.
A finished download leaves this list and appears in `models` or `loras`. A LoRA is checked after its first part has arrived: `error.code`
is `not_a_lora` for another kind of file, and `lora_unfit` if it was made for an AI that is not offered here.
`error` is `{code, message}` when `failed`, and also while `downloading` if nothing has arrived for several attempts. It goes on trying
for about half an hour, then the state becomes `failed`. `start` continues it.

`bench.results[]`, newest first, at most 20:

```json
{"at_ms": 1798341000000, "model_id": "...", "memory": "light", "ctx": 16384, "draft_tokens": 2, "drafted": 480, "draft_accepted": 290,
 "prompt_tokens": 512, "gen_tokens": 128, "runs": 3,
 "prompt_tok_s": 1450.2, "gen_tok_s": 78.4, "gen_tok_s_min": 76.0, "gen_tok_s_max": 80.1, "first_token_ms": 390,
 "peak_model_ram": 3400000000, "peak_model_private": 1900000000, "peak_vram": 11200000000, "avg_cpu": 9.5, "avg_gpu": 71}
```

`avg_cpu` is the model's share of the whole CPU in percent. Speeds are medians over the runs.

### GET /api/metrics?after=<t>

One sample per second, oldest first, at most 120. `after` (optional) returns only samples with a larger `t`.
Sampling stops when nobody has asked for 10 seconds.

```json
{"samples": [{
  "t": 1798341000000,
  "cpu": 12.5, "cpu_model": 8.1,
  "ram_used": 34000000000, "ram_total": 85489201152,
  "model_ram": 9000000000, "model_private": 1900000000, "host_ram": 11000000,
  "vram_used": 11200000000, "vram_total": 12820938752, "gpu": 71, "gpu_watts": 140,
  "phase": "generate", "tok_s": 78.2
}]}
```

- `cpu` whole machine, `cpu_model` the model process, both in percent of all CPUs.
- `model_ram` includes model pages mapped from the SSD, which the system can take back at any time. `model_private` is the rest: RAM that stays taken until the model is unloaded. `host_ram` is this server.
- `phase`: `idle`, `load`, `prompt` (reading), `generate`, `draw` (making an image or video). `tok_s` is the current rate in `prompt` and `generate`, else 0.

## Control

All return `200 {"ok": true}` unless noted. Slow work continues in the background and shows in `/api/state`.

| Request | Body | Effect |
|---|---|---|
| `POST /api/mode` | `{"mode": "code"}` | Switches the active AI. Chat and Code share one loaded model, so that switch is instant. Image and Video need another one: this does not load it, `/api/model/load` does. 409 `mode_not_available` for planned modes. |
| `POST /api/mode/settings` | `{"mode": "chat", "context_id": "general.md", "effort": "low", "temperature": 0.7, "max_tokens": 4096}` | Any subset. `null` clears `context_id` or `temperature`. Image and Video have no settings, 400 `bad_setting`. |
| `POST /api/settings` | any subset of `settings` | Used from the next load on. 400 `bad_setting` if out of range. |
| `POST /api/model/load` | `{"model_id": "..."}` | Loads the requested model or the active mode's `default_model_id`. HTTP 409 with `engine_missing` or `engine_mismatch` leaves the current worker in place when the engine manifest or required libraries are missing or the build is incompatible. |
| `POST /api/model/unload` | `{}` | Ends the model process, which frees all its RAM and VRAM. |
| `POST /api/model/delete` | `{"model_id": "..."}` | Deletes an installed pack or LoRA from the disk. 409 `model_in_use` while it is loaded. |
| `POST /api/downloads` | `{"id": "owner/repo:pack", "action": "start"}` | `start` (also resumes), `pause`, `cancel` (deletes the partial files). |
| `POST /api/bench` | `{"prompt_tokens": 512, "gen_tokens": 128, "runs": 3}` | Runs a benchmark on the loaded chat model. 409 `busy`, `no_model` or `wrong_model`. |
| `POST /api/bench/cancel` | `{}` | |

Ranges: `ctx` 2048 to 262144, `memory` `light`, `balanced` or `fast`, `vram_reserve_mib` 256 to 65536, `draft_tokens` -1 (automatic) to 4,
`threads` 0 (automatic) to 256, `idle_unload_min` 0 (never) to 1440, `max_tokens` 16 to 131072, `temperature` 0 to 2,
`prompt_tokens` 16 to 32768, `gen_tokens` 8 to 2048, `runs` 1 to 10.

`memory` decides where the experts are that do not fit into the video memory. `light` reads them from the SSD when they are needed.
`balanced` lets the system keep the file in spare RAM, which other programs can take back at any time. `fast` loads them into RAM
that stays reserved, roughly the size of the pack. Without a graphics card `light` works like `balanced`.

### GET /api/hf/repo?repo=unsloth/Qwen4-35B-A3B-GGUF

Asks Hugging Face which packs exist. Takes a network round trip. 404 `repo_not_found`, 403 `repo_gated`, 502 `network`.

```json
{"repo": "unsloth/Qwen4-35B-A3B-GGUF", "revision": "3260a77d6f04ad2a5b227b1915b6a1d148140fad", "license": "apache-2.0", "gated": false,
 "packs": [
   {"id": "unsloth/Qwen4-35B-A3B-GGUF:UD-Q4_K_XL", "pack": "UD-Q4_K_XL", "bytes": 36239364384, "files": 2,
    "download_bytes": 24719106144, "installed": false}
 ],
 "base_models": null, "loras": [], "loras_skipped": 0}
```

Packs are sorted by size. `download_bytes` is what still has to be fetched: files that an installed pack already has are
reused. All quantizations of Qwen4 up to Q4 share one 11.5 GB lookup table, for example.

`loras` lists the `.safetensors` files that can be LoRAs, with the same fields and `file`. Whether one is a LoRA and fits an AI is only
known once its download has begun. `loras_skipped` counts the files that were left out because of their name.
`base_models` is what the publisher says they were made for.

## Master contexts

A master context is a Markdown file in the contexts folder. Its text is given to the model before every conversation. The
conversation itself never contains it, and the model keeps its processed form, so a long one costs time only once.

| Request | Body | Response |
|---|---|---|
| `GET /api/contexts/file?id=general.md` | | `{"id": "general.md", "text": "...", "modified_ms": 1798330000000}` |
| `POST /api/contexts/save` | `{"id": "general.md", "text": "...", "expect_modified_ms": 1798330000000}` | `{"ok": true, "modified_ms": ...}`. 409 `changed_on_disk` if someone else edited it since. `expect_modified_ms: null` creates a new file, 409 `exists` if there is one. |
| `POST /api/contexts/dir` | `{"path": "D:/Company/contexts"}` | Points the server at another folder on this computer. 400 `not_a_folder`, also for folders on other computers. |

`id` is a file name ending in `.md`, without a folder. The largest accepted file is 1 MiB. Edits made with any other editor
are picked up at the next message.

## Chat

### POST /v1/chat/completions

Compatible with the OpenAI chat API, so existing clients and portals can use it.

```json
{"messages": [{"role": "user", "content": "Hello"}], "stream": true,
 "stream_options": {"include_progress": true}}
```

| Field | Default | |
|---|---|---|
| `messages` | required | Roles `system`, `developer`, `user`, `assistant`. `content` is a string or an array of `{"type": "text", "text": "..."}`. |
| `mode` | the active mode | `chat` or `code`: which master context and defaults to use. |
| `reasoning_effort` | from the mode | `off`, `low`, `high`, `xhigh` (`none` and `minimal` mean `off`, `medium` means `high`). |
| `max_tokens`, `max_completion_tokens` | from the mode | Includes the thinking. |
| `temperature`, `top_p`, `top_k`, `min_p`, `presence_penalty`, `seed`, `stop` | the publisher's values | |
| `stream` | `false` | |

Send back an assistant message exactly as received, with its `reasoning_content`. The model then continues from its cached
state instead of reading the conversation again.

Streamed chunks, each in one `data:` line:

```json
{"id": "chatcmpl-1", "object": "chat.completion.chunk", "created": 1798341000, "model": "...", "choices": [{"index": 0, "delta": {"role": "assistant", "reasoning_content": "The user"}, "finish_reason": null}]}
{"...": "...", "choices": [{"index": 0, "delta": {"content": "Hello"}, "finish_reason": null}]}
{"...": "...", "choices": [{"index": 0, "delta": {}, "finish_reason": "stop"}], "usage": {"prompt_tokens": 900, "completion_tokens": 42, "total_tokens": 942, "prompt_tokens_details": {"cached_tokens": 880}, "completion_tokens_details": {"reasoning_tokens": 12}},
 "timings": {"queue_ms": 0, "prompt_ms": 35, "prompt_tok_s": 571, "first_token_ms": 48, "gen_ms": 540, "gen_tok_s": 77.8, "draft_tokens": 30, "draft_accepted": 21}}
```

The stream ends with `data: [DONE]`. `finish_reason` is `stop` or `length`. With `include_progress`, chunks with empty
`choices` and `"progress": {"phase": "queued", "position": 1}` or `{"phase": "prompt", "done": 512, "total": 2048}` come
before the first token. With `include_usage`, `usage` and `timings` come in one more chunk with empty `choices` instead, as OpenAI does it. If something fails after the stream started, one chunk `{"error": {"code": "...", "message": "..."}}`
comes before `[DONE]`. Closing the connection cancels the request.

Without `stream`, the response is one `chat.completion` object with `choices[0].message.content` and `.reasoning_content`,
plus the same `usage` and `timings`.

Errors: 409 `no_model` when nothing is loaded, 409 `wrong_model` when an image or video AI is loaded, 400 `context_overflow` when
the conversation does not fit, 429 `queue_full`.

The AIs on this server answer with text and nothing else. They cannot run code, use tools or open addresses, and there is no
part of the server that would do it for them. A request with `tools`, `functions`, `mcp_servers`, `web_search_options`, a
`tool_choice` other than `none` or `auto`, or messages of the roles `tool` and `function` gets 400 `tools_not_allowed`.

### GET /v1/models

The OpenAI list format. Contains the model that would answer a request now: loaded, loading or `asleep`.

## Images and videos

### POST /v1/images/generations

Compatible with the OpenAI images API. Nothing is stored on this computer: the picture is only in the answer.

```json
{"prompt": "A red fishing boat in a harbour at sunrise, photo", "size": "1024x1024", "seed": 7, "stream": true}
```

| Field | Default | |
|---|---|---|
| `prompt` | required | 1 to 8000 bytes. |
| `size` | the first of `sizes` | One of the `sizes` of the loaded AI, see `media[]`. `auto` means the default, and with `image` the shape of that picture at about one megapixel. |
| `image` | none | Pictures only: a PNG or JPEG to change, as Base64 or as a `data:` address. `prompt` says what should change. The loaded AI must have `edits`, else 400 `no_editing`. At most 40 megapixels, and the long side at most four times the short one. |
| `loras` | none | Pictures only: up to 4 of `{"id": "owner/repo:lora-name", "strength": 0.8}` from the installed `loras[]` that fit the loaded AI. `strength` is -2 to 2, by default 1. |
| `seconds` | `max_seconds` | Video only: 1 to `max_seconds`, a whole number. |
| `seed` | random | 0 to 9007199254740991. The same seed, text, size and AI give the same picture. |
| `stream` | `false` | |
| `n` | 1 | Only 1. |
| `response_format` | `b64_json` | Only `b64_json`. |

`model` is ignored, as in chat: the loaded AI answers. Fields that would need something else, like `mask`, are refused with 400 `bad_request`.

Without `stream` the answer comes when the picture is finished:

```json
{"created": 1798341000, "model": "leejet/Z-Image-Turbo-GGUF:image-Q8_0",
 "data": [{"b64_json": "iVBORw0KGgo...", "content_type": "image/png", "width": 1024, "height": 1024, "seed": 7}],
 "timings": {"queue_ms": 0, "read_ms": 900, "draw_ms": 9400, "decode_ms": 1200, "total_ms": 11600}}
```

With `stream`, progress comes first, then the same object, then `data: [DONE]`:

```json
{"progress": {"phase": "queued", "position": 1}}
{"progress": {"phase": "draw", "done": 3, "total": 8}}
```

`phase`: `queued`, `read` (the description), `draw`, `decode`, `pack`. `total` is 0 when it is not known. If something fails after
the stream started, `{"error": {"code": "...", "message": "..."}}` comes before `[DONE]`. Closing the connection cancels the request.

Errors: 400 `bad_image` when `image` cannot be read, 404 `model_not_found` for a LoRA that is not installed, 409 `no_model`, 409 `wrong_model` when another kind of AI is loaded, 429 `queue_full`, 500 `engine_failed`, 503 `model_unloaded`
when the AI was unloaded or exchanged for another one while the request was waiting.

### POST /v1/videos/generations

The same for videos. `data[0]` is `{"b64_json", "content_type": "video/webm", "width", "height", "seconds", "fps", "seed"}`.

## Hephaestus as an MCP server

`POST /mcp` speaks the [Model Context Protocol](https://modelcontextprotocol.io) (Streamable HTTP, version 2025-06-18, without sessions), so
that another AI on this computer can use the AIs here. Hephaestus itself never connects to an MCP server. For Claude Code:

```sh
claude mcp add --transport http hephaestus http://127.0.0.1:7860/mcp
```

| Tool | Input | Asks a person |
|---|---|---|
| `list_ais` | | no |
| `load_ai` | `id` | yes |
| `unload_ai` | | yes |
| `make_picture` | `prompt`, `size`, `seed`, `loras`, `save_to` | only with `save_to` |
| `edit_picture` | the same and `picture`: the name of an earlier picture, such as `picture-3`, or the whole path of a PNG or JPEG on this computer | only with `save_to` |

`save_to` is the whole path of a new `.png` file. Nothing is ever overwritten, and network folders are refused.

A question appears in `approvals[]` of the state as `{"id", "who", "title", "detail", "asked_ms"}` and on every page of the admin screen.
`POST /api/approvals` with `{"id": 4, "allow": true}` answers it, 404 `approval_not_found` if it is gone. Without an answer it ends as refused after 10 minutes.

This guards the tools of `/mcp`. It is no lock against other programs: whatever runs on this computer can also use the endpoints above directly.
