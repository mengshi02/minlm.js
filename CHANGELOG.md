# Changelog

## 1.1.0

The first tagged release of minlm.js brings local chat, project tools and image questions together in a single executable.

### Added

- Choose Chat for questions, Plan for read-only exploration, or Code for editing files and running commands. Inspect diffs, undo file edits and review Git changes in the browser.
- Inspect time to first token, cache hits, prefill and decode rates, and tool execution times. Tool-result requests disable thinking.

- Launch `./build/minlm.js` without arguments, choose a local model in the browser, and restore the selection on the next launch.
- Save model settings, sampling parameters, thinking preferences, and UI language in `~/.minlm/settings.json`. Set `MINLM_HOME` to use a different data directory.
- Run up to four tasks across chats and projects with one shared model. Two inference requests can run concurrently by default. Use `--batch-size 1` to reduce resource use.
- Track active tasks in the sidebar and stop the current chat independently.
- Ask questions about images with Qwen3.5-4B-INT8-Vision. Attach, paste, or drop a PNG, JPEG, or WebP image, then ask follow-up questions in the same chat.
- Search project files by name or content and read large files in sections.
- Start background services, inspect logs, check local HTTP endpoints, and stop processes from Settings.
- Render Markdown in streaming replies and restored chats, including tables, headings, nested lists, and fenced code blocks.

### Changed

- Centralize Chinese UI strings and use English defaults for agent instructions and tool messages. Switching the UI language leaves model requests unchanged.

- Keep project navigation, chat history, file browsing, and draft editing available during inference. Model switching waits for active tasks to finish.
- Use a model dropdown with a custom directory option and in-page dialogs for confirmations and text input.
- Check requested actions against tool results and retry missing steps. Rebuild long coding sessions using recent context and execution records when needed.
- Consolidate the native host into `minlm.cpp` and pin the upstream engine to [v1.1.0](https://github.com/mengshi02/minlm.cpp/releases/tag/v1.1.0). CMake now downloads pinned dependencies, verifies SHA-256 hashes, and caches them under `build/_deps/`.
- Provide an English [README](README.md) and a [Simplified Chinese guide](README.zh-CN.md), both with low-resource launch examples.

### Upgrade notes

- The executable changed from `minlm-agent` to `build/minlm.js`. Update scripts that launch the old binary or use `bin/minlm.js`.
- A clean build needs internet access to fetch dependencies. Download model weights separately. For local engine development, set `-DMINLM_SOURCE_DIR=/path/to/minlm.cpp`.
- On macOS and Linux, launching without arguments enables agent mode. Code mode runs commands and writes files with your account's permissions, without per-action approval or an OS sandbox.
- Attaching an image switches to Chat. Use Qwen3.5 with vision weights. MiniCPM-V is no longer supported. Sending a new image replaces the visual context. History retains a thumbnail. Upload the original again after restarting the service.

## 0.9-loop — 2026-12-22

Development snapshot at commit `269bd70`.

- Moved the active application to the repository root and excluded local tests, documentation, and experiments from version control.
- Included project-scoped chat history, Code, Plan, and Chat modes, file diffs and undo, a project browser, and a read-only Git changes panel.
