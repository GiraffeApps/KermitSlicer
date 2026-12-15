import json

import pytest
from starlette.websockets import WebSocketDisconnect

from .conftest import add_member, make_project, register

IDENTITY = [1.0, 0, 0, 0, 0, 1.0, 0, 0, 0, 0, 1.0, 0, 10.0, 20.0, 0, 1.0]


def connect(client, pid, who):
    return client.websocket_connect(f"/ws/projects/{pid}?token={who['token']}")


def recv(ws, expected_type):
    msg = ws.receive_json()
    assert msg["type"] == expected_type, msg
    return msg


def close_code(ws) -> int:
    with pytest.raises(WebSocketDisconnect) as exc:
        ws.receive_json()
    return exc.value.code


@pytest.fixture
def team(client):
    alice, bob, carol = (register(client, n) for n in ("alice", "bob", "carol"))
    pid = make_project(client, alice)
    add_member(client, pid, alice, bob, "editor")
    add_member(client, pid, alice, carol, "viewer")
    return pid, alice, bob, carol


def test_presence_ops_and_meta(client, team):
    pid, alice, bob, carol = team
    with connect(client, pid, alice) as wa:
        welcome = recv(wa, "welcome")
        assert welcome["you"]["user"]["id"] == alice["user"]["id"] and welcome["you"]["session_id"]
        assert welcome["peers"] == [] and welcome["file_version"] == 0 and welcome["seq"] == 0 and welcome["state"] == []
        sa = welcome["you"]["session_id"]
        wa.send_json({"type": "hello", "client": "KermitSlicer 0.1"})
        wa.send_json({"type": "cursor", "pos": [1.5, 2.5, 0], "plate": 0})
        wa.send_json({"type": "selection", "objects": [3]})
        wa.send_json({"type": "ping"})
        recv(wa, "pong")  # the frames above are handled in order

        with connect(client, pid, bob) as wb:
            wel = recv(wb, "welcome")
            sb = wel["you"]["session_id"]
            assert wel["peers"] == [{"session_id": sa, "user": alice["user"],
                                     "cursor": {"pos": [1.5, 2.5, 0], "plate": 0}, "selection": [3]}]
            join = recv(wa, "peer_join")
            assert join["peer"]["session_id"] == sb and join["peer"]["user"]["id"] == bob["user"]["id"]
            assert join["peer"]["cursor"] is None and join["peer"]["selection"] == []

            wa.send_json({"type": "cursor", "pos": [5, 6, 7], "plate": 1})
            assert recv(wb, "cursor") == {"type": "cursor", "session_id": sa, "pos": [5, 6, 7], "plate": 1}
            wb.send_json({"type": "selection", "objects": [0, 2]})
            assert recv(wa, "selection") == {"type": "selection", "session_id": sb, "objects": [0, 2]}

            op = {"kind": "transform", "object": 0, "instances": [IDENTITY]}
            wa.send_json({"type": "op", "client_seq": 1, "file_version": 0, "op": op})
            assert recv(wa, "ack") == {"type": "ack", "client_seq": 1, "seq": 1}
            assert recv(wb, "op") == {"type": "op", "seq": 1, "session_id": sa, "user_id": alice["user"]["id"],
                                      "file_version": 0, "op": op}
            wb.send_json({"type": "op", "client_seq": 9, "file_version": 0,
                          "op": {"kind": "config", "scope": "print", "values": {"layer_height": "0.16"}}})
            assert recv(wb, "ack")["seq"] == 2
            assert recv(wa, "op")["op"]["values"] == {"layer_height": "0.16"}

            # Stale file version and malformed ops are refused.
            wb.send_json({"type": "op", "client_seq": 10, "file_version": 5,
                          "op": {"kind": "rename", "object": 0, "name": "x"}})
            assert recv(wb, "nack") == {"type": "nack", "client_seq": 10, "reason": "stale file_version"}
            for bad in [{"kind": "transform", "object": 0, "instances": [[1, 2, 3]]},
                        {"kind": "config", "scope": "sla", "values": {"a": "b"}},
                        {"kind": "object_config", "object": -1, "values": {"a": "b"}},
                        {"kind": "rename", "object": 0},
                        {"kind": "explode"}]:
                wb.send_json({"type": "op", "client_seq": 11, "file_version": 0, "op": bad})
                assert recv(wb, "nack")["client_seq"] == 11

            # REST mutations reach the room as meta events.
            r = client.patch(f"/api/projects/{pid}", json={"name": "Renamed"}, headers=bob["headers"])
            assert r.status_code == 200
            for ws in (wa, wb):
                meta = recv(ws, "meta")
                assert meta["kind"] == "project" and meta["data"]["name"] == "Renamed"
            client.post(f"/api/projects/{pid}/plates", json={"name": "P"}, headers=alice["headers"])
            for ws in (wa, wb):
                meta = recv(ws, "meta")
                assert meta["kind"] == "plates" and [p["name"] for p in meta["data"]] == ["P"]
            client.put(f"/api/projects/{pid}/presets/print/fast", json={"x": "1"}, headers=alice["headers"])
            assert recv(wa, "meta")["data"][0]["name"] == "fast"
            assert recv(wb, "meta")["kind"] == "presets"

            # A viewer sees everything, can point and select, but cannot edit.
            with connect(client, pid, carol) as wc:
                wel = recv(wc, "welcome")
                assert wel["seq"] == 2 and [o["seq"] for o in wel["state"]] == [1, 2]
                assert {p["session_id"] for p in wel["peers"]} == {sa, sb}
                sc = wel["you"]["session_id"]
                recv(wa, "peer_join"), recv(wb, "peer_join")
                wc.send_json({"type": "op", "client_seq": 1, "file_version": 0,
                              "op": {"kind": "rename", "object": 0, "name": "x"}})
                assert recv(wc, "nack")["reason"].startswith("forbidden")
                wc.send_json({"type": "cursor", "pos": [0, 0, 0], "plate": None})
                assert recv(wa, "cursor")["session_id"] == sc
                assert recv(wb, "cursor")["session_id"] == sc
            assert recv(wa, "peer_leave") == {"type": "peer_leave", "session_id": sc}
            assert recv(wb, "peer_leave") == {"type": "peer_leave", "session_id": sc}
        assert recv(wa, "peer_leave") == {"type": "peer_leave", "session_id": sb}


