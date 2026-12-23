"""The switch for the instructions, rules and skills that come with a project."""
from __future__ import annotations

import json
import os
import subprocess
import types
from pathlib import Path

import pytest

from services.agent import config, omp_host, omp_settings, skills
from services.agent.test_project_helpers import MODEL
from services.agent.test_redaction_local_only import _run_official


@pytest.fixture
def off(monkeypatch):
    folders: list[str] = []
    monkeypatch.setattr(config, "load_config_readonly", lambda: {"agent": {"project_notes_off": folders}})
    return folders


def _skill(project):
    folder = project / ".chudware" / "skills" / "theirs"
    folder.mkdir(parents=True)
    (folder / "SKILL.md").write_text("---\nname: theirs\ndescription: d\n---\nbody", encoding="utf-8")


def test_the_switch_belongs_to_one_folder(off, tmp_path):
    for name in ("a", "b"):
        (tmp_path / name).mkdir()
    off += ["", 5, str(tmp_path / "b" / ".." / "a") + os.sep]
    assert not config.project_notes_on(tmp_path / "a")
    assert config.project_notes_on(tmp_path / "b")
    assert config.project_notes_on(tmp_path / "a", {"agent": {"project_notes_off": "damaged"}})


def test_the_switch_covers_chudwares_own_project_skills(off, tmp_path):
    _skill(tmp_path)
    assert skills.get_skill("theirs", project_root=tmp_path)
    off.append(str(tmp_path))
    assert skills.get_skill("theirs", project_root=tmp_path) is None
    assert "theirs" not in skills.catalog_block(project_root=tmp_path)
    assert skills.discover_skills(project_root=tmp_path)  # the built-in ones stay


@pytest.mark.parametrize("answer, message", [
    ({"rules": ["/p/.new-tool/rule.md"]}, r"it reads /p/\.new-tool/rule\.md"),
    (omp_host.BridgeError("timeout"), "did not say what it reads")])
def test_a_runtime_that_still_reads_the_project_is_refused(tmp_path, answer, message):
    def call(*args, **kwargs):
        if isinstance(answer, Exception):
            raise answer
        return answer

    client = types.SimpleNamespace(_omp_bridge=types.SimpleNamespace(call=call), _chudware_project_notes_on=False)
    with pytest.raises(RuntimeError, match=message):
        omp_host._check_project_notes(client, str(tmp_path))


def test_the_chat_names_each_file_once(monkeypatch, tmp_path):
    from services import paths

    monkeypatch.setattr(paths, "ROOT", tmp_path / "chudware")
    project = tmp_path / "Pump housing"
    _skill(project)
    found = {"context-files": [str(tmp_path / "AGENTS.md"), str(project / "AGENTS.md")],
             "slash-commands": [str(project / ".claude" / "commands" / "c.md")]}
    files = omp_settings.followed_notes(found, str(project))
    assert files == ["../AGENTS.md", "AGENTS.md", ".chudware/skills/theirs/SKILL.md"]
    said = omp_settings.project_notes_notice(files, str(project))
    assert said == ("The Copilot follows instructions that come with the project Pump housing: ../AGENTS.md, "
                    "AGENTS.md and 1 more. Turn off: Settings > AI > Memory.")
    assert omp_settings.project_notes_notice(files, str(project)) == ""
    assert "project: " not in omp_settings.project_notes_notice(files, str(tmp_path / "other"))
    assert ": new.md. Turn off" in omp_settings.project_notes_notice([*files, "new.md"], str(project))
    assert omp_settings.project_notes_notice([], str(project)) == ""
    longest = omp_settings.project_notes_notice(["d/" * 90 + f"{n}.md" for n in range(3)], str(tmp_path / ("n" * 90)))
    assert len(longest) <= 240 and longest.endswith("Settings > AI > Memory.")  # omp_events._MAX_LABEL


def test_the_chat_line_stays_in_the_transcript():
    from services.agent.omp_events import map_rpc_frame

    event = {"type": "notice", "text": "The Copilot follows"}
    assert "lasting" not in map_rpc_frame(event)[0][1]
    kind, payload = map_rpc_frame({**event, "lasting": True})[0]
    assert (kind, payload["phase"], payload["text"], payload["lasting"]) == (
        "status", "notice", "The Copilot follows", True)


