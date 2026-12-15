"""Exercise the privileged workflow step offline, with no checkout in the publish job."""
from email.message import Message
import hashlib
import io
from pathlib import Path
import subprocess
import urllib.error
import urllib.request
from unittest.mock import Mock

import pytest
import yaml


WORKFLOW = Path(__file__).resolve().parents[1] / ".github/workflows/self-host.yml"
PUBLISH = yaml.safe_load(WORKFLOW.read_text(encoding="utf-8"))["jobs"]["publish"]
STEP = next(step for step in PUBLISH["steps"] if step.get("shell") == "python")
MANIFEST = b'{"schemaVersion":2,"layers":[]}'
DIGEST = "sha256:" + hashlib.sha256(MANIFEST).hexdigest()
IMAGE = PUBLISH["env"]["IMAGE"]
COMMIT = "a" * 40


def response(status, data=b"", digest=DIGEST):
    stream = io.BytesIO(data)
    stream.status = status
    stream.headers = Message()
    stream.headers["Content-Type"] = "application/vnd.oci.image.manifest.v1+json"
    stream.headers["Docker-Content-Digest"] = digest
    return stream


def error(code, body=b'{"errors":[{"code":"MANIFEST_UNKNOWN"}]}'):
    return urllib.error.HTTPError("https://ghcr.io/", code, "registry error", {}, io.BytesIO(body))


@pytest.fixture
def publish(tmp_path, monkeypatch):
    docker = Mock()
    registry = Mock()
    monkeypatch.setattr(subprocess, "run", docker)
    monkeypatch.setattr(urllib.request, "urlopen", registry)
    for name, value in dict(IMAGE=IMAGE, SOURCE_COMMIT=COMMIT, LOCAL_IMAGE="tested",
                            GHCR_USER="test", GHCR_TOKEN="unused",
                            GITHUB_STEP_SUMMARY=str(tmp_path / "summary")).items():
        monkeypatch.setenv(name, value)

    def run(*responses, edge=False):
        monkeypatch.setenv("MOVE_EDGE", str(edge).lower())
        registry.side_effect = [response(200, b'{"token":"unused"}'), *responses]
        exec(compile(STEP["run"], str(WORKFLOW), "exec"), {})

    return run, docker, registry


@pytest.mark.parametrize("edge", [False, True])
@pytest.mark.parametrize("exists", [False, True])
def test_first_and_later_publishers_use_the_same_manifest(publish, exists, edge):
    run, docker, registry = publish
    replies = [] if exists else [error(404)]
    replies.append(response(200, MANIFEST))
    if edge:
        replies.append(response(201))
    run(*replies, edge=edge)
    ref = f"{IMAGE}:sha-{COMMIT}"
    assert [c.args[0] for c in docker.call_args_list] == ([] if exists else [
        ["docker", "tag", "tested", ref], ["docker", "push", ref]])
    assert all(c.kwargs["check"] for c in docker.call_args_list)
    requests = [c.args[0] for c in registry.call_args_list[1:]]
    assert requests[0].full_url.endswith("/manifests/sha-" + COMMIT)
    writes = [req for req in requests if req.get_method() == "PUT"]
    assert len(writes) == int(edge)
    if edge:
        assert writes[0].full_url.endswith("/manifests/edge")
        assert writes[0].data == MANIFEST


@pytest.mark.parametrize("failure", [error(401), error(403), error(429), error(500), TimeoutError()])
def test_lookup_failure_never_authorizes_push(publish, failure):
    run, docker, _ = publish
    with pytest.raises(type(failure)):
        run(failure, edge=True)
    docker.assert_not_called()


@pytest.mark.parametrize("body", [b"Not Found", b'{"errors":[{"code":"DENIED"}]}', b'{}'])
def test_unrecognized_404_cannot_authorize_push(publish, body):
    run, docker, _ = publish
    with pytest.raises((ValueError, urllib.error.HTTPError)):
        run(error(404, body), edge=True)
    docker.assert_not_called()


def test_manifest_mismatch_and_promotion_failure_are_fatal(publish):
    run, docker, _ = publish
    with pytest.raises(SystemExit):
        run(response(200, b"wrong"), edge=True)
    with pytest.raises(urllib.error.HTTPError):
        run(response(200, MANIFEST), error(403), edge=True)
    with pytest.raises(SystemExit):
        run(response(200, MANIFEST), response(201, digest="wrong"), edge=True)
    docker.assert_not_called()


def test_failed_push_cannot_move_edge(publish):
    run, docker, registry = publish
    docker.side_effect = [None, subprocess.CalledProcessError(1, "docker push")]
    with pytest.raises(subprocess.CalledProcessError):
        run(error(404), edge=True)
    assert registry.call_count == 2  # token and initial lookup only