def test_op_log_replay_restart_and_reset(make_client):
    client = make_client()
    alice, bob = register(client, "alice"), register(client, "bob")
    pid = make_project(client, alice)
    add_member(client, pid, alice, bob, "editor")
    client.put(f"/api/projects/{pid}/file", content=b"v1", headers=alice["headers"])

    with connect(client, pid, alice) as wa:
        assert recv(wa, "welcome")["file_version"] == 1
        for i in range(3):
            wa.send_json({"type": "op", "client_seq": i, "file_version": 1,
                          "op": {"kind": "rename", "object": i, "name": f"part {i}"}})
            recv(wa, "ack")

    # A new server on the same database replays the persisted log.
    client2 = make_client()
    with connect(client2, pid, bob) as wb:
        wel = recv(wb, "welcome")
        assert wel["file_version"] == 1 and wel["seq"] == 3
        assert [(o["seq"], o["user_id"], o["file_version"], o["op"]["name"]) for o in wel["state"]] == [
            (1, alice["user"]["id"], 1, "part 0"), (2, alice["user"]["id"], 1, "part 1"), (3, alice["user"]["id"], 1, "part 2")]

        # Uploading a new file clears the log and tells the room.
        r = client2.put(f"/api/projects/{pid}/file", content=b"v2", headers={**alice["headers"], "X-Kermit-Base-Version": "1"})
        assert r.json() == {"version": 2}
        assert recv(wb, "meta") == {"type": "meta", "kind": "file", "data": {"version": 2, "updated_by": alice["user"]["id"]}}
        wb.send_json({"type": "op", "client_seq": 1, "file_version": 1, "op": {"kind": "rename", "object": 0, "name": "x"}})
        assert recv(wb, "nack")["reason"] == "stale file_version"
        wb.send_json({"type": "op", "client_seq": 2, "file_version": 2, "op": {"kind": "rename", "object": 0, "name": "y"}})
        assert recv(wb, "ack")["seq"] == 4  # seq keeps counting across file versions

    with connect(client2, pid, alice) as wa:
        wel = recv(wa, "welcome")
        assert wel["file_version"] == 2 and [o["op"]["name"] for o in wel["state"]] == ["y"]
    client3 = make_client()
    with connect(client3, pid, alice) as wa:
        assert [o["seq"] for o in recv(wa, "welcome")["state"]] == [4]


def test_connect_refused(client, team):
    pid, alice, bob, carol = team
    outsider = register(client, "dave")
    with client.websocket_connect(f"/ws/projects/{pid}?token=garbage") as ws:
        assert close_code(ws) == 4401
    with client.websocket_connect(f"/ws/projects/{pid}") as ws:
        assert close_code(ws) == 4401
    with connect(client, 999, alice) as ws:
        assert close_code(ws) == 4404
    with connect(client, pid, outsider) as ws:
        assert close_code(ws) == 4403


def test_removed_member_and_deleted_project_are_disconnected(client, team):
    pid, alice, bob, carol = team
    with connect(client, pid, alice) as wa, connect(client, pid, bob) as wb:
        recv(wa, "welcome"), recv(wb, "welcome"), recv(wa, "peer_join")
        client.delete(f"/api/projects/{pid}/members/{bob['user']['id']}", headers=alice["headers"])
        assert recv(wa, "meta")["kind"] == "members"
        assert recv(wb, "meta")["kind"] == "members"
        assert close_code(wb) == 4403
        assert recv(wa, "peer_leave")["type"] == "peer_leave"

        client.delete(f"/api/projects/{pid}", headers=alice["headers"])
        assert recv(wa, "meta")["data"] == {"id": pid, "deleted": True}
        assert close_code(wa) == 4404


