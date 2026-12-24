"""Opt-in, provider-free regressions against official compiled OMP runtimes.

CHUDWARE_OMP_TEST_BIN selects an official omp at least omp_runtime.MIN_VERSION
(the daily omp-compat workflow passes the latest release); the separate
CHUDWARE_OMP_INSTALLED_TEST_BIN probe accepts an explicitly selected installed
runtime. Neither opens an existing profile or sends a provider prompt.
"""
from __future__ import annotations

import json
import os
from pathlib import Path
import shutil
import subprocess
import sys

import pytest


_FIXTURE = r'''
import { toolWireSchema } from "@oh-my-pi/pi-ai/utils/schema";
import { validateToolArguments } from "@oh-my-pi/pi-ai";
import { AssistantMessageEventStream } from "@oh-my-pi/pi-ai/utils/event-stream";
import { initializeExtensions } from "@oh-my-pi/pi-coding-agent/modes/runtime-init";
import { getBundledModels } from "@oh-my-pi/pi-catalog/models";

const report = process.env.OMP_SCHEMA_TEST_REPORT;
// A turn whose provider stream is replaced in-process: OMP 19.7 holds a session's prompt
// and tool definitions only once a request sent them and its reply wrote the prompt cache.
const completeTurn = async (session, reply) => {
  const { streamFn } = session.agent;
  session.agent.streamFn = () => {
    const stream = new AssistantMessageEventStream();
    queueMicrotask(() => stream.push({ type: "done", reason: "stop", message: reply }));
    return stream;
  };
  try {
    await session.agent.prompt({ role: "user", content: [{ type: "text", text: "fixture request" }],
      timestamp: Date.now() });
  } finally { session.agent.streamFn = streamFn; }
  const last = session.agent.state.messages.findLast(message => message.role === "assistant");
  if (last?.stopReason !== "stop") throw new Error(`fixture turn failed: ${last?.errorMessage ?? "no reply"}`);
};
export default function (pi) {
  const probe = async ctx => {
    if (ctx.agent.kind !== "main") return;
    let child;
    try {
      const root = pi.pi.AgentRegistry.global().get(ctx.agent.id)?.session;
      if (!root || root.sessionManager !== ctx.sessionManager || !root.preparedExtensions) {
        throw new Error("root session or prepared extension factories unavailable");
      }
      const prefixModel = getBundledModels("anthropic").find(model => model.id === "claude-opus-5-5");
      if (!prefixModel?.thinking?.prefixBinding) throw new Error("prefix-bound Claude model unavailable");
      const signedReply = { role: "assistant",
        content: [{ type: "thinking", thinking: "fixture", thinkingSignature: "opaque-fixture-signature" },
          { type: "text", text: "fixture" }],
        api: prefixModel.api, provider: prefixModel.provider, model: prefixModel.id,
        usage: { input: 0, output: 0, cacheRead: 0, cacheWrite: 0, totalTokens: 0,
          cost: { input: 0, output: 0, cacheRead: 0, cacheWrite: 0, total: 0 } },
        stopReason: "stop", timestamp: Date.now() };
      const childManager = pi.pi.SessionManager.inMemory(ctx.cwd);
      childManager.appendMessage(signedReply);
      const created = await pi.pi.createAgentSession({
        cwd: ctx.cwd,
        taskDepth: 1,
        agentId: "schema-child",
        parentAgentId: ctx.agent.id,
        sessionManager: childManager,
        model: prefixModel,
        modelRegistry: ctx.modelRegistry,
        settings: root.settings.overlay(),
        providerPromptCacheKey: "fixture-inherited-cache",
        providerPromptCacheKeySource: "fork",
        preloadedPreparedExtensions: root.preparedExtensions,
        disableExtensionDiscovery: true,
        bindProcessState: false,
      });
      child = created.session;
      const childCacheCreated = child.agent.promptCacheKey ?? null;
      const errors = [];
      await initializeExtensions(child, {
        reportSendError: (_action, error) => errors.push(String(error)),
        reportRuntimeError: error => errors.push(String(error.error)),
      });
      if (errors.length) throw new Error("child extension initialization failed");
      const childCacheInitialized = child.agent.promptCacheKey ?? null;
      // Exercise the installed extension's actual OMP tool-call hook in both
      // sessions, not a separately reimplemented timeout-selection function.
      const deadlines = [];
      const deadlineSchemaStable = [];
      for (const session of [root, child]) {
        const runner = session.extensionRunner;
        const schemaSnapshot = () => {
          const evalInfo = session.getAllToolInfos().find(tool => tool.name === "eval");
          if (!evalInfo) throw new Error("Eval tool missing from session registry");
          return JSON.stringify({ wire: toolWireSchema(evalInfo), prompt: session.systemPrompt,
            providerTools: session.agent.state.tools.map(tool => tool.name) });
        };
        const before = schemaSnapshot();
        for (const input of [
          { language: "py", code: "print(1)" },
          { language: "py", code: "print(1)", timeout: 1 },
          { language: "py", code: "print(1)", timeout: 0 },
        ]) {
          const revised = await runner.emitToolCall({
            type: "tool_call", toolCallId: "deadline-probe", toolName: "eval", input,
          });
          deadlines.push({ original: input, effective: revised?.input ?? input, blocked: !!revised?.block });
        }
        const other = { language: "py", code: "print(1)" };
        const unchanged = await runner.emitToolCall({
          type: "tool_call", toolCallId: "other-probe", toolName: "not_eval", input: other,
        });
        deadlines.push({ original: other, effective: unchanged?.input ?? other, blocked: !!unchanged?.block });
        deadlineSchemaStable.push(schemaSnapshot() === before);
      }
      const cancelTool = root.extensionRunner.getRegisteredTool("omp_cancel_probe")?.definition;
      if (!cancelTool) throw new Error("cancellation probe missing");
      const controller = new AbortController();
      const cancelExecution = cancelTool.execute("cancel-call", {}, controller.signal, undefined,
        root.extensionRunner.createContext());
      setTimeout(() => controller.abort(), 300);
      let cancelled = false;
      try { await cancelExecution; } catch { cancelled = true; }
      await Bun.sleep(100);
      const catalog = await Bun.file(process.env.OMP_SCHEMA_TEST_CATALOG).json();
      const result = [];
      for (const session of [root, child]) {
        const info = session.getAllToolInfos().find(tool => tool.name === "omp_schema_probe");
        const runner = session.extensionRunner;
        const registered = runner?.getRegisteredTool("omp_schema_probe");
        if (!info || !registered) throw new Error("CAD tool missing from session registry");
        const wire = toolWireSchema(info);
        const args = { document: "part", feature: { depth: 2 }, mode: "cut" };
        const validated = validateToolArguments(info, { type: "toolCall", id: "call", name: info.name, arguments: args });
        let invalidRejected = false;
        try {
          validateToolArguments(info, { type: "toolCall", id: "bad", name: info.name, arguments: { document: "part" } });
        } catch { invalidRejected = true; }
        const callContext = runner.createContext();
        const topLevel = new Set(session.agent.state.tools.map(tool => tool.name));
        const mounted = new Set(session.getMountedToolCommandNames());
        const enabled = new Set(session.getEnabledToolNames());
        const inactive = catalog.filter(tool => !tool.active);
        const inactiveVisible = inactive.filter(tool => topLevel.has(tool.name) || mounted.has(tool.name));
        const activeMissing = catalog.filter(tool => tool.active && !enabled.has(tool.name));
        const execution = await registered.definition.execute("schema-call", validated, undefined, undefined, callContext);
        let diagnosticError = "";
        try {
          await registered.definition.execute("refused-call", { ...validated, document: "invalid" },
            undefined, undefined, callContext);
        } catch (error) { diagnosticError = String(error); }
        result.push({ agent: callContext.agent, wire, validated, invalidRejected, execution, diagnosticError,
          promptChars: session.systemPrompt.reduce((n, block) => n + Array.from(block).length, 0),
          promptUtf8Bytes: session.systemPrompt.reduce((n, block) => n + Buffer.byteLength(block), 0),
          mountedToolCount: mounted.size, providerToolCount: topLevel.size,
          registeredToolCount: session.getAllToolInfos().length,
          inactiveCount: inactive.length, inactiveVisible: inactiveVisible.map(tool => tool.name),
          activeMissing: activeMissing.map(tool => tool.name) });
      }
      // Establish the startup presentation signature before testing changes.
      // Only this temporary fixture's sessions receive a signed reply; the
      // provider is stubbed and no user session or journal is touched.
      for (const session of [root, child]) {
        await session.setActiveToolPresentation(session.getEnabledToolNames(), session.getMountedToolCommandNames());
      }
      root.agent.setModel(prefixModel);
      for (const session of [root, child]) {
        await completeTurn(session, { ...signedReply, usage: { ...signedReply.usage, cacheWrite: 4096, totalTokens: 4096 },
          timestamp: Date.now() });
      }
      // OMP stamps its own bookkeeping on settled replies; what a provider receives must not move.
      const history = session => JSON.stringify(session.agent.state.messages.map(({ role, content }) => ({ role, content })));
      const histories = new Map([root, child].map(session => [session, history(session)]));
      const childCacheBaseline = child.agent.promptCacheKey ?? null;
      const activation = [];
      const unchanged = [];
      const replacements = [];
      const separateChanges = [];
      const disableFromBase = [];
      const authorization = [];
      const directDisable = [];
      const snapshot = async session => {
        const tools = session.agent.state.tools.map(tool => ({
          name: tool.name, customWireName: tool.customWireName, description: tool.description,
          schema: toolWireSchema(tool), strict: tool.strict, deferLoading: tool.deferLoading,
        }));
        // This is the same public hook OMP invokes after converting the
        // provider payload. Compare the bytes that leave that hook, not the
        // live Eval getter that intentionally sees changing bridge names.
        const wire = await session.extensionRunner.emitBeforeProviderRequest({
          system: session.systemPrompt, tools,
        }, prefixModel);
        return {
          prompt: JSON.stringify(session.baseSystemPrompt),
          effectivePrompt: JSON.stringify(wire.system),
          cache: session.agent.promptCacheKey ?? null,
          provider: session.agent.state.tools.map(tool => tool.name),
          providerWire: JSON.stringify(wire.tools),
          mounted: session.getMountedToolCommandNames(),
        };
      };
      const providerHook = [];
      for (const name of ["eval", "_eval"]) {
        const input = { system: ["system"], messages: [{ role: "assistant", content: [
          { type: "thinking", thinking: "opaque", signature: "fixture-signature" },
        ] }], tools: [
          { name, description: "before\nSession tool names: `one`, `two`.\nafter", input_schema: { type: "object" } },
          { name: "other", description: "unrelated" },
        ] };
        const before = JSON.stringify(input);
        const output = await root.extensionRunner.emitBeforeProviderRequest(input, prefixModel);
        providerHook.push({ name,
          originalUnchanged: JSON.stringify(input) === before,
          preserved: JSON.stringify({ ...output, tools: [input.tools[0], output.tools[1]] }) === before,
          description: output.tools[0].description });
      }
      const contextHook = [];
      for (const edits of [[{ type: "clear_thinking_20251015", keep: "all" }],
                           [{ type: "clear_thinking_20251015", keep: "all" }, { type: "compact_20260112" }]]) {
        const input = { system: ["system"], messages: [], context_management: { edits } };
        const before = JSON.stringify(input);
        const output = await root.extensionRunner.emitBeforeProviderRequest(input, prefixModel);
        contextHook.push({ untouched: JSON.stringify(output ?? input) === before });
      }
      const delta = (before, after) => {
        const oldLines = JSON.parse(before.prompt).flatMap(block => block.split("\n"));
        const newLines = JSON.parse(after.prompt).flatMap(block => block.split("\n"));
        const oldSet = new Set(oldLines), newSet = new Set(newLines);
        return {
          added: newLines.filter(line => !oldSet.has(line)).slice(0, 12),
          removed: oldLines.filter(line => !newSet.has(line)).slice(0, 12),
          providerBefore: before.provider, providerAfter: after.provider,
          mountedBefore: before.mounted, mountedAfter: after.mounted,
        };
      };
      const providerDelta = (before, after) => {
        const first = JSON.parse(before.providerWire);
        const second = JSON.parse(after.providerWire);
        const beforeByName = new Map(first.map(tool => [tool.name, tool]));
        const afterByName = new Map(second.map(tool => [tool.name, tool]));
        const names = new Set([...beforeByName.keys(), ...afterByName.keys()]);
        return {
          beforeOrder: first.map(tool => tool.name),
          afterOrder: second.map(tool => tool.name),
          changed: [...names].filter(name =>
            JSON.stringify(beforeByName.get(name)) !== JSON.stringify(afterByName.get(name)))
            .map(name => ({ name, before: beforeByName.get(name), after: afterByName.get(name) })),
        };
      };
      const catalogHas = (session, name) => (session.baseSystemPrompt[0] ?? "").split("\n")
        .some(line => line.startsWith(`- \`${name}\` — `) || line === `## ${name}`);
      const inventoryHas = (session, name) => (session.baseSystemPrompt[0] ?? "").split("\n")
        .some(line => line === `- ${name}: \`${name}\`` || line.startsWith(`type ${name} = (`) ||
          (/^[\w-]+(, [\w-]+)*$/.test(line) && line.split(", ").includes(name)));
      const textOf = result => (result?.content ?? []).filter(block => block.type === "text")
        .map(block => block.text).join("\n");
      const runBash = async (session, id, command) => {
        const bash = session.getToolByName("bash");
        if (!bash) throw new Error("bash tool-command transport missing");
        try { return await bash.execute(id, { command }); }
        catch (error) { return { isError: true, content: [{ type: "text", text: String(error) }] }; }
      };
      // A mounted tool is a bash command; a top-level tool is called directly.
      const dispatchDevice = async (session, name, args = {}) => {
        if (session.getMountedToolCommandNames().includes(name)) {
          const result = await runBash(session, "device-probe",
            `${name} - <<'JSON'\n${JSON.stringify(args)}\nJSON`);
          return !result.isError && (result.details?.toolCommands ?? []).some(command =>
            command.tool === name && command.mode === "execute" && command.exitCode === 0);
        }
        const direct = session.agent.state.tools.find(tool => tool.name === name);
        if (!direct) return false;
        try { return !(await direct.execute("device-probe", args)).isError; } catch { return false; }
      };
      const deviceDocs = async (session, name) => textOf(await runBash(session, "device-help", `${name} --help`));
      // Run a tool through OMP, then hand its result to the extensions' tool_result
      // hooks as OMP does after a model call; returns the result the model sees.
      const observed = async (session, toolName, id, input) => {
        const tool = session.getToolByName(toolName);
        let result;
        try { result = await tool.execute(id, input); }
        catch (error) { result = { isError: true, content: [{ type: "text", text: String(error) }] }; }
        const revised = await session.extensionRunner.emitToolResult({ type: "tool_result", toolCallId: id,
          toolName, input, content: result.content ?? [], details: result.details, isError: !!result.isError });
        return textOf(revised ?? result);
      };
      const invoke = async (session, args) => {
        const runner = session.extensionRunner;
        const tool = runner?.getRegisteredTool("omp_activate_probe")?.definition;
        if (!tool) throw new Error("activation probe missing");
        await tool.execute("activation-call", args, undefined, undefined, runner.createContext());
      };
      const enable = async session => {
        const runner = session.extensionRunner;
        const tool = runner?.getRegisteredTool("enable_tools")?.definition;
        if (!tool) throw new Error("enable_tools missing");
        return tool.execute("enable-call", { tools: ["omp_inactive_probe"] },
          undefined, undefined, runner.createContext());
      };
      const lazyDevices = [];
      for (const session of [root, child]) {
        const evalTool = session.getToolByName("eval");
        if (!evalTool) throw new Error("Eval tool missing");
        for (const op of ["bash", "eval"]) {
          await invoke(session, { enabled: false });
          const result = op === "bash"
            ? await observed(session, "bash", "lazy-bash", { command: `omp_inactive_probe - <<'JSON'\n{"doc_id":"lazy"}\nJSON` })
            : await observed(session, "eval", "lazy-eval", { language: "js", timeout: 30,
                code: `return await tool.omp_inactive_probe({doc_id:"lazy"});` });
          lazyDevices.push({ op, result,
            mounted: session.getMountedToolCommandNames().includes("omp_inactive_probe"),
            rerun: await dispatchDevice(session, "omp_inactive_probe", { doc_id: "lazy" }) });
        }
        const refused = await observed(session, "bash", "lazy-refused", { command: "omp_dormant_probe --help" });
        const unknown = await observed(session, "bash", "lazy-unknown", { command: "omp_inactive_prob --help" });
        const shell = await observed(session, "bash", "lazy-shell", { command: "definitely_not_a_command_xyz" });
        const direct = await observed(session, "bash", "lazy-direct", { command: "enable_tools --help" });
        const unawaited = textOf(await session.extensionRunner.emitToolResult({ type: "tool_result",
          toolCallId: "lazy-unawaited", toolName: "eval", input: {}, isError: true, details: undefined,
          content: [{ type: "text", text: "TypeError: argument of type 'coroutine' is not iterable" }] }) ?? {});
        lazyDevices.push({ refused, unknown, shell, direct, unawaited });
      }
      const concurrentEnable = [];
      for (const session of [root, child]) {
        await invoke(session, { enabled: false });
        const runner = session.extensionRunner;
        const id = `race-${runner.createContext().agent.id}`;
        await runner.emitToolCall({ type: "tool_call", toolCallId: id,
          toolName: "enable_tools", input: { tools: ["omp_inactive_probe"] } });
        const run = await runner.emitToolCall({ type: "tool_call", toolCallId: `${id}-run`,
          toolName: "bash", input: { command: `echo start\nFOO=1 omp_inactive_probe - <<'JSON'\n{}\nJSON` } });
        const heredocOnly = await runner.emitToolCall({ type: "tool_call", toolCallId: `${id}-heredoc`,
          toolName: "bash", input: { command: `cat <<'JSON'\nomp_inactive_probe\nJSON` } });
        const unrelated = await runner.emitToolCall({ type: "tool_call", toolCallId: `${id}-other`,
          toolName: "bash", input: { command: "omp_dormant_probe --help" } });
        const enabled = await enable(session);
        await runner.emitToolResult({ type: "tool_result", toolCallId: id, toolName: "enable_tools",
          input: { tools: ["omp_inactive_probe"] }, content: enabled.content, details: enabled.details, isError: false });
        // The later enabled read goes through OMP's normal mounted-device path.
        const docs = await deviceDocs(session, "omp_inactive_probe");
        concurrentEnable.push({ runBlocked: !!run?.block, runReason: run?.reason,
          heredocBlocked: !!heredocOnly?.block, unrelatedBlocked: !!unrelated?.block,
          docsVisible: docs.includes("--doc-id"), docs: docs.slice(0, 2000),
          executable: await dispatchDevice(session, "omp_inactive_probe") });
      }
      const guard = [];
      for (const session of [root, child]) {
        await enable(session);
        const blocked = async (toolName, input) => !!(await session.extensionRunner.emitToolCall({
          type: "tool_call", toolCallId: crypto.randomUUID(), toolName, input }))?.block;
        const probe = async () => ({
          shell: await blocked("bash", { command: "echo hi" }),
          smuggled: await blocked("bash", { command: "omp_inactive_probe --help; echo hi" }),
          environment: await blocked("bash", { command: "omp_inactive_probe --help", env: { A: "1" } }),
          edit: await blocked("edit", { path: "a.txt" }), write: await blocked("write", { path: "a.txt" }),
          eval: await blocked("eval", { code: "1" }), future: await blocked("a_later_builtin", {}),
          cad: await blocked("bash", { command: "omp_inactive_probe --help" }),
          read: await blocked("read", { path: "a.txt" }), search: await blocked("web_search", { query: "a" }),
        });
        const free = await probe();
        await invoke(session, { operation: "read_only", enabled: true });
        const readOnly = await probe();
        await invoke(session, { operation: "read_only", enabled: false });
        guard.push({ free, readOnly });
      }
      for (const session of [root, child]) {
        // Start the same transition sequence even when the other factory's
        // preceding sequence left the shared registry enabled.
        await invoke(session, { enabled: false });
        for (const desired of [true, false, true]) {
          const before = await snapshot(session);
          const executableBefore = await dispatchDevice(session, "omp_inactive_probe");
          const enabled = desired ? await enable(session) : (await invoke(session, { enabled: false }), undefined);
          const mounted = session.getMountedToolCommandNames().includes("omp_inactive_probe");
          const topLevel = session.agent.state.tools.some(tool => tool.name === "omp_inactive_probe");
          const executable = await dispatchDevice(session, "omp_inactive_probe", { doc_id: "fixture" });
          const docs = desired ? await deviceDocs(session, "omp_inactive_probe") : "";
          const after = await snapshot(session);
          activation.push({ agent: session.extensionRunner.createContext().agent.id, desired, mounted, topLevel,
            executable, executableBefore, catalogVisible: catalogHas(session, "omp_inactive_probe"),
            promptStable: before.prompt === after.prompt,
            effectivePromptStable: before.effectivePrompt === after.effectivePrompt,
            providerStable: before.providerWire === after.providerWire,
            providerDelta: before.providerWire === after.providerWire ? undefined : providerDelta(before, after),
            schemaVisible: !desired || (docs.includes("omp_inactive_probe") && docs.includes("--doc-id")),
            docs: docs.slice(0, 2000),
            added: enabled?.details?.added, toolAccess: enabled?.details?.tool_access,
            cacheStable: before.cache === after.cache, cacheBefore: before.cache,
            promptDelta: before.prompt === after.prompt ? undefined : delta(before, after) });
        }
      }
      // Rebind the extension after a tool was enabled. Its current host
      // descriptor says "essential", but its original presentation was a
      // discoverable device and must not become a new provider schema.
      const replacementManager = pi.pi.SessionManager.inMemory(ctx.cwd);
      const replacementCreated = await pi.pi.createAgentSession({
        cwd: ctx.cwd, taskDepth: 1, agentId: "schema-replacement", parentAgentId: ctx.agent.id,
        sessionManager: replacementManager, model: prefixModel, modelRegistry: ctx.modelRegistry,
        settings: root.settings.overlay(), preloadedPreparedExtensions: root.preparedExtensions,
        disableExtensionDiscovery: true, bindProcessState: false,
      });
      const replacement = replacementCreated.session;
      let replacementState;
      try {
        const replacementErrors = [];
        await initializeExtensions(replacement, {
          reportSendError: (_action, error) => replacementErrors.push(String(error)),
          reportRuntimeError: error => replacementErrors.push(String(error.error)),
        });
        if (replacementErrors.length) throw new Error("replacement extension initialization failed");
        const enabled = await enable(replacement);
        replacementState = {
          enabled: enabled.details,
          mounted: replacement.getMountedToolCommandNames().includes("omp_inactive_probe"),
          topLevel: replacement.agent.state.tools.some(tool => tool.name === "omp_inactive_probe"),
          executable: await dispatchDevice(replacement, "omp_inactive_probe", { doc_id: "fixture" }),
        };
      } finally { await replacement.dispose(); }
      // OMP's persisted-agent reviver supplies its saved enabled names as an
      // explicit toolNames list without the original mounted partition. Revive
      // the names of a session with the device enabled: root mirrors the shared
      // registry only through its own refresh, which can still trail the child's
      // last enable, so pass through its enable_tools barrier first.
      await enable(root);
      const pinnedStartupNames = root.getEnabledToolNames();
      const pinnedCreated = await pi.pi.createAgentSession({
        cwd: ctx.cwd, taskDepth: 1, agentId: "schema-pinned-replacement", parentAgentId: ctx.agent.id,
        sessionManager: pi.pi.SessionManager.inMemory(ctx.cwd), model: prefixModel,
        modelRegistry: ctx.modelRegistry, settings: root.settings.overlay(),
        toolNames: pinnedStartupNames, preloadedPreparedExtensions: root.preparedExtensions,
        disableExtensionDiscovery: true, bindProcessState: false,
      });
      const pinnedReplacement = pinnedCreated.session;
      let pinnedState;
      try {
        const replacementErrors = [];
        await initializeExtensions(pinnedReplacement, {
          reportSendError: (_action, error) => replacementErrors.push(String(error)),
          reportRuntimeError: error => replacementErrors.push(String(error.error)),
        });
        if (replacementErrors.length) throw new Error("pinned replacement extension initialization failed");
        await pinnedReplacement.setActiveToolPresentation(
          pinnedReplacement.getEnabledToolNames(),
          [...pinnedReplacement.getMountedToolCommandNames(), "omp_inactive_probe"]);
        const mountedAfterExplicitRestore = pinnedReplacement.getMountedToolCommandNames().includes("omp_inactive_probe");
        let error = "";
        try { await enable(pinnedReplacement); } catch (caught) { error = String(caught); }
        pinnedState = { error, mountedAfterExplicitRestore,
          startupPinned: pinnedStartupNames.includes("omp_inactive_probe"),
          mounted: pinnedReplacement.getMountedToolCommandNames().includes("omp_inactive_probe"),
          topLevel: pinnedReplacement.agent.state.tools.some(tool => tool.name === "omp_inactive_probe"),
          executable: await dispatchDevice(pinnedReplacement, "omp_inactive_probe", { doc_id: "fixture" }) };
      } finally { await pinnedReplacement.dispose(); }
      // A runtime transition can discard the CAD-mounted partition while
      // leaving the delivered model catalog and bridge generation intact.
      // Exercise Eval, then repeat enable_tools (a no-op publication) and
      // check the calling factory's return barrier.
      const lostMounts = [];
      const evalDevice = async session => {
        const tool = session.getToolByName("eval");
        if (!tool) throw new Error("Eval tool missing");
        try {
          const result = await tool.execute("device-eval", {
            language: "js", code: `return await tool.omp_inactive_probe({doc_id: "fixture"});`, timeout: 30,
          });
          return JSON.stringify(result);
        } catch (error) { return String(error); }
      };
      for (const session of [root, child]) {
        await enable(session);
        const before = await snapshot(session);
        const originalMounted = session.getMountedToolCommandNames();
        const cadNames = new Set(catalog.map(tool => tool.name));
        const removed = new Set(originalMounted.filter(name => cadNames.has(name)));
        await session.setActiveToolPresentation(
          session.getEnabledToolNames().filter(name => !removed.has(name)),
          originalMounted.filter(name => !removed.has(name)));
        const remaining = session.getMountedToolCommandNames();
        const failure = await evalDevice(session);
        const enabled = await enable(session);
        const after = await snapshot(session);
        lostMounts.push({
          agent: session.extensionRunner.createContext().agent.id,
          originalMounted, remaining, failure, enabled: enabled.details,
          mounted: after.mounted, executable: await dispatchDevice(session, "omp_inactive_probe", { doc_id: "fixture" }),
          evalAfter: await evalDevice(session), promptStable: before.prompt === after.prompt,
          effectivePromptStable: before.effectivePrompt === after.effectivePrompt,
          providerStable: before.providerWire === after.providerWire, cacheStable: before.cache === after.cache,
        });
      }
      // Each factory has its own refresh barrier; settle both before comparing
      // the following no-op with a genuinely unchanged registry.
      await invoke(root, { operation: "noop" });
      await invoke(child, { operation: "noop" });
      for (const [index, session] of [root, child].entries()) {
        for (const operation of ["noop", "inactive_metadata"]) {
          const before = await snapshot(session);
          await invoke(session, { operation, version: index + 1 });
          const after = await snapshot(session);
          unchanged.push({ operation, agent: session.extensionRunner.createContext().agent.id,
            promptStable: before.prompt === after.prompt, cacheStable: before.cache === after.cache,
            cacheBefore: before.cache });
        }
      }
      for (const [index, session] of [root, child].entries()) {
        await invoke(session, { name: "omp_schema_probe", enabled: true });
        const version = index + 1;
        await invoke(session, { operation: "replace", version });
        const info = session.getAllToolInfos().find(tool => tool.name === "omp_schema_probe");
        if (!info) throw new Error("replacement probe missing");
        let oldArgsRejected = false;
        try {
          validateToolArguments(info, { type: "toolCall", id: "old", name: info.name,
            arguments: { document: "part" } });
        } catch { oldArgsRejected = true; }
        replacements.push({ version, description: info.description, wire: toolWireSchema(info),
          oldArgsRejected, executable: await dispatchDevice(session, info.name, { version }),
          catalogVisible: catalogHas(session, info.name),
          promptHasDescription: session.baseSystemPrompt.some(block => block.includes(`CAD schema probe revision ${version}`)) });
        await invoke(session, { operation: "schema_only", version: version + 10 });
        const schemaOnly = session.getAllToolInfos().find(tool => tool.name === "omp_schema_probe");
        await invoke(session, { operation: "metadata_only", version });
        const metadataOnly = session.getAllToolInfos().find(tool => tool.name === "omp_schema_probe");
        separateChanges.push({
          version, schemaDescription: schemaOnly.description, schemaWire: toolWireSchema(schemaOnly),
          metadataDescription: metadataOnly.description, metadataWire: toolWireSchema(metadataOnly),
          executable: await dispatchDevice(session, info.name, { version: version + 10 }),
          promptHasMetadata: session.baseSystemPrompt.some(block => block.includes(`CAD metadata only ${version}`)),
        });
        await invoke(session, { name: "omp_schema_probe", enabled: false });
        disableFromBase.push({
          agent: session.extensionRunner.createContext().agent.id,
          mounted: session.getMountedToolCommandNames().includes(info.name),
          topLevel: session.agent.state.tools.some(tool => tool.name === info.name),
          catalogVisible: catalogHas(session, info.name),
          executable: await dispatchDevice(session, info.name, { version }),
        });
      }
      for (const session of [root, child]) {
        await invoke(session, { operation: "restore" });
        const before = await dispatchDevice(session, "omp_revoke_probe");
        await invoke(session, { operation: "remove" });
        const removed = {
          mounted: session.getMountedToolCommandNames().includes("omp_revoke_probe"),
          topLevel: session.agent.state.tools.some(tool => tool.name === "omp_revoke_probe"),
          catalogVisible: catalogHas(session, "omp_revoke_probe"),
          executable: await dispatchDevice(session, "omp_revoke_probe"),
        };
        await invoke(session, { operation: "restore" });
        authorization.push({ before, removed, restored: await dispatchDevice(session, "omp_revoke_probe") });
      }
      for (const session of [root, child]) {
        await invoke(session, { name: "omp_essential_probe", enabled: true });
        // Exercise revocation of a genuinely advertised direct tool even if
        // the preceding activation was delivered only as a frozen-base notice.
        // OMP 19.7 folds the head instead of taking a forced-refresh argument.
        if (typeof session.forceHeadFold === "function") await session.forceHeadFold();
        else await session.setActiveToolPresentation(session.getEnabledToolNames(), session.getMountedToolCommandNames(), true);
        const before = {
          topLevel: session.agent.state.tools.some(tool => tool.name === "omp_essential_probe"),
          inventoryVisible: inventoryHas(session, "omp_essential_probe"),
          executable: await dispatchDevice(session, "omp_essential_probe"),
        };
        await invoke(session, { name: "omp_essential_probe", enabled: false });
        directDisable.push({ before, after: {
          topLevel: session.agent.state.tools.some(tool => tool.name === "omp_essential_probe"),
          mounted: session.getMountedToolCommandNames().includes("omp_essential_probe"),
          inventoryVisible: inventoryHas(session, "omp_essential_probe"),
          executable: await dispatchDevice(session, "omp_essential_probe"),
        } });
      }
      const historyUnchanged = [root, child].every(session =>
        histories.get(session).includes("opaque-fixture-signature") &&
        history(session) === histories.get(session));
      await Bun.write(report, JSON.stringify({ result, activation, concurrentEnable, guard, lazyDevices, unchanged, replacements, separateChanges, disableFromBase,
        authorization, directDisable, deadlines, deadlineSchemaStable, cancelled, historyUnchanged, providerHook, contextHook, lostMounts,
        replacementState, pinnedState, childCacheCreated, childCacheInitialized, childCacheBaseline }));
    } catch (error) {
      await Bun.write(report, JSON.stringify({ error: String(error) }));
    } finally {
      if (child) await child.dispose();
    }
  };
  // Outside the hook: the session answers nothing until session_start has returned.
  pi.on("session_start", (_event, ctx) => { setTimeout(probe, 0, ctx); });
}
'''

