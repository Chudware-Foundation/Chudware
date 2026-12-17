# Chudware public demo front door

A host-side service that offers a **free, public** Chudware web session at
`app.chudware.com` without accounts and without exposing the host. It is not part of the
container image and is separate from the single-operator [gateway](../README.md): that
gateway trusts whoever reaches it, this front door is what makes reaching it safe for a
stranger.

```
 browser ──https──> Cloudflare ──tunnel──> 127.0.0.1:8300  front door (this package)
                                                │  queue · admission · expiry · proxy · AI broker
                          ┌─────────────────────┼─────────────────────┐
                          ▼                     ▼                     ▼
              127.0.0.1:18300         127.0.0.1:18301         127.0.0.1:18302      (published ports)
              podman container        podman container        podman container     (max 3 at once)
              (gateway + engine)      │  /run/chudware-demo/provider.sock  ◄── one unix socket per session
                                      ▼                                        served by the front door
                                  OpenRouter (free models) · Anthropic (Claude), owner keys held only by the front door
```

* **Queue.** At most 3 sessions run at once; everyone else waits in a FIFO queue with a
  waiting page (position, estimated wait, automatic hand-over to the app).
* **Sessions.** No total time limit: a session in use runs indefinitely. After 15 minutes
  idle its container stops ("sleeps") and frees the slot. Activity is the visitor's proxied
  requests, input the app reports with `POST /demo/touch` (orbiting, typing a prompt), and
  the in-app agent's model calls through the AI lane: a running agent turn keeps the
  session awake for up to `AGENT_KEEPALIVE_SECONDS` (4 h) after the visitor was last active.
  In the last `WARN_SECONDS` before a sleep the app shows a "Still there?" strip with
  Keep working and Download your work; after the sleep it shows a "workspace asleep" panel
  (saying why, from `note`) with a link to resume. Sleeping never deletes files.
* **Workspaces.** Each visitor's `/work`, `/data` and `/state/actors` are a persistent
  directory on disk (`<state dir>/workspaces/<sid>/{work,data,actors}`), bind-mounted into
  their container. `/state/actors` is the agent's per-actor state: the conversation
  transcripts a resumed chat continues, and bug reports saved under the actor's home. The same cookie
  resumes the same workspace in a fresh container, across sleeps, restarts and upgrades.
  Per-workspace cap 1 GiB on the visitor's own files and a 20 GiB total cap on brand-new
  workspaces (returning ones always reopen); see `config.example.env` and *Storage* below.
  Only the visitor (`POST /demo/workspace/delete`) or the admin can ever delete one, and
  there is no automatic expiry: files are kept until then.
* **Moving a workspace.** `POST /demo/workspace/link` (the waiting page's *Open in another
  browser*) returns a signed transfer token valid 24 h; opening `/#claim=<token>` in another
  browser posts it to `/demo/workspace/claim`, which sets that browser's cookie to the same
  workspace. The token travels in the URL fragment, so it never reaches a server log. The
  admin page can mint the same link for any workspace (`POST /admin/api/workspace/link`).
* **Isolation.** Every session is its own rootless podman container running as a dedicated
  host user whose network egress is firewalled away from the LAN/tailnet (below).
* **AI.** Free OpenRouter models plus Claude Opus/Sonnet/Haiku 5.5 on the owner's Claude API
  key, through a per-session unix socket. Both keys are read by the front door alone and
  never enter a container.
* **No accounts.** An anonymous signed cookie (1-year `Max-Age`) names the workspace.
  Clearing cookies loses it unless it was first moved with a transfer link (below) or the
  admin mints one — there is no account to reclaim it with.
* **Admin.** `/admin` (only when `CHUDWARE_DEMO_ADMIN_KEY` is set) shows honest traffic
  metrics (document pageviews split from assets/polls/404 scans), host health, live
  sessions and sleeping workspaces, and can sleep a session or delete a workspace.

## Behaviour

