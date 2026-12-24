// Trusted, session-bound CAD extension. No model-visible control commands.
import { connect } from "node:net";
import { createHash } from "node:crypto";
import { closeSync, constants, fstatSync, lstatSync, openSync } from "node:fs";
import { lstat, mkdir, open, realpath } from "node:fs/promises";
import { join } from "node:path";
import { getBlobsDir } from "@oh-my-pi/pi-utils";
import type { ExtensionAPI, ExtensionContext } from "@oh-my-pi/pi-coding-agent";
import { createSettingsHost } from "@oh-my-pi/pi-coding-agent/config/settings-ui";
import { getSettingDef, getSettingsForTab, SETTING_TABS, type SettingDef, type SettingsDisplayEntry } from "@oh-my-pi/pi-coding-agent/config/settings-defs";
import { lookup } from "@oh-my-pi/pi-coding-agent/config/registry";
import { listCapabilities, loadCapability } from "@oh-my-pi/pi-coding-agent/capability";
import { findScopedSettings } from "@oh-my-pi/pi-coding-agent/config/settings";
import { getOAuthCredentialProvider } from "@oh-my-pi/pi-ai/oauth";
import { authProviders } from "@oh-my-pi/pi-catalog/compat/auth";
import type { TSchema } from "@oh-my-pi/pi-ai";

// Capture once at module load, before any subprocess launched by a tool can
// inherit these credentials. Child factories share the module, not a root ctx.
const endpoint = process.env.OMP_CAD_BRIDGE_ENDPOINT;
const token = process.env.OMP_CAD_BRIDGE_TOKEN;
const transport = process.env.OMP_CAD_BRIDGE_TRANSPORT;
const assetStagingDir = process.env.OMP_CAD_ASSET_STAGING_DIR;
const assetJournal = process.env.OMP_CAD_ASSET_JOURNAL;
// A private helper completion (OmpSessionHost.complete_text): no tools at all. omp 19
// refuses --no-tools beside a trusted extension, so this extension clears them instead.
const helperOnly = process.env.OMP_CAD_HELPER === "1";
delete process.env.OMP_CAD_BRIDGE_ENDPOINT;
delete process.env.OMP_CAD_BRIDGE_TOKEN;
delete process.env.OMP_CAD_BRIDGE_TRANSPORT;
delete process.env.OMP_CAD_ASSET_STAGING_DIR;
delete process.env.OMP_CAD_ASSET_JOURNAL;
delete process.env.OMP_CAD_HELPER;
const MAX_FRAME = 16 * 1024 * 1024;

type Descriptor = { name: string; description: string; input_schema: Record<string, unknown>; load_mode: string; active?: boolean; presentation?: "essential" | "discoverable" };
type Command = { id: string; operation: string; arguments: Record<string, unknown> };
type ToolResult = { content: Array<{ type: "text"; text: string } | { type: "image"; data: string; mimeType: string }>; details: unknown };
type ToolState = { done: boolean; updates: ToolResult[]; result: ToolResult; error?: string; error_detail?: string; generation: number; long_poll?: boolean };
const CAD_TOOL_LOADS_ENTRY = "chudware.cad-tool-loads.v1";
const MAX_IMAGE_BLOB_BYTES = 64 * 1024 * 1024;
const IMAGE_HASH = /^[0-9a-f]{64}$/;
const IMAGE_BLOB_PREFIX = "blob:sha256:";
const MAX_IMAGE_REFS = 32768;

// The official session manager and this check use the same OMP directory
// resolver. Never infer the blob root from the session directory or HOME.
async function inspectImageBlob(file: string, hash: string, collect = false):
    Promise<{ state: "missing" | "present" | "invalid"; data?: Buffer }> {
  let handle;
  try {
    const before = await lstat(file);
    if (!before.isFile() || before.isSymbolicLink()) return { state: "invalid" };
    handle = await open(file, constants.O_RDONLY | (constants.O_NOFOLLOW ?? 0) | (constants.O_NONBLOCK ?? 0));
    const info = await handle.stat();
    if (!info.isFile() || info.size > MAX_IMAGE_BLOB_BYTES || info.size < 0 ||
        info.dev !== before.dev || info.ino !== before.ino) return { state: "invalid" };
    const data = collect ? Buffer.alloc(info.size) : undefined;
    const chunk = Buffer.alloc(Math.min(64 * 1024, Math.max(1, info.size)));
    const digest = createHash("sha256");
    let offset = 0;
    while (offset < info.size) {
      const { bytesRead } = await handle.read(chunk, 0, Math.min(chunk.length, info.size - offset), offset);
      if (!bytesRead) return { state: "invalid" };
      digest.update(chunk.subarray(0, bytesRead));
      if (data) chunk.copy(data, offset, 0, bytesRead);
      offset += bytesRead;
    }
    const extra = await handle.read(chunk, 0, 1, offset);
    if (extra.bytesRead || digest.digest("hex") !== hash) return { state: "invalid" };
    return { state: "present", ...(data ? { data } : {}) };
  } catch (error: unknown) {
    if (error && typeof error === "object" && "code" in error && error.code === "ENOENT")
      return { state: "missing" };
    return { state: "invalid" };
  } finally {
    await handle?.close();
  }
}

// Snapcompact prices a frame synchronously before deciding whether to use it.
// Inspect only its safe file metadata; never read or synthesize image bytes.
function imageBlobSize(hash: string): number | undefined {
  let fd: number | undefined;
  try {
    const file = join(getBlobsDir(), hash);
    const before = lstatSync(file);
    if (!before.isFile() || before.isSymbolicLink()) return undefined;
    fd = openSync(file, constants.O_RDONLY | (constants.O_NOFOLLOW ?? 0) | (constants.O_NONBLOCK ?? 0));
    const info = fstatSync(fd);
    if (!info.isFile() || info.dev !== before.dev || info.ino !== before.ino ||
        info.size < 0 || info.size > MAX_IMAGE_BLOB_BYTES) return undefined;
    return info.size;
  } catch { return undefined; }
  finally { if (fd !== undefined) closeSync(fd); }
}

async function imageContextRefs(pi: ExtensionAPI) {
  if (!assetJournal) unsupported();
  // Unlike SessionManager.open(), this public loader does not resolve blobs,
  // create a session, write breadcrumbs, or persist in-memory migrations.
  const loaded = await pi.pi.loadSessionFile(assetJournal, undefined, { throwIfMissing: true });
  if (loaded.invalidHeader || !loaded.entries.length) throw new Error("invalid session journal");
  pi.pi.migrateToCurrentVersion(loaded.entries);
  const entries = loaded.entries.filter(entry => entry.type !== "session");
  const framesSeen = new Set<string>();
  const framesUnavailable = new Set<string>();
  const framesSelected = new Set<string>();
  let malformedFrame = false;
  const context = pi.pi.buildSessionContext(entries, undefined, undefined, {
    resolveFrameData: (data: string) => {
      if (!data.startsWith(IMAGE_BLOB_PREFIX)) return { bytes: data.length, read: () => data };
      const hash = data.slice(IMAGE_BLOB_PREFIX.length);
      if (!IMAGE_HASH.test(hash)) { malformedFrame = true; return undefined; }
      framesSeen.add(hash);
      const size = imageBlobSize(hash);
      if (size === undefined) { framesUnavailable.add(hash); return undefined; }
      return { bytes: Math.ceil(size / 3) * 4, read: () => { framesSelected.add(hash); return data; } };
    },
  });
  const required = new Set<string>();
  let malformedRequired = false;
  const add = (value: unknown) => {
    if (typeof value !== "string" || !value.startsWith(IMAGE_BLOB_PREFIX)) return;
    const hash = value.slice(IMAGE_BLOB_PREFIX.length);
    if (!IMAGE_HASH.test(hash)) malformedRequired = true;
    else required.add(hash);
  };
  const images = (value: unknown, provider = false) => {
    if (!Array.isArray(value)) return;
    for (const block of value) {
      if (!block || typeof block !== "object" || Array.isArray(block)) continue;
      if (block.type === "image") add(block.data);
      else if (provider && ["input_image", "output_image", "image_url"].includes(block.type)) add(block.image_url);
    }
  };
  const providerItems = (value: unknown) => {
    if (!Array.isArray(value)) return;
    for (const item of value) {
      if (!item || typeof item !== "object" || Array.isArray(item)) continue;
      if (item.type === "image_generation_call") add(item.result);
      else if (item.type === "message") images(item.content, true);
      else if (item.type === "computer_call_output") add(item.output?.image_url);
    }
  };
  for (const message of context.messages) {
    // Snapcompact frames follow OMP's omission policy, not the stricter
    // required-direct-image policy; framesSeen still makes omissions explicit.
    if (message.role !== "compactionSummary") {
      if ("content" in message) images(message.content);
      if ("images" in message) images(message.images);
    }
    if ("providerPayload" in message && message.providerPayload?.type === "openaiResponsesHistory")
      providerItems(message.providerPayload.items);
    if ("providerMetadata" in message && message.providerMetadata?.type === "computer")
      add(message.providerMetadata.screenshot?.image_url);
  }
  if (required.size + framesSeen.size + framesSelected.size + framesUnavailable.size > MAX_IMAGE_REFS)
    throw new Error("too many session image references");
  return { required: [...required], framesSeen: [...framesSeen], framesSelected: [...framesSelected],
    framesUnavailable: [...framesUnavailable], malformedRequired, malformedFrame };
}

