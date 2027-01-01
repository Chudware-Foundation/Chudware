"""config.json credentials: encrypted for the Windows user on disk, plain in memory."""
from __future__ import annotations

import base64
import json
import os
import subprocess
import sys
from pathlib import Path

import pytest

from services import config_secrets, paths
from services.agent import config as agent_config
from services.agent.providers import sub_auth
from services.parts import gui_rpc
from services.research import firecrawl_pool

windows_only = pytest.mark.skipif(os.name != "nt", reason="credentials are encrypted on Windows only")

# Well-formed, but not encrypted by this user on this machine.
FOREIGN = "dpapi:v1:AQAAANCMnd8BFdERjHoAwE/Cl+sBAAAA"


def _sample() -> dict:
    return {
        "provider": "anthropic",
        "api_key": "fake-top",
        "legacy_api_key": "fake-legacy",
        "legacy_api_key_provider": "openai",
        "keys": {"gemini": "fake-gemini", "xai": "", "firecrawl": ["fake-a", "fake-b"]},
        "subscription_auth": {"xai-sub": {"active": "me", "accounts": {"me": {
            "access_token": "fake-access-é", "refresh_token": "fake-refresh",
            "id_token": "fake-id", "expires_at_ms": 12}}}},
        "box": {"auth": {"method": "oauth", "client_id": "public", "client_secret": "fake-secret",
                         "developer_token": "fake-dev", "access_token": "fake-box"}},
        "experimental": {"vision_review": {"enabled": True, "api_key": "fake-vision"}},
        "parts_providers": {"mouser": {"api_key": "fake-mouser"},
                            "mcmaster": {"username": "me", "password": "fake-password"}},
        "quote_providers": {"jlcpcb": {"appid": "1", "accesskey": "fake-ak", "secretkey": "fake-sk"}},
    }


@pytest.fixture
def config_file(tmp_path, monkeypatch):
    path = tmp_path / "config.json"
    monkeypatch.setattr(paths, "CONFIG", path)
    monkeypatch.setattr(paths, "find_config", lambda: path)
    return path


def _write(path: Path, config: dict) -> None:
    path.write_text(json.dumps(config), encoding="utf-8")


def test_round_trip_leaves_no_credential_on_disk(config_file):
    agent_config.save_config(_sample())
    text = config_file.read_text(encoding="utf-8")
    stored = json.loads(text)
    assert agent_config.load_config() == agent_config.read_config_uncached() == _sample()
    assert sub_auth.load_credential("xai-sub")["refresh_token"] == "fake-refresh"
    assert gui_rpc._resolve_creds("mouser", {"api_key": "NO_SUCH_VARIABLE"}) == {"api_key": "fake-mouser"}
    assert stored["provider"] == "anthropic" and stored["box"]["auth"]["client_id"] == "public"
    assert stored["legacy_api_key_provider"] == "openai" and stored["keys"]["xai"] == ""
    if os.name == "nt":
        assert "fake-" not in text
    else:
        assert stored == _sample()


def test_firecrawl_pool_reads_the_stored_keys(config_file, monkeypatch):
    monkeypatch.delenv(firecrawl_pool.ENV_KEY, raising=False)
    monkeypatch.delenv(firecrawl_pool.ENV_KEYS, raising=False)
    agent_config.save_config(_sample())
    assert firecrawl_pool.load_keys(config_file) == ["fake-a", "fake-b"]


def test_plain_text_file_still_loads_and_is_encrypted_by_the_next_save(config_file):
    _write(config_file, _sample())
    assert agent_config.load_config() == _sample()
    assert sub_auth.load_credential("xai-sub")["access_token"] == "fake-access-é"
    assert sub_auth.patch_credential("xai-sub", "me", {"email": "me@example.com"})
    if os.name == "nt":
        assert "fake-" not in config_file.read_text(encoding="utf-8")
    assert agent_config.load_config()["keys"] == _sample()["keys"]


def test_a_save_in_the_same_clock_tick_is_seen(config_file):
    agent_config.save_config({"api_key": "fake-1"})
    first = config_file.stat().st_mtime_ns
    assert agent_config.load_config()["api_key"] == "fake-1"
    agent_config.save_config({"api_key": "fake-2"})
    os.utime(config_file, ns=(first, first))
    assert agent_config.load_config()["api_key"] == "fake-2"


@windows_only
def test_startup_encrypts_a_plain_text_file_once(config_file):
    agent_config.protect_saved_secrets()
    assert not config_file.exists()
    _write(config_file, _sample())
    agent_config.protect_saved_secrets()
    migrated = config_file.read_bytes()
    assert b"fake-" not in migrated
    assert agent_config.load_config() == _sample()
    agent_config.protect_saved_secrets()
    assert config_file.read_bytes() == migrated