| | |
|---|---|
| Join | Explicit button on `/` (`POST /demo/join`); crawlers and link previews never take a slot. |
| One per client | At most one active-or-queued entry per client address (IPv6 clients share a /64). The address is `CF-Connecting-IP`, trusted **only** from a loopback peer (the listener is loopback behind cloudflared). A second browser on the same network is refused with `409 ip_limit`; the waiting page then says the demo is already open in another browser and offers *Close the other session and start here*, which is `POST /demo/join?takeover=1`: the holder's entry sleeps (or leaves the queue) with note `taken_over`, its workspace kept, and the caller joins. The join rate limit still applies. |
| Abuse limits | Queue max 30; max 6 joins per client per 10 minutes. |
| Holding a place | A queued visitor must keep asking `GET /demo/status`; an entry not polled for 60 s is dropped. The waiting page keeps one long-poll (`?wait=20`) in flight, which is not a timer, so a background tab whose timers the browser throttles keeps its place. |
| Admission | When a slot frees, the head is admitted: container started, `/healthz` awaited (90 s) → `active`; on failure the entry ends as `start_failed`, everything is cleaned up and the next visitor is admitted. |
| Capacity guard | Admission is refused while host `MemAvailable` < 4 GiB or free disk on podman's storage < 3 GiB (sessions still *starting* count 1 GiB each against the floor). The visitor stays queued with `note: "capacity"`; an unreadable probe fails closed. |
| Activity | Proxied HTTP requests and client-to-server WebSocket frames count; `/healthz`, `GET /workspace/list` (the app's file explorer re-lists open folders on its own every few seconds), `/demo/status` polls and pings do not. Any periodic background traffic from the app therefore keeps a session from idling. There is no other time limit. |
| Sleep | Checked every second. Idle/ended sessions lose their container and become `sleeping` (workspace on disk, resumable). Every 15 s the front door also reconciles with podman: a session whose container died sleeps as `container_exited`, and any untracked `chudware-demo-*` container is removed. Storage is re-measured every 60 s (and 2 s after a proxied write or delete); see *Storage*. |
| Storage | `storage.py` (run under `podman unshare`) splits a workspace into the visitor's files and Chudware's regenerable state under `actors/<actor>/`: `tmp` and `run` (scratch, solver caches; wiped before every container start, so they never outlive a session), `cache` and `home/.omp` (LRU-pruned), `data/<owner>/sim_jobs` (the sim job spool, compacted by `services/sim/jobs.py` to the newest few jobs plus result summaries) and stale per-turn agent directories. Internal state is pruned to `WORKSPACE_INTERNAL_MIB` (512) and only what pruning cannot remove beyond that is charged. Charged bytes against the 1 GiB quota: from 80% the app shows a storage strip and every model request carries a short storage note for the agent; at the quota `POST /workspace/{upload,mkdir,copy,scad-export}` answer `507 storage_full` while reading, downloading, renaming and deleting keep working; past the quota by `WORKSPACE_OVERDRAFT_MIB` (256) the AI lane answers `507 workspace_storage_full` too. Storage never ends a running agent turn and never locks a visitor out: only a workspace still growing past `WORKSPACE_CEILING_MIB` (2 GiB) sleeps (`quota_exceeded`), once no model call came for 2 minutes, and resuming it always works (it may grow by the overdraft from where it resumed before that applies again). |
| Graceful stop | `systemctl stop` sleeps every session (so no container outlives its reaper); workspaces stay on disk. |
| Crash / SIGKILL | On the next start, labelled running containers whose labels are complete, whose host directory exists and that pass a health probe are **adopted** (usage counters restored from the workspace); everything else is removed. Adoption requires a persistent `CHUDWARE_DEMO_COOKIE_KEY` (otherwise nobody could reclaim a session, so containers are removed — their workspaces still survive as sleeping). |

## HTTP surface

Own routes: `GET /`, `GET /demo/status`, `POST /demo/join`, `POST /demo/end`,
`POST /demo/workspace/delete`, `GET /demo/health`, `GET /demo/static/{waiting,admin}.{js,css}`
(also as `/admin/static/…`, so the admin page's assets are same-origin on chudware.com),
and the admin surface below.

Every response carries a CSP. The front door's pages allow only their own origin plus
Cloudflare Web Analytics, which the edge injects into every HTML page: script-src
`https://static.cloudflareinsights.com/beacon.min.js/` (a path prefix: that script, any
version) and connect-src `https://cloudflareinsights.com`. The same two sources are added
to the CSP of proxied app responses; nothing else of the inner policy changes.
Proxied to an **admitted** visitor's container only: `/app`, `/app/*`, `/engine` (WebSocket),
`/workspace/*`, `/files/*`, `/reveng/*`, `/healthz`. Everything else is a 404.

`GET /demo/status` (cookie-scoped, never cached):

```json
{"state":"queued|starting|active|sleeping|expired|none","position":int|null,"queue_length":int,
 "eta_seconds":int|null,"idle_expires_at":epoch|null,"hard_expires_at":null,"warn":bool,
 "note":null|"capacity"|"storage"|"idle"|"ended"|"admin_ended"|"taken_over"|"quota_exceeded"|"queue_timeout"|"start_failed"|"container_exited"|"shutdown",
 "active_sessions":int,"max_sessions":int,"free_ai_available":bool,"claude_available":bool,
 "has_workspace":bool,"workspace_bytes":int,"last_seen_at":epoch|null,
 "storage":null|{"state":"ok|warn|full|over","used_bytes":int,"quota_bytes":int,"warn_bytes":int,"internal_bytes":int}}
```

The first seven keys are the cross-slice contract (`hard_expires_at` is retained, always
null: there is no hard deadline). Additions: `note` (why a session slept, or
`capacity`/`storage` while admission is held), the session counts, `free_ai_available`
(true when some free model is routable: through NVIDIA, or through OpenRouter while its
daily allowance is not spent), `claude_available` (true when a Claude key is configured
and neither the daily nor the monthly USD budget is spent), the workspace fields
(`workspace_bytes` and `storage.used_bytes` are the charged bytes; `storage` is present
while starting, active or sleeping), and the
states `sleeping` (container stopped, files on disk; `POST /demo/join` resumes) and
`none`, returned only to a caller without a valid cookie (an in-app caller whose session
no longer exists gets `expired`). `?wait=N` (clamped to 25)
holds the request until the state or position changes. `idle_expires_at` includes the
agent keepalive; `warn` is true when it is ≤ `WARN_SECONDS` (5 minutes) away.
`POST /demo/touch` (same-origin, admitted session) records activity and returns the same
document. `eta_seconds` is a rough estimate: current
occupants free their slot at idle sleep; visitors ahead are assumed to hold one
for the median of recent sessions (the idle timeout until there is history).

### Admin (`chudware.com/admin`)

The admin page lives on the **website** origin: `https://chudware.com/admin`.
A Cloudflare Access application covers that path (one-time email code,
allowlisted to `CHUDWARE_DEMO_ADMIN_EMAIL`, default the operator's address);
a Pages Function (`website/functions/admin/`) proxies it to this front door,
forwarding the Access JWT. The front door verifies the JWT itself (RS256
against the team's keys, issuer, the app's AUD, expiry) and admits exactly
that one email — the `Cf-Access-Authenticated-User-Email` header alone is
never trusted (`access.py`). Without `CHUDWARE_DEMO_ACCESS_TEAM_DOMAIN` +
`CHUDWARE_DEMO_ACCESS_AUD` every `/admin*` route here is a 404/401, and there
is no key/password login. Break-glass: a direct loopback request carrying no
Cloudflare headers (an SSH tunnel to the host) is accepted as the operator.

`GET /admin/api/metrics` (Access JWT) returns both halves of the webservice:
the demo's own counters and — when `CHUDWARE_DEMO_SITE_CF_ACCOUNT_ID` +
`CHUDWARE_DEMO_SITE_CF_TOKEN` (read-only Analytics token) are set — the
chudware.com site's traffic from its Analytics Engine request log
(`site_metrics.py`, same document-pageview definition). The page shows
document pageviews vs asset/poll/404 traffic (today + 30 days, unique client
tags), join/refusal/sleep events, host memory/disk/load, Claude spend, live
sessions and sleeping workspaces; `POST /admin/api/session/end {"sid"}`
sleeps a session and `POST /admin/api/workspace/delete {"sid"}` erases a
sleeping workspace. Metrics persist in `<state dir>/metrics.json`; client
identity everywhere is the one-way `ip_tag` hash, never a raw address.

Mutating routes require POST and refuse a cross-origin `Origin`. The session cookie is
`__Host-cw_demo`, `HttpOnly; Secure; SameSite=Lax; Path=/`, an HMAC-signed random id.

## AI lane

Per session the front door serves an OpenAI-compatible endpoint (free models) and a native
Claude Messages endpoint on `<session dir>/run/provider.sock`, mounted at
`/run/chudware-demo/provider.sock` (socket mode
0666 in a 0711 directory: the container user can connect, never write). The socket **is** the
identity.

| | |
|---|---|
| `GET /v1/models` | The free routes: a model NVIDIA serves (with an NVIDIA key) under NVIDIA's id, the rest ∩ OpenRouter's live `/models` (cached 10 min), so a retired OpenRouter model disappears instead of erroring. Entries carry `served_by` (`nvidia` or `openrouter`, which the app shows as the provider) and OpenRouter's `name`, `context_length`, `top_provider`, `architecture` and `supported_parameters` when known. `?output_modalities=…` (OMP's rerank/decision discovery) answers an empty list; `/v1/images|embeddings|videos/models` are an instant local 404. Probes are never counted or forwarded. |
| `POST /v1/chat/completions` | Streaming allowed. `model` must be a listed free route, else `403 model_not_allowed`. |
| NVIDIA | With `CHUDWARE_DEMO_NVIDIA_KEY` (free at build.nvidia.com), `nvidia/nemotron-3-ultra-550b-a55b:free` is served as `nvidia/nemotron-3-ultra-550b-a55b` and `nvidia/nemotron-3.5-super-vl:free` as `nvidia/nemotron-3.5-super-vl-120b-a12b` from `CHUDWARE_DEMO_NVIDIA_BASE` (default `https://integrate.api.nvidia.com/v1`); their OpenRouter ids are then not routes. After them come NVIDIA-only models, `CHUDWARE_DEMO_NVIDIA_MODELS` (default `mistralai/mistral-large-4-1t-a52b` "Mistral Large 4", `minimaxai/minimax-m3.1-flash` "MiniMax M3.1 Flash"; `none` for none), chosen because they answer tool calls quickly and correctly. NVIDIA's free API has no daily cap, only a per-minute rate: its 429 is `429 demo_ai_rate_limited` with `Retry-After`. |
| Allowlist | `CHUDWARE_DEMO_AI_MODELS`; every entry must end in `:free` or the front door refuses to start. Default: `nvidia/nemotron-3-ultra-550b-a55b:free`, `nvidia/nemotron-3.5-super-vl:free`, `google/gemma-4-31b-it:free`, `cohere/north-mini-code:free`. |
| No free-model quota | Free models carry no per-session or daily demo cap. Requests and tokens are still counted per session (reported `usage`; a byte-length estimate when a stream ends without one), for the logs only. |
| OpenRouter's daily allowance | OpenRouter allows an account without purchased credits 50 free-model requests per UTC day. Its 429 that names a per-day limit → `429 demo_ai_daily_limit` ("OpenRouter's free allowance for today is used up; …"), and the rest of that UTC day is refused locally for the OpenRouter-served models (persisted at `state_dir/ai-budget.json`); NVIDIA-served models are unaffected. A per-minute 429 is `429 demo_ai_rate_limited` with `Retry-After`. |
| Key | Added by the front door; any client `Authorization`/`X-Api-Key`/cookie is dropped. A key OpenRouter or NVIDIA refuses (401/402/403) is reported to the visitor only as `503 ai_unavailable` and logged. No key configured: `503 ai_unavailable`, the rest of the demo works. |
| Forwarding | `models`, `route`, `provider`, `plugins`, `transforms`, `preset`, `web_search_options` are stripped (they could route to a paid model or add paid plugins); output is capped at 16 384 tokens per request; streams get `include_usage`. |
| Logging | Per request: session id prefix, model, and counters. Never prompts, completions or the key. |
| Retries | Deterministic refusals (`model_not_allowed`, `demo_quota_exhausted` (Claude), `demo_ai_daily_limit`, `ai_unavailable`, `invalid_request`, `request_too_large`) carry `x-should-retry: false`, which OMP's transport honours; without it a 429 is re-POSTed five times. The transient `demo_ai_rate_limited` does not. |
| `POST /v1/messages`, `POST /v1/messages/count_tokens` | Native Claude Messages API, Claude models only; streaming allowed. The front door adds the owner's key (`CHUDWARE_DEMO_ANTHROPIC_KEY`, base `CHUDWARE_DEMO_ANTHROPIC_BASE`). `/v1/models` lists the Claude rows first, then the free rows. |
| Claude allowlist | `CHUDWARE_DEMO_CLAUDE_MODELS`, default and maximum exactly `claude-sonnet-5-5`, `claude-opus-5-5`, `claude-haiku-5-5`; any other id (Fable, Mythos, …) is refused at config and with `403 model_not_allowed`. |
| Claude USD caps | Per session $10 (`CHUDWARE_DEMO_CLAUDE_SESSION_USD`), per client network per UTC day $10 (`…_CLIENT_DAILY_USD`), all sessions per UTC day $30 (`…_DAILY_USD`), per UTC calendar month $99 (`…_MONTHLY_USD`). A request is admitted only if each total plus its advance charge stays within its cap. Session and client caps → `429 demo_quota_exhausted`; daily and monthly → `429 demo_ai_daily_limit`. Errors use `{"type":"error","error":{"type":<code>,"message":…}}`. |
| Claude charging | Every turn is first counted with the (free) upstream `count_tokens`; the advance charge is that count at the dearest input rate (1 h cache write) plus the full `max_tokens` at the output rate. It is settled from the reported usage, including cache read/write pricing and the `iterations` of server-side work; Haiku 5.5 is billed $0.10 in / $0.50 out per MTok for prompts up to 100k tokens and $0.50 / $2.50 above. A stream cut before its final usage, or a read timeout after the request was sent, keeps the advance charge; only a connection that never opened is refunded. A correction settled after midnight (or month end) never lowers the newer period. The ledger persists at `state_dir/claude-spend.json`. |
| Claude forwarding | Only the fields of a plain turn are forwarded (`model`, `messages`, `system`, `max_tokens`, `stop_sequences`, `stream`, `temperature`, `top_p`, `top_k`, `tools`, `tool_choice`, `thinking`, `metadata`, `output_config`, `cache_control`, and `context_management` with `clear_*` edits only), so server compaction, fallbacks, MCP servers, containers, priority tier, fast mode and inference geo never reach the API. Server tools (tool `type` other than `custom`) are dropped. Image and document blocks must be inline (`base64`, `text` or `content` sources, at any nesting): a URL or file-id source could be small when counted and large when billed, so it is refused with `400 invalid_request`. `anthropic-beta` keeps only allowlisted families (interleaved thinking, fine-grained tool streaming, effort, context management, structured outputs, extended cache TTL, mid-conversation system/output-config/tool changes, prompt-caching scope, thinking controls and token count, task budgets). `max_tokens` is capped at 32 000 (`CHUDWARE_DEMO_CLAUDE_MAX_OUTPUT_TOKENS`), and `thinking: {type: "enabled", …}` becomes `{type: "adaptive"}`, the only thinking mode the 5.5 models accept. |
| Claude errors | An upstream 429 → `429 demo_ai_rate_limited` with the upstream `Retry-After`. 401/403, or a 400 mentioning a credit balance → `503 ai_unavailable` (logged, not shown). No Claude key: `503 ai_unavailable`. |

## Session container flags

`podman run -d --rm --name chudware-demo-<sid>` with these flags (built in
`podman.build_run_args`, asserted in `tests/test_podman.py`). The security set was measured on
the target host (Fedora 44, SELinux enforcing, rootless podman 5.8.9); two other candidate
sets failed.

| Flag | Why |
|---|---|
| `--user 10001:10001`, default rootless user namespace | The image's non-root uid; in the default mapping it is an unprivileged subuid on the host, not the demo user. (`--userns=keep-id` would run it *as* the demo user.) |
| `--read-only`, `--cap-drop=ALL`, `--security-opt=no-new-privileges` | Same as `web/compose.yaml`. |
| `--security-opt systempaths=unconfined` | The nested bubblewrap actor sandbox mounts a fresh `/proc`; podman masks parent `/proc` paths and refuses (`bwrap: Can't mount proc on /proc`). |
| `--security-opt label=disable` | Needed on this SELinux host for the same nested mount. **Tradeoff:** SELinux confinement of the container is off. Remaining boundaries: default seccomp profile (deliberately *not* relaxed, `seccomp=unconfined` did not help), the user namespace (container root and uid 10001 are unprivileged subuids), no capabilities, read-only root, no-new-privileges, the nested bwrap sandbox that runs all untrusted worker code, and the dedicated host user with its egress firewall. |
| `--cpus 2 --memory 3500m --memory-swap 3500m --pids-limit 512` | Per-session ceiling; no swap. `--shm-size 256m`, `nofile 8192`, `core 0` as in compose. |
| `--volume <workspace>/<sid>/{work,data,actors}:/{work,data,state/actors}:rw,nosuid,nodev,U`; `--tmpfs` on `/state` 1g, `/run` 64m, `/tmp` 512m, each `rw,nosuid,nodev,U,mode=0700` (`/tmp` 1777) | The visitor's saved files and the agent's per-actor state (chat transcripts, bug reports) persist on disk across containers and count toward the workspace cap; engine caches and the rest of `/state` stay throwaway. Sleeping is `podman rm -f` (the binds are the host's, untouched). `U` chowns the bind to the container's mapped uid (the image refuses a `/data` `/work` `/state` not owned by uid 10001 with mode 0700). tmpfs is charged to the memory limit, so a session filling it to the brim OOMs only itself. Containers adopted from before persistent workspaces keep the old all-tmpfs layout for that one run. |
| `--volume <session dir>/run:/run/chudware-demo:rw,nosuid,nodev,noexec` | The only host path in the container: the provider socket directory. |
| `--network pasta` | The rootless default. Measured: host loopback services are **not** reachable, the public internet is, the LAN **is** (hence the firewall). |
| `--publish 127.0.0.1:<port>:8300/tcp` | The inner gateway, on a free port in `PORT_BASE..` (loopback only). |
| `--pull=never --no-healthcheck --log-driver=k8s-file --log-opt=max-size=5m --rm` | Sessions never pull (`install.sh` pulls once); the front door does its own health probing; bounded logs; self-cleaning. |
| `--label chudware.demo[.sid/.port/.started/.ip]` | What adoption after a restart reads. |
| `--env CHUDWARE_WEB_DEMO=1 …` | The compose environment plus the demo flag. `CHUDWARE_WEB_ALLOWED_HOSTS=127.0.0.1,localhost`: the proxy always addresses the container as `127.0.0.1:<port>`. **No secret is ever passed.** |

The front door also runs `podman` with a scrubbed environment and removes the secrets from
its own environment at start.

### Proxy

Only a verified cookie naming an `active` session is proxied, and only to that session's own
port. Host and Origin are rewritten to `127.0.0.1:<port>` / `http://127.0.0.1:<port>` (what
the inner TrustedHost / same-origin checks need); the cookie, `Authorization`, `Cf-*`,
`X-Forwarded-*` are removed, upstream `Set-Cookie`/`Server`/`Date` are dropped, `Location`
headers pointing at the inner address are made relative, and COOP/COEP and every other
upstream header are preserved. Dot segments, backslashes, control characters and non-ASCII
targets are refused. A request body is capped at 110 MiB; a WebSocket frame at 4 MiB;
open WebSockets are closed the moment their session ends.

## Host isolation: dedicated user and egress firewall

Measured with default pasta: LAN addresses (e.g. the router) **are** reachable from a session
container. So the front door and its rootless podman run as a dedicated system account,
`chudware-demo`, and `deploy/egress.nft` firewalls that account's egress. Pasta originates
every container connection as a socket of the user running podman, so an output-hook rule on
`meta skuid "chudware-demo"` covers container traffic:

* accepted: `127.0.0.0/8`, `::1` (front door → published ports) and the public internet;
* rejected: `10/8`, `172.16/12`, `192.168/16`, `100.64/10` (CGNAT / Tailscale), `169.254/16`,
  `224/4`, `fc00::/7` (incl. Tailscale `fd7a:`), `fe80::/10`, `ff00::/8`.

It is its own table (`inet chudware_demo`) so firewalld does not flush it, and
`chudware-demo-egress.service` (root oneshot, ordered before the demo user's manager) loads
it at boot. Stopping that unit leaves the rules in place (fail closed); remove with
`nft delete table inet chudware_demo`. (Rules use `reject` rather than `drop` so a blocked
connect fails immediately instead of hanging.)

Residual risks, stated plainly:

* **DNS.** Pasta forwards container DNS to the host's resolvers. With systemd-resolved
  (`127.0.0.53`) nothing is needed. If `/etc/resolv.conf` names a LAN resolver, DNS breaks:
  add it to `dns_resolvers_v4/v6` in `egress.nft` (port 53 only) and reload.
* The `127.0.0.0/8` accept also covers anything pasta maps to the host loopback. Measured
  unreachable on this host; re-verify with the smoke commands after a podman/passt upgrade.
* `label=disable` (above).
* An exposed listener would let a client forge `CF-Connecting-IP` and evade the per-client
  limits: keep `--host 127.0.0.1`.

## Install

On the demo host (a systemd Linux with rootless podman, `nft`, `newuidmap`, `loginctl`),
from a checkout of this repository:

```sh
sudo web/demo/deploy/install.sh        # [--no-pull] [--no-start]
```

Idempotent. It: creates the `chudware-demo` user (nologin shell, home
`/var/lib/chudware-demo`, subuid/subgid ranges, linger); loads the egress firewall *before*
anything can start a container; installs the front door to `/opt/chudware-demo` (root-owned,
own venv from `web/gateway/requirements.txt`: no new dependencies); creates
`/etc/chudware-demo/demo.env` from `config.example.env` **only if absent** (mode 0600, owner
`chudware-demo`, fresh cookie key); installs and enables the user unit; pulls the session
image as that user; starts the service. Then:

1. Put the keys in `/etc/chudware-demo/demo.env` (`CHUDWARE_DEMO_OPENROUTER_KEY=…`,
   `CHUDWARE_DEMO_ANTHROPIC_KEY=…`; for Claude use a key from a dedicated Claude Console
   workspace with a monthly spend limit set, as a hard backstop behind the USD caps) and
   `sudo systemctl --machine=chudware-demo@.host --user restart chudware-demo.service`.
2. Point the existing tunnel (`app.chudware.com`) at `http://127.0.0.1:8300`.

Update: pull the repository and re-run `install.sh` (to change the image, set
`CHUDWARE_DEMO_IMAGE_TAG` in the env file first). Sessions are ended by the restart.
Logs: `sudo journalctl _UID=$(id -u chudware-demo)`. All settings: `config.example.env`.

The unit deliberately sets no `NoNewPrivileges` (rootless podman needs the setuid
`newuidmap`/`newgidmap`). The unit has `MemoryMax=1G`; sessions run in their own transient
scopes and are bounded by the flags above, not by the unit.

## Verification

Automated (isolated container; no podman, no network, no real OpenRouter):

```sh
scripts/testbox.py --suite platform                       # includes web/demo/tests
scripts/testbox.py -- python -m pytest web/demo/tests -q  # just this package
```

Covers: queue FIFO and 3-slot admission, poll-timeout drop, idle sleep (files kept) and the warn flag,
workspace persistence/resume/delete, per-workspace quota sleep, admin auth + metrics pageview split
(fake clock), start failure → next admitted, capacity guard, per-client and rate limits,
adoption of labelled containers, reconcile, the exact podman flag set, proxy refusing
non-admitted/queued/tampered cookies, header isolation, Host/Origin rewriting, WebSocket
proxying and teardown, allowlist 403, quotas 429, daily budget, missing-key 503, client
`Authorization` stripped, streaming usage, model catalogue, deploy-asset invariants.

Smoke on the demo host (after `install.sh`; `dp` runs podman as the demo user):

```sh
dp() { (cd / && sudo -u chudware-demo env HOME=/var/lib/chudware-demo \
        XDG_RUNTIME_DIR=/run/user/$(id -u chudware-demo) podman "$@"); }
B=http://127.0.0.1:8300

sudo nft list table inet chudware_demo | head -30           # firewall loaded
sudo systemctl --machine=chudware-demo@.host --user status chudware-demo.service
curl -s $B/demo/health; echo                                  # {"ok":true,"active":0,"queued":0,"max":3}
curl -s $B/demo/status; echo                                  # "state":"none", free_ai_available
curl -s -o /dev/null -w '%{http_code} %{redirect_url}\n' $B/healthz       # 401 (not admitted)

# Join, wait for admission (container start, < 60 s), use the app through the proxy.
C=$(curl -si -X POST $B/demo/join | sed -n 's/^[Ss]et-[Cc]ookie: \([^;]*\).*/\1/p')
until curl -s -H "Cookie: $C" $B/demo/status | grep -q '"state":"active"'; do sleep 2; done
curl -s -H "Cookie: $C" $B/demo/status; echo
curl -si -H "Cookie: $C" $B/healthz                          # 200 {"ok":true,"demo":true}
curl -sI -H "Cookie: $C" $B/app/ | grep -i 'cross-origin'    # COOP/COEP preserved
dp ps --format '{{.Names}} {{.Status}}'                       # one chudware-demo-<sid>
SID=$(dp ps --format '{{.Names}}' | head -1)

# Hardening as built.
dp inspect $SID --format '{{.HostConfig.ReadonlyRootfs}} {{.HostConfig.CapDrop}} {{.HostConfig.SecurityOpt}} {{.HostConfig.Memory}} {{.HostConfig.PidsLimit}}'
dp exec -i $SID /opt/chudware/venv/bin/python - <<'EOF'
import socket
def probe(addr, port):
    s = socket.socket(); s.settimeout(3)
    try: return s.connect_ex((addr, port)) == 0
    finally: s.close()
print("public 1.1.1.1:443        ", probe("1.1.1.1", 443), "(expect True)")
print("LAN router 192.168.1.1:80 ", probe("192.168.1.1", 80), "(expect False)")
print("host guest-addr 169.254.1.2:8300", probe("169.254.1.2", 8300), "(expect False)")
try: print("host.containers.internal:8300", probe(socket.gethostbyname("host.containers.internal"), 8300), "(expect False)")
except OSError: print("host.containers.internal does not resolve (fine)")
c = socket.socket(socket.AF_UNIX); c.connect("/run/chudware-demo/provider.sock"); print("provider.sock connect: ok")
EOF
dp exec $SID /opt/chudware/venv/bin/python -c "import urllib.request as u; print(u.urlopen('http://127.0.0.1:18081/v1/models').read()[:200])"

# AI lane from the host side: allowlist and error shapes (socket dir is 0711; the socket is 0666).
SOCK=/run/user/$(id -u chudware-demo)/chudware-demo/${SID#chudware-demo-}/run/provider.sock
sudo curl -s --unix-socket $SOCK http://x/v1/models | head -c 300; echo
sudo curl -s --unix-socket $SOCK -d '{"model":"gpt-4o","messages":[]}' http://x/v1/chat/completions   # 403 model_not_allowed

# Sleep/resume: temporarily set WARN_SECONDS=60, IDLE_SECONDS=60 in
# /etc/chudware-demo/demo.env and restart. Join; status shows "warn":true for the last minute,
# then "sleeping" (note idle); `dp ps` is empty and /run/user/<uid>/chudware-demo/ has no <sid> dir,
# but the workspace remains under the state dir's workspaces/<sid>/ and rejoining resumes it.
# Queue: set CHUDWARE_DEMO_MAX_ACTIVE=1, join from two "clients" (loopback peers may set the header):
curl -si -X POST -H 'CF-Connecting-IP: 198.51.100.1' $B/demo/join >/dev/null
curl -s  -X POST -H 'CF-Connecting-IP: 198.51.100.2' $B/demo/join   # state queued, position 1, eta_seconds
# Adoption: with a session active, `sudo systemctl --machine=chudware-demo@.host --user kill -s KILL chudware-demo.service`
# (restarts itself): the same cookie is still "active" and `dp ps` shows the same container.
# Podman/passt flags: dp run --rm --network pasta docker.io/library/alpine true   (pasta present)
```

## Contract with the container image

The image side (not part of this package) must provide, and this package relies on:
`GET /healthz` → `{"ok": true, "demo": true}` when `CHUDWARE_WEB_DEMO=1` (a probe without
`demo` is accepted with a warning, i.e. an old image); the provider lane at
`http://127.0.0.1:18081/v1` forwarding to `/run/chudware-demo/provider.sock`; and the app
shell polling `GET /demo/status` (same origin, ≈ every 15 s) only when `/healthz` says
`demo: true`.

## Known limits

* The session gets full CAD with no time limit while it stays active; the front door cannot
  judge *what* a visitor runs. Containment is the container/bwrap/user/firewall stack above,
  not content filtering.
* The free-tier OpenRouter allowance (≈ 50 requests/day account-wide) is the real AI
  ceiling; the demo says so on the waiting page and degrades to "modeling still works".
* Idle detection counts client-to-server traffic; if the app sends periodic background
  requests, a session whose tab is merely left open may never sleep. That is accepted:
  there is no hard limit to fall back on, only the 3-session slot cap and the admin page.
* Sleeping workspaces accumulate until the 20 GiB stored-total cap holds new visitors;
  nothing auto-deletes them, so watch `/admin` (stored bytes, sleeping list) and delete
  abandoned workspaces there deliberately.
* Capacity guard and `--memory` are *limits*, not reservations: three sessions at their
  3.5 GiB ceiling plus the other service on the host can still exceed 15 GiB.
