import re

import httpx
import pytest

VERIFY = "http://dashboard.test/api/auth/verify"
PUBLIC = "http://apps.example.test/kermit"


@pytest.fixture
def sso_client(make_client, monkeypatch):
    monkeypatch.setenv("KERMIT_SSO_VERIFY_URL", VERIFY)
    monkeypatch.setenv("KERMIT_SSO_LOGIN_URL", "http://apps.example.test/")
    monkeypatch.setenv("KERMIT_PUBLIC_URL", PUBLIC)
    client = make_client()
    tokens = {"good": {"email": "Jane.Doe@wzmh.com", "displayName": "Jane Doe", "name": "Jane", "isAdmin": False}}
    calls = []

    def handler(request: httpx.Request) -> httpx.Response:
        import json
        token = json.loads(request.content)["token"]
        calls.append(token)
        if token in tokens:
            return httpx.Response(200, json={"valid": True, "user": tokens[token]})
        return httpx.Response(401, json={"valid": False})

    client.app.state.sso_transport = httpx.MockTransport(handler)
    client.tokens, client.calls = tokens, calls
    return client


def start(client):
    r = client.post("/api/auth/sso/start")
    assert r.status_code == 200, r.text
    data = r.json()
    assert re.fullmatch(r"[A-Z2-9]{3}-[A-Z2-9]{3}", data["code"])
    assert data["url"] == f"{PUBLIC}/api/auth/sso/go/{data['login_id']}"
    return data


def go_path(data):
    return f"/api/auth/sso/go/{data['login_id']}"


def poll(client, data):
    return client.post("/api/auth/sso/poll", json={"login_id": data["login_id"], "poll_secret": data["poll_secret"]})


def nonce_from(page: str) -> str:
    return re.search(r'name="nonce" value="([^"]+)"', page).group(1)


def test_providers(sso_client, client):
    assert sso_client.get("/api/auth/providers").json()["sso"] == {"enabled": True, "name": "WZMH"}


def test_disabled_without_config(client):
    assert client.get("/api/auth/providers").json()["sso"]["enabled"] is False
    assert client.post("/api/auth/sso/start").status_code == 404


def test_full_sign_in(sso_client):
    c = sso_client
    data = start(c)
    assert poll(c, data).status_code == 202

    # No dashboard cookie: off to the dashboard's login with a way back.
    r = c.get(go_path(data), follow_redirects=False)
    assert r.status_code == 302
    assert r.headers["location"].startswith("http://apps.example.test/?return_to=")
    assert "tried%3D1" in r.headers["location"]

    c.cookies.set("wzmh_sso_token", "good")
    r = c.get(go_path(data) + "?tried=1")
    assert r.status_code == 200 and data["code"] in r.text and "jane.doe@wzmh.com" in r.text
    assert poll(c, data).status_code == 202  # nothing happens until the user confirms

    r = c.post(go_path(data), data={"nonce": nonce_from(r.text)})
    assert r.status_code == 200 and "Signed in" in r.text
    result = poll(c, data).json()
    assert result["user"]["username"] == "jane.doe" and result["user"]["display_name"] == "Jane Doe"
    assert result["user"]["provider"] == "sso"
    me = c.get("/api/me", headers={"Authorization": f"Bearer {result['token']}"})
    assert me.json()["id"] == result["user"]["id"]

    # A second sign-in maps to the same account.
    data2 = start(c)
    r = c.get(go_path(data2))
    c.post(go_path(data2), data={"nonce": nonce_from(r.text)})
    assert poll(c, data2).json()["user"]["id"] == result["user"]["id"]


def test_confirm_needs_the_page_nonce(sso_client):
    c = sso_client
    data = start(c)
    c.cookies.set("wzmh_sso_token", "good")
    c.get(go_path(data))
    r = c.post(go_path(data), data={"nonce": "forged"})
    assert r.status_code == 400
    assert poll(c, data).status_code == 202


def test_invalid_cookie_after_dashboard_round_trip(sso_client):
    c = sso_client
    data = start(c)
    c.cookies.set("wzmh_sso_token", "expired")
    r = c.get(go_path(data) + "?tried=1")
    assert r.status_code == 400 and "did not reach KermitSlicer" in r.text


def test_dashboard_down(sso_client):
    c = sso_client
    c.app.state.sso_transport = httpx.MockTransport(lambda req: (_ for _ in ()).throw(httpx.ConnectError("down")))
    data = start(c)
    c.cookies.set("wzmh_sso_token", "good")
    assert c.get(go_path(data)).status_code == 502


def test_password_login_can_be_disabled(make_client):
    c = make_client(allow_password_login=False)
    assert c.post("/api/auth/login", json={"username": "abc", "password": "x" * 10}).status_code == 403
    assert c.post("/api/auth/register", json={"username": "abc", "password": "x" * 10}).status_code == 403
    assert c.get("/api/auth/providers").json()["password"] is False


def signed_in_owner(c):
    data = start(c)
    c.cookies.set("wzmh_sso_token", "good")
    r = c.get(go_path(data))
    c.post(go_path(data), data={"nonce": nonce_from(r.text)})
    result = poll(c, data).json()
    return {"Authorization": f"Bearer {result['token']}"}


def test_add_member_by_email_before_first_sign_in(sso_client, monkeypatch):
    monkeypatch.setenv("KERMIT_SSO_EMAIL_DOMAINS", "wzmh.com")
    c = sso_client
    owner = signed_in_owner(c)
    pid = c.post("/api/projects", json={"name": "Farm"}, headers=owner).json()["id"]

    r = c.post(f"/api/projects/{pid}/members", json={"username": "SCliff-Smith@wzmh.com", "role": "editor"}, headers=owner)
    assert r.status_code == 200, r.text
    member_id = r.json()["user_id"]
    # A bare name means the same person in the only allowed domain.
    r = c.post(f"/api/projects/{pid}/members", json={"username": "scliff-smith", "role": "viewer"}, headers=owner)
    assert r.json()["user_id"] == member_id and r.json()["role"] == "viewer"
    # Other domains are refused.
    r = c.post(f"/api/projects/{pid}/members", json={"username": "someone@gmail.com", "role": "editor"}, headers=owner)
    assert r.status_code == 400

    # Their first sign-in takes over the invited account and sees the project.
    c.tokens["sam"] = {"email": "SCliff-Smith@wzmh.com", "displayName": "Sam Cliff-Smith"}
    c.cookies.set("wzmh_sso_token", "sam")
    data = start(c)
    r = c.get(go_path(data))
    c.post(go_path(data), data={"nonce": nonce_from(r.text)})
    result = poll(c, data).json()
    assert result["user"]["id"] == member_id and result["user"]["display_name"] == "Sam Cliff-Smith"
    projects = c.get("/api/projects", headers={"Authorization": f"Bearer {result['token']}"}).json()
    assert [p["id"] for p in projects] == [pid]


def test_unknown_username_without_sso_domain(client):
    from .conftest import make_project, register
    owner = register(client, "owner1")
    pid = make_project(client, owner)
    r = client.post(f"/api/projects/{pid}/members", json={"username": "nobody", "role": "editor"}, headers=owner["headers"])
    assert r.status_code == 404