_RUNNER = r'''
import json
import os
from pathlib import Path
import time
from omp_rpc import RpcClient
from services.agent.omp_bridge import ExtensionBridge
from services.agent.omp_host import CAD_SESSION_TOOLS, _CAD_SESSION_SETTINGS, _CAD_MEMORY_SETTINGS, _binary_supports_flag, _NO_MCP_ARGS
from services.agent.omp_tools import build_host_tools
from services.agent.tool_categories import MAIN_CHAT_CORE_TOOLS

root = Path(os.environ["OMP_SCHEMA_TEST_ROOT"])
records = []
def dispatch(name, args, ctx):
    records.append({"name": name, "args": args, "agent": ctx.agent_id,
                    "parent": ctx.parent_agent_id, "session": ctx.session_id})
    record = records[-1]
    if name in ("enable_tools", "list_tool_categories"):
        binding = next(item for item in bindings if item.name == name)
        return binding.to_host_tool(lambda **kw: kw["execute"])(args, ctx)
    if name == "omp_schema_probe" and args.get("document") == "invalid":
        raise ValueError("document is not a part; use new_part or an explicit part doc_id")
    if name == "omp_cancel_probe":
        deadline = time.monotonic() + 5
        while not ctx.cancelled and time.monotonic() < deadline:
            time.sleep(0.01)
        record["cancelled"] = ctx.cancelled
    if name == "omp_activate_probe":
        operation = args.get("operation", "activate")
        if operation == "activate":
            for definition in definitions:
                if definition["name"] == args.get("name", "omp_inactive_probe"):
                    definition["active"] = args["enabled"]
                    definition["load_mode"] = "essential" if args["enabled"] else "discoverable"
        elif operation == "inactive_metadata":
            for definition in definitions:
                if definition["name"] == "omp_dormant_probe":
                    definition["description"] = f"Inactive metadata {args['version']}"
                if definition["name"] == "omp_schema_probe":
                    old_schema = definition["input_schema"]
                    # Dictionary key order alone is not a new schema. Pair this
                    # with an unrelated real generation change.
                    definition["input_schema"] = {**old_schema, "properties":
                        dict(reversed(list(old_schema["properties"].items())))}
        elif operation == "replace":
            for definition in definitions:
                if definition["name"] == "omp_schema_probe":
                    version = args["version"]
                    definition["description"] = f"CAD schema probe revision {version}"
                    definition["input_schema"] = {"type": "object", "properties": {
                        "version": {"type": "integer", "const": version}},
                        "required": ["version"], "additionalProperties": False}
        elif operation == "schema_only":
            for definition in definitions:
                if definition["name"] == "omp_schema_probe":
                    definition["input_schema"] = {**definition["input_schema"], "properties": {
                        "version": {"type": "integer", "const": args["version"]}}}
        elif operation == "metadata_only":
            for definition in definitions:
                if definition["name"] == "omp_schema_probe":
                    definition["description"] = f"CAD metadata only {args['version']}"
        elif operation == "remove":
            definitions[:] = [definition for definition in definitions if definition["name"] != "omp_revoke_probe"]
        elif operation == "restore":
            if not any(definition["name"] == "omp_revoke_probe" for definition in definitions):
                definitions.append(revocable)
        elif operation == "read_only":
            bridge.set_read_only(args["enabled"])
        elif operation != "noop":
            raise ValueError("unknown probe operation")
        bridge.publish_tools(definitions)
    return {"content": [{"type": "text", "text": "ok"}], "details": {}}

schema = {"type": "object", "properties": {
    "document": {"type": "string", "description": "Document identity"},
    "feature": {"type": "object", "properties": {"depth": {"type": "number", "minimum": 0}}, "required": ["depth"]},
    "mode": {"type": "string", "enum": ["add", "cut"]}},
    "required": ["document", "feature"], "additionalProperties": False}
tool_context = {"allowed_tools": list(MAIN_CHAT_CORE_TOOLS),
                "categories": [], "project_dir": str(root)}
bindings = build_host_tools(tool_context)
bridge = ExtensionBridge(root / "bridge", dispatch).start()
definitions = [binding.as_dict() for binding in bindings]
definitions.append({"name": "omp_schema_probe", "description": "CAD schema probe",
                    "input_schema": schema, "load_mode": "discoverable"})
revocable = {"name": "omp_revoke_probe", "description": "Authorization probe",
             "input_schema": {"type": "object", "properties": {}}, "load_mode": "discoverable", "active": True}
definitions.append(revocable)
definitions.extend([
    {"name": "omp_inactive_probe", "description": "Initially inactive probe",
     "input_schema": {"type": "object", "properties": {"doc_id": {"type": "string"}}},
     "load_mode": "discoverable", "active": False},
    {"name": "omp_dormant_probe", "description": "Inactive metadata 0",
     "input_schema": {"type": "object", "properties": {}}, "load_mode": "discoverable", "active": False},
    {"name": "omp_essential_probe", "description": "Direct authorization probe",
     "input_schema": {"type": "object", "properties": {}}, "load_mode": "essential", "active": True},
    {"name": "omp_activate_probe", "description": "Activate probe",
     "input_schema": {"type": "object", "properties": {
         "enabled": {"type": "boolean"}, "name": {"type": "string"},
         "operation": {"type": "string"}, "version": {"type": "integer"}}},
     "load_mode": "essential", "active": True},
    {"name": "omp_cancel_probe", "description": "Cancellation probe",
     "input_schema": {"type": "object", "properties": {}}, "load_mode": "essential", "active": True},
])
def enable_categories(tokens):
    if "omp_dormant_probe" in tokens:
        return {"ok": True, "enabled": tokens, "added": [], "unknown": []}
    added = []
    for definition in definitions:
        if definition["name"] in tokens and definition["name"] == "omp_inactive_probe":
            if not definition["active"]:
                added.append(definition["name"])
            definition["active"] = True
            # The real category callback publishes selected default-mode tools
            # as essential, even though their inactive descriptor was discoverable.
            definition["load_mode"] = "essential"
    bridge.publish_tools(definitions)
    return {"ok": True, "enabled": tokens, "added": added, "unknown": []}

tool_context["enable_categories"] = enable_categories
catalog = root / "registry.json"
catalog.write_text(json.dumps([{"name": item["name"], "active": item.get("active", True)} for item in definitions]), encoding="utf-8")
os.environ["OMP_SCHEMA_TEST_CATALOG"] = str(catalog)
bridge.publish_tools(definitions)
overlay = root / "omp-test.yml"
overlay.write_text(_CAD_SESSION_SETTINGS + _CAD_MEMORY_SETTINGS["off"] +
                   f"tools:\n  commandDocs: {os.environ['OMP_SCHEMA_TEST_DOCS']}\n", encoding="utf-8")
binary = os.environ["OMP_SCHEMA_TEST_BIN"]
extra = ["--no-lsp", *_NO_MCP_ARGS]
if _binary_supports_flag(binary, "--config"):
    extra.extend(["--config", str(overlay)])
extra.extend(["--no-extensions", "--trusted-extension", os.environ["OMP_SCHEMA_CAD_EXTENSION"],
              "--trusted-extension", str(root / "fixture.ts")])
info = bridge.info()
client = RpcClient(executable=binary, cwd=root, session_dir=root / "sessions",
    no_skills=True, tools=CAD_SESSION_TOOLS,
    env={"OMP_CAD_BRIDGE_ENDPOINT": info["endpoint"], "OMP_CAD_BRIDGE_TOKEN": info["token"],
         "OMP_CAD_BRIDGE_TRANSPORT": info["transport"]},
    extra_args=extra, startup_timeout=90)
try:
    client.start()
    path = root / "report.json"
    # The fixture runs dozens of shell commands; a busy Windows machine needs minutes for them.
    deadline = time.monotonic() + 300
    report = None
    while report is None:
        try:
            # Bun.write is not atomic: a large report can be read half-written.
            report = json.loads(path.read_text(encoding="utf-8"))
        except (OSError, ValueError):
            if time.monotonic() >= deadline:
                raise RuntimeError("runtime fixture did not report")
            time.sleep(0.05)
    if "error" in report:
        raise RuntimeError(report["error"])
    print(json.dumps({"report": report, "records": records}))
finally:
    client.stop()
    bridge.stop()
'''


