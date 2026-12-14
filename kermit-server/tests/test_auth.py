from kermit_server.db import PALETTE

from .conftest import PASSWORD, register


def test_health_and_providers(client):
    assert client.get("/api/health").json()["ok"] is True
    assert client.get("/api/auth/providers").json() == {
        "password": True, "printsphere": {"enabled": False, "name": "PrintSphere"},
        "sso": {"enabled": False, "name": ""}}


def test_register_login_me(client):
    alice = register(client, "Alice")
    user = alice["user"]
    assert user["username"] == "Alice" and user["display_name"] == "Alice"
    assert user["provider"] == "password" and user["color"] == PALETTE[0]
    bob = register(client, "bob")
    assert bob["user"]["color"] == PALETTE[1]

    r = client.post("/api/auth/login", json={"username": "alice", "password": PASSWORD})
    assert r.status_code == 200 and r.json()["user"]["id"] == user["id"]
    me = client.get("/api/me", headers={"Authorization": f"Bearer {r.json()['token']}"})
    assert me.json() == user


def test_register_validation(client):
    register(client, "alice")
    for body, status in [
        ({"username": "ALICE", "password": PASSWORD}, 409),
        ({"username": "ab", "password": PASSWORD}, 400),
        ({"username": "has space", "password": PASSWORD}, 400),
        ({"username": "x" * 33, "password": PASSWORD}, 400),
        ({"username": "carol", "password": "short"}, 400),
        ({"username": "carol"}, 422),
    ]:
        r = client.post("/api/auth/register", json=body)
        assert r.status_code == status, (body, r.text)
        assert isinstance(r.json()["detail"], str)


def test_bad_password_and_unknown_user(client):
    register(client, "alice")
    assert client.post("/api/auth/login", json={"username": "alice", "password": "wrong-pass"}).status_code == 401
    assert client.post("/api/auth/login", json={"username": "nobody", "password": PASSWORD}).status_code == 401


def test_bad_token(client):
    assert client.get("/api/me").status_code == 401
    assert client.get("/api/me", headers={"Authorization": "Bearer nope"}).status_code == 401


def test_login_rate_limit(client):
    register(client, "alice")
    for _ in range(10):
        assert client.post("/api/auth/login", json={"username": "alice", "password": "wrong-pass"}).status_code == 401
    r = client.post("/api/auth/login", json={"username": "Alice", "password": PASSWORD})
    assert r.status_code == 429
    # Other usernames from the same address are unaffected.
    register(client, "bob")
    assert client.post("/api/auth/login", json={"username": "bob", "password": PASSWORD}).status_code == 200


def test_registration_disabled(make_client):
    client = make_client(allow_registration=False)
    r = client.post("/api/auth/register", json={"username": "alice", "password": PASSWORD})
    assert r.status_code == 403
