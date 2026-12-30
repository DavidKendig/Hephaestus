# Hephaestus · Local AI hosting research

**Feasibility review · 26 December 2026 · Research only**

A small business could host private chat, generate images and queue short video and music jobs on any of the three desktops. The most credible starting point is **one installation per business, one active GPU workload at a time**. Several people can have accounts and saved conversations. The evidence does not establish how many simultaneous conversations one card can sustain.

**Start with an existing deployment.** [Harbor](https://github.com/av/harbor) already wires [Open WebUI to Strata](https://github.com/av/harbor/wiki/2.2.30-Backend-Strata), also supports llama.cpp, and includes [ComfyUI integration](https://github.com/av/harbor/wiki/2.1.2-Frontend:-ComfyUI). Open WebUI provides accounts, groups, model permissions, chat, and admin-configured workflows for [images](https://docs.openwebui.com/features/images/comfyui/) and [video](https://docs.openwebui.com/features/images/video/). Compare this combination with [LocalAI](https://localai.io/docs/concepts/users-and-sharing/) before commissioning a new interface.

## Which model to try first

| Question | Recommendation | Why |
|---|---|---|
| What could anchor a paid chat service? | **Qwen4-35B-A3B**, starting with the 36.24 GB UD-Q4_K_XL pack. Keep Qwen3.5-9B as a fast fallback. | [Qwen4](https://huggingface.co/Qwen/Qwen4-35B-A3B) is Apache-2.0 and supports hybrid inference. Compare Strata and llama.cpp on the same files. |
| What should get the first quality evaluation? | **Mistral 5 Nano Preview**, 95B, GSQ-RCO IQ3_S, 39.97 GB. | Strong [published evaluation](https://huggingface.co/mistralai/NemoChonk-Nano-95B-A7B-Preview) and [runs on all three cards](https://github.com/Niko1221/Strata/releases/tag/v0.2.42). Its [license](https://huggingface.co/mistralai/NemoChonk-Nano-95B-A7B-Preview/blob/main/LICENSE.md) has a separate model-hosting condition. Keep this test internal. |
| What larger model could ship under permissive terms? | Test **Mistral Small 4 119B** at 44.41 GB and **Qwen3.5-122B** at 46.56 GB, each at UD-IQ3_S. | Both fit the host weight budget on paper. Compare answer quality at these lower precisions against Qwen4. [Mistral](https://huggingface.co/mistralai/Mistral-Small-4-119B-2603) · [Qwen](https://huggingface.co/Qwen/Qwen3.5-122B-A10B) |
| Can it run Kimi? | **Kimi Linear 48B Instruct**, Q4_K_M, 30.06 GB. | [MIT-licensed model](https://huggingface.co/moonshotai/Kimi-Linear-48B-A3B-Instruct) with [llama.cpp support](https://github.com/ggml-org/llama.cpp/blob/master/src/models/kimi-linear.cpp). K2 and K3 are separate, far larger models. |
| How far can we push one card? | On **12 GB**, try **Hy4.1-Flash 220B** first, then **DeepSeek-V4.1-Flash-1214 763B** as an SSD experiment. On **8–10 GB**, try Qwen3.5-397B only as a slow offloading test. | [Strata's Hy4.1 profile](https://github.com/Niko1221/Strata/blob/v0.2.44/terminal/strata_control/hy4_gguf.py) targets 12 GB + 64 GB. [DeepSeek](https://github.com/Niko1221/Strata/blob/v0.2.44/terminal/strata_control/dsv41_family.py) benefits from more RAM. [WinMoE](https://github.com/idan82labs/WinMoE) shows why the expert count matters. |

These choices separate answer quality, operating cost, size and licensing. The largest checkpoint is a poor proxy for the most useful model.

## Hardware decision

Assume desktop cards, 64 GiB installed system RAM and a single 500 GB decimal M.2 **NVMe SSD**, including the OS. The CPU, RAM channels and SSD model are unspecified. [NVIDIA 30 series](https://www.nvidia.com/en-us/geforce/graphics-cards/30-series/) · [NVIDIA 5070 family](https://www.nvidia.com/en-us/geforce/graphics-cards/50-series/rtx-5070-family/)

| Desktop GPU | First trial | Worth pushing | Main limitation |
|---|---|---|---|
| RTX 3070, 8 GB | Qwen3.5-9B, then Qwen4 hybrid at 4K | Mistral 5 Nano internally, one small media job | Desktop VRAM use and model switching. Keep 4B available. |
| RTX 3080, 10 GB | Qwen4 hybrid at 4K–8K | 119B/122B or Nano, one at a time | The 10 GB card misses several 12 GB runtime thresholds. |
| RTX 3080, 12 GB | Same, start at 8K | Hy4.1, then the DeepSeek experiment | Test the actual card. A 3080 Ti result is a different device. |
| RTX 5070, 12 GB | Preferred new test machine. Qwen4 hybrid at 8K | Best evidence here for Hy4.1 and Nano. Try 16K after a stable run. | Still a single 12 GB card. Slow NVMe and low spare RAM can dominate. |

Keep an existing 3070 or 3080 for the first trial. If a purchase is necessary within this list, favor the 5070. If the goal shifts to routine 700B-class testing, compare a RAM upgrade to 128 GiB and a larger SSD before spending on another 12 GB card. More VRAM or a second worker matters more for concurrent chat and video.

[Compare text generation and prompt processing on the three GPUs](gpu-comparison.html) using one published Mistral 5 Nano test. Host RAM was unspecified in that test.

## Administration and billing

For a staff-only trial, use Open WebUI?s [groups and model permissions](https://docs.openwebui.com/features/authentication-access/rbac/groups/). Its [active indicator](https://github.com/open-webui/open-webui/blob/main/backend/open_webui/models/users.py) means activity in the last three minutes. Use an identity provider for a session inventory. If the administrator needs a separate site, compare [LibreChat?s Admin Panel](https://www.librechat.ai/docs/features/admin_panel). For external customers, [New API](https://github.com/QuantumNous/new-api) already has subscriptions and [Stripe checkout](https://github.com/QuantumNous/new-api/blob/main/controller/subscription_payment_stripe.go). Budget enforcement still needs to cover media jobs.

## What the disk can hold

A proposed starter set takes **80.78 GB of weights**. It includes Qwen3.5-9B, Qwen4 with its vision projector, Z-Image-Turbo INT8, Wan2.2 5B and ACE-Step 1.5 with a 0.6B language model. With Kimi Linear and Mistral Small 4 it reaches **155.24 GB**. Only the active task needs to be loaded. The [storage scenarios](data/storage.csv) assume a 300 GB weight allowance and reserve 200 GB for the rest of the machine. Those reserves are adjustable.

The remaining product work is coordinating GPU ownership across servers, restricting workflows and outputs to the right people, making updates and recovery reliable, and connecting a paying account to enforceable usage limits. **No model files were downloaded, no services were installed, and no hardware tests were run.** Speeds in the research are attributed reports. File sizes come from repository metadata. Proposed limits and deployment choices are estimates.

## Research files

- [Hardware, models and inference engines](01-local-inference.md) covers quantization, RAM and NVMe offload, performance evidence, and extreme cases.
- [Existing hosting and administration options](02-hosting-and-access.md) compares one-click deployment, users, access, sessions, branding, private operation and billing.
- [Image, video and music workflows](03-media.md) compares models, existing user interfaces, admin controls and GPU sharing.
- [Evaluation and capacity plan](04-evaluation.md) gives a later test sequence, storage math, decision criteria and evidence limits.
- [Model inventory](data/models.csv) · [Weight files, pinned revisions and publisher hashes](data/weight-files.csv) · [Performance observations](data/observations.csv) · [Storage scenarios](data/storage.csv)

Links throughout lead to original documentation, source code, license text, model cards or first-hand reports. Review the exact release and license before distribution or public service.