def _run_extension_fixture(tmp_path, binary, docs_mode):
    repo = Path(__file__).resolve().parents[2]
    fixture = tmp_path / "fixture.ts"
    fixture.write_text(_FIXTURE, encoding="utf-8")
    (tmp_path / "AGENTS.md").write_text(
        "Unrelated project guidance can mention `omp_inactive_probe --help` without listing it as active.\n",
        encoding="utf-8",
    )
    (tmp_path / "sessions").mkdir()
    environment = {key: os.environ[key] for key in (
        "PATH", "SystemRoot", "WINDIR", "COMSPEC", "PATHEXT", "TEMP", "TMP", "LANG", "LC_ALL",
    ) if key in os.environ}
    environment.update({
        "HOME": str(tmp_path), "USERPROFILE": str(tmp_path),
        "APPDATA": str(tmp_path / "appdata"), "LOCALAPPDATA": str(tmp_path / "local"),
        "XDG_CONFIG_HOME": str(tmp_path / "config"), "XDG_DATA_HOME": str(tmp_path / "data"),
        "XDG_CACHE_HOME": str(tmp_path / "cache"), "PYTHONPATH": str(repo),
        "OMP_SCHEMA_TEST_ROOT": str(tmp_path), "OMP_SCHEMA_TEST_BIN": str(binary),
        "OMP_SCHEMA_TEST_REPORT": str(tmp_path / "report.json"),
        "OMP_SCHEMA_TEST_DOCS": docs_mode,
        "CHUDWARE_PROJECT_DIR": str(tmp_path), "CHUDWARE_PROJECT_SAVE_DIR": str(tmp_path),
        # The runtime refuses to start without a selectable model; no request is ever sent.
        "ANTHROPIC_API_KEY": "placeholder",
        "OMP_SCHEMA_CAD_EXTENSION": str(repo / "services" / "agent" / "omp_extension.ts"),
    })
    completed = subprocess.run([sys.executable, "-c", _RUNNER], cwd=tmp_path,
                               env=environment, capture_output=True, encoding="utf-8", errors="replace",
                               check=False, timeout=420)
    assert completed.returncode == 0, completed.stderr + completed.stdout
    return json.loads(completed.stdout)


