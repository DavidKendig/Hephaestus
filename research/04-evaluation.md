# Capacity budget and evaluation plan

[Overview](../README.md) · [Inference](01-local-inference.md) · [Administration](02-hosting-and-access.md) · [Media](03-media.md)

**Research snapshot · 26 December 2026.** This is a test plan for a later phase. No software or models were installed or benchmarked. The proposed limits below are starting points for a pilot. They are neither vendor specifications nor measured service levels.

## 1. Plan the 500 GB drive

Count decimal GB for purchases and file transfers. Divide bytes by 1,073,741,824 for GiB. A 500 GB drive is about **465.66 GiB** before formatting or recovery partitions. Assume it is also the boot drive.

| Proposed allocation | GB | Rationale |
|---|---:|---|
| OS, drivers and unrelated files | 60 | Check the existing installation before enrollment. |
| Container layers, environments, databases and logs | 40 | Several CUDA or PyTorch environments can exceed this. Avoid duplicating them. |
| Uploaded files, generated media and work in progress | 50 | Enforce retention and quotas. A local cache is not a backup. |
| Free space for staging updates and recovery | 50 | Enough for some one-pack replacements. Oversized packs need a separate update strategy. |
| Weight allowance | **300** | One stored copy of each selected pack, including mandatory tables. |
| Total | **500** | Adjust all categories using actual free space. |

### Combinations that can coexist on disk

| Scenario | Weights, GB | Remaining from 300 GB | Implication |
|---|---:|---:|---|
| Two chat models, vision, image, video, music | 80.78 | 219.22 | Recommended starter set. |
| Starter plus Kimi Linear and Mistral Small 4 | 155.24 | 144.76 | Comfortable download and rollback room under the stated assumptions. |
| Qwen4 and Mistral 5 Nano with Nano draft and vision | 81.56 | 218.44 | Temporary internal comparison. |
| Starter plus Hy4.1 with draft and vision | 208.75 | 91.25 | Plausible 12 GB evaluation installation. |
| DeepSeek IQ1_S with draft, vision and 9B fallback | 229.14 | 70.86 | Dedicated experiment. Verify minimum free room for the largest shard and any repacking. |
| Same DeepSeek bundle plus starter instead of only 9B | 304.24 | −4.24 | Over budget. The starter already includes 9B. |
| Kimi K2.5 TQ1 plus starter | 320.31 | −20.31 | Exceeds the proposed allowance even at very low precision. |
| Kimi K2.5 Q2 alone | 374.76 | −74.76 | Possible raw disk fit with a radically smaller reserve. Little room for the rest of the service. |

See [storage.csv](data/storage.csv) for each exact set of model IDs. The starter is Q9 + Q4Q + Q4V + ZIT + WAN22 + ACE6. The selected weights occupy about 75.23 GiB. Allow extra space for tokenizers, node packages, cached graph data, alternate draft models and conversion or unpacking. The same application can store a model more than once in separate caches. An update with a second full copy of the 214.44 GB DeepSeek pack exceeds available space under this plan. Prefer verified reusable files and staged, reversible changes. Keep independent backups of configuration, users and business data.

## 2. What to benchmark before choosing a product

### Record the machine

