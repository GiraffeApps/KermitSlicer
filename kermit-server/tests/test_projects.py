from .conftest import add_member, make_project, register


def test_project_crud(client):
    alice = register(client, "alice")
    pid = make_project(client, alice, "Farm A")
    projects = client.get("/api/projects", headers=alice["headers"]).json()
    assert [(p["id"], p["name"], p["role"], p["file_version"]) for p in projects] == [(pid, "Farm A", "owner", 0)]

    r = client.patch(f"/api/projects/{pid}", json={"description": "batch"}, headers=alice["headers"])
    assert r.status_code == 200 and r.json()["description"] == "batch" and r.json()["name"] == "Farm A"

    full = client.get(f"/api/projects/{pid}", headers=alice["headers"]).json()
    assert full["project"]["id"] == pid
    assert [(m["user_id"], m["role"]) for m in full["members"]] == [(alice["user"]["id"], "owner")]
    assert full["printers"] == [] and full["plates"] == []

    assert client.delete(f"/api/projects/{pid}", headers=alice["headers"]).status_code == 200
    assert client.get(f"/api/projects/{pid}", headers=alice["headers"]).status_code == 404


def test_roles(client):
    alice, bob, carol, dave = (register(client, n) for n in ("alice", "bob", "carol", "dave"))
    pid = make_project(client, alice)
    add_member(client, pid, alice, bob, "editor")
    add_member(client, pid, alice, carol, "viewer")

    assert client.get(f"/api/projects/{pid}", headers=dave["headers"]).status_code == 403
    assert client.get(f"/api/projects/{pid}", headers=carol["headers"]).status_code == 200
    assert client.patch(f"/api/projects/{pid}", json={"name": "x"}, headers=carol["headers"]).status_code == 403
    assert client.post(f"/api/projects/{pid}/plates", json={}, headers=carol["headers"]).status_code == 403
    assert client.put(f"/api/projects/{pid}/file", content=b"x", headers=carol["headers"]).status_code == 403
    assert client.patch(f"/api/projects/{pid}", json={"name": "Y"}, headers=bob["headers"]).status_code == 200
    assert client.delete(f"/api/projects/{pid}", headers=bob["headers"]).status_code == 403
    assert client.post(f"/api/projects/{pid}/members", json={"username": "dave", "role": "viewer"},
                       headers=bob["headers"]).status_code == 403
    assert client.get("/api/projects/999", headers=alice["headers"]).status_code == 404


def test_members(client):
    alice, bob, carol = (register(client, n) for n in ("alice", "bob", "carol"))
    pid = make_project(client, alice)
    r = client.post(f"/api/projects/{pid}/members", json={"username": "BOB", "role": "viewer"}, headers=alice["headers"])
    assert r.status_code == 200 and r.json()["role"] == "viewer" and r.json()["user"]["username"] == "bob"
    # Posting again changes the role.
    r = client.post(f"/api/projects/{pid}/members", json={"username": "bob", "role": "editor"}, headers=alice["headers"])
    assert r.json()["role"] == "editor"
    assert client.post(f"/api/projects/{pid}/members", json={"username": "ghost", "role": "editor"},
                       headers=alice["headers"]).status_code == 404
    assert client.post(f"/api/projects/{pid}/members", json={"username": "alice", "role": "viewer"},
                       headers=alice["headers"]).status_code == 400
    assert client.post(f"/api/projects/{pid}/members", json={"username": "carol", "role": "boss"},
                       headers=alice["headers"]).status_code == 422
    add_member(client, pid, alice, carol, "viewer")

    # A member cannot remove others but can leave; the owner cannot leave.
    bid, cid, aid = bob["user"]["id"], carol["user"]["id"], alice["user"]["id"]
    assert client.delete(f"/api/projects/{pid}/members/{cid}", headers=bob["headers"]).status_code == 403
    assert client.delete(f"/api/projects/{pid}/members/{bid}", headers=bob["headers"]).status_code == 200
    assert client.delete(f"/api/projects/{pid}/members/{aid}", headers=alice["headers"]).status_code == 400
    assert client.delete(f"/api/projects/{pid}/members/{cid}", headers=alice["headers"]).status_code == 200
    assert client.get(f"/api/projects/{pid}", headers=carol["headers"]).status_code == 403
    assert client.get("/api/projects", headers=bob["headers"]).json() == []


def test_printers(client):
    alice = register(client, "alice")
    pid = make_project(client, alice)
    base = f"/api/projects/{pid}/printers"
    r = client.post(base, json={"name": "X1C #1", "printer_model": "Bambu Lab X1 Carbon", "bed_width": 256,
                                "bed_depth": 256, "bed_height": 250, "print_host": "192.168.1.20"}, headers=alice["headers"])
    assert r.status_code == 200
    printer = r.json()
    assert printer["target_kind"] == "printer" and printer["bed_width"] == 256 and printer["project_id"] == pid
    assert client.post(base, json={"name": "bad", "target_kind": "nope"}, headers=alice["headers"]).status_code == 422
    r = client.patch(f"{base}/{printer['id']}", json={"name": "X1C A", "print_host": None}, headers=alice["headers"])
    assert r.json()["name"] == "X1C A" and r.json()["print_host"] is None and r.json()["bed_width"] == 256
    assert client.patch(f"{base}/{printer['id']}", json={"name": None}, headers=alice["headers"]).status_code == 400
    assert [p["id"] for p in client.get(base, headers=alice["headers"]).json()] == [printer["id"]]
    assert client.delete(f"{base}/{printer['id']}", headers=alice["headers"]).status_code == 200
    assert client.get(base, headers=alice["headers"]).json() == []
    assert client.delete(f"{base}/{printer['id']}", headers=alice["headers"]).status_code == 404


