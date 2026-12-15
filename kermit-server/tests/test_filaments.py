import httpx

from kermit_server import filaments

from .conftest import register


def labels(client, user, n=2):
    r = client.post("/api/filaments/labels", json={"count": n}, headers=user["headers"])
    assert r.status_code == 200, r.text
    return r.json()


def test_parse_bambu_sku_and_colour_code():
    fil = filaments.parse_bambu("A00-K0-1.75-1000-SPL")
    assert fil["material"] == "PLA Basic" and fil["color_name"] == "Black" and fil["fila_id"] == "GFA00"
    assert fil["nominal_g"] == 1000 and fil["sku"] == "A00-K0-1.75-1000-SPL" and fil["category"] == "PLA"
    assert filaments.parse_bambu("SN 10101 lot 7")["color_name"] == "Black"
    assert filaments.parse_bambu("0123456789012") is None
    assert filaments.category_of("Support for PLA") == "Support"
    assert filaments.category_of("PETG HF") == "PETG"
    assert filaments.category_of("PA6-CF") == "PA"


def test_label_setup_weigh_and_events(client):
    alice = register(client, "alice")
    made = labels(client, alice, 3)
    assert len(made) == 3 and all(l["svg"].startswith("<svg") and l["url"].endswith("/m/r/" + l["code"]) for l in made)
    code = made[0]["code"]

    r = client.post("/api/filaments/lookup", json={"text": made[0]["url"]}, headers=alice["headers"])
    assert r.json()["kind"] == "roll" and r.json()["roll"]["status"] == "label"

    r = client.post("/api/filaments/lookup", json={"text": "A00-K0-1.75-1000-SPL"}, headers=alice["headers"])
    found = r.json()
    assert found["kind"] == "filament" and found["filament"]["color_name"] == "Black"

    body = {k: v for k, v in found["filament"].items() if v is not None}
    r = client.patch(f"/api/filaments/rolls/{code}", json={**body, "remaining_g": 980, "spool_g": 250},
                     headers=alice["headers"])
    assert r.status_code == 200, r.text
    roll = r.json()
    assert roll["status"] == "storage" and roll["remaining_g"] == 980 and roll["category"] == "PLA"

    r = client.patch(f"/api/filaments/rolls/{code.lower()}", json={"remaining_g": 700}, headers=alice["headers"])
    assert r.json()["remaining_g"] == 700
    events = client.get(f"/api/filaments/rolls/{code}", headers=alice["headers"]).json()["events"]
    assert [e["kind"] for e in events] == ["weighed", "weighed", "setup", "created"]
    assert events[0]["by"] == "alice"

    # The empty-spool weight is offered again for the next roll of that SKU.
    r = client.post("/api/filaments/lookup", json={"text": "A00-K0-1.75-1000-SPL"}, headers=alice["headers"])
    assert r.json()["filament"]["spool_g"] == 250


def test_unknown_barcode_is_learned(client):
    alice = register(client, "alice")
    code = labels(client, alice, 1)[0]["code"]
    r = client.post("/api/filaments/lookup", json={"text": "0712345678901"}, headers=alice["headers"])
    assert r.json() == {"kind": "unknown", "barcode": "0712345678901", "bambu": False}
    client.patch(f"/api/filaments/rolls/{code}", json={"brand": "Polymaker", "material": "PLA Pro", "color_name": "Teal",
                                                         "color_hex": "#008080", "barcode": "0712345678901"},
                 headers=alice["headers"])
    r = client.post("/api/filaments/lookup", json={"text": "0712345678901"}, headers=alice["headers"])
    assert r.json()["kind"] == "filament" and r.json()["filament"]["brand"] == "Polymaker"


def test_add_roll_without_label_and_validation(client):
    alice = register(client, "alice")
    r = client.post("/api/filaments/rolls", json={"brand": "eSun", "material": "PETG", "remaining_g": 500},
                    headers=alice["headers"])
    assert r.status_code == 200 and r.json()["status"] == "storage" and r.json()["category"] == "PETG"
    assert client.patch(f"/api/filaments/rolls/{r.json()['code']}", json={"color_hex": "red"},
                        headers=alice["headers"]).status_code == 400
    assert client.get("/api/filaments/rolls/ZZZZZ", headers=alice["headers"]).status_code == 404
    assert client.get("/api/filaments/rolls").status_code == 401


def sync(client, user, trays, dev_id="DEV1", name="P1S Left"):
    r = client.post("/api/filaments/printers/sync", json={"printers": [
        {"dev_id": dev_id, "name": name, "model": "P1S", "trays": trays}]}, headers=user["headers"])
    assert r.status_code == 200, r.text
    return r.json()["updated"]


