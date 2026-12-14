import hashlib
import json

import pytest

from kermit_server import updates


def write_installer(tmp_path, name="KermitSlicer_Setup_2.6.1.exe", data=b"installer-bytes"):
    path = tmp_path / name
    path.write_bytes(data)
    return path


def test_no_update_published(client):
    assert client.get("/api/updates/windows-x64").status_code == 404
    assert client.get("/api/updates/not-a-platform").status_code == 404


def test_publish_and_download(make_client, tmp_path):
    updates_dir = tmp_path / "updates"
    client = make_client(updates_dir=str(updates_dir))
    installer = write_installer(tmp_path)
    data = updates.publish(str(updates_dir), "windows-x64", "2.6.1", str(installer), "Fixes")
    assert data["sha256"] == hashlib.sha256(b"installer-bytes").hexdigest()

    r = client.get("/api/updates/windows-x64")
    assert r.status_code == 200
    body = r.json()
    assert body["version"] == "2.6.1" and body["notes"] == "Fixes" and body["size"] == len(b"installer-bytes")
    assert body["url"] == "/api/updates/windows-x64/files/KermitSlicer_Setup_2.6.1.exe"

    r = client.get(body["url"])
    assert r.status_code == 200 and r.content == b"installer-bytes"
    # Only the installer the manifest names is served.
    assert client.get("/api/updates/windows-x64/files/manifest.json").status_code == 404
    assert client.get("/api/updates/windows-x64/files/..%2Fsecret").status_code == 404
    assert client.get("/api/updates/linux-x64").status_code == 404
    latest = client.get("/api/updates/windows-x64/latest")
    assert latest.status_code == 200 and latest.content == b"installer-bytes"
    assert "KermitSlicer_Setup_2.6.1.exe" in latest.headers["content-disposition"]
    assert client.get("/api/updates/linux-x64/latest").status_code == 404


def test_publish_replaces_previous_installer(tmp_path):
    updates_dir = tmp_path / "updates"
    old = write_installer(tmp_path, "Setup_2.6.1.exe", b"old")
    new = write_installer(tmp_path, "Setup_2.6.2.exe", b"new")
    updates.publish(str(updates_dir), "windows-x64", "2.6.1", str(old))
    updates.publish(str(updates_dir), "windows-x64", "2.6.2", str(new))
    files = sorted(p.name for p in (updates_dir / "windows-x64").iterdir())
    assert files == ["Setup_2.6.2.exe", "manifest.json"]
    assert updates.manifest(str(updates_dir), "windows-x64")["version"] == "2.6.2"


def test_publish_rejects_bad_input(tmp_path):
    installer = write_installer(tmp_path)
    with pytest.raises(ValueError):
        updates.publish(str(tmp_path / "u"), "windows-x64", "latest", str(installer))
    with pytest.raises(ValueError):
        updates.publish(str(tmp_path / "u"), "amiga", "2.6.1", str(installer))


def test_manifest_with_missing_file_is_ignored(tmp_path):
    folder = tmp_path / "windows-x64"
    folder.mkdir()
    (folder / "manifest.json").write_text(json.dumps({"version": "2.6.1", "file": "gone.exe", "sha256": "0" * 64}))
    assert updates.manifest(str(tmp_path), "windows-x64") is None


def test_cli_publish(tmp_path, capsys):
    installer = write_installer(tmp_path)
    assert updates.main(["publish", "--platform", "windows-x64", "--version", "2.6.1", "--dir",
                         str(tmp_path / "u"), str(installer)]) == 0
    assert json.loads(capsys.readouterr().out)["version"] == "2.6.1"