def test_plates(client):
    alice, bob = register(client, "alice"), register(client, "bob")
    pid = make_project(client, alice)
    add_member(client, pid, alice, bob, "editor")
    h = alice["headers"]
    printer = client.post(f"/api/projects/{pid}/printers",
                          json={"name": "P1", "bed_width": 220, "bed_depth": 230, "bed_height": 240}, headers=h).json()
    base = f"/api/projects/{pid}/plates"

    p0 = client.post(base, json={}, headers=h).json()
    assert p0["position"] == 0 and p0["name"] == "Plate 1" and p0["printed"] is False
    p1 = client.post(base, json={"target_kind": "printer", "printer_id": printer["id"]}, headers=h).json()
    assert p1["position"] == 1 and (p1["bed_width"], p1["bed_depth"], p1["bed_height"]) == (220, 230, 240)
    p2 = client.post(base, json={"target_kind": "printer", "printer_id": printer["id"], "bed_width": 100}, headers=h).json()
    assert p2["bed_width"] == 100 and p2["bed_depth"] == 230
    p3 = client.post(base, json={"target_kind": "type", "target_value": "CoreXY 256", "position": 7}, headers=h).json()
    assert p3["position"] == 7 and p3["bed_width"] is None
    assert client.post(base, json={"printer_id": 999}, headers=h).status_code == 400

    # Re-targeting an existing plate at the printer copies its bed.
    r = client.patch(f"{base}/{p0['id']}", json={"target_kind": "printer", "printer_id": printer["id"]}, headers=h)
    assert r.json()["bed_width"] == 220

    # printed flag
    r = client.patch(f"{base}/{p0['id']}", json={"printed": True}, headers=bob["headers"])
    plate = r.json()
    assert plate["printed"] is True and plate["printed_by"] == bob["user"]["id"] and plate["printed_at"]
    r = client.patch(f"{base}/{p0['id']}", json={"printed": True}, headers=h)
    assert r.json()["printed_by"] == bob["user"]["id"]  # already printed: unchanged
    r = client.patch(f"{base}/{p0['id']}", json={"printed": False}, headers=h)
    assert r.json()["printed"] is False and r.json()["printed_by"] is None and r.json()["printed_at"] is None

    # Deleting the printer detaches plates aimed at it.
    client.delete(f"/api/projects/{pid}/printers/{printer['id']}", headers=h)
    plates = client.get(base, headers=h).json()
    assert [p["position"] for p in plates] == [0, 1, 2, 7]
    assert all(p["printer_id"] is None for p in plates)
    assert client.delete(f"{base}/{p3['id']}", headers=h).status_code == 200
    assert len(client.get(base, headers=h).json()) == 3


def test_file_upload_download_conflict(client):
    alice = register(client, "alice")
    pid = make_project(client, alice)
    h = alice["headers"]
    url = f"/api/projects/{pid}/file"
    assert client.get(url, headers=h).status_code == 404

    r = client.put(url, content=b"PK\x03\x04first", headers=h)
    assert r.status_code == 200 and r.json() == {"version": 1}
    r = client.get(url, headers=h)
    assert r.content == b"PK\x03\x04first" and r.headers["X-Kermit-File-Version"] == "1"
    assert r.headers["content-type"] == "application/octet-stream"

    r = client.put(url, content=b"second", headers={**h, "X-Kermit-Base-Version": "1"})
    assert r.json() == {"version": 2}
    r = client.put(url, content=b"stale", headers={**h, "X-Kermit-Base-Version": "1"})
    assert r.status_code == 409 and r.json()["version"] == 2 and r.json()["detail"]
    assert client.get(url, headers=h).content == b"second"
    assert client.get(f"/api/projects/{pid}", headers=h).json()["project"]["file_version"] == 2


def test_file_size_limit(make_client):
    client = make_client(max_file_mb=1)
    alice = register(client, "alice")
    pid = make_project(client, alice)
    r = client.put(f"/api/projects/{pid}/file", content=b"x" * (1024 * 1024 + 1), headers=alice["headers"])
    assert r.status_code == 413


def test_presets(client):
    alice, carol = register(client, "alice"), register(client, "carol")
    pid = make_project(client, alice)
    add_member(client, pid, alice, carol, "viewer")
    h = alice["headers"]
    base = f"/api/projects/{pid}/presets"
    body = {"layer_height": "0.2", "inherits": "0.20mm Standard"}
    r = client.put(f"{base}/print/My 0.2mm", json=body, headers=h)
    assert r.status_code == 200 and r.json()["name"] == "My 0.2mm" and r.json()["preset_type"] == "print"
    client.put(f"{base}/filament/PLA%2FBasic", json={"a": 1}, headers=h)
    assert client.get(f"{base}/print/My 0.2mm", headers=carol["headers"]).json() == body
    assert client.get(f"{base}/filament/PLA/Basic", headers=h).json() == {"a": 1}
    listed = client.get(base, headers=h).json()
    assert [(p["preset_type"], p["name"]) for p in listed] == [("filament", "PLA/Basic"), ("print", "My 0.2mm")]
    assert all(p["updated_at"] for p in listed)

    assert client.put(f"{base}/sla/x", json={}, headers=h).status_code == 400
    assert client.put(f"{base}/print/{'n' * 129}", json={}, headers=h).status_code == 400
    assert client.put(f"{base}/print/bad", content=b"{nope", headers=h).status_code == 400
    assert client.put(f"{base}/print/x", json={}, headers=carol["headers"]).status_code == 403
    assert client.delete(f"{base}/print/My 0.2mm", headers=h).status_code == 200
    assert client.get(f"{base}/print/My 0.2mm", headers=h).status_code == 404
    assert client.delete(f"{base}/print/My 0.2mm", headers=h).status_code == 404