def test_load_into_printer_and_ams_sync(client):
    alice = register(client, "alice")
    a, b = (l["code"] for l in labels(client, alice, 2))
    black = filaments.parse_bambu("A00-K0-1.75-1000-SPL")
    for code in (a, b):
        client.patch(f"/api/filaments/rolls/{code}", json={**black, "remaining_g": 1000}, headers=alice["headers"])

    # Unknown printer first.
    assert client.patch(f"/api/filaments/rolls/{a}", json={"status": "printer", "printer_dev_id": "DEV1"},
                        headers=alice["headers"]).status_code == 400
    trays = [{"slot": "A1", "type": "PLA", "setting_id": "GFA00", "color": "000000FF", "remain": 80, "weight": 1000,
              "uuid": "AB12"},
             {"slot": "A2", "type": "PETG", "setting_id": "GFG00", "color": "FFFFFFFF", "remain": -1, "weight": 0, "uuid": ""}]
    sync(client, alice, trays)
    printers = client.get("/api/filaments/printers", headers=alice["headers"]).json()
    assert printers[0]["name"] == "P1S Left" and printers[0]["trays"][0]["color"] == "#000000"

    # Loaded without a slot: matched to the one tray with this filament and colour.
    r = client.patch(f"/api/filaments/rolls/{a}", json={"status": "printer", "printer_dev_id": "DEV1"}, headers=alice["headers"])
    assert r.json()["printer_name"] == "P1S Left"
    assert sync(client, alice, trays) == [a]
    roll = client.get(f"/api/filaments/rolls/{a}", headers=alice["headers"]).json()
    assert roll["ams_slot"] == "A1" and roll["remaining_g"] == 800 and roll["rfid_uuid"] == "AB12"
    assert roll["events"][0]["kind"] == "ams"
    # Same reading again: nothing changes.
    assert sync(client, alice, trays) == []
    trays[0]["remain"] = 75
    assert sync(client, alice, trays) == [a]

    # Loading roll b into A1 sends roll a back to storage.
    client.patch(f"/api/filaments/rolls/{b}", json={"status": "printer", "printer_dev_id": "DEV1", "ams_slot": "A1"},
                 headers=alice["headers"])
    assert client.get(f"/api/filaments/rolls/{a}", headers=alice["headers"]).json()["status"] == "storage"

    # The printer finds roll a's RFID spool in another printer: it follows.
    sync(client, alice, [{**trays[0], "slot": "B3"}], dev_id="DEV2", name="X1C")
    roll = client.get(f"/api/filaments/rolls/{a}", headers=alice["headers"]).json()
    assert roll["status"] == "printer" and roll["printer_dev_id"] == "DEV2" and roll["ams_slot"] == "B3"

    r = client.patch(f"/api/filaments/rolls/{a}", json={"status": "empty"}, headers=alice["headers"])
    assert r.json()["printer_dev_id"] == "" and r.json()["ams_slot"] == ""


def sso_env(monkeypatch):
    monkeypatch.setenv("KERMIT_SSO_VERIFY_URL", "http://dash/api/auth/verify")
    monkeypatch.setenv("KERMIT_SSO_LOGIN_URL", "http://apps.example.com/")
    monkeypatch.setenv("KERMIT_PUBLIC_URL", "http://apps.example.com/kermit")


def test_phone_site_signs_in_with_the_sso_cookie(client, monkeypatch):
    sso_env(monkeypatch)
    calls = []

    def handler(request: httpx.Request) -> httpx.Response:
        calls.append(request)
        ok = b'"good"' in request.content
        return httpx.Response(200, json={"valid": ok, "user": {"email": "sadi@example.com", "displayName": "Sadi"}})

    client.app.state.sso_transport = httpx.MockTransport(handler)
    client.cookies.set("wzmh_sso_token", "good")
    # Without the header, the cookie is not enough (a form on another site could send it).
    assert client.get("/api/filaments/rolls").status_code == 401
    r = client.get("/api/me", headers={"X-Kermit-Web": "1"})
    assert r.status_code == 200 and r.json()["display_name"] == "Sadi"
    client.get("/api/filaments/rolls", headers={"X-Kermit-Web": "1"})
    assert len(calls) == 1  # cached
    client.cookies.set("wzmh_sso_token", "bad")
    assert client.get("/api/me", headers={"X-Kermit-Web": "1"}).status_code == 401

    r = client.get("/api/auth/sso/web", params={"return_to": "http://evil.example/"}, follow_redirects=False)
    assert r.headers["location"].startswith("http://apps.example.com/?return_to=")
    assert "evil" not in r.headers["location"]


def test_phone_site_pages(client):
    assert client.get("/m", follow_redirects=False).headers["location"] == "m/"
    r = client.get("/m/")
    assert r.status_code == 200 and "static/app.js" in r.text
    assert client.get("/m/r/abcde", follow_redirects=False).headers["location"] == "../?r=ABCDE"
    assert client.get("/m/static/app.js").status_code == 200
    assert client.get("/m/static/zxing.min.js").status_code == 200
    assert client.get("/m/static/..%2Fapp.py").status_code == 404
    assert len(client.get("/api/filaments/catalog").json()) > 100


def test_changes_are_pushed_to_live_streams(client):
    import asyncio
    alice = register(client, "alice")
    q = asyncio.Queue()
    client.app.state.filament_listeners.add(q)
    code = labels(client, alice, 1)[0]["code"]
    client.patch(f"/api/filaments/rolls/{code}", json={"material": "PLA", "remaining_g": 10}, headers=alice["headers"])
    sync(client, alice, [])
    got = [q.get_nowait() for _ in range(q.qsize())]
    assert got == [{"type": "rolls", "codes": [code]}, {"type": "rolls", "codes": [code]}, {"type": "printers", "codes": []}]
    assert client.get("/api/filaments/stream").status_code == 401


def test_bambu_box_ean(client):
    alice = register(client, "alice")
    r = client.post("/api/filaments/lookup", json={"text": "6975337030041"}, headers=alice["headers"]).json()
    assert r["kind"] == "filament" and r["filament"]["material"] == "PLA Matte" and r["filament"]["color_name"] == "Ivory White"
    r = client.post("/api/filaments/lookup", json={"text": "6975337099990"}, headers=alice["headers"]).json()
    assert r["kind"] == "unknown" and r["bambu"] is True
    # The filament code printed on the box label names the filament.
    r = client.post("/api/filaments/lookup", json={"text": "11100"}, headers=alice["headers"]).json()
    assert r["filament"]["color_name"] == "Ivory White"