For each desktop, capture the GPU model and dedicated VRAM, display load, CPU model and instruction support, physical cores, memory channels and speed, installed and available memory, OS, NVIDIA driver, CUDA build, power limits and cooling. Record the SSD model, PCIe generation and width, free space, direct versus virtualized storage, sequential and random reads, and thermal behavior. If running under WSL, Docker or a service manager, check what memory the process can actually use. [A Strata field report](https://github.com/Niko1221/Strata/issues/11375) documents how a service-level memory cap defeated the intended RAM cache.

### Run the smallest informative sequence

| Stage | Comparison | What it decides |
|---|---|---|
| 1. Establish a floor | Qwen3.5-9B Q4_K_M at 4K, then Qwen4 UD-Q4_K_XL on llama.cpp and Strata. Start at one request. | Does a customer need a separate quick model? Is the specialist engine worth maintaining? |
| 2. Assess answer quality | Qwen4 Q4 versus Q5, Mistral Small 4 119B and Qwen3.5-122B IQ3_S, Kimi Linear Q4. Add Mistral 5 Nano IQ3_S in a permitted temporary internal test. | Choose the smallest candidate meeting quality and response targets. Compare errors and cost per accepted answer. |
| 3. Stress the memory boundary | Qwen3.8 as an internal comparison if permitted. On 12 GB try Hy4.1 IQ2_CH, then DeepSeek IQ1_S. On 8–10 GB isolate the Qwen397B experiment. | Decide which models to publish, offer only as slow jobs, or remove. Log any change to routing. |
| 4. Run media separately | Test one saved workflow per modality, then unloaded and warm transitions from chat to media and back. | Identify peak allocations, cold-start cost and timeouts. Prove the machine can return to chat without manual cleanup. |
| 5. Compare portals | Use the same approved backend and test accounts in Open WebUI and LocalAI. Add LibreChat if a separate admin service is critical. | Check what a small office can operate without command-line intervention. |
| 6. Validate tenancy and billing | Two unrelated organizations or isolated test deployments, one admin, two users and one revoked user. Use sandbox payment events only. | Confirm access boundaries, cost reconciliation, idempotent retries and revocation before any external access. |

### Make the numbers comparable

- Freeze engine version, pack revision, chat template, context, reasoning effort, enabled tools, output cap, draft mode, sampler and placement. Record any implicit download, conversion, changed expert count or automatic CPU fallback. Keep vision off for the text baseline.
- Measure one cold process launch, one discarded warmup and at least five warm runs per configuration. Use short prompts and fresh 4K, 8K and 16K inputs that leave space for output. Separate a repeated prefix test. Repeat the finalists for at least 30 runs under ordinary load and report medians, p95 and failures with sample counts.
- Measure prompt ingestion, time to first token, **time to first visible answer**, generation rate, wall time to completion and accepted output length. Separate queue time and reasoning tokens. Track peak host usage and commit, VRAM, hard page faults, SSD reads per token, GPU utilization, energy if available and restart time.
- Run at one active sequence, then two. Attempt four only if two are stable. Keep prompt and answer lengths fixed when comparing. Record per-user latency as well as aggregate throughput. A stream that terminates early, produces gibberish or fails a tool call is a failed trial even if its tokens/s look impressive.
- Use [llama-bench](https://github.com/ggml-org/llama.cpp/blob/master/tools/llama-bench/README.md) for a low-level baseline, then measure actual HTTP requests through the chosen UI. [Strata's benchmark example](https://github.com/Niko1221/Strata/issues/8697) separates timing and truncation. Benchmark with synthetic or approved material and disable result publication.

### A small business evaluation set

Use 30 synthetic cases with reference answers. Include five each for email drafting with constraints, accurate policy Q&A with a missing-information case, extracting invoices to a strict schema, spreadsheet arithmetic checked independently, long-document summarization with source references, and tool selection including a request that must be denied. Repeat representative cases with a second user to detect leakage. Blind the reviewer to model identity and score correctness, completeness, grounding, instruction following and time to usable answer. Report critical errors separately from averages.

For images check text legibility, prompt adherence and repeatability at two sizes. For video verify playback, actual dimensions, duration, motion and visual continuity. For music use original prompts and check duration, silence, clipping, artifacts and rights compliance. Include malformed uploads and a cancelled job. Measure both generation and reloading chat afterward.

## 3. Decision gates for a later pilot

These thresholds are recommendations to revise with the business. They do not describe an existing installation.

| Tier | Suggested initial test | Consequence of failure |
|---|---|---|
| Quick chat | On short warm prompts, p95 first visible answer ≤ 5 seconds and median generation ≥ 15 tokens/s. | Try 9B or 4B, cap reasoning and shorten context. |
| Higher-quality chat | Require a measurable quality improvement, short-prompt p95 first visible answer ≤ 15 seconds and median generation ≥ 5 tokens/s. | Restrict to queued work or retain the faster model. |
| Slow analysis | Report estimated wait and allow cancellation. A 300-token answer at 1 token/s already takes five minutes plus prefill. | Keep lab-only if it cannot finish reliably, routes fewer experts without disclosure or blocks the office. |
| Media | Complete five consecutive jobs for each offered preset and return to chat each time. Include cold start, failure and cancellation. | Reduce resolution, frames or helper size. Offer a separate worker if interruptions are unacceptable. |
| Quality | Aim for at least 27 of 30 approved cases with zero critical errors, then expand the test set before consequential use. | Review failed cases by task. Limit the model's enabled functions. |
| Access and cost | No unauthorized model calls, cross-user artifacts or stale-key access. Zero duplicate charges in retry, timeout and cancellation tests. | Keep external access disabled pending correction. |
| Deployment | First install, restart, offline chat, update, rollback and restore succeed on each supported host. A failed download leaves the last good configuration usable. | Narrow the supported hardware or package list until reproducible. |

**Capacity example.** A machine generating 15 tokens/s needs at least 20 seconds for a 300-token reply. Four serialized requests arriving together need at least 80 seconds to finish, before prompt processing, reasoning or any video job. Even a quick model cannot guarantee short waits if the same GPU is occupied by a several-minute render. Make queue depth and estimated waits visible. Test scheduled media windows or a second worker before selling concurrency.

## 4. Evidence and reproducibility

- [models.csv](data/models.csv) contains 54 selected bundles or companions. Each row has a stable local ID, role, exact bytes, decimal GB, GiB, primary repository revision and a short license screen. A row is an example selection. It does not list every quantization.
- [weight-files.csv](data/weight-files.csv) contains 252 file references. We queried publisher and quantizer Hugging Face model metadata with file sizes, selected the named packs, summed all numbered shards and added separate required lookup tables where applicable. Each row has a repository, revision, filename, byte count, repository-provided SHA-256 and pinned file page. Hashes are metadata. The binaries were not downloaded or verified locally. Repeated files can appear in multiple alternatives. Do not add all inventory rows together.
- [observations.csv](data/observations.csv) contains 32 reported observations with engine, hardware, workload, units, caveats and source. Blank measurements mean unreported or inapplicable. A vendor release, a maintainer test, a user issue and a storage calculation have different evidentiary weight. The file does not pool their averages.
- [storage.csv](data/storage.csv) sums the selected bundle IDs using raw bytes. Remaining space equals 300,000,000,000 bytes minus that sum. Values in prose are rounded independently. Sidecar usage depends on the chosen runtime.
- Documentation links can move. Model revisions in the data are pinned. Strata release comparisons distinguish [0.2.42](https://github.com/Niko1221/Strata/releases/tag/v0.2.42), [0.2.43](https://github.com/Niko1221/Strata/releases/tag/v0.2.43) and [0.2.44](https://github.com/Niko1221/Strata/releases/tag/v0.2.44). Recheck the exact container, CUDA support, engine, model license, dependency licenses and file digests at installation time.

**Open questions that need hardware or business evidence** include the actual CPU and SSD, peak simultaneous demand, acceptable interruptions, whether customer machines have spare OS disk space, and which entity will provide inference to outsiders. Public sources alone cannot settle them.