def test_role_change_applies_to_open_session(client, team):
    pid, alice, bob, carol = team
    with connect(client, pid, carol) as wc:
        recv(wc, "welcome")
        add_member(client, pid, alice, carol, "editor")
        assert recv(wc, "meta")["kind"] == "members"
        wc.send_json({"type": "op", "client_seq": 1, "file_version": 0, "op": {"kind": "rename", "object": 0, "name": "a"}})
        assert recv(wc, "ack")["seq"] == 1


@pytest.mark.parametrize("frame, code", [
    ("not json", 1008),
    ("[1, 2]", 1008),
    (json.dumps({"type": "cursor", "pos": "here"}), 1008),
    (json.dumps({"type": "selection", "objects": [-1]}), 1008),
    (json.dumps({"type": "cursor", "pos": [0, 0, 0], "pad": "x" * (256 * 1024)}), 1009),
    (json.dumps({"type": "preview"}), 1008),
    (json.dumps({"type": "preview", "objects": [{"object": 0, "instances": []}]}), 1008),
    (json.dumps({"type": "preview", "objects": [{"object": -1, "instances": [IDENTITY]}]}), 1008),
    (json.dumps({"type": "preview", "objects": [{"object": 0, "instances": [IDENTITY[:15]]}]}), 1008),
    ('{"type": "preview", "objects": [{"object": 0, "instances": [[NaN' + ', 0' * 15 + ']]}]}', 1008),
    (json.dumps({"type": "preview", "objects": [{"object": i, "instances": [IDENTITY]} for i in range(65)]}), 1008),
])
def test_misbehaving_client_is_dropped(client, team, frame, code):
    pid, alice, bob, carol = team
    with connect(client, pid, alice) as wa:
        recv(wa, "welcome")
        wa.send_text(frame)
        assert close_code(wa) == code


def test_unknown_frame_types_are_ignored(client, team):
    pid, alice, bob, carol = team
    with connect(client, pid, alice) as wa:
        recv(wa, "welcome")
        wa.send_json({"type": "future_feature"})
        wa.send_json({"type": "ping"})
        recv(wa, "pong")


def test_idle_socket_is_closed(make_client):
    client = make_client(ws_idle_seconds=0.3)
    alice = register(client, "alice")
    pid = make_project(client, alice)
    with connect(client, pid, alice) as wa:
        recv(wa, "welcome")
        assert close_code(wa) == 4408


def test_preview_is_relayed_but_not_stored(client, team):
    pid, alice, bob, carol = team
    with connect(client, pid, alice) as wa, connect(client, pid, bob) as wb, connect(client, pid, carol) as wc:
        sa = recv(wa, "welcome")["you"]["session_id"]
        recv(wb, "welcome"), recv(wc, "welcome")
        recv(wa, "peer_join"), recv(wa, "peer_join"), recv(wb, "peer_join")

        objects = [{"object": i, "instances": [IDENTITY, IDENTITY]} for i in range(64)]
        wa.send_json({"type": "preview", "objects": [{**objects[0], "extra": 1}] + objects[1:]})
        for ws in (wb, wc):
            assert recv(ws, "preview") == {"type": "preview", "session_id": sa, "file_version": 0, "objects": objects}
        wa.send_json({"type": "ping"})
        recv(wa, "pong")  # the sender gets no echo

        # A viewer's preview is ignored, even a malformed one, and the socket stays open.
        wc.send_json({"type": "preview", "objects": objects[:1]})
        wc.send_json({"type": "preview", "objects": "bad"})
        wc.send_json({"type": "ping"})
        recv(wc, "pong")
        wa.send_json({"type": "ping"})
        recv(wa, "pong")  # nothing from carol arrived before this

    with connect(client, pid, alice) as wa:
        wel = recv(wa, "welcome")
        assert wel["seq"] == 0 and wel["state"] == []


def test_config_op_keeps_the_printer_it_belongs_to():
    from kermit_server.realtime import validate_op

    values = {"nozzle_diameter": "0.6"}
    op = validate_op({"kind": "config", "scope": "printer", "printer": "Voron 2.4 350", "values": values})
    assert op == {"kind": "config", "scope": "printer", "printer": "Voron 2.4 350", "values": values}
    # Older clients send no printer; a printer that isn't a string is dropped, not refused.
    assert "printer" not in validate_op({"kind": "config", "scope": "print", "values": values})
    assert "printer" not in validate_op({"kind": "config", "scope": "printer", "printer": 7, "values": values})