function toolLoadScope(args: Record<string, unknown>): string {
  if (typeof args.scope !== "string" || !/^[0-9a-f]{64}$/.test(args.scope)) invalid();
  return args.scope;
}

function toolLoadNames(value: unknown): string[] {
  if (!Array.isArray(value) || value.length > 4096 ||
      value.some(name => typeof name !== "string" || !name || name.length > 256)) invalid();
  return [...new Set(value as string[])];
}
const COMPACTION_KEYS = ["enabled", "methodOrder", "supersedeReads", "dropUseless", "keepRecentTokens",
  "thresholdTokens", "modelThresholds", "modelThresholdsEnabled"] as const;
/** The auto-compaction thresholds: absent from an OMP without them, refused there when asked for. */
const OPTIONAL_COMPACTION_KEYS: ReadonlySet<string> = new Set(["thresholdTokens", "modelThresholds", "modelThresholdsEnabled"]);

type ConfigOption = { value: string; label: string; description?: string };

// OMP's own settings panel decides which settings can be shown as a checkbox or a list of
// choices, which tab and group they sit in, and in what order: Chudware never restates it.
type PanelDef = SettingDef & { type: "boolean" | "enum" | "submenu" };

function renderable(def: SettingDef): def is PanelDef {
  if (lookup(def.path)?.isCredential) return false;
  if (def.type === "boolean" || def.type === "enum") return true;
  return def.type === "submenu" && def.options.length > 0;
}

function panelDef(entries: readonly SettingsDisplayEntry[], key: string): PanelDef {
  const def = getSettingDef(entries, key);
  if (!def || !renderable(def)) unsupported();
  return def;
}

function choices(def: PanelDef): ConfigOption[] {
  return def.type === "boolean" ? []
    : def.type === "enum" ? def.values.map(value => ({ value, label: value }))
    : def.options.map(({ value, label, description }) => ({ value: String(value), label, description }));
}

// One OMP setting as OMP's own settings panel presents it: label, description and
// choices come from its registry. `current` and `default` are option values; `visible`
// is OMP's own condition for showing the row.
function configEntry(settings: ExtensionAPI["pi"]["settings"], def: PanelDef) {
  const handle = lookup(def.path)!;
  const options = choices(def);
  const choice = (value: unknown): string => {
    const text = String(value);
    if (def.schemaType !== "number") return text;
    // OMP's panels offer "default" for thresholds whose default is a sentinel (-1);
    // "0.90" and 0.9 are the same choice.
    if (text === String(handle.default) && options.some(option => option.value === "default")) return "default";
    return options.find(option => Number(option.value) === Number(value))?.value ?? text;
  };
  return { key: def.path, tab: def.tab, group: def.group ?? null, label: def.label, description: def.description,
    type: def.schemaType, options, current: choice(handle.get(settings)), default: choice(handle.default),
    source: settings.getProvenance(handle), visible: def.condition?.() ?? true };
}

function sleep(ms: number): Promise<void> {
  const { promise, resolve } = Promise.withResolvers<void>();
  setTimeout(resolve, ms);
  return promise;
}

// A CAD tool body runs in the same worker process as this bridge's control server, so
// one long GIL-holding native call in any tool (decoding a 40 MB engine reply took 1.7 s;
// a bare numpy sort held it for 10 s) leaves every bridge request unanswered meanwhile.
// Connecting to a dead worker fails at once; the idle timeout only bounds how long a live
// but stalled one is given.
const REQUEST_TIMEOUT_MS = 5000;
// A poll for a running call gets a far longer wait: the bridge holds it open for a few seconds
// until the call finishes or reports progress. It must not be timed out and re-sent:
// the server still executes the abandoned poll, which drains progress updates and drops a
// finished call's state, so the re-sent poll would lose the result.
const POLL_TIMEOUT_MS = 60_000;

// On a loaded machine every pipe can be busy for a moment, and Windows then refuses the connection
// at once. The check before each model call used to end the whole turn on one such refusal.
// A request that never connected was not delivered, so any action may be sent again. These may
// also be sent again after the server timed out or was busy: repeating them changes nothing (the
// bridge keeps the first "result" of a command).
const REPEATABLE = new Set(["bootstrap", "tool_ack", "model_policy", "result"]);
const REPEATABLE_RETRY_MS = 30_000;
const UNDELIVERED_RETRY_MS = 2000;

class BridgeFailure extends Error {
  constructor(message: string, readonly kind: "undelivered" | "transient") { super(message); }
}

async function request<T>(action: string, params: object = {},
    wait: { timeoutMs?: number; signal?: AbortSignal } = {}): Promise<T> {
  const repeatable = REPEATABLE.has(action);
  const deadline = Date.now() + (repeatable ? REPEATABLE_RETRY_MS : UNDELIVERED_RETRY_MS);
  while (true) {
    try {
      return await requestOnce<T>(action, params, wait);
    } catch (error) {
      if (!(error instanceof BridgeFailure) || (error.kind === "transient" && !repeatable) ||
          wait.signal?.aborted || Date.now() >= deadline) throw error;
      await sleep(100);
    }
  }
}

async function requestOnce<T>(action: string, params: object,
    wait: { timeoutMs?: number; signal?: AbortSignal }): Promise<T> {
  if (!endpoint || !token || !["unix", "named_pipe"].includes(transport || "")) throw new Error("bridge unavailable");
  const payload = JSON.stringify({ token, action, params }) + "\n";
  if (Buffer.byteLength(payload) > MAX_FRAME) throw new Error("bridge frame too large");
  const { promise, resolve, reject } = Promise.withResolvers<T>();
  const socket = connect(endpoint);
  const chunks: Buffer[] = [];
  let length = 0;
  let settled = false;
  let connected = false;
  const abort = () => finish(new Error("bridge request aborted"));
  const finish = (error?: Error, value?: T) => {
    if (settled) return;
    settled = true;
    wait.signal?.removeEventListener("abort", abort);
    socket.destroy();
    if (error) reject(error);
    else resolve(value as T);
  };
  const timeoutMs = wait.timeoutMs ?? REQUEST_TIMEOUT_MS;
  socket.setTimeout(timeoutMs, () =>
    finish(new BridgeFailure(`bridge gave no answer within ${timeoutMs / 1000} s`, connected ? "transient" : "undelivered")));
  socket.on("error", () => finish(new BridgeFailure("bridge unavailable", connected ? "transient" : "undelivered")));
  socket.on("connect", () => { connected = true; socket.write(payload); });
  socket.on("data", (chunk: Buffer) => {
    length += chunk.length;
    if (length > MAX_FRAME) return finish(new Error("bridge frame too large"));
    chunks.push(chunk);
    if (chunk.indexOf(10) < 0) return;
    const all = Buffer.concat(chunks, length);
    const end = all.indexOf(10);
    try {
      // The peer is the authenticated per-runtime ControlServer; each caller
      // checks the fields it needs before using a response.
      const envelope = JSON.parse(all.subarray(0, end).toString("utf8")) as { ok: boolean; result?: T; error?: { code?: string } };
      if (!envelope.ok && ["busy", "timeout"].includes(envelope.error?.code ?? "")) {
        return finish(new BridgeFailure(`bridge rejected request: ${envelope.error!.code}`, "transient"));
      }
      if (!envelope.ok || !envelope.result) return finish(new Error("bridge rejected request"));
      finish(undefined, envelope.result);
    } catch { finish(new Error("invalid bridge response")); }
  });
  socket.on("end", () => finish(new BridgeFailure("bridge closed", "transient")));
  if (wait.signal?.aborted) abort();
  else wait.signal?.addEventListener("abort", abort, { once: true });
  return promise;
}

/** What the app is told about a command that did not run: a known code, and why. */
function commandFailure(command: Command, error: unknown): { error: string; detail?: string } {
  const code = error && typeof error === "object" && "code" in error ? error.code : undefined;
  return { error: code === "unsupported" || code === "invalid_request" || code === "busy" || code === "timeout" || code === "cancelled" ? code : "failed",
    // The text of an error about a key or a setting could repeat its value.
    detail: command.operation === "set_api_key" || command.operation === "config_set" ? undefined : String(error).slice(0, 300) };
}

function invalid(): never { throw Object.assign(new Error("invalid request"), { code: "invalid_request" }); }
function unsupported(): never { throw Object.assign(new Error("unsupported"), { code: "unsupported" }); }
function keysOnly(args: Record<string, unknown>, allowed: string[]) {
  if (!args || typeof args !== "object" || Array.isArray(args) || Object.keys(args).some(key => !allowed.includes(key))) invalid();
}
function provider(args: Record<string, unknown>): string {
  if (typeof args.provider !== "string" || !args.provider || args.provider.length > 256) invalid();
  return args.provider;
}