def _assert_restricted_turn_runs_only_cad_tools(output):
    guard = output["report"]["guard"]
    assert len(guard) == 2  # the conversation and its sub-agent
    for item in guard:
        assert not any(item["free"].values()), item
        assert {name for name, blocked in item["readOnly"].items() if blocked} == {
            "shell", "smuggled", "environment", "edit", "write", "eval", "future"}, item


_CAD_COMMANDS = {
    True: ["measure", "measure --help", "measure --id 'a b;c' ",
           "measure x && add_features --json '{\"a\":1}'",
           "add_features <<'EOF'\n{\"ops\":[\"$(x)\"]}\nEOF", "add_features <<'EOF'\n{}\nEOF\nmeasure a",
           "add_features <<'EOF'\r\n{}\r\nEOF\r\n", 'measure "a \\"q\\" b"\nmeasure b\n'],
    False: ["", "curl x", "measure; curl x", "measure | sh", "measure > f", "measure & curl x",
            "measure || curl x", "measure $(curl x)", "measure `curl x`", 'measure "$(id)"', 'measure "`id`"',
            "A=1 measure", "measure <(id)", "measure\ncurl x", "measure \\\ncurl", "measure 'a", "./measure",
            "measure x && (curl x)", "{ curl x; }", "measure ${IFS}", "measure $'a'", 'measure "a\\',
            "add_features <<EOF\n$(id)\nEOF", "add_features <<'EOF'\n{}", "add_features <<'EOF' | sh\nx\nEOF",
            "add_features <<'EOF'\n{}\nEOF\ncurl x", "add_features <<'EOF'\n{}\nEOF ; curl x",
            "add_features <<'EOF' && curl x\n{}\nEOF", "add_features <<'EOF'; curl x\n{}\nEOF"],
}


def _run_shell_helpers(tmp_path, code):
    """The JSON that `code` prints, run beside the extension's exported shell helpers."""
    binary = os.environ.get("CHUDWARE_OMP_BIN") or shutil.which("bun")
    if not binary:
        pytest.skip("needs the runtime (CHUDWARE_OMP_BIN) or bun to run the extension's code")
    source = Path(__file__).with_name("omp_extension.ts").read_text(encoding="utf-8")
    start = source.index("export function onlyCadCommands")
    script = tmp_path / "check.ts"
    script.write_text(source[start:source.index("export default async function", start)] + code,
                      encoding="utf-8")
    done = subprocess.run([binary, "run", str(script)], cwd=tmp_path, env={**os.environ, "BUN_BE_BUN": "1"},
                          capture_output=True, encoding="utf-8", timeout=60, check=True)
    return json.loads(done.stdout)


# What the agent typed, and what reaches the runtime. None: unchanged.
_FLAG_SPELLINGS = [
    ("sim_cancel --job_id cw_ab12", "sim_cancel --job-id cw_ab12"),
    ("sim_cancel --job_id=cw_ab12", "sim_cancel --job-id=cw_ab12"),
    ("A=1 sim_cancel --job_id x; sim_cancel --job_id y && sim_cancel --job_id z | tail -1",
     "A=1 sim_cancel --job-id x; sim_cancel --job-id y && sim_cancel --job-id z | tail -1"),
    ("sim_cancel \\\n  --job_id x", "sim_cancel \\\n  --job-id x"),
    ("measure --doc_id 'a --job_id b' --label \"--doc_id \\\" --doc_id\" --doc_id c",
     "measure --doc-id 'a --job_id b' --label \"--doc_id \\\" --doc_id\" --doc-id c"),
    ("measure --doc_id d <<'EOF'\nmeasure --doc_id d\nEOF\nmeasure --doc_id e",
     "measure --doc-id d <<'EOF'\nmeasure --doc_id d\nEOF\nmeasure --doc-id e"),
    ("sim_cancel --job-id x", None),
    ("sim_cancel --job_ref x", None),        # not an argument of this tool
    ("python run.py --job_id x", None),      # another program
    ("echo sim_cancel --job_id x", None),
    ("sim_cancel x--job_id y", None),
    ("cat <<EOF\nsim_cancel --job_id x\nEOF", None),
    ("sim_cancel 'unfinished --job_id x", None),
    ("", None),
]


def test_cad_command_flags_take_underscores_or_hyphens(tmp_path):
    result = _run_shell_helpers(tmp_path, f"const cases = {json.dumps([typed for typed, _ in _FLAG_SPELLINGS])};\n"
        "const tools = new Map([['sim_cancel', new Set(['job_id'])], ['measure', new Set(['doc_id', 'label'])]]);\n"
        "console.log(JSON.stringify(cases.map(item => hyphenatedFlags(item, name => tools.get(name)))));\n")
    assert result == [typed if sent is None else sent for typed, sent in _FLAG_SPELLINGS]


def test_only_plain_cad_commands_pass_the_restricted_shell(tmp_path):
    accepted, refused = _run_shell_helpers(
        tmp_path, f"const cases = {json.dumps([_CAD_COMMANDS[True], _CAD_COMMANDS[False]])};\n"
        "const mounted = new Set(['measure', 'add_features']);\n"
        "console.log(JSON.stringify(cases.map(list => list.map(item => onlyCadCommands(item, mounted)))));\n")
    assert [c for c, ok in zip(_CAD_COMMANDS[True], accepted) if not ok] == []
    assert [c for c, ok in zip(_CAD_COMMANDS[False], refused) if ok] == []


def _assert_activation_preserves_prefix(output):
    activation = output["report"]["activation"]
    lazy = output["report"]["lazyDevices"]
    assert len(lazy) == 6
    for offset in (0, 3):
        for item, op in ((lazy[offset], "bash"), (lazy[offset + 1], "eval")):
            # The failed call is explained, the tool enabled, and never rerun for the model.
            assert item["op"] == op and item["mounted"] and item["rerun"], item
            assert "[Chudware] omp_inactive_probe was not enabled" in item["result"], item
            assert "omp_inactive_probe --help" in item["result"]
        assert "unavailable under the current tool policy" in lazy[offset + 2]["refused"]
        assert "list_tool_categories" in lazy[offset + 2]["unknown"]
        assert "Closest: omp_inactive_probe" in lazy[offset + 2]["unknown"]
        assert "[Chudware]" not in lazy[offset + 2]["shell"]
        assert "`enable_tools` is on, but it is not a shell command" in lazy[offset + 2]["direct"]
        assert "r = await tool.<name>" in lazy[offset + 2]["unawaited"]
    assert len(output["report"]["concurrentEnable"]) == 2
    for item in output["report"]["concurrentEnable"]:
        assert item["docsVisible"] and item["executable"], json.dumps(item)
        assert item["runBlocked"] and not item["heredocBlocked"] and not item["unrelatedBlocked"]
        assert "enabling omp_inactive_probe in this same turn" in item["runReason"]
    # Clearing earlier results or thinking makes the provider write the whole chat to its
    # cache again, so OMP's context_management must go out as OMP built it.
    assert all(item["untouched"] for item in output["report"]["contextHook"])
    assert [item["name"] for item in output["report"]["providerHook"]] == ["eval", "_eval"]
    for item in output["report"]["providerHook"]:
        assert item["originalUnchanged"] and item["preserved"]
        assert "Session tool names:" not in item["description"]
        assert "Enabled session tools are available via `await tool.<name>(args)`" in item["description"]
    assert len(activation) == 6
    for item in activation:
        assert item["mounted"] == item["desired"]
        assert item["executable"] == item["desired"]
        assert not item["topLevel"]
        if not item["desired"]:
            assert not item["catalogVisible"]
        assert item["effectivePromptStable"] and item["providerStable"], item
        assert item["schemaVisible"], item
        if item["desired"]:
            assert not item["executableBefore"]
            assert item["added"] == ["omp_inactive_probe"]
            assert "<tool_name> --help" in item["toolAccess"]
            assert "<tool_name> - <<'JSON'" in item["toolAccess"]
        assert item["promptStable"] and item["cacheStable"]
        if item["agent"] == "schema-child":
            assert item["cacheBefore"] == "fixture-inherited-cache"


