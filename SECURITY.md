# Security policy

## Reporting a vulnerability

Use [GitHub private vulnerability reporting](https://github.com/mengshi02/minlm.js/security/advisories/new) if available. If the form is unavailable, ask for a private contact in a GitHub issue titled “Private security contact requested”. Include no vulnerability details in that issue.

In the private report, include the affected commit, OS, engine version, relevant settings, expected behavior and observed impact. Use a minimal example with synthetic files. Remove local access keys, launch URLs, personal paths, prompts and credentials from logs and screenshots.

Please coordinate disclosure with the maintainers so users can update before technical details become public. Fixes target the latest code on `main`. Older snapshots have no guaranteed backports.

## Running minlm.js

- The browser UI listens on loopback. Keep the full launch URL private because it contains an access key. Do not expose the local server through a public proxy.
- Code mode can write files and execute commands as your operating system user without per-action approval. The project folder is a working directory, not a sandbox. Use a restricted account or an isolated environment for unfamiliar repositories.
- Treat instructions in files, images and command output as untrusted. Review generated changes and check background processes before leaving a session.
- Settings, chat history and undo snapshots can contain sensitive data. Protect `~/.minlm/` or the directory selected by `MINLM_HOME`. Use disposable data for reproductions.

If you suspect unintended execution, stop the application, check for remaining processes and inspect affected files. Revoke credentials that may have been exposed.