function authState(ctx: ExtensionContext, p: string) {
  const credentials = ctx.modelRegistry.authStorage.credentials;
  const credentialProvider = getOAuthCredentialProvider(p);
  const keys = ctx.modelRegistry.authStorage.keys;
  const source = keys.source(credentialProvider, { env: "aliases" });
  const keylessMarker = keys.keyless(credentialProvider);
  return { provider: p, credentialProvider, configured: source !== undefined,
    effectiveSource: source?.kind ?? null, effectiveSourceConcrete: source?.concrete ?? false,
    oauth: credentials.hasOAuth(credentialProvider), keylessMarker,
    hasApiKey: !keylessMarker && credentials.list(credentialProvider).some(row => row.credential.type === "api_key") };
}

async function control(pi: ExtensionAPI, ctx: ExtensionContext, settings: ExtensionAPI["pi"]["settings"], operation: string, args: Record<string, unknown>, requestId: string): Promise<unknown> {
  switch (operation) {
    case "auth_state":
    case "set_api_key":
    case "remove_api_key": {
      const credentials = ctx.modelRegistry.authStorage.credentials;
      keysOnly(args, operation === "set_api_key" ? ["provider", "api_key"] : ["provider"]);
      const p = provider(args);
      const credentialProvider = getOAuthCredentialProvider(p);
      if (operation === "set_api_key") {
        if (typeof args.api_key !== "string" || !args.api_key || args.api_key.length > 16384) invalid();
        await credentials.upsert(credentialProvider, { type: "api_key", key: args.api_key });
      } else if (operation === "remove_api_key") {
        for (const row of credentials.list(credentialProvider)) {
          if (row.credential.type === "api_key") await credentials.removeById(credentialProvider, row.id);
        }
      }
      return authState(ctx, p);
    }
    case "auth_states": {
      keysOnly(args, ["providers"]);
      if (!Array.isArray(args.providers) || args.providers.length > 32 ||
          args.providers.some(p => typeof p !== "string" || !p || p.length > 128)) invalid();
      return { providers: (args.providers as string[]).map(p => {
        try { return authState(ctx, p); }
        catch { return { provider: p }; }
      }) };
    }
    case "setup_providers": {
      keysOnly(args, []);
      return { providers: authProviders()
        .filter(entry => !entry.allowsMissingApiKey && !entry.nativeAuthApis?.length &&
          (!entry.login || entry.login.kind === "api-key" || entry.result === "api-key"))
        .map(entry => ({ id: entry.id, name: entry.name, authKinds: ["api_key"] })) };
    }
    case "memory_status":
      keysOnly(args, []);
      if (!ctx.memory) unsupported();
      return await ctx.memory.status();
    case "memory_search": {
      keysOnly(args, ["query", "limit"]);
      if (!ctx.memory) unsupported();
      if (typeof args.query !== "string" || !args.query || (args.limit !== undefined && (typeof args.limit !== "number" || !Number.isInteger(args.limit) || args.limit < 1 || args.limit > 100))) invalid();
      return await ctx.memory.search(args.query, args.limit === undefined ? undefined : { limit: args.limit as number });
    }
    case "memory_save": {
      keysOnly(args, ["content", "context", "source", "importance"]);
      if (!ctx.memory) unsupported();
      if (typeof args.content !== "string" || !args.content || (args.context !== undefined && typeof args.context !== "string") || (args.source !== undefined && typeof args.source !== "string") || (args.importance !== undefined && (typeof args.importance !== "number" || !Number.isFinite(args.importance)))) invalid();
      return await ctx.memory.save({ content: args.content, context: args.context as string | undefined,
        source: args.source as string | undefined, importance: args.importance as number | undefined });
    }
    case "project_notes": {
      // Everything this runtime takes from the project folder, by kind. MCP servers never start
      // here (--only-mcp), and there is no SSH tool.
      keysOnly(args, []);
      const found: Record<string, string[]> = {};
      for (const kind of listCapabilities()) {
        if (kind === "mcps" || kind === "ssh") continue;
        const { items } = await loadCapability<{ _source: { level: string; path: string } }>(kind, { cwd: ctx.cwd });
        const paths = items.filter(item => item._source.level === "project").map(item => item._source.path);
        if (paths.length) found[kind] = [...new Set(paths)];
      }
      return found;
    }
    case "model_metadata": {
      keysOnly(args, []);
      const model = ctx.models.current();
      return model ? { provider: model.provider, id: model.id, name: model.name, contextWindow: model.contextWindow, maxTokens: model.maxTokens, input: model.input, reasoning: model.reasoning } : null;
    }
    case "cad_image_context_refs": {
      keysOnly(args, []);
      const session = pi.pi.AgentRegistry.global().get(ctx.agent.id)?.session;
      if (ctx.agent.kind !== "main" || !session || session.sessionManager !== ctx.sessionManager) unsupported();
      return await imageContextRefs(pi);
    }
    case "cad_image_blobs_status":
    case "cad_image_blob_import": {
      const session = pi.pi.AgentRegistry.global().get(ctx.agent.id)?.session;
      if (ctx.agent.kind !== "main" || !session || session.sessionManager !== ctx.sessionManager) unsupported();
      if (operation === "cad_image_blobs_status") {
        keysOnly(args, ["hashes"]);
        if (!Array.isArray(args.hashes) || args.hashes.length > 128 ||
            args.hashes.some(hash => typeof hash !== "string" || !IMAGE_HASH.test(hash))) invalid();
        const hashes = [...new Set(args.hashes as string[])];
        const states = [];
        for (const hash of hashes) {
          const result = await inspectImageBlob(join(getBlobsDir(), hash), hash);
          states.push({ hash, state: result.state });
        }
        return { root: getBlobsDir(), states };
      }
      keysOnly(args, ["hash"]);
      if (typeof args.hash !== "string" || !IMAGE_HASH.test(args.hash) || !assetStagingDir) invalid();
      const hash = args.hash;
      const root = await lstat(assetStagingDir);
      if (!root.isDirectory() || root.isSymbolicLink()) invalid();
      const existing = await inspectImageBlob(join(getBlobsDir(), hash), hash);
      if (existing.state !== "missing") return { hash, state: existing.state };
      const staged = await inspectImageBlob(join(assetStagingDir, hash), hash, true);
      if (staged.state !== "present" || !staged.data) return { hash, state: "invalid" };
      await mkdir(getBlobsDir(), { recursive: true, mode: 0o700 });
      // Do not replace an asset that appeared while the staged file was read.
      const raced = await inspectImageBlob(join(getBlobsDir(), hash), hash);
      if (raced.state !== "missing") return { hash, state: raced.state };
      const result = await ctx.sessionManager.putBlob(staged.data);
      if (result.hash !== hash || result.ref !== `blob:sha256:${hash}`) throw new Error("blob reference mismatch");
      const installed = await inspectImageBlob(join(getBlobsDir(), hash), hash);
      if (installed.state !== "present") return { hash, state: "invalid" };
      return { hash, state: "imported", ref: result.ref };
    }
    case "cad_tool_loads_get":
    case "cad_tool_loads_put":
    case "cad_tool_loads_legacy": {
      keysOnly(args, operation === "cad_tool_loads_put" ? ["scope", "authority", "tools"] :
        operation === "cad_tool_loads_legacy" ? ["scope", "authority", "sessionId", "sessionFile", "workspace"] : ["scope", "authority"]);
      const scope = toolLoadScope(args);
      if (typeof args.authority !== "string" || !/^[0-9a-f]{64}$/.test(args.authority)) invalid();
      const authority = args.authority;
      const session = pi.pi.AgentRegistry.global().get(ctx.agent.id)?.session;
      if (ctx.agent.kind !== "main" || !session || session.sessionManager !== ctx.sessionManager) unsupported();
      const manager = session.sessionManager;
      const sessionId = manager.getSessionId();
      const branch = manager.getBranchView();
      const prior = branch.findLast(item =>
        item.type === "custom" && item.customType === CAD_TOOL_LOADS_ENTRY);
      const data = prior && prior.type === "custom" && prior.data && typeof prior.data === "object"
        ? prior.data as Record<string, unknown> : undefined;
      const header = manager.getHeader();
      // A real fork mints a new runtime identity but copies its ancestor's
      // custom entries. Only the same workspace and credential owner may
      // adopt that selection; reopening the same journal under another
      // conversation must not transfer ownership.
      const inherited = !!data && data.authority === authority &&
        typeof data.sessionId === "string" && data.sessionId !== sessionId &&
        header?.id === sessionId && typeof header.parentSession === "string" &&
        !!header.parentSession && header.parentSession !== manager.getSessionFile();
      const exact = !!data && data.scope === scope && data.sessionId === sessionId &&
        (data.authority === undefined || data.authority === authority);
      if (operation === "cad_tool_loads_put") {
        if (prior && !exact && !inherited) unsupported();
        const tools = toolLoadNames(args.tools);
        if (!manager.getSessionFile()) throw new Error("CAD tool loads require a persisted session");
        await manager.ensureOnDisk();
        pi.appendEntry(CAD_TOOL_LOADS_ENTRY, { scope, authority, sessionId, tools });
        // The worker may exit while the model is still in this turn.
        await manager.flush();
        return { tools };
      }
      if (operation === "cad_tool_loads_get") {
        const found = !!prior && (exact || inherited);
        return { tools: found ? toolLoadNames(data!.tools) : [], found, claimed: !!prior,
          rebind: found && (inherited || data!.authority === undefined) };
      }
      if (prior) return { tools: [] };
      if (typeof args.sessionId !== "string" || !args.sessionId || args.sessionId.length > 256 ||
          typeof args.sessionFile !== "string" || !args.sessionFile || args.sessionFile.length > 4096 ||
          typeof args.workspace !== "string" || !args.workspace || args.workspace.length > 4096) invalid();
      const sessionFile = manager.getSessionFile();
      if (!header || header.id !== sessionId || sessionId !== args.sessionId ||
          !sessionFile || typeof header.cwd !== "string") return { tools: [] };
      try {
        const [recordedCwd, currentCwd, workspace, recordedFile, expectedFile] = await Promise.all([
          realpath(header.cwd), realpath(manager.getCwd()), realpath(args.workspace),
          realpath(sessionFile), realpath(args.sessionFile),
        ]);
        const key = (value: string) => process.platform === "win32" ? value.toLowerCase() : value;
        if (key(recordedCwd) !== key(workspace) || key(currentCwd) !== key(workspace) ||
            key(recordedFile) !== key(expectedFile)) return { tools: [] };
      } catch { return { tools: [] }; }
      const tools = new Set<string>();
      for (const entry of branch) {
        if (entry.type === "reset_boundary") { tools.clear(); continue; }
        if (entry.type !== "message") continue;
        const message = entry.message as unknown as Record<string, unknown>;
        if (!message || message.role !== "toolResult" || message.toolName !== "enable_tools" ||
            message.isError !== false || !message.details || typeof message.details !== "object") continue;
        const details = message.details as Record<string, unknown>;
        if (details.ok !== true) continue;
        try {
          for (const name of toolLoadNames(details.added)) tools.add(name);
        } catch { /* malformed metadata is not evidence of an activation */ }
      }
      return { tools: [...tools] };
    }
    case "tool_state": {
      keysOnly(args, []);
      const enabled = new Set(pi.getActiveTools());
      return { tools: pi.getAllTools().map(tool => ({
        name: tool.name,
        description: tool.description.slice(0, 256),
        builtin: tool.sourceInfo.source === "builtin",
        available: enabled.has(tool.name),
      })) };
    }
    case "handoff": {
      keysOnly(args, ["customInstructions"]);
      if (args.customInstructions !== undefined && (typeof args.customInstructions !== "string" || args.customInstructions.length > 16384)) invalid();
      const session = pi.pi.AgentRegistry.global().get(ctx.agent.id)?.session;
      // Agent registry ids are process-global; bind to this exact session, not
      // merely its id or the workspace currently selected in the UI.
      if (!session || session.sessionManager !== ctx.sessionManager) unsupported();
      if (!ctx.isIdle()) throw Object.assign(new Error("session busy"), { code: "busy" });
      const controller = new AbortController();
      let timedOut = false;
      let checking = false;
      const deadline = setTimeout(() => { timedOut = true; controller.abort(); }, 85000);
      const heartbeat = setInterval(() => {
        if (checking || controller.signal.aborted) return;
        checking = true;
        void request<{ pending: boolean }>("is_pending", { id: requestId })
          .then(state => { if (!state.pending) controller.abort(); })
          .catch(() => controller.abort())
          .finally(() => { checking = false; });
      }, 500);
      try {
        const live = await request<{ pending: boolean }>("is_pending", { id: requestId });
        if (!live.pending) {
          controller.abort();
          throw Object.assign(new Error("handoff cancelled"), { code: "cancelled" });
        }
        const result = await session.handoff(args.customInstructions as string | undefined, { signal: controller.signal });
        if (controller.signal.aborted) throw Object.assign(new Error("handoff interrupted"), { code: timedOut ? "timeout" : "cancelled" });
        if (!result || typeof result.document !== "string") throw new Error("handoff did not complete");
        return { document: result.document, ...(result.savedPath === undefined ? {} : { savedPath: result.savedPath }) };
      } catch (error) {
        if (controller.signal.aborted) throw Object.assign(new Error("handoff interrupted"), { code: timedOut ? "timeout" : "cancelled" });
        throw error;
      } finally {
        clearTimeout(deadline);
        clearInterval(heartbeat);
      }
    }
    case "settings_get":
    case "settings_set": {
      keysOnly(args, operation === "settings_set" ? ["compaction"] : []);
      const handles = COMPACTION_KEYS.flatMap(key => {
        const handle = lookup(`compaction.${key}`);
        if (!handle) {
          if (OPTIONAL_COMPACTION_KEYS.has(key)) return [];
          unsupported();
        }
        return [[key, handle!] as const];
      });
      if (operation === "settings_set") {
        const value = args.compaction;
        if (!value || typeof value !== "object" || Array.isArray(value)) invalid();
        const policy = value as Record<string, unknown>;
        keysOnly(policy, [...COMPACTION_KEYS]);
        if (Object.keys(policy).some(key => !handles.some(([known]) => known === key))) unsupported();
        if (policy.methodOrder !== undefined &&
            (!Array.isArray(policy.methodOrder) || policy.methodOrder.length !== 1 ||
             !["snapcompact", "shake", "soft", "remote", "handoff"].includes(policy.methodOrder[0]))) invalid();
        for (const [key, handle] of handles) {
          if (Object.hasOwn(policy, key)) {
            try { handle.assertWritable(policy[key]); } catch { invalid(); }
          }
        }
        const layers = settings.overlayLayers().overrides as Record<string, unknown>;
        const previous = layers.compaction && typeof layers.compaction === "object"
          ? layers.compaction as Record<string, unknown> : {};
        try {
          for (const [key, handle] of handles) {
            if (Object.hasOwn(policy, key)) handle.override(settings, policy[key] as never);
            else handle.clearOverride(settings);
          }
          // Automatic (no methodOrder) runs the runtime's effective order minus the
          // experimental snapcompact, which runs only when selected explicitly.
          if (!Object.hasOwn(policy, "methodOrder")) {
            const [, orderHandle] = handles.find(([key]) => key === "methodOrder")!;
            const order = orderHandle.get(settings) as unknown;
            if (Array.isArray(order) && order.includes("snapcompact")) {
              const stable = order.filter(method => method !== "snapcompact");
              orderHandle.override(settings, (stable.length ? stable : ["soft"]) as never);
              if ((orderHandle.get(settings) as unknown[]).includes("snapcompact")) unsupported();
            }
          }
          // An environment binding may outrank the in-memory override.
          for (const [key, handle] of handles) {
            if (Object.hasOwn(policy, key) && JSON.stringify(handle.get(settings)) !== JSON.stringify(policy[key])) unsupported();
          }
        } catch (error) {
          for (const [key, handle] of handles) {
            if (Object.hasOwn(previous, key)) handle.override(settings, previous[key] as never);
            else handle.clearOverride(settings);
          }
          throw error;
        }
      }
      return { compaction: Object.fromEntries(handles.map(([key, handle]) => [key, handle.get(settings)])) };
    }
    case "config_get": {
      keysOnly(args, ["keys"]);
      if (!Array.isArray(args.keys) || args.keys.length > 64 ||
          args.keys.some(key => typeof key !== "string" || !key || key.length > 256)) invalid();
      const panel = createSettingsHost().entries;
      return { agentDir: settings.getAgentDir(),
        settings: (args.keys as string[]).map(key => configEntry(settings, panelDef(panel, key))) };
    }
    case "config_list": {
      // Every renderable setting of the requested OMP tabs and groups, in OMP's panel order.
      keysOnly(args, ["sources"]);
      if (!Array.isArray(args.sources) || args.sources.length > 16) invalid();
      const panel = createSettingsHost().entries;
      const seen = new Set<string>();
      const listed: unknown[] = [];
      for (const source of args.sources as Record<string, unknown>[]) {
        keysOnly(source, ["tab", "groups"]);
        const groups = source.groups;
        if (typeof source.tab !== "string" || !SETTING_TABS.includes(source.tab as never) ||
            !Array.isArray(groups) || groups.length > 32 || groups.some(group => typeof group !== "string")) invalid();
        for (const def of getSettingsForTab(panel, source.tab as never)) {
          if (!def.group || !groups.includes(def.group) || !renderable(def) || seen.has(def.path)) continue;
          seen.add(def.path);
          listed.push(configEntry(settings, def));
        }
      }
      return { agentDir: settings.getAgentDir(), settings: listed };
    }
    case "config_set": {
      // Persists to the user's own OMP config; every live runtime watches it.
      keysOnly(args, ["key", "value"]);
      if (typeof args.key !== "string" || typeof args.value !== "string" || args.value.length > 256) invalid();
      const def = panelDef(createSettingsHost().entries, args.key);
      const handle = lookup(def.path)!;
      // "default" resets the setting, except where OMP lists a real choice of that name
      // (service tiers): that choice is then the value.
      let value: unknown;
      if (args.value !== "default" || (def.schemaType !== "number" && choices(def).some(option => option.value === "default"))) {
        try { value = handle.parse(args.value); } catch { invalid(); }
      }
      try { handle.set(settings, value as never); } catch { invalid(); }
      await settings.flush();
      return configEntry(settings, def);
    }
    case "config_parse": {
      // OMP's own validation of a value Chudware persists in its own settings layer.
      keysOnly(args, ["key", "value"]);
      if (typeof args.key !== "string" || typeof args.value !== "string" || args.value.length > 256) invalid();
      const handle = lookup(panelDef(createSettingsHost().entries, args.key).path)!;
      try {
        const value = handle.parse(args.value);
        handle.assertWritable(value);
        return { value };
      } catch { invalid(); }
    }
    case "compact": {
      keysOnly(args, ["mode", "instructions"]);
      if (args.mode !== undefined && args.mode !== "soft" && args.mode !== "snapcompact") unsupported();
      if (args.instructions !== undefined && typeof args.instructions !== "string") invalid();
      if (args.mode === "snapcompact" && args.instructions) unsupported();
      const session = pi.pi.AgentRegistry.global().get(ctx.agent.id)?.session;
      if (!session || session.sessionManager !== ctx.sessionManager) unsupported();
      // Use the owning OMP session's official compact operation. The extension
      // context overload accepts either a mode OR focus text, not both.
      const previousId = session.sessionManager.getBranchView()
        .findLast(entry => entry.type === "compaction")?.id;
      const usage = () => {
        try {
          const value = session.getContextBreakdown();
          return value ? { tokens: value.usedTokens, estimated: !value.anchored } : undefined;
        } catch { return undefined; }
      };
      const contextBefore = usage();
      const result = await session.compact(
        args.instructions as string | undefined,
        args.mode === undefined ? undefined : { mode: args.mode as "soft" | "snapcompact" },
      );
      const entry = session.sessionManager.getBranchView().findLast(item => item.type === "compaction");
      if (!entry || entry.id === previousId) throw new Error("compaction returned without a new journal entry");
      return { completed: true, result, method: entry.method, contextBefore, contextAfter: usage() };
    }
    default: unsupported();
  }
}

