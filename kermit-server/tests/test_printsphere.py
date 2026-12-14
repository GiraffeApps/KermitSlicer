import asyncio
import base64
import hashlib
import secrets
from urllib.parse import parse_qs, urlsplit

import httpx
import pytest

from kermit_server import printsphere
from kermit_server.printsphere import PrintSphereConfig, PrintSphereError

PS_URL = "https://ps.example"
PUBLIC_URL = "http://testserver"  # the TestClient's own address
CLIENT_ID, CLIENT_SECRET = "kermit-slicer", "s3cret"
CONFIG = PrintSphereConfig(url=PS_URL, client_id=CLIENT_ID, client_secret=CLIENT_SECRET, public_url=PUBLIC_URL)
MO = {"sub": "customer:42", "email": "maker@example.com", "email_verified": True, "name": "Maker Mo",
      "account_type": "customer"}


class FakePrintSphere:
    """Stands in for PrintSphere's authorize, token and userinfo endpoints."""

    def __init__(self):
        self.codes = {}    # code -> (code_challenge, redirect_uri, userinfo)
        self.tokens = {}   # access token -> userinfo
        self.disabled = set()
        self.token_error = None
        self.transport = httpx.MockTransport(self.handle)

    def authorize(self, location: str, user: dict) -> dict:
        """The user signs in at `location`; returns the callback's query."""
        parts = urlsplit(location)
        assert f"{parts.scheme}://{parts.netloc}{parts.path}" == f"{PS_URL}/oauth/authorize"
        q = {k: v[0] for k, v in parse_qs(parts.query).items()}
        assert q["response_type"] == "code" and q["client_id"] == CLIENT_ID
        assert q["redirect_uri"] == f"{PUBLIC_URL}/api/auth/printsphere/callback"
        assert q["code_challenge_method"] == "S256" and q["scope"] == "openid profile email"
        code = secrets.token_urlsafe(8)
        self.codes[code] = (q["code_challenge"], q["redirect_uri"], user)
        return {"code": code, "state": q["state"]}

    def handle(self, request: httpx.Request) -> httpx.Response:
        if request.url.path == "/oauth/token" and request.method == "POST":
            expected = "Basic " + base64.b64encode(f"{CLIENT_ID}:{CLIENT_SECRET}".encode()).decode()
            if request.headers.get("authorization") != expected:
                return httpx.Response(401, json={"error": "invalid_client"})
            if self.token_error:
                return httpx.Response(400, json={"error": self.token_error})
            form = {k: v[0] for k, v in parse_qs(request.content.decode()).items()}
            entry = self.codes.pop(form.get("code"), None)  # single use
            if form.get("grant_type") != "authorization_code" or entry is None:
                return httpx.Response(400, json={"error": "invalid_grant"})
            challenge, redirect_uri, user = entry
            verifier_hash = base64.urlsafe_b64encode(hashlib.sha256(form["code_verifier"].encode()).digest()).rstrip(b"=")
            if form.get("redirect_uri") != redirect_uri or verifier_hash.decode() != challenge:
                return httpx.Response(400, json={"error": "invalid_grant"})
            token = secrets.token_urlsafe(8)
            self.tokens[token] = user
            return httpx.Response(200, json={"access_token": token, "token_type": "Bearer", "expires_in": 600,
                                             "scope": "openid profile email"})
        if request.url.path == "/oauth/userinfo":
            user = self.tokens.get(request.headers.get("authorization", "")[7:])
            if user is None or user["sub"] in self.disabled:
                return httpx.Response(401, json={"error": "invalid_token"})
            return httpx.Response(200, json=user)
        return httpx.Response(404)


@pytest.fixture
def ps(client, monkeypatch):
    monkeypatch.setenv("PRINTSPHERE_URL", PS_URL + "/")
    monkeypatch.setenv("PRINTSPHERE_CLIENT_ID", CLIENT_ID)
    monkeypatch.setenv("PRINTSPHERE_CLIENT_SECRET", CLIENT_SECRET)
    monkeypatch.setenv("KERMIT_PUBLIC_URL", PUBLIC_URL)
    fake = FakePrintSphere()
    client.app.state.printsphere_transport = fake.transport
    return fake


def start(client) -> dict:
    r = client.post("/api/auth/printsphere/start")
    assert r.status_code == 200, r.text
    return r.json()


def go(client, login) -> str:
    r = client.get(login["url"], follow_redirects=False)
    assert r.status_code == 302, r.text
    return r.headers["location"]


def poll(client, login):
    return client.post("/api/auth/printsphere/poll", json={"login_id": login["login_id"],
                                                           "poll_secret": login["poll_secret"]})


def sign_in(client, ps, user=MO):
    login = start(client)
    r = client.get("/api/auth/printsphere/callback", params=ps.authorize(go(client, login), user))
    return login, r


