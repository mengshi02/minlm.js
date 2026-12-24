# Contributing to minlm.js

minlm.js is a small local coding assistant for resource-constrained machines. Keep changes focused. For a new dependency or an extra model request, explain what it costs and what users gain.

## Before opening a pull request

1. Reproduce the problem in a disposable project. For security issues, follow [SECURITY.md](SECURITY.md).
2. Branch from `main`. Edit the browser UI and agent loop in `minlm.js`, or the native host in `minlm.cpp`. The upstream inference engine is a separate project. Files under `build/_deps/` are generated.
3. Build from the repository root. Use the [build guide](README.md) for prerequisites and model setup.

   ```sh
   cmake -S . -B build -DCMAKE_BUILD_TYPE=Release -U MINLM_SOURCE_DIR
   cmake --build build --parallel 4
   ```

4. Run the executable with isolated settings and a disposable working directory. This example uses a POSIX shell.

   ```sh
   app="$PWD/build/minlm.js"
   scratch="$(mktemp -d)"
   mkdir "$scratch/project"
   (cd "$scratch/project" && MINLM_HOME="$scratch/state" "$app")
   ```

   Select a local model. This separates test data from your normal sessions. Commands still run with your account's permissions.

## What to verify

- **UI** — Check English and Simplified Chinese, reload after switching languages, and confirm that user text, code and command output stay unchanged. Keep Chinese UI strings in the `zh` dictionary.
- **Agent** — Try a read, a write and a command. Check the actual file and exit status. Include a failure or cancellation case and confirm the assistant does not claim success.
- **Engine** — For a dependency update, pin the release commit and SHA-256 hashes in CMake. Test a fresh build without a local engine override.
- **Performance** — Compare the same model, prompt and settings. Report cold and cached runs separately.

Include reproduction steps, expected and observed results, OS, model and tests run in the pull request. Note anything you could not test. Update both READMEs for user-facing changes. Exclude weights, local settings, chat history and build output.

Please follow the [Code of Conduct](CODE_OF_CONDUCT.md).