// The command words of a bash script: the first word of each simple command,
// past leading variable assignments. Heredoc bodies are skipped, so JSON passed
// on stdin is never mistaken for a command. Used only to refuse a run that
// would race a same-batch enable, so an occasional miss is harmless.
function commandNames(script: string): string[] {
  const names: string[] = [];
  let heredoc: string | undefined;
  for (const line of script.split("\n")) {
    if (heredoc !== undefined) {
      if (line.trim() === heredoc) heredoc = undefined;
      continue;
    }
    for (const match of line.matchAll(/(?:^|[;&|(`]|\$\()\s*(?:[A-Za-z_]\w*=\S*\s+)*([A-Za-z_][\w-]*)/g)) names.push(match[1]);
    heredoc = /<<-?\s*['"]?([A-Za-z_]\w*)['"]?/.exec(line)?.[1];
  }
  return names;
}

// Built-in tools that neither change anything nor start a program. Every other built-in is
// refused while the turn is restricted, so one a later runtime adds starts out refused.
const HARMLESS_BUILTINS = new Set(["read", "glob", "grep", "find", "task", "wait", "todo", "ask", "yield",
  "web_search", "checkpoint", "rewind", "context_notes", "new_context", "retain", "recall", "reflect"]);
const LOCAL_SCHEMES = /^(?:local|memory|skill|agent|artifact|rule|omp|history):\/\//i;

// Whether a bash script does nothing but run the mounted CAD commands: plain or quoted
// arguments, a quoted heredoc for stdin, joined by `;`, `&&` or new lines. No other program,
// expansion, pipe or redirection. Anything it does not recognize is refused.
export function onlyCadCommands(script: string, mounted: ReadonlySet<string>): boolean {
  const word = String.raw`(?:[\w./:=,@%+\[\]{}-]|'[^']*'|"(?:[^"\\$\x60]|\\["\\])*")+`;
  const step = new RegExp(String.raw`[ \t\r\n]*([A-Za-z_][\w-]*)((?:[ \t]+${word})*)[ \t]*` +
    String.raw`(?:<<[ \t]*(['"])([A-Za-z_]\w*)\3[ \t]*\r?\n(?:[\s\S]*?\n)??\4[ \t]*(?=\r?\n|$)|(?=\r?\n|;|&&|$))[ \t]*(?:\r?\n|;|&&|$)`, "y");
  let ran = false;
  while (step.lastIndex < script.length) {
    if (!script.slice(step.lastIndex).trim()) break;
    const match = step.exec(script);
    if (!match || !mounted.has(match[1])) return false;
    ran = true;
  }
  return ran;
}

// CAD commands spell a flag with hyphens (`--job-id`) for an argument every guide and
// error names with underscores (`job_id`); the runtime refuses `--job_id` as unknown. Spell
// such a flag its way. `argumentsOf` gives a CAD command's argument names. Quoted text,
// heredoc bodies, other programs and unknown flags stay as they were.
export function hyphenatedFlags(script: string, argumentsOf: (command: string) => ReadonlySet<string> | undefined): string {
  let out = "", quote = "", command: ReadonlySet<string> | undefined, named = false;
  let heredocs: string[] = [];
  for (let i = 0; i < script.length;) {
    const char = script[i];
    if (quote) {
      if (char === "\\" && quote === '"') { out += script.slice(i, i + 2); i += 2; continue; }
      if (char === quote) quote = "";
      out += char; i++;
      continue;
    }
    if (char === "\n") {
      out += char; i++;
      for (const end of heredocs) {
        while (i < script.length) {
          const stop = script.indexOf("\n", i);
          const line = script.slice(i, stop < 0 ? script.length : stop + 1);
          out += line; i += line.length;
          if (line.trim() === end) break;
        }
      }
      heredocs = []; named = false; command = undefined;
      continue;
    }
    if (";&|()`".includes(char)) { named = false; command = undefined; out += char; i++; continue; }
    if (char === " " || char === "\t" || char === "\r") { out += char; i++; continue; }
    const heredoc = /^<<-?[ \t]*(['"]?)([A-Za-z_]\w*)\1/.exec(script.slice(i, i + 80));
    if (heredoc) { heredocs.push(heredoc[2]); out += heredoc[0]; i += heredoc[0].length; continue; }
    // One word: plain characters up to the next space, separator or quote.
    const word = /^(?:\\[\s\S]|[^\s;&|()`'"\\])+/.exec(script.slice(i))?.[0] ?? "";
    if (!word) { quote = char === "'" || char === '"' ? char : ""; out += char; i++; continue; }
    const starts = i === 0 || /[\s;&|()`]/.test(script[i - 1]);
    const flag = starts && command ? /^--([A-Za-z]\w*)/.exec(word)?.[1] : undefined;
    if (flag?.includes("_") && command?.has(flag)) {
      out += `--${flag.replaceAll("_", "-")}` + word.slice(flag.length + 2);
    } else out += word;
    if (starts && !named && !/^[A-Za-z_]\w*=/.test(word)) { named = true; command = argumentsOf(word); }
    i += word.length;
  }
  return out;
}

export default async function cadExtension(pi: ExtensionAPI) {
  if (helperOnly) {
    pi.on("session_start", async () => { await pi.setActiveTools([]); });
    pi.on("tool_call", () => ({ block: true, reason: "Helper completions run without tools." }));
  }
  // Tool-call hooks run for the entire batch before execution. Never await an
  // enable here: doing so would prevent that same enable from starting.
  const enabling = new Map<string, Set<string>>();
  // Discoverable CAD tools run as commands inside OMP's `bash` (tools.commands).
  // A bash run in the same batch as the enable_tools that mounts its command
  // would race that enable, so refuse it; the model reruns it afterwards.
  pi.on("tool_call", (event, ctx) => {
    if (event.toolName === "enable_tools" && Array.isArray(event.input.tools)) {
      enabling.set(event.toolCallId,
        new Set(event.input.tools.filter((name): name is string => typeof name === "string")));
      return;
    }
    if (event.toolName !== "bash" || typeof event.input.command !== "string" || !enabling.size) return;
    const pending = new Set([...enabling.values()].flatMap(names => [...names]));
    const session = pi.pi.AgentRegistry.global().get(ctx.agent.id)?.session;
    if (!session || session.sessionManager !== ctx.sessionManager) return;
    const name = commandNames(event.input.command).find(candidate => pending.has(candidate) &&
      registered.has(candidate) && !session.getMountedToolCommandNames().includes(candidate) &&
      !session.agent.state.tools.some(tool => tool.name === candidate));
    if (name) {
      return { block: true, reason: `enable_tools is enabling ${name} in this same turn; ` +
        `once it succeeds, run \`${name} --help\` and then the command.` };
    }
  });
  // A CAD tool that is not enabled is not a bash command and not an Eval tool:
  // the call fails with "command not found" or "registered but not available".
  // Enable it for the conversation (subject to tool policy) and tell the model to
  // run it again. Never rerun it here: the failed bash script or Eval cell may
  // have done other work that must not repeat.
  pi.on("tool_result", async (event, ctx) => {
    if (event.toolName === "enable_tools") {
      enabling.delete(event.toolCallId);
      return;
    }
    if (event.toolName !== "bash" && event.toolName !== "eval") return;
    const text = event.content.filter(block => block.type === "text").map(block => block.text).join("\n");
    const missing = event.toolName === "bash"
      ? [...text.matchAll(/(?:^|\n)(?:[^\n:]*: )?(?:line \d+: )?([A-Za-z_][\w-]*): command not found/g)].map(match => match[1])
      : [...text.matchAll(/(?:registered but not available in this session|Unknown tool from js runtime): ([A-Za-z_][\w-]*)/g)].map(match => match[1]);
    const names = [...new Set(missing)];
    // Eval's tool.<name>(...) is async (OMP's bridge; there is no sync facade to
    // install from here). An un-awaited call hands the cell a coroutine/Promise, and
    // the next line fails on it with a TypeError that never names the cause (live
    // demo: "argument of type 'coroutine' is not iterable" after `r = tool.x(...)`).
    // A Python coroutine never ran; a JS Promise may have, so the note says which.
    const unawaited = event.toolName === "eval" &&
      /'coroutine' object|type 'coroutine'|coroutine '[^']*' was never awaited|\[object Promise\]|Promise \{/.test(text);
    if (!names.length && !unawaited) return;
    const notes: string[] = unawaited
      ? ["CAD helpers in Eval are async: tool.<name>(args) returns a coroutine (Python; that call did not " +
         "run) or a Promise (JS; it may have run, so check before repeating an edit). " +
         "Write `r = await tool.<name>({...})`."]
      : [];
    const session = pi.pi.AgentRegistry.global().get(ctx.agent.id)?.session;
    if (names.length && (!session || session.sessionManager !== ctx.sessionManager)) return;
    for (const name of names) {
      const note = await enableMissing(session, name, `${event.toolCallId}-${name}`);
      if (note) notes.push(note);
    }
    if (!notes.length) return;
    return { content: [...event.content, { type: "text" as const, text: `\n[Chudware] ${notes.join("\n[Chudware] ")}` }],
      details: event.details, isError: event.isError };
  });
  // Explain a missing command that names a CAD tool or a CAD op; anything else
  // (an ordinary shell command) is left alone.
  async function enableMissing(session: any, name: string, callId: string): Promise<string | undefined> {
    const opKinds = ["add_feature", "edit_feature", "delete_feature", "set_suppressed", "reorder_feature", "rename",
      "set_folder", "copy_feature", "asm_delete_component"];
    if (opKinds.includes(name)) return `\`${name}\` is an op inside add_features(ops=[{op:"${name}"}]), not a tool.`;
    if (!registered.has(name)) {
      const distance = (a: string, b: string) => {
        let row = Array.from({ length: b.length + 1 }, (_, i) => i);
        for (let i = 0; i < a.length; i++) {
          const next = [i + 1];
          for (let j = 0; j < b.length; j++)
            next.push(Math.min(next[j] + 1, row[j + 1] + 1, row[j] + (a[i] === b[j] ? 0 : 1)));
          row = next;
        }
        return row[b.length];
      };
      const close = [...registered.keys()].map(candidate => ({ candidate, score: distance(name, candidate) }))
        .filter(item => item.score <= 2).sort((a, b) => a.score - b.score || a.candidate.localeCompare(b.candidate))
        .slice(0, 3).map(item => item.candidate);
      return close.length ? `\`${name}\` is not a CAD tool. Closest: ${close.join(", ")}. Use list_tool_categories to discover tools.` : undefined;
    }
    if (session.getMountedToolCommandNames().includes(name)) return undefined;
    if (session.agent.state.tools.some((tool: any) => tool.name === name))
      return `\`${name}\` is on, but it is not a shell command. Call it directly as a tool, or as \`await tool.${name}({...})\` in Eval.`;
    try {
      const enable = session.getToolByName("enable_tools");
      if (!enable) throw new Error("CAD tool activation unavailable");
      const enabled = await enable.execute(`${callId}-enable`, { tools: [name] });
      const details = enabled.details as { ok?: boolean; error?: string; reason?: string } | undefined;
      if (enabled.isError || details?.ok !== true) {
        return `${name} could not be enabled: ${details?.error || details?.reason ||
          enabled.content.filter((block: any) => block.type === "text").map((block: any) => block.text).join(" ") || "CAD tool activation failed"}`;
      }
      if (!session.getMountedToolCommandNames().includes(name) && !session.agent.state.tools.some((tool: any) => tool.name === name))
        return `Tool ${name} is unavailable under the current tool policy.`;
      return `${name} was not enabled, so that call did not run. It is enabled now: run \`${name} --help\` for its arguments, then run it again.`;
    } catch (error) {
      return `${name} could not be enabled: ${error instanceof Error ? error.message : String(error)}`;
    }
  }
  pi.on("turn_end", () => {
    enabling.clear();
  });
  // Ask and Plan are read-only, and an administrator can take the shell away.
  // CAD tools enforce that themselves; this covers the runtime's own tools, in sub-agents too.
  // The policy is read for every call because it can change while this process runs.
  pi.on("tool_call", async (event, ctx) => {
    if (registered.has(event.toolName) || helperOnly) return;
    let policy: { restricted?: boolean; network?: boolean; reason?: string };
    try {
      policy = await request("builtin_policy");
    } catch {
      return { block: true, reason: "Chudware could not confirm what this turn may do." };
    }
    const input = event.input as Record<string, unknown>;
    if (policy.network !== true) {
      const targets = [input.path, input.paths, input.url].flat().filter(item => typeof item === "string");
      if (event.toolName === "web_search" || targets.some(target => /^\s*(?:[\\/]{2}|www\.)/i.test(target) ||
          (/^\s*[a-z][a-z0-9+.-]*:\/\//i.test(target) && !LOCAL_SCHEMES.test(target.trim())))) {
        return { block: true, reason: "Offline or redaction mode is on: nothing outside this computer can be reached." };
      }
    }
    if (policy.restricted === false || HARMLESS_BUILTINS.has(event.toolName)) return;
    const why = policy.reason || "this turn is restricted";
    if (event.toolName !== "bash") {
      return { block: true, reason: `${event.toolName} is not available: ${why}. Use the CAD tools.` };
    }
    const session = pi.pi.AgentRegistry.global().get(ctx.agent.id)?.session;
    const mounted = new Set<string>((session?.getMountedToolCommandNames() ?? [])
      .filter((name: string) => registered.has(name)));
    if (typeof input.command !== "string" || input.env !== undefined || !onlyCadCommands(input.command, mounted)) {
      return { block: true, reason: `bash can only run enabled CAD tool commands now: ${why}. Call each as ` +
        "`<tool> <args>`, with JSON on stdin through a quoted heredoc (<<'EOF'), and no pipes, redirections, " +
        "variables or other programs. enable_tools adds a tool that is not enabled yet." };
    }
  });
  // OMP's omitted Eval deadline is 30s, shorter than CAD's 45s synchronous
  // solve-to-job handoff. Use the supported input-revision hook so the effective
  // deadline is visible in the call and still subject to OMP's timeout ceiling.
  // An explicit deadline (including zero) and Stop always retain their meaning.
  pi.on("tool_call", event => {
    if (event.toolName === "eval" && event.input.timeout === undefined) {
      return { input: { ...event.input, timeout: 120 } };
    }
    if (event.toolName === "bash" && typeof event.input.command === "string") {
      const command = hyphenatedFlags(event.input.command, name => registered.get(name)?.arguments);
      if (command !== event.input.command) return { input: { ...event.input, command } };
    }
  });
  // OMP's Eval description renders the live bridge names, including mounted
  // tool commands. A mount would therefore rewrite the provider tool array even
  // when Eval's schema and the system prompt are unchanged. Keep the provider
  // description independent of that changing roster; enabled tools announce
  // their names and `<name> --help` usage in the enable_tools result instead.
  // A resumed conversation can reference an image whose file is gone (deleted, or
  // lost with a runtime before scoped stores were persistent). OMP then leaves its
  // `blob:sha256:` reference in place of the base64 data, which a provider rejects and
  // which would end the conversation. Send the model a note in that image's place.
  pi.on("context", event => {
    let changed = false;
    const replace = (content: unknown): unknown => {
      if (!Array.isArray(content)) return content;
      let local = false;
      const next = content.map(part => {
        if (!part || typeof part !== "object") return part;
        const item = part as Record<string, unknown>;
        if (item.type !== "image" || typeof item.data !== "string" || !item.data.startsWith(IMAGE_BLOB_PREFIX))
          return part;
        local = true;
        return { type: "text", text: "[An image was here; it is no longer available.]" };
      });
      if (!local) return content;
      changed = true;
      return next;
    };
    const messages = event.messages.map(message => {
      const content = (message as { content?: unknown }).content;
      const next = replace(content);
      return next === content ? message : { ...message, content: next } as typeof message;
    });
    return changed ? { messages } : undefined;
  });
  pi.on("before_provider_request", event => {
    const payload = event.payload;
    if (!payload || typeof payload !== "object" || Array.isArray(payload)) return;
    const body = payload as Record<string, unknown>;
    if (!Array.isArray(body.tools)) return;
    let changed = false;
    const tools = body.tools.map(tool => {
      if (!tool || typeof tool !== "object" || Array.isArray(tool)) return tool;
      const item = tool as Record<string, unknown>;
      if ((item.name !== "eval" && item.name !== "_eval") || typeof item.description !== "string") return tool;
      const description = item.description.replace(/^Session tool names: [^\n]*$/m,
        "Enabled session tools are available via `await tool.<name>(args)`, which returns {text, details}; " +
        "run `<name> --help` in bash for a tool's arguments. " +
        "A Python forwarding helper needs a positional-only selector, `async def cad(tool_name, /, **args)`: many CAD tools take `name=`. " +
        "tool.X failing with 'registered but not available' means call enable_tools(tools=[...]) first. " +
        "A refused CAD call returns details {ok:false, error, ...}: check ok first; oversized results are at details._truncated.full_result.");
      if (description === item.description) return tool;
      changed = true;
      return { ...item, description };
    });
    if (changed) return { ...body, tools };
  });
  const snapshot = await request<{ tools: Descriptor[]; generation: number }>("bootstrap");
  if (!Array.isArray(snapshot.tools)) throw new Error("invalid CAD registry");
  let generation = snapshot.generation;
  let disposeAdmission: (() => void) | undefined;
  let refreshTools: ((fresh?: boolean) => Promise<void>) | undefined;
  let disposeRefresh: (() => void) | undefined;
  const registered = new Map<string, { signature: string; loadMode: "essential" | "discoverable"; arguments: ReadonlySet<string> }>();
  // The bridge retains the runtime's original presentation across newly
  // created root and child factories. An enabled descriptor can otherwise say
  // "essential" even though it was first registered as a discoverable device.
  function register(tool: Descriptor, defaultInactive = tool.active === false) {
    if (!tool || typeof tool.name !== "string" || typeof tool.description !== "string" || !tool.input_schema || typeof tool.input_schema !== "object" ||
        (tool.presentation !== undefined && tool.presentation !== "essential" && tool.presentation !== "discoverable")) throw new Error("invalid CAD descriptor");
    const loadMode = registered.get(tool.name)?.loadMode ?? tool.presentation ??
      (defaultInactive || tool.load_mode !== "essential" ? "discoverable" : "essential");
    const signature = JSON.stringify(
      { name: tool.name, description: tool.description, input_schema: tool.input_schema, load_mode: loadMode },
      (_key, value) => value && typeof value === "object" && !Array.isArray(value)
        ? Object.fromEntries(Object.entries(value).sort(([a], [b]) => a.localeCompare(b)))
        : value,
    );
    if (registered.get(tool.name)?.signature === signature) return;
    pi.registerTool({
      name: tool.name, label: tool.name, description: tool.description,
      // OMP accepts and validates raw JSON Schema at its serialization boundary.
      parameters: tool.input_schema as unknown as TSchema,
      loadMode,
      defaultInactive,
      async execute(toolCallId, args, signal, onUpdate, ctx) {
        const started = await request<{ id?: string }>("tool_start", { name: tool.name, arguments: args,
          context: { tool_call_id: toolCallId, agent_id: ctx.agent.id,
            parent_agent_id: ctx.agent.parentId ?? null, session_id: ctx.sessionManager.getSessionId() } });
        if (!started.id) throw new Error("CAD tool unavailable");
        const cancelCall = () => { void request("tool_cancel", { id: started.id }).catch(() => {}); };
        signal?.addEventListener("abort", cancelCall, { once: true });
        try {
        while (true) {
          if (signal?.aborted) {
            cancelCall();
            throw new Error("CAD tool cancelled");
          }
          let state: ToolState;
          try {
            state = await request<ToolState>("tool_poll", { id: started.id }, { timeoutMs: POLL_TIMEOUT_MS, signal });
          } catch (error) {
            // Stop must not wait out a stalled worker's poll; the abort listener already sent the cancel.
            if (signal?.aborted) throw new Error("CAD tool cancelled");
            // The call is still running in the worker: a failed poll must not leave it running
            // unowned, holding the worker's GIL against every other agent's calls.
            cancelCall();
            throw new Error(`${tool.name}: lost contact with the CAD worker (${error instanceof Error ? error.message : String(error)}), ` +
              "so this call was cancelled. Repeat it if it only reads; if it edits, read the document first, because the edit may have been applied.");
          }
          if (state.error && !state.done) throw new Error("CAD tool unavailable");
          for (const update of state.updates || []) onUpdate?.(update);
          if (state.done) {
            if (signal?.aborted) throw new Error("CAD tool cancelled");
            if (state.error) throw new Error(state.error_detail
              ? `${tool.name}: ${state.error_detail}` : "CAD tool failed");
            // A no-op enable can follow a session transition that discarded
            // mounts without changing the bridge generation. Check the actual
            // presentation as well as the generation before reporting success.
            const deadline = Date.now() + 20000;
            do {
              if (signal?.aborted) throw new Error("CAD tool cancelled");
              if (tool.name === "enable_tools" || generation < state.generation) {
                if (!refreshTools) throw new Error("CAD tool registry is not initialized");
                await refreshTools(true);
              }
              if (generation >= state.generation) break;
              if (Date.now() >= deadline) throw new Error("CAD tool registry refresh timed out");
              await sleep(50);
            } while (true);
            return state.result;
          }
          // A poll the bridge held open (`long_poll`) is followed by the next at once. Pace
          // the loop only after progress, so a chatty tool cannot spin it, and for a bridge
          // that answered without waiting.
          if (!state.long_poll || state.updates?.length) await sleep(100);
        }
        } finally {
          signal?.removeEventListener("abort", cancelCall);
        }
      },
    });
    registered.set(tool.name, { signature, loadMode,
      arguments: new Set(Object.keys((tool.input_schema as { properties?: object }).properties ?? {})) });
  }
  // A non-forced OMP update preserves its base prompt and announces mount
  // deltas. If that base already advertises a CAD tool that is now unavailable,
  // however, retaining it would leave a stale catalog. Examine only the
  // runtime-generated inventory/command sections, not arbitrary project text,
  // and only names this extension registered.
  function stalePromptCatalog(prompt: readonly string[], topLevel: ReadonlySet<string>, mounted: ReadonlySet<string>): boolean {
    let section: "inventory" | "commands" | undefined;
    let catalogList = false;
    for (const line of (prompt[0] ?? "").split("\n")) {
      if (line === "# Tool Inventory") { section = "inventory"; catalogList = false; continue; }
      if (line === "# Tool Commands") { section = "commands"; catalogList = false; continue; }
      if (line.startsWith("§ ") || line.startsWith("⁂ ") || line.startsWith("# ")) {
        section = undefined;
        catalogList = false;
        continue;
      }
      if (section === "inventory") {
        // `- label: \`name\``, a `type name = (` declaration, or OMP 19's default
        // single comma-separated line of names.
        const compact = /^- (?:[^`]*: )?`([^`]+)`$/.exec(line);
        const declaration = /^type (\S+) = \(/.exec(line);
        const names = compact || declaration ? [(compact ?? declaration)![1]]
          : /^[A-Za-z_][\w-]*(?:, [A-Za-z_][\w-]*)*$/.test(line) ? line.split(", ") : [];
        if (names.some(name => registered.has(name) && !topLevel.has(name))) return true;
      } else if (section === "commands") {
        if (line === "## More commands (help on demand)") { catalogList = true; continue; }
        const entry = catalogList ? /^- `([^`]+)` — /.exec(line) : /^## ([A-Za-z_][\w-]*)$/.exec(line);
        if (catalogList && !line) catalogList = false;
        if (entry && registered.has(entry[1]) && !mounted.has(entry[1])) return true;
      }
    }
    return false;
  }
  for (const tool of snapshot.tools) register(tool);
  // Each child factory refreshes its own registry; only the root accepts SDK
  // controls. Acquire its concrete settings during the session-scoped hook.
  pi.on("session_shutdown", () => {
    disposeAdmission?.(); disposeAdmission = undefined;
    disposeRefresh?.(); disposeRefresh = undefined;
    refreshTools = undefined;
  });
  pi.on("session_start", (_event, ctx) => {
    const settings = findScopedSettings();
    const session = pi.pi.AgentRegistry.global().get(ctx.agent.id)?.session;
    if (!session || session.sessionManager !== ctx.sessionManager) {
      ctx.abort();
      throw new Error("Cannot bind CAD tools to their owning session");
    }
    // OMP can revive a child with an explicit toolNames list but without the
    // saved mounted partition. Its SDK pins those startup names top-level for
    // the lifetime of that session; they stay callable as top-level tools.
    const childPinned = new Set(ctx.agent.kind === "sub"
      ? session.agent.state.tools.filter(tool => registered.get(tool.name)?.loadMode === "discoverable")
        .map(tool => tool.name)
      : []);
    // Discoverable tools become bash commands only while bash is enabled and
    // tools.commands is on; otherwise OMP keeps every enabled tool top-level.
    const mountsCommands = () => session.getEnabledToolNames().includes("bash") &&
      lookup("tools.commands")?.get(session.settings) !== false;
    const wantsMount = (name: string) => mountsCommands() &&
      registered.get(name)?.loadMode === "discoverable" && !childPinned.has(name);
    if (ctx.agent.kind === "sub") {
      // The child admission checks below use this same owning session.
      let preparing = false;
      let revision = 0;
      let preparedRevision = -1;
      let preparedModel = session.agent.state.model;
      const unsubscribe = session.subscribe(event => {
        if (event.type !== "model_changed") return;
        revision++;
        if (preparing) session.agent.abort(new Error("Model changed during admission"));
      });
      const authorize = async () => {
        const model = session.agent.state.model;
        if (!model?.provider || !model.id) throw new Error("No child model is selected");
        const initialRevision = revision;
        const credentialProvider = getOAuthCredentialProvider(model.provider);
        const keys = ctx.modelRegistry.authStorage.keys;
        let policy: { allowed: boolean; refused?: string };
        try {
          policy = await request<{ allowed: boolean; refused?: string }>("model_policy", { provider: model.provider });
        } catch {
          throw new Error("Cannot verify child model authorization");
        }
        if (typeof policy.allowed !== "boolean") throw new Error("Cannot verify child model authorization");
        if (policy.refused) throw new Error(policy.refused);
        if (revision !== initialRevision || session.agent.state.model !== model) throw new Error("Model changed during admission");
        if (!keys.source(credentialProvider, { env: "aliases" }) && !policy.allowed) {
          throw new Error(`Provider ${model.provider} has no configured authentication or keyless opt-in`);
        }
        return { model, revision: initialRevision };
      };
      const removeBefore = session.agent.addBeforeModelCallHook(async () => {
        preparing = true;
        try {
          const admitted = await authorize();
          preparedModel = admitted.model;
          preparedRevision = admitted.revision;
        } catch (error) {
          preparing = false;
          throw error;
        }
      });
      const removeGate = session.agent.addBeforeModelCall(async () => {
        try {
          const admitted = await authorize();
          if (admitted.model !== preparedModel || admitted.revision !== preparedRevision) {
            throw new Error("Model changed during admission");
          }
        } finally { preparing = false; }
      });
      disposeAdmission?.();
      disposeAdmission = () => { unsubscribe(); removeBefore(); removeGate(); };
    }
    let refreshing: Promise<void> | undefined;
    refreshTools = async (fresh = false) => {
      if (refreshing) {
        await refreshing;
        // A timer may have inspected the old presentation before this tool
        // returned or the model boundary was reached. Recheck after it settles.
        if (fresh) await refreshTools!();
        return;
      }
      const pending = (async () => {
        const next = await request<{ tools: Descriptor[]; generation: number }>("bootstrap");
        if (!Array.isArray(next.tools) || !Number.isInteger(next.generation)) throw new Error("invalid CAD registry");
        const priorNames = new Set(registered.keys());
        const nextNames = new Set(next.tools.map(tool => tool.name));
        const currentEnabled = new Set(session.getEnabledToolNames());
        const currentMounted = new Set(session.getMountedToolCommandNames());
        const selected = next.tools.filter(tool => tool.active !== false);
        const selectedNames = new Set(selected.map(tool => tool.name));
        const drifted = next.tools.some(tool =>
          currentEnabled.has(tool.name) !== selectedNames.has(tool.name) ||
          currentMounted.has(tool.name) !== (selectedNames.has(tool.name) && wantsMount(tool.name))) ||
          [...priorNames].some(name => !nextNames.has(name) &&
            (currentEnabled.has(name) || currentMounted.has(name)));
        if (generation !== next.generation || drifted) {
          const retained = [...currentEnabled].filter(name => !priorNames.has(name));
          const retainedMounted = [...currentMounted].filter(name => !priorNames.has(name));
          // New late registrations must not activate themselves before the
          // exact SDK partition is installed. Existing enabled definitions
          // still use OMP's own metadata-replacement refresh.
          for (const tool of next.tools) register(tool, !priorNames.has(tool.name) || tool.active === false);
          const enabled = [...new Set([...retained, ...selected.map(tool => tool.name)])];
          const mounted = [...new Set([...retainedMounted,
            ...selected.filter(tool => wantsMount(tool.name)).map(tool => tool.name)])];
          // Presentation mutations share OMP's registration queue, so this
          // await is also the registration and enable_tools return barrier.
          await session.setActiveToolPresentation(enabled, mounted);
          const actualEnabled = new Set(session.getEnabledToolNames());
          const actualMounted = new Set(session.getMountedToolCommandNames());
          if (next.tools.some(tool =>
            actualEnabled.has(tool.name) !== selectedNames.has(tool.name) ||
            actualMounted.has(tool.name) !== (selectedNames.has(tool.name) && wantsMount(tool.name))) ||
            [...priorNames].some(name => !nextNames.has(name) &&
              (actualEnabled.has(name) || actualMounted.has(name)))) {
            throw new Error("CAD tool presentation could not be restored");
          }
          const providerNames = new Set(session.agent.state.tools.flatMap(tool =>
            tool.customWireName ? [tool.name, tool.customWireName] : [tool.name]));
          const accessible = new Set([...actualMounted, ...[...childPinned].filter(name => actualEnabled.has(name))]);
          if (stalePromptCatalog(session.baseSystemPrompt, providerNames, accessible)) {
            // OMP 19.7 replaced the forced-refresh argument (now an AbortSignal) with a head fold.
            if (typeof session.forceHeadFold === "function") await session.forceHeadFold();
            else await session.setActiveToolPresentation(enabled, mounted, true);
          }
          generation = next.generation;
        }
        if (ctx.agent.kind === "main") await request("tool_ack", { generation });
      })();
      refreshing = pending;
      try { await pending; }
      finally { if (refreshing === pending) refreshing = undefined; }
    };
    // OMP may restore or replace a session's tool partition without publishing
    // a new bridge generation. Check it at every model boundary, not just on a
    // timer, so a prompt never observes a stale catalog or an empty device set.
    disposeRefresh?.();
    disposeRefresh = session.agent.addBeforeModelCallHook(async () => {
      // OMP can move a session to another model by itself (a retry fallback), and Offline or
      // redaction mode can be turned on during a turn: ask before every call.
      const provider = session.agent.state.model?.provider;
      if (provider) {
        const policy = await request<{ refused?: string }>("model_policy", { provider });
        if (policy.refused) throw new Error(policy.refused);
      }
      await refreshTools!(true);
    });
    ctx.setInterval(() => {
      void refreshTools?.().catch(() => { /* retry at the next tick or model boundary */ });
    }, 200);
    if (ctx.agent.kind !== "main" || !settings) return;
    let polling = false;
    let active = 0;
    // Each poll names the last command that arrived; until then the bridge hands it out again,
    // because a reply sent while the worker stalls can be lost.
    let received: string | undefined;
    ctx.setInterval(() => {
      if (polling || active >= 16) return;
      polling = true;
      void (async () => {
        try {
          const response = await request<{ command: Command | null }>("poll", { received });
          const command = response.command;
          if (!command || command.id === received) return;
          received = command.id;
          active++;
          void (async () => {
            try {
              let answer: object;
              try {
                answer = { result: await control(pi, ctx, settings, command.operation, command.arguments, command.id) };
              } catch (error: unknown) { answer = commandFailure(command, error); }
              try {
                await request("result", { id: command.id, ...answer });
              } catch (error: unknown) {
                // An answer too large for the pipe is reported; a bridge that is gone gets no more.
                if (error instanceof BridgeFailure) return;
                await request("result", { id: command.id, ...commandFailure(command, error) });
              }
            } catch { /* bridge already closed */ } finally { active--; }
          })();
        } catch { /* private bridge may be shutting down */ }
        finally { polling = false; }
      })();
    }, 100);
  });
}