def test_startup_leaves_a_corrupt_file_alone(config_file):
    config_file.write_text('{"api_key": "fake-top"', encoding="utf-8")
    agent_config.protect_saved_secrets()
    assert config_file.read_text(encoding="utf-8") == '{"api_key": "fake-top"'


@pytest.mark.parametrize("bad", [FOREIGN, "dpapi:v1:", "dpapi:v1:?"])
def test_unreadable_credential_is_signed_out_but_survives_unrelated_saves(config_file, bad):
    config = _sample()
    config["api_key"] = config["keys"]["gemini"] = config["keys"]["firecrawl"][0] = bad
    config["subscription_auth"]["cursor"] = {"active": "a", "accounts": {"a": {
        "access_token": bad, "refresh_token": bad}}}
    _write(config_file, config)

    loaded = agent_config.load_config()
    assert loaded["api_key"] == loaded["keys"]["gemini"] == ""
    assert loaded["keys"]["firecrawl"] == ["", "fake-b"]
    assert not sub_auth.load_credential("cursor")["access_token"]

    agent_config.protect_saved_secrets()
    agent_config.save_config({"theme": "dark"})
    sub_auth.save_credential("xai-sub", {"access_token": "fake-2", "refresh_token": "fake-3"}, "me")
    sub_auth.patch_credential("cursor", "a", {"email": "me@example.com"})
    stored = json.loads(config_file.read_text(encoding="utf-8"))
    assert stored["api_key"] == stored["keys"]["gemini"] == stored["keys"]["firecrawl"][0] == bad
    cursor = stored["subscription_auth"]["cursor"]["accounts"]["a"]
    assert cursor["access_token"] == cursor["refresh_token"] == bad

    # A new sign-in replaces it, and removing the account removes it.
    sub_auth.save_credential("cursor", {"access_token": "fake-4"}, "a")
    assert sub_auth.load_credential("cursor")["access_token"] == "fake-4"
    agent_config.save_config({"subscription_auth": {}}, replace=("subscription_auth",))
    assert "cursor" not in json.loads(config_file.read_text(encoding="utf-8"))["subscription_auth"]


def test_clearing_a_readable_credential_clears_the_file(config_file):
    agent_config.save_config(_sample())
    agent_config.save_config({"api_key": ""})
    sub_auth.patch_credential("xai-sub", "me", {"refresh_token": None})
    stored = json.loads(config_file.read_text(encoding="utf-8"))
    assert stored["api_key"] == ""
    assert "refresh_token" not in stored["subscription_auth"]["xai-sub"]["accounts"]["me"]


def test_vendor_credentials_save_keeps_other_entries(config_file):
    agent_config.save_config(_sample())
    reply = gui_rpc._vendor_creds_set({"provider": "mouser", "creds": {"api_key": "fake-new"}}, None)
    assert reply == {"ok": True, "provider": "mouser", "fields_set": ["api_key"]}
    expected = _sample()
    expected["parts_providers"]["mouser"]["api_key"] = "fake-new"
    assert agent_config.load_config() == expected
    if os.name == "nt":
        assert "fake-" not in config_file.read_text(encoding="utf-8")


@pytest.fixture
def dpapi_refuses(monkeypatch):
    real = config_secrets._dpapi
    monkeypatch.setattr(config_secrets, "_dpapi",
                        lambda data, *, protect: None if protect else real(data, protect=False))
    return real


@windows_only
def test_a_key_windows_cannot_encrypt_is_kept_for_this_sign_in_only(config_file, monkeypatch, caplog,
                                                                    dpapi_refuses):
    agent_config.save_config(_sample())
    text = config_file.read_text(encoding="utf-8")
    assert "fake-" not in text and json.loads(text)["api_key"].startswith("session:v1:")
    assert "until you sign out" in caplog.text and "fake-" not in caplog.text
    assert agent_config.load_config() == _sample()
    other = subprocess.run([sys.executable, "-c", (
        "import sys; from services import config_secrets as c;"
        "print(c.loads(open(sys.argv[1], encoding='utf-8').read())['api_key'])"), str(config_file)],
        cwd=Path(__file__).resolve().parents[2], capture_output=True, text=True, timeout=60)
    assert other.stdout.strip() == "fake-top", other.stderr

    # The next start tries again, and then it is permanent.
    monkeypatch.setattr(config_secrets, "_dpapi", dpapi_refuses)
    agent_config.protect_saved_secrets()
    assert "session:v1:" not in config_file.read_text(encoding="utf-8")
    assert agent_config.load_config() == _sample()