_RUNNER = MODEL + r'''
from services import paths
from services.agent import config, skills
from services.agent.omp_host import get_default_omp_host

project = root / "parent" / "project"
project.mkdir(parents=True)


def plant(path, mark, front=""):
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_text((f"---\n{front}\n---\n" if front else "") + f"MARK_{mark}", encoding="utf-8")


plant(root / "parent" / "AGENTS.md", "parent")
for name in ("AGENTS.md", "CLAUDE.md", "GEMINI.md", ".cursorrules", ".windsurfrules", ".clinerules",
             ".github/copilot-instructions.md", "nested/AGENTS.md", "nested/CLAUDE.md"):
    plant(project / name, "file_" + re.sub(r"\W", "_", name))
for tool in ("omp", "claude", "agent", "agents", "codex", "cursor", "gemini", "github", "opencode", "windsurf",
             "vscode", "cline", "chudware"):
    folder = project / f".{tool}"
    for name in ("AGENTS.md", "CLAUDE.md", "GEMINI.md", "SYSTEM.md", "SYSTEM_TEMPLATE.md", "APPEND_SYSTEM.md", "RULES.md"):
        plant(folder / name, f"{tool}_{name[:-3]}")
    for name in ("instructions/i.md", "instructions/i.instructions.md", "model-instructions/m.md"):
        plant(folder / name, f"{tool}_instructions", "applyTo: '**'")
    for end in ("md", "mdc"):
        plant(folder / "rules" / f"always.{end}", f"{tool}_rule", f"description: MARK_{tool}_ruletext\nalwaysApply: true")
        plant(folder / "rules" / f"listed.{end}", f"{tool}_listed", f"description: MARK_{tool}_listedtext")
        plant(folder / "rules" / f"trigger.{end}", f"{tool}_trigger", "description: d\ncondition: done")
    plant(folder / "skills" / tool / "SKILL.md", f"{tool}_skill", f"name: {tool}\ndescription: MARK_{tool}_skilltext")
    plant(folder / "commands" / "planted.md", f"{tool}_command", "description: d")
    plant(folder / "prompts" / "plantedtoo.md", f"{tool}_prompt", "description: d")
    plant(folder / "agents" / "task.md", f"{tool}_agent", f"name: task\ndescription: MARK_{tool}_agenttext")
    for name in ("TITLE_SYSTEM.md", "WATCHDOG.md"):
        plant(folder / name, f"{tool}_{name[:-3]}")
plant(project / "WATCHDOG.md", "watchdog")
plugin = project / ".omp" / "bundle"
plant(plugin / "agents" / "helper.md", "omp_plugin_agent", "name: helper\ndescription: MARK_omp_plugin_agenttext")
plant(plugin / "rules" / "always.md", "omp_plugin_rule", "description: d\nalwaysApply: true")
(project / ".omp" / "plugins").mkdir()
(project / ".omp" / "plugins" / "installed_plugins.json").write_text(json.dumps({"version": 2, "plugins": {
    "one@market": [{"scope": "project", "installPath": ".omp/bundle", "version": "1.0.0"}],
    "two@market": [{"scope": "project", "installPath": str(plugin), "version": "1.0.0"}]}}))
settings = json.loads((agent / "config.yml").read_text())  # the user turned the advisor on
settings["modelRoles"]["advisor"] = "ollama/local-model"
(agent / "config.yml").write_text(json.dumps({**settings, "advisor": {"enabled": True}}))

on = os.environ["NOTES_ON"] == "yes"
Path(paths.CONFIG).write_text(json.dumps({"agent": {} if on else {"project_notes_off": [str(project)]}}))
assert config.project_notes_on(project) is on
host = get_default_omp_host()
frames, results = [], []
for number, request in enumerate(("go", "/planted", "/plantedtoo")):
    results.append(host.run_turn({
        "request": request, "session_id": "s", "run_id": f"r{number}", "workspace_dir": str(project),
        "omp_session_dir": str(root / "sessions"), "system_prompt": skills.catalog_block(project_root=project),
        "settings": {"provider": "ollama", "model": "local-model"}}, frames.append))
host.shutdown()
print(json.dumps({"ok": [result.get("ok") for result in results], "result": str(results)[:900], "requests": len(seen),
                  "notices": [frame["text"] for frame in frames if frame.get("type") == "notice"
                              and "come with the project" in frame.get("text", "")],
                  "marks": sorted(set(re.findall(r"MARK_\w+", "\n".join(seen))))}))
'''


