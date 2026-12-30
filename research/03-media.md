# Simple media generation with administrator-owned workflows

[Overview](../README.md) · [Hosting and access](02-hosting-and-access.md) · [File inventory](data/models.csv) · [Evaluation](04-evaluation.md)

**26 December 2026.** Keep ComfyUI as a private production tool. An operator can build and test a graph, export its API representation, and publish a small set of inputs. Give ordinary users a prompt, a reference upload where appropriate, a preset and a result. Existing software covers much of this already.

## 1. Existing ways to hide the graph

| Project | Already available | Best fit and caveat |
|---|---|---|
| [Open WebUI images](https://docs.openwebui.com/features/images/comfyui/) and [video](https://docs.openwebui.com/features/images/video/) | The administrator maps API workflow node inputs to chat fields. An image connection holds a generation and an editing graph. Video connections support a saved video graph, references, size, frame rate, length and per-connection access. | Try first. The user stays in chat. Check the exact release, selected chat model's native tool support, permission toggles and result ownership. Video uses a built-in tool. The documented default wait is 15 minutes with five-second polling. |
| [ComfyUI App Mode and App Builder](https://blog.comfy.org/p/from-workflow-to-app-introducing) | The author selects and arranges visible inputs. The app runs on the same instance and queue as the graph. | Fastest way to prototype a form with trusted operators. It does not provide a separate security boundary. Avoid cloud sharing for private customer work. |
| [ViewComfy](https://github.com/ViewComfy/ViewComfy) | Creates forms from workflows. Playground Mode can show a configured form using a local ComfyUI backend. | Useful reference for standalone forms, especially music. Verify access controls and [AGPL obligations](https://github.com/ViewComfy/ViewComfy/blob/main/LICENSE). |
| [SwarmUI](https://github.com/mcmonkeyprojects/SwarmUI) | MIT-licensed Generate tab for ordinary creation, advanced workflow tab and [ComfyUI backend](https://github.com/mcmonkeyprojects/SwarmUI/blob/master/src/BuiltinExtensions/ComfyUIBackend/README.md). | Strong alternative for an image workspace with more editing control. Prove that restricted users cannot enter advanced workflows or retrieve others' files. |
| [WanGP](https://github.com/deepbeepmeep/WanGP) | Maintainer supplies low-VRAM generation paths across multiple media types. | Useful comparison harness when a Comfy workflow runs out of memory. A low minimum on one model does not transfer to every listed model. |
| [LocalAI](https://github.com/mudler/LocalAI) | Multimodal API with separate image, video, speech, music and sound capabilities. | Test if a single server is preferable. Verify exact workflow pinning and per-user permissions before replacing ComfyUI. |

## 2. What to test on these machines

**Disk figures are sums of complete selected weight sets**, including the listed encoder and decoder, from [the file manifest](data/weight-files.csv). They exclude software, small configuration files, caches, updates and outputs. They do not predict peak VRAM. Proposed sizes and durations below are conservative trial settings.

### Images

| Option | Weight files | Evaluation |
|---|---:|---|
| **[Z-Image-Turbo](https://huggingface.co/Tongyi-MAI/Z-Image-Turbo)**, Apache-2.0 | **12.17 GB** | First choice. Use the [official Comfy INT8 graph](https://docs.comfy.org/tutorials/image/z-image/z-image-turbo) with 6.20 GB INT8 diffusion, 5.63 GB mixed FP8 Qwen encoder and 0.34 GB VAE. Batch one, eight steps, initially 512 or 768 square. Stage the encoder and decoder. |
| [SDXL Base 1.0](https://huggingface.co/stabilityai/stable-diffusion-xl-base-1.0) | 6.94 GB | Simple single-checkpoint fallback. Test with no refiner, LoRAs or upscaler. The [Open RAIL++ license](https://huggingface.co/stabilityai/stable-diffusion-xl-base-1.0/blob/main/LICENSE.md) has downstream use restrictions, including for hosted offerings. |
| [FLUX.2 klein 4B](https://huggingface.co/black-forest-labs/FLUX.2-klein-4B), Apache-2.0 | 16.13 GB | Useful second test for image editing. The [Comfy pack](https://huggingface.co/Comfy-Org/Flux-2-Klein-4B) includes a 7.75 GB model, 8.04 GB full encoder and 0.34 GB VAE. The publisher quotes about 13 GB VRAM for its standard path. Budget offload on every target. Check the specific 4B release. |

The original Z-Image path targets 16 GB. A [separate implementation](https://github.com/huan-yin/Z_Image_Inference_From_Scratch) reports generating at 1024 square in 8 GB by moving BF16 layers individually. This establishes another possible approach. It does not validate the exact INT8 Comfy graph on a 3070. Test kernel compatibility and peak VRAM on Ampere and Blackwell separately. Prefer a supported staged fallback if mixed-precision loading fails.

### Video

**First trial — [Wan2.2 TI2V 5B](https://docs.comfy.org/tutorials/video/wan/wan2_2).** The Comfy team explicitly describes an 8 GB route using native offload. Its [three files](https://huggingface.co/Comfy-Org/Wan-2.2) total **18.14 GB**. They are the 10.00 GB FP16 diffusion model, 6.74 GB scaled FP8 UMT5 and 1.41 GB Wan2.2 VAE. The [publisher's reference command](https://huggingface.co/Wan-AI/Wan2.2-TI2V-5B) specifies at least 24 GB VRAM. The lower estimate belongs to the Comfy workflow. Start with a short reference-image clip, one job, the small template resolution or 512 × 288 if supported, 49 frames at 24 fps, then 81 frames. Verify the actual output file. Do not advertise 720p performance from the presence of the weights.

- **Fallback.** [Wan2.1 T2V 1.3B](https://huggingface.co/Wan-AI/Wan2.1-T2V-1.3B) uses about 8.19 GB VRAM on its reference path. The selected [Comfy weights](https://huggingface.co/Comfy-Org/Wan-2.1) total 9.83 GB. An 8 GB desktop with a display still needs offload. It is a text-to-video fallback. Both selected Wan releases list Apache-2.0.
- **Alternative.** [LTX-2.5](https://github.com/Lightricks/LTX-2) has a [community low-memory test](https://github.com/reventadirecta/LTX-2.5-I2V-8GB-VRAM/blob/main/docs/PERFORMANCE.md) on a 4060 laptop with 8 GB VRAM and 16 GB RAM. The author reports 84.58 seconds for a roughly three-second silent output using quantized components. The actual file was 512 × 256 despite a 512 × 288 setting. Test motion, dimensions, playback and audio explicitly. The [publisher repository](https://huggingface.co/Lightricks/LTX-2.5) is gated. Its full terms were not verified in this review.
- **MiniMax video.** [H3 has local weights](https://huggingface.co/MiniMaxAI/MiniMax-H3). The [Comfy guide](https://github.com/Comfy-Org/docs/blob/main/tutorials/video/minimax/minimax-h3.mdx) lists about 16 GB for its smallest diffusion file alone. The [upstream agreement](https://huggingface.co/MiniMaxAI/MiniMax-H3/blob/main/LICENSE) excludes the US, UK, EU and Republic of Korea from its applicable territory, and contains other commercial and hosted-service conditions. Exclude H3 from the default catalog. Do not rely on a reseller summary to clear deployment or outputs. [MiniMax's video API](https://platform.minimax.io/docs/api-reference/video-generation-v2-create) would involve an outside provider, separate terms, costs and data transfer.

### Music

**First trial — [ACE-Step 1.5](https://github.com/ACE-Music/ACE-Step-1.5).** Its [published bundle](https://huggingface.co/ACE-Music/Ace-Step1.5) includes Turbo, a Qwen embedding model, a VAE and an optional language model. Weight totals are **6.32 GB** without the language model, **7.64 GB** with [0.6B](https://huggingface.co/ACE-Music/acestep-5Hz-lm-0.6B), or **10.03 GB** with 1.7B. These are upstream service files. Comfy repacks can differ. The project and selected weights list MIT. Check notices and the rights to any references, lyrics or voices separately.

- At 8 GB, try Turbo with the 0.6B helper, then the diffusion-only mode if constrained. At 10 GB start with 0.6B. At 12 GB compare 1.7B with offload, holding duration fixed. Start with one original 15–30 second instrumental.
- [ComfyUI has native ACE-Step 1.5 nodes](https://github.com/Comfy-Org/ComfyUI/blob/master/comfy_extras/nodes_ace.py). Alternatively, the [ACE API](https://github.com/ACE-Music/ACE-Step-1.5/blob/main/docs/en/API.md) accepts a queued task and supports polling and API-key authentication. This is a credible separate service if the graph route is harder to maintain. No native one-click music path in Open WebUI was verified. A limited form or authenticated tool remains an integration item.

**Second trial — [MiniMax Music 3](https://huggingface.co/MiniMaxAI/MiniMax-Music3).** Its authors describe a layer-streamed route down to 8 GB VRAM. [ComfyUI's supported workflow](https://github.com/Comfy-Org/docs/blob/main/tutorials/audio/minimax/minimax-music-3.mdx) can use the [INT8 files](https://huggingface.co/Comfy-Org/MiniMax-Music-3) totaling **11.92 GB** including the pruned encoder and VAE. The author’s minimum and this repack are different configurations. Compare generation time, audio integrity and cold start before adoption. The [Music3 Community License](https://huggingface.co/MiniMaxAI/MiniMax-Music3/blob/main/LICENSE) requires prominent naming on commercial interfaces, prior written authorization above US$20M in relevant aggregate annual revenue including affiliates, and tested safeguards for third-party generation. The conversion repository's Apache metadata is insufficient. Music3 and H3 use different licenses.

## 3. What a safe published workflow looks like

A suggested operating pattern, based on the [ComfyUI server routes](https://docs.comfy.org/development/comfyui-server/comms_routes) and [security model](https://github.com/Comfy-Org/ComfyUI/blob/master/SECURITY.md). ComfyUI assumes anyone reaching its URL is trusted. Custom nodes can execute arbitrary Python.

| User sees | Administrator fixes and versions | Service checks |
|---|---|---|
| Create image, prompt, aspect ratio, optional reference | Model and encoder hashes, sampler, steps, approved sizes, save node | File type and dimensions, batch one, private output |
| Animate image, reference, motion prompt, short or extended preset | Exact video graph, frame count, FPS, resolution, VAE and encoding | Maximum frames and pixels, queue position, cancellation and playback |
| Create music, description, instrumental or approved lyrics, duration | ACE or Music3 workflow, language helper, sample rate, allowed reference behavior | Rights confirmation where appropriate, duration limit, private audio file |

1. **Author privately.** Save the editable graph and API export separately. Record runtime, graph revision, model hashes, node versions and expected output types. Prefer native nodes. [ComfyUI flags](https://github.com/Comfy-Org/ComfyUI/blob/master/comfy/cli_args.py) support disabling or allowlisting custom nodes.
2. **Publish a bounded preset.** Only the administrator changes the graph, file paths, URLs, model names or code. A regular user submits the approved input fields. Reject arbitrary graph JSON and out-of-range values on the server, including requests made outside chat.
3. **Associate each job with a user and organization.** The trusted service submits the graph to `/prompt`, keeps the returned ID, uses `/ws` or history for status, and retrieves the result through an authorized path. Verify ownership before status, download, retry or cancel. Comfy queue identifiers and filenames are insufficient authorization.
4. **Coordinate GPU ownership.** On a one-card host, admit either chat inference or one heavy generation. Drain chat first, unload its model, verify VRAM recovery, then start the media job. Release the media model after completion and rewarm chat if useful. The Comfy `/free` route concerns its own models. A separate text server needs its own unload operation. For built-in chat tools, test whether the model remains loaded while waiting for a media job. Avoid a circular wait by releasing the text slot or returning a job ID first.
5. **Control wait and storage.** Let the user see job status and return later. Preserve ownership across restarts. Prevent a user from issuing a global interrupt against someone else's job. Verify metadata before releasing files because workflow details or prompts can be embedded. Apply per-user retention and output quotas, clean failed jobs, and keep a rollback graph.

Day-one scope can stay small. One successful image workflow, one bounded video preset, and one music form would prove the central idea. Real-time video, unlimited concurrency and a public node editor would need separate evidence.
