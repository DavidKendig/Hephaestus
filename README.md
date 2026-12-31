# Hephaestus

Runs an AI on a company's own computer. One small C program downloads the model from Hugging Face, runs it, measures it and shows an admin screen in the browser.

**Hephaestus supports Qwen4 chat, code as text, images and short videos.** Music is planned. There are no user accounts yet. The program answers only on the computer it runs on.

## Start the Linux AppImage

On x86-64 Linux, make the file executable and run it from a terminal.

```sh
chmod +x Hephaestus-0.1.0-x86_64.AppImage
./Hephaestus-0.1.0-x86_64.AppImage
```

The admin screen opens at http://127.0.0.1:7860. Press Ctrl+C in the terminal to stop the server. Use `--no-open` to skip opening the browser. If FUSE is unavailable, start it with `APPIMAGE_EXTRACT_AND_RUN=1 ./Hephaestus-0.1.0-x86_64.AppImage`.

The AppImage includes both CPU engines. Download models separately from **Models**. It saves settings, logs, models and editable contexts in `$XDG_DATA_HOME/Hephaestus` (normally `~/.local/share/Hephaestus`). To use separately installed engines, pass `--engine-root /path/to/folder` pointing to the parent of `engine` and `engine-media`. The host supplies glibc, libcurl, libstdc++ and libgomp. Compatibility with older distributions depends on the build system.

## Start it on Windows