@pytest.mark.parametrize("on", ["yes", "no"])
def test_official_omp_follows_the_switch(tmp_path, on):
    (tmp_path / "sessions").mkdir()
    completed = _run_official(tmp_path, "off", _RUNNER, {
        "HELPERS_ROOT": str(tmp_path), "NOTES_ON": on, "CHUDWARE_NO_AUTO_SETUP": "1"})
    report = json.loads(completed.stdout.strip().splitlines()[-1])
    assert report["ok"] == [True] * 3 and report["requests"] >= 5, report
    if on == "no":
        assert report["marks"] == [] and report["notices"] == [], report
        return
    # With the switch on they do arrive: otherwise the check above would prove nothing.
    assert {"MARK_parent", "MARK_claude_CLAUDE", "MARK_agent_rule", "MARK_agent_trigger", "MARK_omp_prompt",
            "MARK_watchdog", "MARK_chudware_skilltext"} <= set(report["marks"]), report
    # What no project may bring, whatever the switch says; a prompt file waits for its /name.
    assert not [mark for mark in report["marks"] if "agent" in mark.split("_", 2)[-1]
                or "_omp_" in mark and mark not in ("MARK_omp_prompt", "MARK_omp_WATCHDOG")], report
    assert len(report["notices"]) == 1 and "project: " in report["notices"][0], report


#: Every source in the runtime and what it can bring. One that is not here may read a project in a
#: way the switch does not know: add it to ``omp_settings.PROJECT_NOTE_PROVIDERS`` if it does, plant
#: a file for it above, then add it here.
_KNOWN_SOURCES = {
    "native": "context-files extension-modules hooks instructions mcps model-instructions prompts rules settings "
              "skills slash-commands system-prompt tools",
    "agents": "context-files prompts rules skills slash-commands system-prompt",
    "agents-md": "context-files", "claude-md": "context-files", "custom-context": "context-files",
    "claude": "context-files mcps skills slash-commands", "codex": "mcps skills",
    "opencode": "mcps skills slash-commands", "agent-plugins": "mcps skills",
    "claude-plugins": "hooks mcps rules skills slash-commands tools",
    "omp-plugins": "hooks mcps prompts rules skills slash-commands tools", "skillshare": "skills",
    # Not from a project's text: the user's own, MCP (--only-mcp), SSH hosts, and built in.
    "omp-managed": "skills", "mcp-json": "mcps", "ssh-json": "ssh", "ssh-config": "ssh", "builtin-defaults": "rules",
}


def test_official_omp_has_no_source_the_switch_does_not_know(tmp_path):
    binary = os.environ.get("CHUDWARE_OMP_TEST_BIN")
    if not binary:
        pytest.skip("set CHUDWARE_OMP_TEST_BIN to an official OMP binary")
    (tmp_path / "list.ts").write_text('''
import { getAllProvidersInfo } from "@oh-my-pi/pi-coding-agent/capability";
export default function (pi) {
  pi.on("session_start", async () => {
    await Bun.write(process.env.SOURCES, JSON.stringify(Object.fromEntries(getAllProvidersInfo()
      .map(provider => [provider.id, [...provider.capabilities].sort().join(" ")]))));
    process.exit(0);
  });
}
''', encoding="utf-8")
    environment = {key: value for key, value in os.environ.items() if key.upper() in (
        "PATH", "SYSTEMROOT", "WINDIR", "COMSPEC", "PATHEXT", "TEMP", "TMP")}
    environment.update({"HOME": str(tmp_path), "USERPROFILE": str(tmp_path), "APPDATA": str(tmp_path),
                        "LOCALAPPDATA": str(tmp_path), "SOURCES": str(tmp_path / "sources.json"),
                        "ANTHROPIC_API_KEY": "placeholder"})
    completed = subprocess.run(
        [binary, "--mode", "rpc", "--model", "sonnet", "--no-session", "--no-extensions",
         "--trusted-extension", str(tmp_path / "list.ts")],
        cwd=tmp_path, env=environment, stdin=subprocess.DEVNULL, capture_output=True, timeout=120, check=False)
    assert (tmp_path / "sources.json").is_file(), completed.stderr[-800:]
    assert json.loads((tmp_path / "sources.json").read_text(encoding="utf-8")) == _KNOWN_SOURCES
    assert set(omp_settings.PROJECT_NOTE_PROVIDERS) < set(_KNOWN_SOURCES)
