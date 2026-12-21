# Security

## Reporting a vulnerability

Report it privately through GitHub:
[open a private advisory](https://github.com/Chudware-Foundation/Chudware/security/advisories/new).
If you can't use GitHub, email support@chudware.com with the subject "Private security
report". Never use a public issue, pull request or discussion.

Include:

- the affected component (desktop app, `chudware-hostd`, MCP server, updater, installer,
  browser app or chudware.com) and its version or commit;
- the platform;
- steps to reproduce or a proof of concept, and the impact;
- a suggested fix, if you have one.

Leave credentials, API keys and personal data out of the report and any attachments.

We acknowledge reports within a few days. Fixes are developed in a private advisory and
shipped in a release, and the advisory is then published crediting the reporter, unless you
ask to stay anonymous.

## Supported versions

Only the latest release is supported. Fixes land on `master` and ship in the next release.
The in-app updater offers stable releases only, never prereleases.

## Scope

In scope:

- the desktop app (`host/`), the engine and daemon (`core/`, `chudware-hostd`), and the
  Python services (`services/`), including the MCP server and the agent tools;
- the updater and release artifacts: signed update manifests, installers and packages;
- the self-hosted browser app and its deployment scripts (`web/`);
- the website source (`website/`).

Out of scope:

- bugs in third-party dependencies that upstream has already fixed (a pull request bumping
  the pin is welcome);
- the model providers an agent session connects to;
- attacks that need an already-compromised local account or physical access.

## How Chudware stores secrets

API keys, sign-in tokens and account email addresses live in `config.json` in the user's
profile. On Windows each is encrypted with DPAPI for the current user: a copied file does not
reveal them, but any program running as that user can decrypt them. On Linux they are plain
text in a file only the owner can read. Oh My Pi keeps the copilot credentials you give it in
its own store.

Real configuration and `.env` files are ignored by git; the template is
`docs/reference/config.example.json`.
