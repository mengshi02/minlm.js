# minlm.js

**English** · [简体中文](README.zh-CN.md)

**How small can a useful local agent be?**

On our test Mac, the minlm.js executable was **2.62 MiB**. It bundles the [minlm.cpp](https://github.com/mengshi02/minlm.cpp) inference engine, an agent loop and a browser UI. Download model weights separately and choose a model that fits your machine and your task.

[Quick start](#quick-start) · [Choose a model](#choose-a-model) · [Measured performance](#measured-performance)

## From one request to a running service

Open an empty folder in **Code** mode on a machine with Go installed. Try this request.

> Write a Go HTTP server and start it in the background on port 8900.

In a local run with Qwen3.5-4B INT8, the agent created `server.go` and started a background process. Opening `http://127.0.0.1:8900/` in a browser returned:

```text
Hello from Go HTTP Server!
```

Expand the activity log to inspect the file change and process ID. To have the agent check the service itself, add “Fetch the home page after startup and report the status code and response body.”

## Extract a server UUID from a terminal screenshot

A teammate sends a screenshot of a server’s hardware inventory. You need the UUID for an asset record, but the text is inside an image and the serial number is right above it. Paste the screenshot into **Chat** and ask:

> What’s the UUID in this screenshot?

In this run, the agent picked out the UUID from the SMBIOS output and returned just that field. The UI recorded 29 seconds for the full turn. The response is masked here for privacy.

```text
3d4148bf-****-****-****-********6b9f
```

Try a follow-up in the same chat: “Put the manufacturer, product model and boot status in one CSV row. Leave out the serial number and UUID.”

## Built for machines with limited resources

- **Runs on a CPU with a browser.** Once the executable and weights are on disk, inference works offline. The agent needs no GPU, cloud API key, Python or Node.js. Install the tools your project uses separately.
- **Chats share one copy of the weights.** Open a second conversation without loading another model. Limit threads, concurrency and context size to leave room for an editor or compiler.
- **Two core source files.** [minlm.cpp](minlm.cpp) hosts native tools and processes. [minlm.js](minlm.js) runs the agent loop and browser UI. CMake fetches the upstream engine and other dependencies at build time.

## What can you do with it?

| Use case | Mode | Example request |
| --- | --- | --- |
| Offline Q&A and notes | **Chat** answers without project tools. | “Turn the meeting notes below into a checklist with owners and deadlines.” |
| Explore a project and plan changes | **Plan** searches and reads files without writing or running commands. | “Trace how settings load. Which files would a new option touch, and how would we test it?” |
| Automate local work | **Code** edits files, runs commands and manages background processes. | “Write a script to summarize CSV files in this folder. Run it on two samples and report the actual output.” |
| Inspect screenshots | **Chat** accepts an image and follow-up questions. | “What is the first error in this screenshot? Based on what you can see, what should I check next?” |

## Quick start

On macOS or Linux, install Git, CMake 3.24 or later, a C compiler, and a C++20 compiler.

```bash
git clone https://github.com/mengshi02/minlm.js.git
cd minlm.js
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build --parallel 4
./build/minlm.js
```

The first configuration needs internet access. CMake downloads dependencies, verifies their SHA-256 hashes, and caches them in `build/_deps/`. **Download model weights separately** before building or after the first launch.

1. Open the full local URL printed in the terminal, including everything after `#`.
2. Select a model in **Model & inference**. The list includes model directories under `~/model-hub/`. Choose **Other folder…** to enter a different path.
3. Click **Apply & reload**. Future launches with `./build/minlm.js` restore your saved settings.
4. Choose **Open folder** to work on an existing project or **New project** to create a directory. The initial project is the directory where you launched the program.

The UI defaults to English. To switch to Chinese, open the gear menu at the bottom of the sidebar and select **Language**.

> **Execution permissions** — Code mode writes files and runs commands with your user account’s permissions, without per-action approval or an OS sandbox. The project directory sets the working directory. Commands can access the network and files outside the project. Try a temporary project first, or use Plan for read-only exploration.

## Choose a model

Match the model to the task, then select a mode. These examples use minlm.cpp v1.1.0. **Plan and Code require tool calling**, which this engine supports for MiniCPM5 and Qwen3.5.

| Workload | Example model | When to use it |
| --- | --- | --- |
| Lightweight chat | Qwen3-0.6B | Use Chat for short questions, rewrites and information extraction when memory is tight. Paste relevant file excerpts into the conversation. |
| Simple tool calls | MiniCPM5-1B | Find files, read short functions or make a single edit. Start with 2B for multi-step work. |
| Planning and execution | MiniCPM5-2B | Map dependencies and scope changes in Plan. Switch to Code to edit files, run tests and inspect logs. |
| Vision and coding | Qwen3.5-4B, Qwen3.5-9B | Inspect screenshots and charts with a vision checkpoint. Use Plan or Code for text tasks. Try 4B first on limited hardware. |
| Sparse mixture of experts (MoE) | OLMoE-1B-7B-0125-Instruct | Compare summaries or classifications in Chat. Turn thinking off. Only some experts activate per token, but all weights must fit in RAM. |

A model directory should contain `config.json`, `tokenizer.json` and complete Safetensors weights. For sharded models, include the index and every shard. Keep the original templates and preprocessing configuration.

## Running on a constrained machine

After selecting a model, try these limits on your next launch.

```bash
./build/minlm.js --threads 2 --batch-size 1 --context 4096 --max-tokens 1024
```

This limits inference to two threads and one request at a time, with a 4,096-token context window and up to 1,024 output tokens per generation. A shorter context leaves less room for code and conversation history. The executable size measures disk space only. Memory use also depends on model weights, inference caches, and workload.

## Measured performance

These single-run observations come from an Apple M2 Pro with 16 GiB of unified memory running macOS arm64. We used Qwen3.5-4B-INT8-Vision with six CPU threads, temperature 0, warmup off and thinking off.

| Image question | Input tokens | Cached | Prefilled | Time to first token |
| --- | ---: | ---: | ---: | ---: |
| Identify the color of a solid green 256 × 256 image | 107 | 0 | 107 | 9.80 s |
| Ask for the color again in the same chat without reattaching the image | 126 | 100 | 26 | 1.60 s |

Both replies were `green`. Time to first token includes queueing. Each reply used just one token, so these runs cannot establish sustained generation speed.

**File write.** In a separate Code run, we asked the agent to write `lemon` to `notes.txt` without a newline. The full turn took **57.28 seconds** across three inference requests. The write tool itself took **2 ms**. A separate check on disk confirmed exactly five bytes matching the request.

**Executable size.** The macOS arm64 Release build with minlm.cpp v1.1.0 measured 2,744,325 bytes (2.62 MiB) on disk, excluding model weights.

## Examples

### Your first coding task

Open an empty directory, choose **Code**, and send the following request. This example requires Python 3.

> Create hello.py in the current directory. Have it print Hello, minlm! Run it with python3 and report the actual output.

Expand the elapsed time above the answer to see the steps. Check the file changes and command output to verify the result. Code blocks in a reply do not execute automatically.

- **File changes** — Open the upper-right panel to browse files and Git changes. Review diffs, undo, or redo edits made by file tools. Undo checks the current file contents first. It cannot reverse shell command side effects.
- **Background services** — Ask the agent to start a service in the background and check its port. View logs or stop processes under **Settings → Background processes**.
- **Concurrent tasks** — Submit a task in another chat. The sidebar shows which chats are running. The stop button and Esc cancel only the current chat’s task. Completed edits remain on disk.

### Image questions

Select **Qwen3.5-4B** with vision weights and a vision-capable minlm.cpp build (older text-only INT8 exports lack these weights) and click **+**, drag an image into the composer, or paste from the clipboard. PNG, JPEG, and WebP files up to 20 MiB are supported.

Attach one image at a time. Ask follow-up questions without attaching it again. Sending a new image resets the visual context. Chat history keeps a thumbnail, and the temporary inference image is removed after the turn. Upload the original again to resume image analysis after a restart.

## Configuration

The first launch creates `~/.minlm/settings.json`. Set `MINLM_HOME` to store settings and chat data in a different directory.

| Setting | Default | Purpose |
| --- | --- | --- |
| `model` | `""` | Local model directory selected in the UI |
| `context` | `8192` | Context window in tokens |
| `max_tokens` | `2048` | Output limit per generation, smaller than the context window |
| `temperature` | `0.9` | Set to 0 for greedy decoding |
| `top_p` / `top_k` | `0.95` / `20` | Sampling parameters |
| `thinking` | `true` | Enable thinking by default on supported models |
| `language` | `"en"` | UI language, also accepts `"zh"` |

**Settings → Model & inference** saves global defaults. All chats share one model instance. Wait for all tasks to finish before switching models. Switching clears the inference cache and keeps chat history on disk.

**Settings → Prompts & memory** controls project and mode preferences. You can enable thinking for Code, disable it for Chat, or inherit the global setting. Choose how much chat history to include. Insert `{{soul}}` and `{{memory}}` in a prompt to include the project’s `SOUL.md` and `MEMORY.md`.

### Command-line overrides

Command-line arguments apply to the current launch. When passing a model directory explicitly, add `--agent` to enable project tools.

```bash
# Load a model with project tools enabled
./build/minlm.js ~/model-hub/MiniCPM5-2B --agent --temperature 0

# Start an image chat
./build/minlm.js ~/model-hub/Qwen3.5-4B-INT8-Vision --no-thinking

# Use the saved model with one inference request at a time
./build/minlm.js --batch-size 1
```

One server accepts up to four active tasks and schedules two concurrent inference requests by default. Wait for a turn to finish before submitting another in the same chat. Chats share the filesystem, so avoid editing the same file concurrently.

## Developing with a local engine

The default build pins minlm.cpp v1.1.0. To test unreleased changes, point CMake at the upstream source directory containing `minlm.cpp`.

```bash
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release \
  -DMINLM_SOURCE_DIR="$HOME/cpp/minlm.cpp"
cmake --build build --parallel 4
```

CMake remembers the path. Rebuild and restart after source changes. To return to the pinned version, clear the cached path.

```bash
cmake -S . -B build -U MINLM_SOURCE_DIR
cmake --build build --parallel 4
```

## Community

[Contributing](CONTRIBUTING.md) · [Security policy](SECURITY.md) · [Code of conduct](CODE_OF_CONDUCT.md)

## License

minlm.js is licensed under [Apache-2.0](LICENSE). Retain the licenses for minlm.cpp, QuickJS, cpp-httplib, and markdown-it when distributing the application. Model weights are subject to their respective licenses.
