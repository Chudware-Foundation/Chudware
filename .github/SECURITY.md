# Security Policy

## Reporting a vulnerability

Please report security issues privately through GitHub private vulnerability reporting:
open <https://github.com/Chudware-Foundation/Chudware/security> and choose **Report a vulnerability**
(direct link: <https://github.com/Chudware-Foundation/Chudware/security/advisories/new>).

Do not open a public issue, pull request, or discussion for a suspected vulnerability.

A useful report includes:

- the affected component (desktop app, `chudware-hostd`, MCP server, updater, installer,
  browser web app, or the chudware.com website) and the version or commit;
- the platform (Linux, Windows, macOS, browser);
- reproduction steps or a proof of concept, and the impact you observed;
- any suggested fix or mitigation.

You should receive an acknowledgement within a few days. Fixes are developed in a private
security advisory, released, and then disclosed in the advisory with credit to the reporter
unless you ask to remain anonymous.

## Supported versions

Security fixes are made on the default branch and shipped in the next release. Only the
latest published release is supported. The optional in-app updater offers verified stable
(non-prerelease) updates when available; its default channel does not offer prereleases.

## Scope

In scope:

- the native desktop application (`host/`), the engine library and daemon (`core/`,
  `chudware-hostd`), and the Python services they run (`services/`), including the MCP
  server and the agent tool surface;
- the auto-updater and release artifacts (signed update manifests, installers, packages);
- the experimental self-hosted browser app and its deployment scripts (`web/`);
- the promotional website source (`website/`).

Out of scope:

- vulnerabilities in third-party dependencies that are already fixed upstream (report them
  upstream; a pull request that bumps the pin is welcome);
- the third-party model providers an agent session talks to;
- findings that require an already-compromised local account or physical access.

## Handling secrets

Never include credentials, API keys, or personal data in a report attachment, an issue, or a
pull request. Configuration templates live in `docs/reference/config.example.json`; real configuration and
`.env` files are ignored by git.

Chudware keeps API keys, sign-in tokens and account email addresses in `config.json` in the
user's profile. On Windows each one is encrypted with DPAPI for the current Windows user, so a
copied file does not reveal them, but any program running as that user can still decrypt them.
On Linux and macOS they are plain text in a file only the owner can read. Oh My Pi keeps the
copilot credentials you give it in its own store.