You need Windows 10 or 11, about 40 GB of free disk space and, for good speed, an NVIDIA card with 8 GB or more: RTX 20 series or newer, with driver 580 or newer. To build it, install the free [Build Tools for Visual Studio](https://visualstudio.microsoft.com/downloads/#build-tools-for-visual-studio) with "Desktop development with C++".

```bat
scripts\build.cmd
scripts\get-engine.cmd
build\bin\hephaestus.exe
```

The first command builds the program, the second downloads the AI engine (656 MB, checked against its published SHA-256), the third starts everything and opens the admin screen at http://127.0.0.1:7860. Images and videos need a second engine, see [Images and videos](#images-and-videos).

If other people have accounts on this computer, put the folder below your own user folder. Windows lets every account change files in a folder that lies directly on a drive, and so replace the program.

Then, in the admin screen:

1. **Models**: press *Show packs*, then *Download*. The recommended pack is 36.2 GB. A download can be paused, and nothing is lost by a crash or a restart: press *Resume* to go on.
2. Press *Load*.
3. **Try it**: write a message. Speed, RAM, video memory, CPU and GPU use are shown while it answers.

## What the admin screen does

| Page | |
|---|---|
| Top bar | Shows on every page whether the model is loaded, and loads or unloads it. |
| Every page | Questions of other AIs that want to control Hephaestus, with *Allow* and *Refuse*. |
| Try it | Switches between Chat, Code, Image and Video, with live readings. Chat and Code have a test conversation with speed figures for every answer, and share one loaded model, so that switch is instant. Image and Video have a form for the description, the size, the length and the seed. Image can also change a picture and use LoRAs. |
| Models | Download, load, unload and delete chat models, image and video AIs and LoRAs. |
| Context | Choose and edit the master context for Chat and Code. |
| Performance | Live meters and a repeatable benchmark for chat models (tokens per second, RAM, video memory, CPU). |
| Settings | Context size, memory mode, video memory to leave free, drafting, idle unload, control by other AIs, appearance (dark, light or like the system). |

## Master contexts

A master context is a Markdown file with standing instructions, for example who the company is and how the assistant should answer. The administrator keeps these files in one folder ([contexts](contexts), or any other folder on this computer) and selects one per mode. The model gets it before every conversation, and the conversation itself never contains it. An edit counts from the next message on, with any editor.

The model reads a master context once. Its processed form is kept in memory and on the disk, so a long one does not slow down later conversations or restarts.

## Images and videos

Windows and Linux use a second engine, [stable-diffusion.cpp](https://github.com/leejet/stable-diffusion.cpp), for images and videos. Chat works without it. Install it once from the project folder. The NVIDIA download is about 1 GB and the installer checks its published SHA-256.

```bat
scripts\get-engine.cmd -Media
```

```sh
./scripts/get-engine.sh media
```

Then, in the admin screen:

1. **Models**: under *Image and video AIs* press *Download*. A download can be paused and resumed like any other.
2. Press *Load*. Only one AI is loaded at a time. Hephaestus checks the engine version and required library files before unloading the current model. A later failure, such as running out of video memory, can still require reloading the previous model.
3. **Try it**: choose *Image* or *Video*, describe what you want to see and press Enter.

| AI | Makes | Download | Sizes | License |
|---|---|---|---|---|
| Z-Image Turbo | Pictures (PNG), also with readable text in them | 11.2 GB | 1024 x 1024, 1280 x 720, 720 x 1280, 1216 x 832, 832 x 1216, 512 x 512 | Apache-2.0 |
| FLUX.2 klein | Pictures, the fastest of the three | 8.9 GB | the same | Apache-2.0 |
| Qwen Image | Pictures, the best of the three at longer texts in them, by far the slowest | 20.7 GB | 1024 x 1024, 1328 x 1328, 1280 x 720, 720 x 1280, 1664 x 928, 928 x 1664, 512 x 512 | Apache-2.0 |
| FastWan 2.2 | Videos (WebM) of 1 to 5 seconds, 16 frames per second, without sound | 12.9 GB | 832 x 480, 480 x 832 | Apache-2.0 |
| Wan 2.2 | The same. FastWan was made from it to be faster | 12.9 GB | the same | Apache-2.0 |

On drives that support hard links, shared files are verified before reuse. With Z-Image Turbo installed, FLUX.2 klein normally needs only 4.6 GB more. With either video AI installed, the other normally needs 5.4 GB more. If a shared file fails verification, Hephaestus downloads a fresh copy for the new pack.

Each AI is a fixed set of files from Hugging Face, with the exact version and the SHA-256 of every file written in [src/media.c](src/media.c). Other image and video models cannot be added in the admin screen.

### Change a picture

In *Image*, press *Change a picture*, paste one or drop it on the page. Then describe what should change and what should stay. *Change this picture* below a result goes on from there. The result has the shape of the original at about one megapixel. Parts that you did not mention can change slightly, because the AI draws the whole picture again.

Only **FLUX.2 klein** can do this. If another AI is loaded, the page offers to load it. It has room in 10 GB of video memory: on an RTX 5070 an edit took 9 seconds, and together with a LoRA the whole computer used 7.6 GB at the peak.

### LoRAs

A LoRA is a small file, often 50 to 300 MB, that teaches an image AI a style, a person or a thing. Under *Models*, *LoRAs for the image AIs*, enter a repository of Hugging Face and download the file. Then switch it on under *LoRAs* in *Image*, with a strength from -2 to 2. Up to four can be used at once.

- A LoRA only works with the AI it was made for. Hephaestus reads that from the file after the first part of the download, and refuses LoRAs for AIs that it does not offer, such as FLUX.1 or SDXL.
- Many need certain words in the description. The page shows them if the publisher names them.
- Each LoRA has a license of its own, and some forbid business use or name none. The license is shown before and after the download. Hephaestus does not judge it.

### Good to know

The sizes above are disk space. Actual RAM, video memory and generation time depend on the AI, resolution, duration and other programs using the card. The *Try it* page shows the model name, seed and elapsed time with each finished result.

The limits:

- One picture can be changed at a time. Marking an area, combining several pictures and videos that start from a picture are not possible.
- Requests are answered one after the other, with one picture or video each.
- The server returns generated files in the response. The admin screen keeps them until the page closes. Save the ones you want to keep.
- To repeat a result, use the same AI, description, size, duration and seed. An AI unloaded by the idle timer wakes for the next request of the same kind.

## What the AIs may do

They answer with text, images and videos, and with nothing else. They cannot run programs, use tools or open addresses. No part of the server does any of that for them, and a request that offers tools to a model is refused. Program code in an answer is only text.

### Control by other AIs

Other AIs can control Hephaestus, but Hephaestus controls no other program. It is an MCP server, and never connects to one. For Claude Code, run

```sh
claude mcp add --transport http hephaestus http://127.0.0.1:7860/mcp
```

Claude can then see which AIs and LoRAs are installed, load and unload an AI, and make and change pictures. Loading, unloading and saving a file wait until you allow them in the admin screen, so keep it open. Making a picture with the AI that is already loaded does not ask. To change a picture, the other AI can name any PNG or JPEG on this computer.

These questions guard the MCP tools. They are no lock against other programs: whatever runs on this computer can also use the [plain API](docs/api.md), which does not ask.

### The process of the AI

Every AI runs in a process of its own, and the operating system enforces this for that process:

| System | |
|---|---|
| Windows | It cannot start other programs. It is not cut off from the network. |
| Linux | It can neither start programs nor open network connections. |
| macOS | The code for this is written, but was never tested. |

Downloads are made by the server, never by the process with the AI, and only when somebody starts one in the admin screen or through the API. Only files that hold the numbers of a model are accepted (`.gguf`, `.safetensors`), no programs.

## How it keeps the load low

Qwen4-35B-A3B is a mixture of experts: only a small part of its weights is used for each token. The experts used most stay in the video memory, and the memory setting decides where the others are. Measured on an RTX 5070 with 12 GB and a Ryzen AI 9 HX 370, with the recommended pack of 36.2 GB and a context of 16,384 tokens:

| Memory setting | Writes | RAM that stays taken | RAM other programs can take back | CPU threads busy | Loads in |
|---|---|---|---|---|---|
| **Light** (default): experts come from the SSD | 22 to 30 tokens/s | 1.3 GB | 2.4 GB | 0.5 | 5 to 6 s |
| Balanced: experts stay in spare RAM | 45 to 51 tokens/s | 1.1 GB | 20 GB | 1 | 8 to 10 s |
| Fast: experts in reserved RAM | 53 to 60 tokens/s | 21.3 GB | none | 1 | 15 to 17 s |

- **Video memory:** 10 GB in each case. When it is limited to about 6 GB, as on an 8 GB card, light writes 13 tokens/s and the other two about 30.
- **Without a graphics card:** 21 tokens/s with 8 busy threads, 1.2 GB of RAM taken and 19 GB that can be taken back.
- **First word of an answer** in light mode: about 0.5 s after a short follow-up question, 3.5 s after 500 new tokens, 14 s after a document of 12,000 tokens. The other two settings take about half of that. In balanced mode the very first question after loading takes about 10 s longer, because the system then reads the file into RAM.
- **Idle:** no measurable CPU use. *Unload when idle* also gives back the RAM and video memory.
- **SSD:** light reads about 40 to 60 MB for each written token, so it needs an NVMe SSD to be this fast. It only reads, which does not wear the SSD.
- **Compared with the official llama.cpp server** and the same file: its best setting writes 65 tokens/s, but keeps 10 CPU threads busy for it.

## Use it from other programs

The APIs for chat and for images are compatible with OpenAI's: `POST http://127.0.0.1:7860/v1/chat/completions` and `/v1/images/generations`. `/v1/videos/generations` works like the one for images. The AI that is loaded answers, and a request for another kind gets an error. All endpoints are described in [docs/api.md](docs/api.md).

To make a picture on Linux, load an image AI and run

```sh
curl -s http://127.0.0.1:7860/v1/images/generations -H 'Content-Type: application/json' \
  -d '{"prompt": "A red fishing boat in a harbor at sunrise, photo", "size": "1024x1024"}' \
  | python3 -c 'import base64, json, sys; sys.stdout.buffer.write(base64.b64decode(json.load(sys.stdin)["data"][0]["b64_json"]))' > boat.png
```

The same in PowerShell on Windows:

```powershell
$body = @{ prompt = 'A red fishing boat in a harbor at sunrise, photo'; size = '1024x1024' } | ConvertTo-Json
$answer = Invoke-RestMethod http://127.0.0.1:7860/v1/images/generations -Method Post -ContentType 'application/json' -Body $body
[IO.File]::WriteAllBytes("$PWD\boat.png", [Convert]::FromBase64String($answer.data[0].b64_json))
```

For a video, load a video AI and send `{"prompt":"A red boat sails across the harbor","size":"832x480","seconds":3}` to `/v1/videos/generations`. Save the decoded bytes as `boat.webm`. The square image size in the earlier example is invalid for these video models.

## How it is built

`hephaestus.exe` is one file of 0.6 MB with no installer. It runs as a small server, and starts itself a second time as the worker that holds the model. Unloading ends the worker, which gives back all of its memory, and a crash in the graphics driver cannot take the admin screen down.

| Path | |
|---|---|
| [src/worker.c](src/worker.c) | Loads Qwen4 and generates: placement of the weights, prefix cache, drafting, sampling. |
| [src/worker_media.c](src/worker_media.c) | Makes images and videos. |
| [src/media.c](src/media.c) | The list of image and video AIs, with their files and settings. |
| [src/prompt.c](src/prompt.c) | Qwen4's conversation layout, tested against the publisher's template. |
| [src/model.c](src/model.c) | Starts, stops and supervises the worker, and queues requests. |
| [src/hf.c](src/hf.c) | Downloads from Hugging Face: parallel, resumable, checked by SHA-256. |
| [src/app.c](src/app.c), [src/chat.c](src/chat.c), [src/generate.c](src/generate.c) | API and settings. |
| [src/mcp_server.c](src/mcp_server.c) | The tools for other AIs, and the questions to the person. |
| [src/http.c](src/http.c) | The web server. |
| [src/plat_win32.c](src/plat_win32.c), [src/plat_posix.c](src/plat_posix.c) | Everything that differs between operating systems. |
| [ui](ui) | The admin screen, plain HTML, CSS and JavaScript. |

The calculations are done by [llama.cpp](https://github.com/ggml-org/llama.cpp) (MIT license) in the exact release `b13726`, and for images and videos by [stable-diffusion.cpp](https://github.com/leejet/stable-diffusion.cpp) (MIT license) in the exact release `master-1352-400a530`. Models, settings and logs are in `data`.

After a build, run `scripts\env.cmd ctest --test-dir build -j 4` on Windows or `ctest --test-dir build -j 4` on Linux and macOS. CMake includes the admin-screen test if Node.js is installed. The tests use separate files in the build directory. The Python mock server simulates chat only.

When you reinstall an engine, the installer keeps the previous folder in a uniquely named `.previous.*` directory and prints its location. Allow space for both installations. A failed Windows install may also leave a `.new.*` staging directory. Existing `.old` and `.new` folders are left alone.

## Linux and macOS

Build with `./scripts/build.sh` and install the chat engine with `./scripts/get-engine.sh`. Online installs require curl. On Ubuntu, install the build and download tools with `sudo apt install build-essential cmake libcurl4-openssl-dev curl`. The Linux media installer also needs CMake, unzip or bsdtar to unpack the archive.

- **Linux:** the whole program was built and run on Ubuntu 24.04 with the CPU engine, including answers from Qwen4. It has not been run there with a graphics card.
- **macOS** has an untested chat build. The image and video engine is unavailable on macOS.

### Build and test the AppImage

On x86-64 Linux, install the normal build dependencies plus ImageMagick 7 (`magick`), tar, a ZIP extractor and [appimagetool](https://github.com/AppImage/appimagetool). Put appimagetool on PATH or set `APPIMAGETOOL` to its executable path. Set `APPIMAGE_RUNTIME` to a local x86-64 AppImage runtime to avoid fetching one during packaging.

```sh
./scripts/appimage.sh
(cd dist && sha256sum -c Hephaestus-0.1.0-x86_64.AppImage.sha256)
python3 tests/test_appimage.py dist/Hephaestus-0.1.0-x86_64.AppImage
```

Packaging uses the engine installer to verify both CPU archives. Set `ARCHIVES` to the directory containing previously downloaded archives for an offline build with a local runtime. The smoke test runs twice in a temporary data folder and checks the UI, API, metrics, settings and edited contexts without downloading models.

## Research

The earlier comparison of models, hardware, hosting options and media generation is in [research](research/README.md).