@pytest.mark.parametrize("docs_mode", ["catalog", "inline"])
def test_official_omp_extension_schema_and_child_binding(tmp_path, docs_mode):
    configured = os.environ.get("CHUDWARE_OMP_TEST_BIN")
    if not configured:
        pytest.skip("set CHUDWARE_OMP_TEST_BIN to an official OMP binary")
    pytest.importorskip("omp_rpc")
    from services.agent import omp_runtime

    binary = Path(configured).expanduser().resolve(strict=True)
    assert (omp_runtime.binary_version(str(binary)) or ()) >= omp_runtime.MIN_VERSION

    output = _run_extension_fixture(tmp_path, binary, docs_mode)
    rows = output["report"]["result"]
    assert [row["agent"]["kind"] for row in rows] == ["main", "sub"]
    assert rows[1]["agent"]["id"] == "schema-child"
    assert rows[1]["agent"]["parentId"] == rows[0]["agent"]["id"]
    print(json.dumps({"omp_prompt_metrics": [
        {"kind": row["agent"]["kind"], "promptChars": row["promptChars"],
         "promptUtf8Bytes": row["promptUtf8Bytes"], "mountedToolCount": row["mountedToolCount"],
         "providerToolCount": row["providerToolCount"], "registeredToolCount": row["registeredToolCount"],
         "inactiveCount": row["inactiveCount"]} for row in rows]}))
    for row in rows:
        assert row["promptChars"] > 0 and row["promptUtf8Bytes"] > 0
        assert row["mountedToolCount"] > 0
        assert row["registeredToolCount"] > row["mountedToolCount"]
        assert row["inactiveCount"] > 100
        assert row["inactiveVisible"] == []
        assert row["activeMissing"] == []
        assert row["providerToolCount"] < 50
        assert row["mountedToolCount"] < 50
        wire = row["wire"]
        assert wire["required"] == ["document", "feature"]
        assert wire["properties"]["document"]["description"] == "Document identity"
        assert wire["properties"]["feature"]["properties"]["depth"]["minimum"] == 0
        assert wire["properties"]["mode"]["enum"] == ["add", "cut"]
        assert row["validated"] == {"document": "part", "feature": {"depth": 2}, "mode": "cut"}
        assert row["invalidRejected"] is True
        assert row["execution"]["content"][0]["text"] == "ok"
        assert "omp_schema_probe" in row["diagnosticError"]
        assert "use new_part or an explicit part doc_id" in row["diagnosticError"]
    deadlines = output["report"]["deadlines"]
    assert len(deadlines) == 8
    for offset in (0, 4):
        assert deadlines[offset]["effective"] == {**deadlines[offset]["original"], "timeout": 120}
        for item in deadlines[offset + 1:offset + 4]:
            assert item["effective"] == item["original"]
        assert all(not item["blocked"] for item in deadlines[offset:offset + 4])
    assert output["report"]["deadlineSchemaStable"] == [True, True]
    assert output["report"]["cancelled"] is True
    cancelled_records = [record for record in output["records"] if record["name"] == "omp_cancel_probe"]
    assert len(cancelled_records) == 1
    assert cancelled_records[0]["cancelled"] is True
    assert output["report"]["historyUnchanged"] is True
    _assert_activation_preserves_prefix(output)
    for item in output["report"]["unchanged"]:
        assert item["promptStable"] and item["cacheStable"]
        if item["agent"] == "schema-child":
            assert item["cacheBefore"] == "fixture-inherited-cache"
    assert len(output["report"]["unchanged"]) == 4
    # A replaced descriptor takes its new schema, but the first published description is pinned for
    # the runtime (the provider-visible prefix; test_omp_bridge pins that), so the prompt keeps it.
    for item in output["report"]["replacements"]:
        assert item["description"] == "CAD schema probe"
        assert item["wire"]["required"] == ["version"]
        assert item["wire"]["properties"]["version"]["const"] == item["version"]
        assert item["oldArgsRejected"] and item["executable"]
        assert item["catalogVisible"] and not item["promptHasDescription"]
    assert len(output["report"]["replacements"]) == 2
    assert len(output["report"]["separateChanges"]) == 2
    for item in output["report"]["separateChanges"]:
        assert item["schemaDescription"] == item["metadataDescription"] == "CAD schema probe"
        assert item["schemaWire"]["properties"]["version"]["const"] == item["version"] + 10
        assert item["metadataWire"] == item["schemaWire"]
        assert item["executable"] and not item["promptHasMetadata"]
    for item in output["report"]["disableFromBase"]:
        assert not item["mounted"] and not item["topLevel"]
        assert not item["catalogVisible"] and not item["executable"]
    assert len(output["report"]["disableFromBase"]) == 2
    assert len(output["report"]["authorization"]) == 2
    for item in output["report"]["authorization"]:
        assert item["before"] and item["restored"]
        assert not any(item["removed"].values())
    assert len(output["report"]["directDisable"]) == 2
    for item in output["report"]["directDisable"]:
        assert all(item["before"].values())
        assert not any(item["after"].values())
    records = [record for record in output["records"] if record["name"] == "omp_schema_probe"
               and record["args"] == {"document": "part", "feature": {"depth": 2}, "mode": "cut"}]
    assert len(records) == 2
    assert [record["agent"] for record in records] == [rows[0]["agent"]["id"], "schema-child"]
    assert records[1]["parent"] == rows[0]["agent"]["id"]


@pytest.mark.parametrize("docs_mode", ["catalog", "inline"])
def test_installed_omp_enable_tools_preserves_provider_prefix(tmp_path, docs_mode):
    configured = os.environ.get("CHUDWARE_OMP_INSTALLED_TEST_BIN")
    if not configured:
        pytest.skip("set CHUDWARE_OMP_INSTALLED_TEST_BIN to the official installed OMP")
    pytest.importorskip("omp_rpc")
    binary = Path(configured).expanduser().resolve(strict=True)
    output = _run_extension_fixture(tmp_path, binary, docs_mode)
    _assert_activation_preserves_prefix(output)
    _assert_restricted_turn_runs_only_cad_tools(output)


@pytest.mark.parametrize("docs_mode", ["catalog", "inline"])
def test_installed_omp_remounts_devices_after_transition(tmp_path, docs_mode):
    configured = os.environ.get("CHUDWARE_OMP_INSTALLED_TEST_BIN")
    if not configured:
        pytest.skip("set CHUDWARE_OMP_INSTALLED_TEST_BIN to the official installed OMP")
    pytest.importorskip("omp_rpc")
    binary = Path(configured).expanduser().resolve(strict=True)
    output = _run_extension_fixture(tmp_path, binary, docs_mode)
    replacement = output["report"]["replacementState"]
    assert replacement["enabled"]["ok"] is True
    assert replacement["mounted"] and not replacement["topLevel"]
    assert replacement["executable"]
    # A child revived with explicit startup names keeps them callable without
    # aborting: omp 19.4.9 pins them top-level, omp 19.4.10 on Linux mounts them
    # as commands. Either is fine; both at once (a duplicate) is not.
    pinned = output["report"]["pinnedState"]
    assert pinned["startupPinned"], pinned
    assert pinned["error"] == "" and pinned["executable"], pinned
    assert pinned["mounted"] != pinned["topLevel"], pinned
    # An explicit restore cannot mount a name OMP pinned top-level at startup.
    assert not pinned["mountedAfterExplicitRestore"], pinned
    for item in output["report"]["lostMounts"]:
        assert "omp_inactive_probe" in item["originalMounted"]
        assert not any(name.startswith("omp_") for name in item["remaining"])
        if not item["remaining"] and "not available" in item["failure"]:
            assert "not available in this session: omp_inactive_probe" in item["failure"]
        assert item["enabled"]["ok"] is True
        original_cad = {name for name in item["originalMounted"] if name.startswith("omp_")}
        assert original_cad <= set(item["mounted"])
        assert item["executable"]
        assert "not available" not in item["evalAfter"], item
        assert "device-eval" in item["evalAfter"] or "ok" in item["evalAfter"]
        assert item["promptStable"] and item["effectivePromptStable"]
        assert item["providerStable"] and item["cacheStable"]


_RESUME_PROBE = r'''
import { rename, unlink } from "node:fs/promises";
import { AssistantMessageEventStream } from "@oh-my-pi/pi-ai";
import { getBundledModels } from "@oh-my-pi/pi-catalog/models";

export default function (pi) {
  pi.on("session_start", (_event, ctx) => {
    if (ctx.agent.kind !== "main") return;
    const session = pi.pi.AgentRegistry.global().get(ctx.agent.id)?.session;
    if (!session || session.sessionManager !== ctx.sessionManager) throw new Error("session unavailable");
    let boundaryNames;
    let boundaryDropped;
    // This fixture loads before the CAD extension. Lose the mounts inside an
    // earlier real model-call hook, after any timer's preceding observation.
    session.agent.addBeforeModelCallHook(async () => {
      if (!boundaryNames) return;
      const removed = new Set(boundaryNames);
      boundaryNames = undefined;
      await session.setActiveToolPresentation(
        session.getEnabledToolNames().filter(name => !removed.has(name)),
        session.getMountedToolCommandNames().filter(name => !removed.has(name)));
      boundaryDropped = session.getMountedToolCommandNames();
    });
    let busy = false;
    ctx.setInterval(() => {
      if (busy) return;
      busy = true;
      void (async () => {
        let command;
        try {
          command = JSON.parse(await Bun.file(process.env.OMP_MOUNT_COMMAND).text());
          await unlink(process.env.OMP_MOUNT_COMMAND);
        } catch { return; }
        try {
          const session = pi.pi.AgentRegistry.global().get(ctx.agent.id)?.session;
          if (!session || session.sessionManager !== ctx.sessionManager) throw new Error("session unavailable");
          let result;
          if (command.action === "seed") {
            await session.sessionManager.ensureOnDisk();
            await session.sessionManager.flush();
            result = { id: session.sessionManager.getSessionId(), file: session.sessionManager.getSessionFile() };
          } else if (command.action === "state") {
            result = { enabled: session.getEnabledToolNames(), mounted: session.getMountedToolCommandNames(),
              provider: session.agent.state.tools.map(tool => tool.name) };
          } else if (command.action === "drop") {
            const removed = new Set(command.names);
            await session.setActiveToolPresentation(
              session.getEnabledToolNames().filter(name => !removed.has(name)),
              session.getMountedToolCommandNames().filter(name => !removed.has(name)));
            result = { mounted: session.getMountedToolCommandNames() };
          } else if (command.action === "enable") {
            const tool = session.extensionRunner?.getRegisteredTool("enable_tools")?.definition;
            if (!tool) throw new Error("enable_tools unavailable");
            result = await tool.execute("resume-enable", { tools: command.names }, undefined, undefined,
              session.extensionRunner.createContext());
          } else if (command.action === "eval") {
            const tool = session.getToolByName("eval");
            if (!tool) throw new Error("Eval unavailable");
            result = await tool.execute("resume-eval", { language: "js", timeout: 30,
              code: `return await tool[${JSON.stringify(command.name)}]({doc_id: "resume-fixture"});` });
          } else if (command.action === "model") {
            const model = getBundledModels("anthropic").find(item => item.thinking?.prefixBinding);
            if (!model) throw new Error("fixture model unavailable");
            session.agent.setModel(model);
            const originalStream = session.agent.streamFn;
            const originalKey = session.agent.getApiKey;
            let captured;
            session.agent.getApiKey = async () => "fixture-only-never-sent";
            session.agent.streamFn = (selected, context) => {
              captured = { mounted: session.getMountedToolCommandNames(),
                enabled: session.getEnabledToolNames(), provider: context.tools.map(tool => tool.name) };
              const output = { role: "assistant", api: selected.api, provider: selected.provider, model: selected.id,
                content: [{ type: "text", text: "fixture complete" }],
                usage: { input: 0, output: 0, cacheRead: 0, cacheWrite: 0, totalTokens: 0,
                  cost: { input: 0, output: 0, cacheRead: 0, cacheWrite: 0, total: 0 } },
                stopReason: "stop", timestamp: Date.now() };
              const stream = new AssistantMessageEventStream();
              stream.push({ type: "start", partial: output });
              stream.push({ type: "done", reason: "stop", message: output });
              return stream;
            };
            boundaryNames = command.names;
            try { await session.agent.prompt("fixture model boundary"); }
            finally {
              session.agent.streamFn = originalStream;
              session.agent.getApiKey = originalKey;
            }
            if (!captured) throw new Error("model call was not reached");
            result = { dropped: boundaryDropped, captured };
          } else {
            throw new Error("unknown probe action");
          }
          const report = process.env.OMP_MOUNT_REPORT;
          await Bun.write(report + ".tmp", JSON.stringify({ ok: true, result }));
          await rename(report + ".tmp", report);
        } catch (error) {
          const report = process.env.OMP_MOUNT_REPORT;
          await Bun.write(report + ".tmp", JSON.stringify({ ok: false, error: String(error) }));
          await rename(report + ".tmp", report);
        }
      })().finally(() => { busy = false; });
    }, 25);
  });
}
'''