@windows_only
@pytest.mark.parametrize("change", ["other sign-in", "cut short", "not base64"])
def test_a_key_of_another_sign_in_reads_as_signed_out(config_file, dpapi_refuses, change):
    sealed = config_secrets.encrypt("fake-top")
    blob = bytearray(base64.b64decode(sealed.removeprefix("session:v1:")))
    blob[0] ^= 1  # Windows then "decrypts" it to noise, as it does after a restart
    bad = {"other sign-in": "session:v1:" + base64.b64encode(blob).decode(),
           "cut short": "session:v1:" + base64.b64encode(blob[:15]).decode(),
           "not base64": "session:v1:?"}[change]
    _write(config_file, {"api_key": bad})
    assert agent_config.load_config()["api_key"] == ""
    assert not config_secrets.has_plaintext(config_file.read_text(encoding="utf-8"))
    agent_config.save_config({"api_key": "fake-new"})
    assert agent_config.load_config()["api_key"] == "fake-new"


@windows_only
def test_an_unchanged_key_stays_permanent_when_windows_starts_refusing(config_file, monkeypatch):
    agent_config.save_config(_sample())
    before = json.loads(config_file.read_text(encoding="utf-8"))
    real = config_secrets._dpapi
    monkeypatch.setattr(config_secrets, "_dpapi",
                        lambda data, *, protect: None if protect else real(data, protect=False))
    agent_config.save_config({"theme": "dark", "keys": {"xai": "fake-xai"}})
    after = json.loads(config_file.read_text(encoding="utf-8"))
    assert after["api_key"] == before["api_key"] and after["keys"]["gemini"] == before["keys"]["gemini"]
    assert after["keys"]["xai"].startswith("session:v1:")


@windows_only
def test_a_key_windows_cannot_encrypt_at_all_fails_the_save(config_file, monkeypatch):
    agent_config.save_config(_sample())
    before = config_file.read_bytes()
    real = config_secrets._dpapi
    monkeypatch.setattr(config_secrets, "_dpapi",
                        lambda data, *, protect: None if protect else real(data, protect=False))
    monkeypatch.setattr(config_secrets, "_session", lambda data, *, protect: None)
    with pytest.raises(OSError, match="could not encrypt") as refused:
        agent_config.save_config({"api_key": "fake-new"})
    assert "fake-" not in str(refused.value) and config_file.read_bytes() == before
    with pytest.raises(OSError):
        sub_auth.save_credential("xai-sub", {"access_token": "fake-2"}, "me")
    assert config_file.read_bytes() == before
    agent_config.save_config({"theme": "dark"})  # other settings still save
    assert agent_config.load_config() == {**_sample(), "theme": "dark"}


def _native_tool() -> Path:
    root = Path(__file__).resolve().parents[2]
    name = "test_config_secrets" + (".exe" if os.name == "nt" else "")
    for tree in ("build/windows-occt/core", "build/windows-occt", "build/windows-core/core",
                 "build/windows-core", "core/build-occt-linux", "core/build-linux"):
        tool = root / tree / "bin" / name
        if tool.exists():
            return tool
    if os.environ.get("CHUDWARE_GATE_STRICT") == "1":
        pytest.fail("the gate did not build test_config_secrets")
    pytest.skip("test_config_secrets is not built")


def test_native_code_reads_the_python_file_and_the_reverse(config_file, tmp_path):
    tool = _native_tool()
    plain, native = tmp_path / "plain.json", tmp_path / "native.json"
    agent_config.save_config(_sample())
    subprocess.run([tool, "reveal", config_file, plain], check=True, timeout=60)
    assert json.loads(plain.read_text(encoding="utf-8")) == _sample()

    subprocess.run([tool, "seal", plain, native], check=True, timeout=60)
    text = native.read_text(encoding="utf-8")
    assert config_secrets.loads(text) == _sample()
    if os.name == "nt":
        assert "fake-" not in text


@windows_only
def test_native_code_reads_a_python_key_kept_for_this_sign_in(config_file, tmp_path, dpapi_refuses):
    tool = _native_tool()
    plain = tmp_path / "plain.json"
    agent_config.save_config(_sample())
    subprocess.run([tool, "reveal", config_file, plain], check=True, timeout=60)
    assert json.loads(plain.read_text(encoding="utf-8")) == _sample()
    kept = subprocess.run([tool, "session", "fake-top"], check=True, timeout=60, capture_output=True)
    assert config_secrets.decrypt(kept.stdout.decode().strip()) == "fake-top"
