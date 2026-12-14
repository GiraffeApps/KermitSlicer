import pytest
from fastapi.testclient import TestClient

from kermit_server import auth
from kermit_server.app import create_app
from kermit_server.config import Settings

auth.BCRYPT_ROUNDS = 4  # fast hashes for tests

PASSWORD = "correct-horse"


@pytest.fixture
def make_client(tmp_path, monkeypatch):
    """Builds clients on one data directory; a second call simulates a server restart."""
    for name in ("PRINTSPHERE_URL", "PRINTSPHERE_CLIENT_ID", "PRINTSPHERE_CLIENT_SECRET", "KERMIT_PUBLIC_URL",
                 "KERMIT_SSO_VERIFY_URL", "KERMIT_SSO_LOGIN_URL"):
        monkeypatch.delenv(name, raising=False)
    clients = []

    def make(**overrides) -> TestClient:
        settings = Settings(jwt_secret="test-secret-test-secret-test-secret!", db_path=str(tmp_path / "kermit.db"),
                            data_dir=str(tmp_path / "files"), **overrides)
        client = TestClient(create_app(settings))
        client.__enter__()
        clients.append(client)
        return client

    yield make
    for client in reversed(clients):
        client.__exit__(None, None, None)


@pytest.fixture
def client(make_client) -> TestClient:
    return make_client()


def register(client: TestClient, username: str, password: str = PASSWORD) -> dict:
    r = client.post("/api/auth/register", json={"username": username, "password": password})
    assert r.status_code == 200, r.text
    data = r.json()
    data["headers"] = {"Authorization": f"Bearer {data['token']}"}
    return data


def make_project(client: TestClient, owner: dict, name: str = "Farm") -> int:
    r = client.post("/api/projects", json={"name": name}, headers=owner["headers"])
    assert r.status_code == 200, r.text
    return r.json()["id"]


def add_member(client: TestClient, pid: int, owner: dict, member: dict, role: str) -> None:
    r = client.post(f"/api/projects/{pid}/members", json={"username": member["user"]["username"], "role": role},
                    headers=owner["headers"])
    assert r.status_code == 200, r.text