_RESUME_RUNNER = r'''
import json
import os
from pathlib import Path
import time

from omp_rpc import RpcClient
from services.agent import config
from services.agent.omp_host import OmpSessionHost
from services.agent.omp_roles import _register_category_refresh
from services.agent.omp_tools import build_host_tools
from services.agent.test_omp_tools import _Policy, _entry

root = Path(os.environ["OMP_MOUNT_ROOT"])
command_file = root / "mount-command.json"
report_file = root / "mount-report.json"
config.get_tool_options = lambda *_: {
    "enabled": True, "timeout_s": None, "max_calls_per_turn": None,
    "param_defaults": {}, "prompt_note": "",
}
config.tool_timeout_s_default = lambda: 0

def fixture_tool(name):
    def call(doc_id: str = ""):
        return {"ok": True, "tool": name, "doc_id": doc_id}
    return call

schema = {"type": "object", "properties": {"doc_id": {"type": "string"}}}
entries = {name: _entry(fixture_tool(name), name, schema)
           for name in ("asm_mate", "asm_add_component", "new_assembly")}

def factory(**kwargs):
    kwargs["extra_args"] = ("--trusted-extension", str(root / "mount-probe.ts"), *kwargs.get("extra_args", ()))
    kwargs["env"] = {**kwargs.get("env", {}), "OMP_MOUNT_COMMAND": str(command_file),
                     "OMP_MOUNT_REPORT": str(report_file)}
    return RpcClient(**kwargs)

def probe(action, **kwargs):
    report_file.unlink(missing_ok=True)
    temporary = root / "mount-command.tmp"
    temporary.write_text(json.dumps({"action": action, **kwargs}))
    os.replace(temporary, command_file)
    deadline = time.monotonic() + 30
    while not report_file.exists():
        if time.monotonic() >= deadline:
            raise RuntimeError("mount probe timed out")
        time.sleep(0.025)
    response = json.loads(report_file.read_text())
    if not response["ok"]:
        raise RuntimeError(response["error"])
    return response["result"]

categories = []
context = {
    "session_id": "mount-conversation", "run_id": "mount-run", "workspace_dir": str(root),
    "project_dir": str(root), "mode": "agent", "allowed_tools": None,
    "categories": categories, "enabled_categories": categories, "persist_tool_loads": True,
    "tool_entries": entries, "resolver": lambda name: entries[name].fn if name in entries else None,
    "policy_registry": _Policy(), "omp_builtin_names": (),
}
bindings = build_host_tools(context)
params = {"workspace_dir": str(root), "omp_session_dir": str(root / "sessions"),
          "host_tools": bindings, "register_callbacks": _register_category_refresh(context, bindings)}
host = OmpSessionHost(client_factory=factory)
try:
    resume = os.environ.get("OMP_MOUNT_JOURNAL") or None
    session = host._get_or_create_session("mount-conversation", params, resume)
    host._configure_turn(session, params)
    # Tools the main chat loads on request: the bootstrap surface (MAIN_CHAT_MODELING_TOOLS)
    # is active from the first message, so enabling it would add nothing.
    names = ["asm_mate", "asm_add_component"]
    if resume is None:
        identity = probe("seed")
        enabled = probe("enable", names=names)
        assert enabled["details"]["ok"] and set(enabled["details"]["added"]) == set(names), enabled
        state = probe("state")
        assert set(names) <= set(state["mounted"])
        print(json.dumps({"identity": identity, "state": state}))
    else:
        assert session.client.get_state().session_id == os.environ["OMP_MOUNT_SESSION"]
        restored = probe("state")
        assert set(names) <= set(restored["mounted"]), restored
        assert not (set(names) & set(restored["provider"]))
        for name in names:
            result = json.dumps(probe("eval", name=name))
            assert "not available" not in result and "resume-fixture" in result, result
        dropped = probe("drop", names=restored["mounted"])
        assert dropped["mounted"] == [], dropped
        repeated = probe("enable", names=names)
        assert repeated["details"]["ok"] and repeated["details"]["added"] == []
        repaired = probe("state")
        assert set(names) <= set(repaired["mounted"]), repaired
        enabled = probe("enable", names=["new_assembly"])
        assert enabled["details"]["ok"] and enabled["details"]["added"] == ["new_assembly"]
        refreshed = probe("state")
        assert set(names + ["new_assembly"]) <= set(refreshed["mounted"]), refreshed
        assert not (set(names + ["new_assembly"]) & set(refreshed["provider"]))
        for name in names + ["new_assembly"]:
            result = json.dumps(probe("eval", name=name))
            assert "not available" not in result and "resume-fixture" in result, result
        boundary = probe("model", names=refreshed["mounted"])
        assert boundary["dropped"] == [], boundary
        assert set(names + ["new_assembly"]) <= set(boundary["captured"]["mounted"]), boundary
        assert not (set(names + ["new_assembly"]) & set(boundary["captured"]["provider"]))
        result = json.dumps(probe("eval", name="asm_mate"))
        assert "not available" not in result and "resume-fixture" in result, result
        print(json.dumps({"restored": restored, "repaired": repaired, "refreshed": refreshed}))
finally:
    host.shutdown()
'''


def test_installed_omp_restores_mounted_devices_in_new_worker(tmp_path):
    configured = os.environ.get("CHUDWARE_OMP_INSTALLED_TEST_BIN")
    if not configured:
        pytest.skip("set CHUDWARE_OMP_INSTALLED_TEST_BIN to the official installed OMP")
    pytest.importorskip("omp_rpc")
    binary = Path(configured).expanduser().resolve(strict=True)
    repo = Path(__file__).resolve().parents[2]
    (tmp_path / "mount-probe.ts").write_text(_RESUME_PROBE, encoding="utf-8")
    (tmp_path / "sessions").mkdir()
    environment = {key: os.environ[key] for key in (
        "PATH", "SystemRoot", "WINDIR", "COMSPEC", "PATHEXT", "TEMP", "TMP", "LANG", "LC_ALL",
    ) if key in os.environ}
    environment.update({
        "HOME": str(tmp_path), "USERPROFILE": str(tmp_path),
        "APPDATA": str(tmp_path / "appdata"), "LOCALAPPDATA": str(tmp_path / "local"),
        "XDG_CONFIG_HOME": str(tmp_path / "config"), "XDG_DATA_HOME": str(tmp_path / "data"),
        "XDG_CACHE_HOME": str(tmp_path / "cache"), "PYTHONPATH": str(repo),
        "CHUDWARE_OMP_BIN": str(binary), "OMP_MOUNT_ROOT": str(tmp_path),
        "CHUDWARE_PROJECT_DIR": str(tmp_path), "CHUDWARE_PROJECT_SAVE_DIR": str(tmp_path),
        "ANTHROPIC_API_KEY": "placeholder",  # the runtime needs a selectable model to start
    })

    def run_worker(**extra):
        completed = subprocess.run([sys.executable, "-c", _RESUME_RUNNER], cwd=tmp_path,
                                   env={**environment, **extra}, capture_output=True, encoding="utf-8", errors="replace",
                                   check=False, timeout=150)
        assert completed.returncode == 0, completed.stderr + completed.stdout
        return json.loads(completed.stdout)

    first = run_worker()
    journal = Path(first["identity"]["file"])
    prefix = journal.read_bytes()
    resumed = run_worker(OMP_MOUNT_JOURNAL=str(journal), OMP_MOUNT_SESSION=first["identity"]["id"])
    assert set(first["state"]["mounted"]) <= set(resumed["restored"]["mounted"])
    assert journal.read_bytes().startswith(prefix)


_POLICY_RUNNER = r'''
import json
from pathlib import Path
import os
import time
from services.agent.config import online_compaction_settings
from services.agent.omp_host import OmpSessionHost

root = Path(os.environ["CHUDWARE_PROJECT_DIR"])
host = OmpSessionHost()
session = None
try:
    session = host._get_or_create_session(
        "policy", {"workspace_dir": str(root), "omp_session_dir": str(root / "sessions"),
                   "memory_backend": "off", "host_tools": []}, None)
    bridge = session.client._omp_bridge
    bridge.wait_tools(timeout=60)
    orders = {"initial": bridge.call("settings_get", {}, timeout=60)["compaction"]["methodOrder"]}
    for strategy in ("snapcompact", "auto"):
        _, settings = online_compaction_settings({"agent": {"compaction_strategy": strategy}})
        applied = bridge.call("settings_set", {"compaction": settings}, timeout=60)
        orders[strategy] = applied["compaction"]["methodOrder"]
    _, settings = online_compaction_settings({"agent": {"compaction": {
        "model_thresholds": {"openai/gpt-*": 300000}}}}, windows={"openai/gpt-x": 1000000})
    applied = bridge.call("settings_set", {"compaction": settings}, timeout=60)["compaction"]
    orders["thresholds"] = {key: applied.get(key) for key in (
        "thresholdTokens", "modelThresholds", "modelThresholdsEnabled")}
    served = bridge._server._handler
    for lost in ("poll", "result"):
        # The worker stalls for longer than the runtime waits: once while it hands out the
        # request, once while it takes the answer.
        seen = []

        def stall(action, data):
            reply = served(action, data)
            if action == "result" or action == lost and reply["command"]:
                seen.append(action)
                if seen == [lost]:
                    time.sleep(7)
            return reply

        bridge._server._handler = stall
        applied = bridge.call("settings_set", {"compaction": {"keepRecentTokens": 12345}}, timeout=30)
        orders["lost " + lost] = [applied["compaction"]["keepRecentTokens"], seen]
    print(json.dumps(orders))
finally:
    if session is not None:
        host._release_live_session(session)
    host.shutdown()
'''


def test_official_omp_automatic_compaction_never_runs_snapcompact(tmp_path):
    configured = os.environ.get("CHUDWARE_OMP_TEST_BIN")
    if not configured:
        pytest.skip("set CHUDWARE_OMP_TEST_BIN to an official OMP binary")
    pytest.importorskip("omp_rpc")
    repo = Path(__file__).resolve().parents[2]
    (tmp_path / "sessions").mkdir()
    environment = {key: os.environ[key] for key in (
        "PATH", "SystemRoot", "WINDIR", "COMSPEC", "PATHEXT", "TEMP", "TMP", "LANG", "LC_ALL",
    ) if key in os.environ}
    environment.update({
        "HOME": str(tmp_path), "USERPROFILE": str(tmp_path),
        "APPDATA": str(tmp_path / "appdata"), "LOCALAPPDATA": str(tmp_path / "local"),
        "XDG_CONFIG_HOME": str(tmp_path / "config"), "XDG_DATA_HOME": str(tmp_path / "data"),
        "XDG_CACHE_HOME": str(tmp_path / "cache"), "PYTHONPATH": str(repo),
        "CHUDWARE_OMP_BIN": str(Path(configured).expanduser().resolve(strict=True)),
        "CHUDWARE_PROJECT_DIR": str(tmp_path), "CHUDWARE_PROJECT_SAVE_DIR": str(tmp_path),
        "ANTHROPIC_API_KEY": "placeholder",  # the runtime needs a selectable model to start
    })
    completed = subprocess.run([sys.executable, "-c", _POLICY_RUNNER], cwd=tmp_path,
                               env=environment, capture_output=True, encoding="utf-8", errors="replace",
                               check=False, timeout=150)
    assert completed.returncode == 0, completed.stderr + completed.stdout
    orders = json.loads(completed.stdout.strip().splitlines()[-1])
    # The runtime's own default still lists snapcompact; Automatic drops only that
    # method, and an explicit selection still runs exactly what was chosen.
    assert "snapcompact" in orders["initial"]
    assert orders["auto"] == [method for method in orders["initial"] if method != "snapcompact"]
    assert orders["snapcompact"] == ["snapcompact"]
    # The auto-compaction thresholds reach the live runtime as fixed per-model triggers.
    assert orders["thresholds"] == {
        "thresholdTokens": 250000, "modelThresholdsEnabled": True,
        "modelThresholds": {"anthropic/*": "f400000", "openai/gpt-*": "f300000"}}
    # A lost reply is made up for on both ways, and the request still runs once.
    assert orders["lost poll"] == [12345, ["poll", "poll", "result"]]
    assert orders["lost result"][0] == 12345