def test_full_flow_and_relinking(client, ps):
    login = start(client)
    assert login["url"] == f"{PUBLIC_URL}/api/auth/printsphere/go/{login['login_id']}"
    assert login["expires_in"] == 600 and login["poll_secret"]
    assert poll(client, login).status_code == 202 and poll(client, login).json() == {"status": "pending"}

    # A local user already owns the name derived from the email, so the linked user gets a suffix.
    client.post("/api/auth/register", json={"username": "maker", "password": "local-password"})
    r = client.get("/api/auth/printsphere/callback", params=ps.authorize(go(client, login), MO))
    assert r.status_code == 200 and "text/html" in r.headers["content-type"]
    assert "Signed in to KermitSlicer as Maker Mo" in r.text

    r = poll(client, login)
    assert r.status_code == 200, r.text
    user = r.json()["user"]
    assert user["provider"] == "printsphere" and user["external_id"] == "customer:42"
    assert user["username"] == "maker-ps" and user["display_name"] == "Maker Mo"
    me = client.get("/api/me", headers={"Authorization": f"Bearer {r.json()['token']}"}).json()
    assert me["id"] == user["id"]
    assert poll(client, login).status_code == 410  # single use
    # The linked user has no local password.
    assert client.post("/api/auth/login", json={"username": "maker-ps", "password": "x" * 8}).status_code == 401

    # The same PrintSphere account links to the same user, with its new name.
    login2, r = sign_in(client, ps, {**MO, "name": "Mo the Maker", "email": "other@example.com"})
    assert r.status_code == 200 and "Mo the Maker" in r.text
    again = poll(client, login2).json()["user"]
    assert again["id"] == user["id"] and again["username"] == "maker-ps" and again["display_name"] == "Mo the Maker"

    # A different account with the same email local part gets the next free name.
    login3, _ = sign_in(client, ps, {**MO, "sub": "staff:7", "name": "Staff"})
    assert poll(client, login3).json()["user"]["username"] == "maker-ps2"


def test_state_mismatch(client, ps):
    login = start(client)
    query = ps.authorize(go(client, login), MO)
    r = client.get("/api/auth/printsphere/callback", params={**query, "state": "forged"})
    assert r.status_code == 400 and "expired" in r.text
    assert poll(client, login).status_code == 202  # the real sign-in is untouched
    assert client.get("/api/auth/printsphere/callback", params=query).status_code == 200
    assert poll(client, login).status_code == 200
    # A replayed callback finds nothing.
    assert client.get("/api/auth/printsphere/callback", params=query).status_code == 400


def test_callback_needs_the_browser_that_opened_the_link(client, ps):
    login = start(client)
    location = go(client, login)
    assert client.get(login["url"], follow_redirects=False).status_code == 409  # /go is single use
    client.cookies.clear()
    r = client.get("/api/auth/printsphere/callback", params=ps.authorize(location, MO))
    assert r.status_code == 400
    r = poll(client, login)
    assert r.status_code == 410 and "browser" in r.json()["detail"]


def test_expired_login(client, ps):
    login = start(client)
    location = go(client, login)
    client.app.state.pending_logins.get(login["login_id"]).expires = 0
    assert client.get("/api/auth/printsphere/callback", params=ps.authorize(location, MO)).status_code == 400
    r = poll(client, login)
    assert r.status_code == 410 and "expired" in r.json()["detail"]
    login2 = start(client)
    client.app.state.pending_logins.get(login2["login_id"]).expires = 0
    assert client.get(login2["url"], follow_redirects=False).status_code == 410


@pytest.mark.parametrize("query, reason", [
    ({"error": "access_denied"}, "cancelled"),
    ({"error": "server_error", "error_description": "maintenance"}, "maintenance"),
    ({}, "did not return a sign-in code"),
])
def test_provider_error_in_callback(client, ps, query, reason):
    login = start(client)
    state = ps.authorize(go(client, login), MO)["state"]
    r = client.get("/api/auth/printsphere/callback", params={"state": state, **query})
    assert r.status_code == 400 and reason in r.text
    r = poll(client, login)
    assert r.status_code == 410 and reason in r.json()["detail"]


def test_token_and_userinfo_errors(client, ps):
    ps.token_error = "invalid_grant"
    login, r = sign_in(client, ps)
    assert r.status_code == 502
    assert "invalid or had expired" in poll(client, login).json()["detail"]

    ps.token_error = None
    ps.disabled.add(MO["sub"])
    login, r = sign_in(client, ps)
    assert r.status_code == 502 and "disabled" in r.text
    assert "disabled" in poll(client, login).json()["detail"]


def test_poll_with_wrong_secret(client, ps):
    login = start(client)
    r = client.post("/api/auth/printsphere/poll", json={"login_id": login["login_id"], "poll_secret": "nope"})
    assert r.status_code == 410
    assert poll(client, login).status_code == 202


def test_disabled_without_full_config(client, monkeypatch):
    assert client.get("/api/auth/providers").json()["printsphere"]["enabled"] is False
    assert client.post("/api/auth/printsphere/start").status_code == 404
    monkeypatch.setenv("PRINTSPHERE_URL", PS_URL)
    monkeypatch.setenv("PRINTSPHERE_CLIENT_ID", CLIENT_ID)
    monkeypatch.setenv("PRINTSPHERE_CLIENT_SECRET", CLIENT_SECRET)
    assert client.get("/api/auth/providers").json()["printsphere"]["enabled"] is False  # no public URL
    monkeypatch.setenv("KERMIT_PUBLIC_URL", PUBLIC_URL + "/")
    assert client.get("/api/auth/providers").json()["printsphere"]["enabled"] is True
    assert PrintSphereConfig.from_env() == CONFIG
    # The old password-forwarding endpoint is gone.
    assert client.post("/api/auth/printsphere", json={"username": "a", "password": "b"}).status_code in (404, 405)


def test_start_is_rate_limited(make_client, monkeypatch):
    client = make_client(printsphere_start_max=3)
    for name, value in (("PRINTSPHERE_URL", PS_URL), ("PRINTSPHERE_CLIENT_ID", CLIENT_ID),
                        ("PRINTSPHERE_CLIENT_SECRET", CLIENT_SECRET), ("KERMIT_PUBLIC_URL", PUBLIC_URL)):
        monkeypatch.setenv(name, value)
    assert [client.post("/api/auth/printsphere/start").status_code for _ in range(4)] == [200, 200, 200, 429]


def test_unreachable_printsphere():
    def down(request):
        raise httpx.ConnectError("down")
    with pytest.raises(PrintSphereError, match="unreachable"):
        asyncio.run(printsphere.fetch_user(CONFIG, "code", "verifier", transport=httpx.MockTransport(down)))