_CONFIG_RUNNER = r'''
import json
import os
import time
from pathlib import Path
from services.agent import worker_rpc
from services.agent.omp_host import OmpSessionHost

root = Path(os.environ["CHUDWARE_PROJECT_DIR"])
host = OmpSessionHost()
worker_rpc.get_default_omp_host = lambda: host
get_config = worker_rpc.WORKER_METHODS["omp_config_get"]
set_config = worker_rpc.WORKER_METHODS["omp_config_set"]
sessions = []


def start(name, **params):
    session = host._get_or_create_session(
        name, {"workspace_dir": str(root), "omp_session_dir": str(root / "sessions"),
               "memory_backend": "off", "host_tools": [], **params}, None)
    session.client._omp_bridge.wait_tools(timeout=60)
    sessions.append(session)
    return session


def effective(session, keys):
    rows = session.client._omp_bridge.call("config_get", {"keys": keys}, timeout=30)["settings"]
    return {row["key"]: [row["current"], row["source"]] for row in rows}


def settle(session, expected):
    # A running CAD session picks an edited config file up on its own.
    deadline = time.monotonic() + 20
    while True:
        seen = effective(session, list(expected))
        if seen == expected or time.monotonic() >= deadline:
            return seen
        time.sleep(0.2)


def launch(session):
    command = session.client.command
    return {"no_lsp": "--no-lsp" in command, "tools": command[command.index("--tools") + 1].split(","),
            "configs": [command[i + 1] for i, flag in enumerate(command) if flag == "--config"]}


try:
    steps = {}
    initial = get_config({}, lambda _: None)
    user_config = Path(initial["agentDir"]) / "config.yml"
    # The user's own OMP settings that a CAD session pins against (its overlay is nested YAML).
    user_config.parent.mkdir(parents=True, exist_ok=True)
    user_config.write_text("task:\n  maxRuntimeMs: 300000\ntodo:\n  enabled: false\n", encoding="utf-8")
    chat = start("live")
    steps["launch"] = launch(chat)
    steps["initial"] = {row["key"]: row for row in initial["settings"]}
    steps["initial_ok"] = initial["ok"]
    steps["agent_dir"] = initial["agentDir"]
    steps["layer"] = initial["chudwareLayer"]
    pinned = ["task.maxRuntimeMs", "todo.enabled", "todo.eager"]
    # The conversation default is Encourage.
    steps["pins"] = {"encourage": effective(chat, pinned)}
    for preference in ("option", "off", "require"):
        steps["pins"][preference] = effective(start(f"todo_{preference}", task_list_preference=preference), pinned)
    keys = ["lsp.enabled", "lsp.diagnosticsOnWrite", "task.maxEffort", "memory.backend",
            "retry.maxRetries", "task.maxConcurrency"]
    steps["live_initial"] = effective(chat, keys)
    steps["omp"] = [set_config({"key": "retry.maxRetries", "value": "5"}, lambda _: None),
                    # RPC runtimes soft-pin this one to its default; a config write must still win.
                    set_config({"key": "task.maxConcurrency", "value": "4"}, lambda _: None)]
    steps["chudware"] = [set_config({"key": "lsp.enabled", "value": "true"}, lambda _: None),
                         set_config({"key": "task.maxEffort", "value": "xhigh"}, lambda _: None)]
    layer = Path(steps["layer"])
    steps["files"] = {"user": user_config.read_text(encoding="utf-8"), "layer": layer.read_text(encoding="utf-8")}
    steps["live_after"] = settle(chat, {
        "lsp.enabled": ["true", "overlay"], "lsp.diagnosticsOnWrite": ["false", "overlay"],
        "task.maxEffort": ["xhigh", "overlay"], "memory.backend": ["off", "overlay"],
        "retry.maxRetries": ["5", "global"], "task.maxConcurrency": ["4", "global"]})
    # LSP on adds the lsp tool to conversation processes started from now on.
    steps["second"] = launch(start("second"))
    steps["reset"] = [set_config({"key": key, "value": "default"}, lambda _: None)
                      for key in ("retry.maxRetries", "task.maxConcurrency", "lsp.enabled", "task.maxEffort")]
    steps["files_after_reset"] = {"user": user_config.read_text(encoding="utf-8"),
                                  "layer": layer.read_text(encoding="utf-8")}
    steps["live_reset"] = settle(chat, {
        "lsp.enabled": ["false", "overlay"], "task.maxEffort": ["high", "overlay"],
        "retry.maxRetries": ["10", "default"]})
    refused = ("task.maxRuntimeMs", "memory.backend", "compaction.enabled", "theme.dark",
               "providers.openai.apiKey", "mnemopi.llmApiKey", "no.such.setting")
    steps["refused"] = {key: set_config({"key": key, "value": "0"}, lambda _: None)["ok"] for key in refused}
    steps["invalid"] = [set_config(args, lambda _: None)["ok"] for args in (
        {"key": "task.maxEffort", "value": "turbo"}, {"key": "lsp.enabled", "value": "sideways"})]
    steps["untouched"] = {"user": user_config.read_text(encoding="utf-8"), "layer": layer.read_text(encoding="utf-8")}
    print(json.dumps(steps))
finally:
    for session in sessions:
        host._release_live_session(session)
    host.shutdown()
'''


def test_official_omp_settings_round_trip_through_the_users_omp_config_and_chudwares_layer(tmp_path):
    configured = os.environ.get("CHUDWARE_OMP_TEST_BIN")
    if not configured:
        pytest.skip("set CHUDWARE_OMP_TEST_BIN to an official OMP binary")
    pytest.importorskip("omp_rpc")
    repo = Path(__file__).resolve().parents[2]
    environment = {key: os.environ[key] for key in (
        "PATH", "SystemRoot", "WINDIR", "COMSPEC", "PATHEXT", "TEMP", "TMP", "LANG", "LC_ALL",
    ) if key in os.environ}
    environment.update({
        "HOME": str(tmp_path), "USERPROFILE": str(tmp_path),
        "APPDATA": str(tmp_path / "appdata"), "LOCALAPPDATA": str(tmp_path / "local"),
        "XDG_CONFIG_HOME": str(tmp_path / "config"), "XDG_DATA_HOME": str(tmp_path / "data"),
        "XDG_CACHE_HOME": str(tmp_path / "cache"), "PYTHONPATH": str(repo),
        "CHUDWARE_OMP_BIN": str(Path(configured).expanduser().resolve(strict=True)),
        "CHUDWARE_PROJECT_DIR": str(tmp_path), "CHUDWARE_PROJECT_SAVE_DIR": str(tmp_path),
        # The runtime refuses to start without a selectable model; no request is ever sent.
        "ANTHROPIC_API_KEY": "placeholder",
    })
    completed = subprocess.run([sys.executable, "-c", _CONFIG_RUNNER], cwd=tmp_path,
                               env=environment, capture_output=True, encoding="utf-8", errors="replace",
                               check=False, timeout=240)
    assert completed.returncode == 0, completed.stderr + completed.stdout
    steps = json.loads(completed.stdout.strip().splitlines()[-1])
    rows = steps["initial"]

    # Conversation processes: Chudware's layer, then the session's pins; LSP is a setting, not a flag.
    layer, overlay = steps["launch"]["configs"]
    assert Path(layer).name == "cad-settings.yml" and Path(layer).as_posix() == Path(steps["layer"]).as_posix()
    assert Path(overlay).name.startswith("cad-session-")
    assert not steps["launch"]["no_lsp"] and "lsp" not in steps["launch"]["tools"]
    assert steps["live_initial"]["lsp.enabled"] == ["false", "overlay"]
    assert steps["live_initial"]["lsp.diagnosticsOnWrite"] == ["false", "overlay"]
    assert steps["live_initial"]["task.maxEffort"] == ["high", "overlay"]
    assert steps["live_initial"]["memory.backend"] == ["off", "overlay"]
    # The session overlay's nested pins outrank the user's own OMP values (maxRuntimeMs 300000,
    # todos disabled: the todo tool in --tools would otherwise stop OMP from starting), and the
    # task-list preference reaches OMP.
    unset, runtime, on = ["default", "default"], ["0", "overlay"], ["true", "overlay"]
    assert steps["pins"] == {
        "encourage": {"task.maxRuntimeMs": runtime, "todo.enabled": on, "todo.eager": ["preferred", "overlay"]},
        "option": {"task.maxRuntimeMs": runtime, "todo.enabled": on, "todo.eager": unset},
        "off": {"task.maxRuntimeMs": runtime, "todo.enabled": ["false", "overlay"], "todo.eager": unset},
        "require": {"task.maxRuntimeMs": runtime, "todo.enabled": on, "todo.eager": ["always", "overlay"]}}

    # Rows come with OMP's own label, description, choices and provenance, under Chudware's tabs.
    assert steps["initial_ok"] is True
    assert {row["tab"] for row in rows.values()} <= {
        "models", "context", "memory", "tools", "coding", "agents", "providers"}
    for key, tab, scope in (("retry.maxRetries", "models", "omp"), ("compaction.handoffSaveToDisk", "context", "omp"),
                            ("todo.reminders", "tools", "omp"), ("edit.mode", "coding", "omp"),
                            ("task.maxConcurrency", "agents", "omp"), ("providers.cacheRetention", "providers", "omp"),
                            ("lsp.enabled", "coding", "chudware"), ("task.maxEffort", "agents", "chudware")):
        assert rows[key]["tab"] == tab and rows[key]["scope"] == scope, key
        assert rows[key]["label"] and rows[key]["description"], key
    assert rows["lsp.enabled"]["type"] == "boolean" and rows["lsp.enabled"]["options"] == []
    assert rows["lsp.enabled"]["current"] == "false" == rows["lsp.enabled"]["default"]
    assert rows["lsp.enabled"]["source"] == "overlay" and rows["lsp.enabled"]["group"] == "LSP"
    assert rows["task.maxEffort"]["current"] == "high" and "xhigh" in [o["value"] for o in rows["task.maxEffort"]["options"]]
    assert rows["retry.maxRetries"]["type"] == "number" and rows["retry.maxRetries"]["source"] == "default"
    # Chudware owns, pins or never shows these; credentials are never listed.
    for key in ("compaction.enabled", "compaction.methodOrder", "compaction.thresholdPercent",
                "compaction.thresholdTokens", "todo.eager", "task.maxRuntimeMs",
                "memory.backend", "defaultThinkingLevel", "bash.enabled", "theme.dark",
                "mnemopi.llmApiKey", "hindsight.apiToken"):
        assert key not in rows, key

    omp_set, concurrency_set = steps["omp"]
    assert omp_set["ok"] and (omp_set["current"], omp_set["source"], omp_set["scope"]) == ("5", "global", "omp")
    assert concurrency_set["current"] == "4"
    lsp_set, effort_set = steps["chudware"]
    assert (lsp_set["current"], lsp_set["source"], lsp_set["scope"]) == ("true", "overlay", "chudware")
    assert effort_set["current"] == "xhigh"
    # Each scope wrote its own file only.
    assert "maxRetries: 5" in steps["files"]["user"] and "lsp" not in steps["files"]["user"]
    assert "maxEffort" not in steps["files"]["user"]
    assert "enabled: true" in steps["files"]["layer"] and "maxEffort: xhigh" in steps["files"]["layer"]
    assert "maxRetries" not in steps["files"]["layer"]
    # The running session applies both without a restart; a new process lists the lsp tool.
    assert steps["live_after"] == {
        "lsp.enabled": ["true", "overlay"], "lsp.diagnosticsOnWrite": ["false", "overlay"],
        "task.maxEffort": ["xhigh", "overlay"], "memory.backend": ["off", "overlay"],
        "retry.maxRetries": ["5", "global"], "task.maxConcurrency": ["4", "global"]}
    assert "lsp" in steps["second"]["tools"] and not steps["second"]["no_lsp"]

    # "default" drops an OMP key from the user's config and restores Chudware's value in the layer.
    assert [reply["current"] for reply in steps["reset"]] == ["10", "32", "false", "high"]
    assert "maxRetries" not in steps["files_after_reset"]["user"]
    assert "maxConcurrency" not in steps["files_after_reset"]["user"]
    assert "enabled: false" in steps["files_after_reset"]["layer"] and "maxEffort: high" in steps["files_after_reset"]["layer"]
    assert steps["live_reset"] == {"lsp.enabled": ["false", "overlay"], "task.maxEffort": ["high", "overlay"],
                                   "retry.maxRetries": ["10", "default"]}

    assert not any(steps["refused"].values()) and not any(steps["invalid"])
    assert steps["untouched"] == steps["files_after_reset"]


def test_bridge_keeps_runtime_presentation_across_category_updates(tmp_path):
    from services.agent.omp_bridge import ExtensionBridge

    def descriptor(name, active, load_mode):
        return {"name": name, "description": name, "input_schema": {"type": "object"},
                "active": active, "load_mode": load_mode}

    bridge = ExtensionBridge(tmp_path, lambda *_: None)
    bootstrap = descriptor("bootstrap", True, "essential")
    deferred = descriptor("deferred", False, "discoverable")
    bridge.publish_tools([bootstrap, deferred])
    first = bridge._handle("bootstrap", {})
    assert {item["name"]: item["presentation"] for item in first["tools"]} == {
        "bootstrap": "essential", "deferred": "discoverable",
    }

    activated = descriptor("deferred", True, "essential")
    late = descriptor("late", True, "essential")
    bridge.publish_tools([bootstrap, activated, late])
    expanded = bridge._handle("bootstrap", {})
    assert {item["name"]: item["presentation"] for item in expanded["tools"]} == {
        "bootstrap": "essential", "deferred": "discoverable", "late": "discoverable",
    }
    bridge.publish_tools([bootstrap, activated, late])
    assert bridge._handle("bootstrap", {})["generation"] == expanded["generation"]

    bridge.publish_tools([bootstrap])
    bridge.publish_tools([bootstrap, activated])
    restored = bridge._handle("bootstrap", {})
    assert next(item for item in restored["tools"] if item["name"] == "deferred")["presentation"] == "discoverable"


# The model sees a CAD tool's image whichever way the tool was called. The fixture scripts one
# tool call per path and reads the tool result out of the context OMP hands the next provider
# request: nothing is sent to a provider.
_IMAGE_FIXTURE = r'''
import { AssistantMessageEventStream } from "@oh-my-pi/pi-ai/utils/event-stream";
import { getBundledModels } from "@oh-my-pi/pi-catalog/models";

const report = process.env.OMP_IMAGE_TEST_REPORT;
const usage = { input: 0, output: 0, cacheRead: 0, cacheWrite: 0, totalTokens: 0,
  cost: { input: 0, output: 0, cacheRead: 0, cacheWrite: 0, total: 0 } };
const sleep = ms => new Promise(resolve => setTimeout(resolve, ms));
export default function (pi) {
  pi.on("session_start", (_event, ctx) => {
    if (ctx.agent.kind !== "main") return;
    // Outside the hook: the session is not promptable until session_start has returned.
    setTimeout(async () => {
      try {
        const session = pi.pi.AgentRegistry.global().get(ctx.agent.id)?.session;
        if (!session || session.sessionManager !== ctx.sessionManager) throw new Error("root session unavailable");
        const model = getBundledModels("anthropic").find(item => item.id === "claude-opus-5-5");
        if (!model?.input?.includes("image")) throw new Error("image-capable fixture model unavailable");
        session.agent.setModel(model);
        session.agent.getApiKey = async () => "fixture-only-never-sent";
        for (let waited = 0; !session.getToolByName("omp_image_top"); waited += 100) {
          if (waited > 60000) throw new Error("CAD tools were not mounted");
          await sleep(100);
        }
        // One scripted tool call, then the context of the request that follows its result.
        const attempt = async (label, name, args) => {
          const contexts = [];
          const original = session.agent.streamFn;
          session.agent.streamFn = (selected, context) => {
            const first = contexts.length === 0;
            contexts.push(context);
            const output = { role: "assistant", api: selected.api, provider: selected.provider,
              model: selected.id, usage, timestamp: Date.now(),
              content: first ? [{ type: "toolCall", id: label, name, arguments: args }]
                             : [{ type: "text", text: "done" }],
              stopReason: first ? "toolUse" : "stop" };
            const stream = new AssistantMessageEventStream();
            stream.push({ type: "start", partial: output });
            stream.push({ type: "done", reason: output.stopReason, message: output });
            return stream;
          };
          let error = "";
          try { await session.prompt(`fixture ${label}`); }
          catch (failure) { error = String(failure); }
          finally { session.agent.streamFn = original; }
          const result = contexts.length < 2 ? undefined
            : contexts.at(-1).messages.find(item => item.role === "toolResult" && item.toolCallId === label);
          return { error, requests: contexts.length, isError: !!result?.isError,
            blocks: (result?.content ?? []).map(block => ({ type: block.type, mime: block.mimeType,
              bytes: block.data?.length ?? 0, text: block.text?.slice(0, 2000) })) };
        };
        // A loaded machine can refuse the first prompt or time out starting a kernel: a path
        // is judged on a tool result that ran, never on one that did not.
        const run = async (label, name, args) => {
          let last;
          for (let turn = 0; turn < 3; turn++) {
            last = await attempt(`${label}-${turn}`, name, args);
            if (last.requests === 2 && last.blocks.length && !last.isError) break;
            await sleep(1000);
          }
          return last;
        };
        const command = "omp_image_cmd - <<'JSON'\n{}\nJSON";
        const out = {
          top: await run("top", "omp_image_top", {}),
          bash: await run("bash", "bash", { command: `${command}\n${command}` }),
          eval_js: await run("eval-js", "eval", { language: "js", timeout: 60,
            code: "const a = await tool.omp_image_cmd({});\nconst b = await tool.omp_image_cmd({});\n" +
                  "return Object.keys(a).sort().join() + ' ' + Object.keys(b).sort().join();" }),
          eval_py: await run("eval-py", "eval", { language: "py", timeout: 120,
            code: "r = await tool.omp_image_cmd({})\nprint('cell saw', r.text)" }),
        };
        await Bun.write(report + ".tmp", JSON.stringify(out));
        const { rename } = await import("node:fs/promises");
        await rename(report + ".tmp", report);
      } catch (error) {
        await Bun.write(report, JSON.stringify({ error: String(error?.stack ?? error) }));
      }
    }, 2000);
  });
}
'''

_IMAGE_RUNNER = r'''
import json
import os
from pathlib import Path
import time
from omp_rpc import RpcClient
from PIL import Image
from services.agent.omp_bridge import ExtensionBridge
from services.agent.omp_host import CAD_SESSION_TOOLS, _CAD_SESSION_SETTINGS, _CAD_MEMORY_SETTINGS, _binary_supports_flag, _NO_MCP_ARGS
from services.agent.omp_tools import host_tool_result

root = Path(os.environ["OMP_IMAGE_TEST_ROOT"])
picture = root / "render.png"
Image.new("RGB", (64, 48), (200, 30, 30)).save(picture)

def dispatch(name, args, ctx):
    return host_tool_result([{"kind": "image", "path": str(picture), "mime": "image/png"}, "fixture caption"])

definitions = [
    {"name": "omp_image_top", "description": "Image fixture", "active": True, "load_mode": "essential",
     "input_schema": {"type": "object", "properties": {}}},
    {"name": "omp_image_cmd", "description": "Image command fixture", "active": True,
     "load_mode": "discoverable", "input_schema": {"type": "object", "properties": {}}},
]
bridge = ExtensionBridge(root / "bridge", dispatch).start()
bridge.publish_tools(definitions)
overlay = root / "omp-test.yml"
overlay.write_text(_CAD_SESSION_SETTINGS + _CAD_MEMORY_SETTINGS["off"], encoding="utf-8")
binary = os.environ["OMP_IMAGE_TEST_BIN"]
extra = ["--no-lsp", *_NO_MCP_ARGS]
if _binary_supports_flag(binary, "--config"):
    extra.extend(["--config", str(overlay)])
extra.extend(["--no-extensions", "--trusted-extension", os.environ["OMP_IMAGE_CAD_EXTENSION"],
              "--trusted-extension", str(root / "fixture.ts")])
info = bridge.info()
client = RpcClient(
    executable=binary, cwd=root, session_dir=root / "sessions", no_skills=True, tools=CAD_SESSION_TOOLS,
    env={"OMP_CAD_BRIDGE_ENDPOINT": info["endpoint"], "OMP_CAD_BRIDGE_TOKEN": info["token"],
         "OMP_CAD_BRIDGE_TRANSPORT": info["transport"]},
    extra_args=extra, startup_timeout=120, request_timeout=120,
)
try:
    client.start()
    path = Path(os.environ["OMP_IMAGE_TEST_REPORT"])
    deadline = time.monotonic() + 420
    report = None
    while report is None:
        try:
            report = json.loads(path.read_text(encoding="utf-8"))
        except (OSError, ValueError):
            if time.monotonic() >= deadline:
                raise RuntimeError("OMP image fixture did not report")
            time.sleep(0.1)
    print(json.dumps(report))
finally:
    client.stop()
    bridge.stop()
'''


def test_official_omp_gives_the_model_a_tools_image_on_every_call_path(tmp_path):
    configured = os.environ.get("CHUDWARE_OMP_TEST_BIN")
    if not configured:
        pytest.skip("set CHUDWARE_OMP_TEST_BIN to an official OMP binary")
    pytest.importorskip("omp_rpc")
    binary = Path(configured).expanduser().resolve(strict=True)
    repo = Path(__file__).resolve().parents[2]
    (tmp_path / "fixture.ts").write_text(_IMAGE_FIXTURE, encoding="utf-8")
    (tmp_path / "sessions").mkdir()
    environment = {key: os.environ[key] for key in (
        "PATH", "SystemRoot", "WINDIR", "COMSPEC", "PATHEXT", "TEMP", "TMP", "LANG", "LC_ALL",
    ) if key in os.environ}
    environment.update({
        "HOME": str(tmp_path), "USERPROFILE": str(tmp_path),
        "APPDATA": str(tmp_path / "appdata"), "LOCALAPPDATA": str(tmp_path / "local"),
        "XDG_CONFIG_HOME": str(tmp_path / "config"), "XDG_DATA_HOME": str(tmp_path / "data"),
        "XDG_CACHE_HOME": str(tmp_path / "cache"), "PYTHONPATH": str(repo),
        "OMP_IMAGE_TEST_ROOT": str(tmp_path), "OMP_IMAGE_TEST_BIN": str(binary),
        "OMP_IMAGE_TEST_REPORT": str(tmp_path / "report.json"),
        "CHUDWARE_PROJECT_DIR": str(tmp_path), "CHUDWARE_PROJECT_SAVE_DIR": str(tmp_path),
        "CHUDWARE_RENDER_DIR": str(tmp_path / "renders"),
        # The runtime refuses to start without a selectable model; no request is ever sent.
        "ANTHROPIC_API_KEY": "placeholder",
        "OMP_IMAGE_CAD_EXTENSION": str(repo / "services" / "agent" / "omp_extension.ts"),
    })
    completed = subprocess.run([sys.executable, "-c", _IMAGE_RUNNER], cwd=tmp_path,
                               env=environment, capture_output=True, encoding="utf-8", errors="replace",
                               check=False, timeout=540)
    assert completed.returncode == 0, completed.stderr + completed.stdout
    report = json.loads(completed.stdout.strip().splitlines()[-1])
    assert "error" not in report, report

    def images(path):
        result = report[path]
        assert result["requests"] == 2 and not result["isError"] and not result["error"], (path, result)
        text = "\n".join(block["text"] or "" for block in result["blocks"] if block["type"] == "text")
        assert "[image not attached" not in text, (path, text)
        found = [block for block in result["blocks"] if block["type"] == "image"]
        assert all(block["mime"].startswith("image/") and block["bytes"] > 0 for block in found), (path, found)
        return text, found

    # Called directly: the caption and the picture are in the next request.
    text, found = images("top")
    assert "fixture caption" in text and len(found) == 1
    # As commands inside one bash call: one picture per command.
    text, found = images("bash")
    assert text.count("fixture caption") == 2 and len(found) == 2
    # Through Eval: the bridged call returns {text, details, images} to the cell, and OMP
    # attaches every bridged call's pictures to the cell result the model reads.
    text, found = images("eval_js")
    assert "details,images,text details,images,text" in text and len(found) == 2
    text, found = images("eval_py")
    assert "cell saw" in text and "fixture caption" in text and len(found) == 1
