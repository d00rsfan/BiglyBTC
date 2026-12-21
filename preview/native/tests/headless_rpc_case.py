# SPDX-License-Identifier: GPL-2.0-or-later
from contextlib import contextmanager
import base64
import hashlib
import http.client
import json
import os
from pathlib import Path
import socket
import subprocess
import sys
import tempfile
import time


def bencode(value):
    if isinstance(value, int):
        return f"i{value}e".encode()
    if isinstance(value, dict):
        pairs = (bencode(key) + bencode(value[key]) for key in sorted(value))
        return b"d" + b"".join(pairs) + b"e"
    if isinstance(value, list):
        return b"l" + b"".join(bencode(item) for item in value) + b"e"
    raw = value.encode() if isinstance(value, str) else value
    return str(len(raw)).encode() + b":" + raw


def reserve_port():
    with socket.socket() as sock:
        sock.bind(("127.0.0.1", 0))
        return sock.getsockname()[1]


def profile_settings(rpc_port, peer_port):
    defaults = {
        key: 0
        for key in (
            "Download History Enabled", "peercontrol.udp.public.enable", "Plugin.DHT.dht.enabled",
            "Plugin.mldht.enable", "PluginInfo.mldht.enabled", "Peer Source Selection Default.DHT",
            "Peer Source Selection Default.Tracker", "Peer Source Selection Default.PeerExchange",
            "Plugin.UPnP.upnp.enable", "Plugin.UPnP.natpmp.enable", "IPV6 Enable Support",
        )
    }
    defaults.update({
        "Bind IP": "127.0.0.1", "Enforce Bind IP": 1, "TCP.Listen.Port.Enable": 1,
        "TCP.Listen.Port": peer_port, "UDP.Listen.Port": peer_port, "UDP.NonData.Listen.Port": peer_port,
        "PluginInfo.xmwebui.enabled": 1, "Plugin.xmwebui.Enable": 1, "Plugin.xmwebui.Port": rpc_port,
        "Plugin.xmwebui.Protocol": "HTTP", "Plugin.xmwebui.Mode": "Full", "Plugin.xmwebui.Password Enable": 0,
        "Plugin.xmwebui.User": "rpc-fixture", "Plugin.xmwebui.Password": hashlib.sha1(b"profile-token").digest(),
    })
    return defaults


def rpc(port, payload, token=None, auth=True):
    headers = {"Content-Type": "application/json"}
    if auth:
        headers["Authorization"] = "Basic " + base64.b64encode(b"rpc-fixture:profile-token").decode()
    if token:
        headers["X-Transmission-Session-Id"] = token
    conn = http.client.HTTPConnection("127.0.0.1", port, timeout=2)
    try:
        conn.request("POST", "/transmission/rpc", json.dumps(payload), headers)
        response = conn.getresponse()
        return response.status, response.getheader("X-Transmission-Session-Id"), response.read()
    finally:
        conn.close()


def wait_for_token(process, port):
    end = time.monotonic() + 15
    while time.monotonic() < end and process.poll() is None:
        try:
            status, token, _ = rpc(port, {})
        except OSError:
            time.sleep(0.05)
            continue
        assert status == 409 and token
        return token
    raise AssertionError("The saved loopback RPC listener did not start")


def simple_api(port, target, method="GET", headers=None):
    conn = http.client.HTTPConnection("127.0.0.1", port, timeout=2)
    try:
        conn.request(method, target, headers=headers or {})
        response = conn.getresponse()
        return response.status, response.getheader("Content-Type"), response.read()
    finally:
        conn.close()


def check_simple_api(app, scratch, env, port, peer_port):
    profile = scratch / "simple-api-profile"
    profile.mkdir(mode=0o700)
    settings = {key: value for key, value in profile_settings(port, peer_port).items() if "xmwebui" not in key}
    prefix = "Plugin.azintsimpleapi."
    settings.update({prefix + "Port": port, prefix + "apikey": "isolated-profile-token"})
    config = profile / "biglybt.config"
    config.write_bytes(bencode(settings))
    command = [app, "--headless-simple-api", str(profile)]
    refused = subprocess.run(command, env=env, capture_output=True, timeout=15)
    assert refused.returncode == 1 and b"Enable the saved Simple API listener" in refused.stderr, refused
    assert not (profile / "downloads.config").exists()

    settings[prefix + "Enable"] = 1
    config.write_bytes(bencode(settings))
    payload = b"owned fixture bytes"
    name = "simple-api.bin"
    data_path = scratch / "mapped-simple-api.bin"
    data_path.write_bytes(payload)
    info = {"length": len(payload), "name": name, "piece length": 16384, "pieces": hashlib.sha1(payload).digest()}
    hash_bytes = hashlib.sha1(bencode(info)).digest()
    info_hash = hash_bytes.hex().upper()
    (profile / "active").mkdir()
    state = profile / "active" / (info_hash + ".dat")
    state.write_bytes(bencode({"info": info, "attributes": {
        "networks": ["Public"], "storetypes": ["L"], "filedownloaded": {"downloaded": [len(payload)]},
        "filelinks2": [f"0\n{scratch / name}\n{data_path}"],
    }}))
    (profile / "downloads.config").write_bytes(bencode({"downloads": [{
        "torrent_hash": hash_bytes, "torrent": str(state), "save_dir": str(scratch), "save_file": name,
        "persistent": 1, "state": 70, "position": 1, "file_priorities": [1],
    }]}))
    (profile / "tag.config").write_bytes(bencode({
        "3": {"1": {"n": "Simple API tag", "o": [base64.b32encode(hash_bytes)]}},
    }))
    archived_hash = b"a" * 20
    archived_path = str(scratch / "archived.bin")
    archived = {"hash": archived_hash, "name": "Archived fixture", "l": archived_path,
                "dt": 5000, "dc": 3100, "s": 4096, "t": ["Archive tag"]}
    prior_archive = dict(archived, hash=b"b" * 20, name="Previous archive", dt=4000)
    prior_archive.pop("t")
    history = {"u": 20, "h": hash_bytes, "n": name, "s": str(data_path),
               "a": 1200, "c": -1, "r": -1, "z": len(payload)}
    dead = {"u": 21, "h": archived_hash, "n": "Archived fixture", "s": archived_path,
            "a": 2300, "c": 3100, "r": 4200, "z": 4096, "t": ["History tag"]}
    saved_sources = {
        profile / "dlarchive.config": bencode({"stubs": [prior_archive, archived]}),
        profile / "dlhistorya.config": bencode({"records": [history]}),
        profile / "dlhistoryd.config": bencode({"records": [dead]}),
    }
    for path, contents in saved_sources.items():
        path.write_bytes(contents)
    subscription_id, file_stem, saved_subscription, definition = (
        Path(__file__).with_name("fixtures") / "subscription-rpc-edit.hex"
    ).read_text().splitlines()[:4]
    (profile / "subscriptions.config").write_bytes(bytes.fromhex(saved_subscription))
    subscriptions = profile / "subs"
    subscriptions.mkdir()
    (subscriptions / (file_stem + ".biglybt")).write_bytes(bytes.fromhex(definition))
    result_path = subscriptions / (file_stem + ".results")
    keys = [b"owned-res1", b"owned-res2", b"owned-res3"]
    result_ids = [base64.b32encode(key).decode() for key in keys]
    rows = [
        {"key": keys[0], "read": 0, "result_json": '{"n":"First","opaque":"preserved"}'},
        {"key": keys[1], "read": 0, "result_json": '{"n":"Second"}'},
        {"key": keys[2], "read": 0, "deleted": 1, "dls": int(time.time() // 86400)},
    ]
    initial_results = bencode({"results": rows})
    result_path.write_bytes(initial_results)
    with running(command, env) as process:
        end = time.monotonic() + 15
        query = "/?ApiKey=isolated%2Dprofile%2Dtoken&MeThoD=TeSt"
        while time.monotonic() < end and process.poll() is None:
            try:
                code, _, body = simple_api(port, query)
                assert code == 200 and body == b"OK"
                break
            except OSError:
                time.sleep(0.05)
        else:
            raise AssertionError("The saved Simple API listener did not start")
        assert simple_api(port, "/?method=test")[0] == 403
        assert simple_api(port, "/?method=test&apikey=wrong")[0] == 403
        assert simple_api(port, query + "&apikey=wrong")[0] == 400
        assert simple_api(port, query, headers={"Origin": "http://fixture.invalid"})[0] == 403
        assert simple_api(port, query, headers={"Host": "fixture.invalid"})[0] == 400
        assert simple_api(port, query, method="POST")[0] == 405
        code, mime, body = simple_api(port, "/?apikey=isolated-profile-token&method=listdownloads")
        assert code == 200 and mime == "application/json; charset=UTF-8", (code, mime, body)
        assert json.loads(body) == [{
            "DisplayName": name, "InfoHash": info_hash, "SavePath": str(data_path),
            "SavePathType": "File", "Tags": ["Simple API tag"],
        }], body
        file_query = "/?apikey=isolated-profile-token&method=listfiles"
        extended_hash = hash_bytes + bytes(range(12))
        for identity in (info_hash, base64.b32encode(hash_bytes).decode().lower(),
                         extended_hash.hex(), base64.b32encode(extended_hash).decode().rstrip("=")):
            code, mime, body = simple_api(port, file_query + "&hash=" + identity)
            assert code == 200 and mime == "application/json; charset=UTF-8", (code, mime, body)
            assert json.loads(body) == [{
                "Index": 0, "Size": len(payload), "Downloaded": len(payload), "Name": name,
                "RelativePath": name, "DataPath": str(data_path), "IsPad": False,
                "IsSkipped": False, "Priority": 1,
            }], body
        assert simple_api(port, file_query + "&hash=invalid")[0] == 400
        assert simple_api(port, file_query + "&hash=" + "A" * 51 + "0")[0] == 400
        assert simple_api(port, file_query + "&hash=" + info_hash + "&calc_root_hashes=true")[0] == 501
        code, mime, body = simple_api(port, "/?apikey=isolated-profile-token&method=listarchiveddownloads")
        assert code == 200 and mime == "application/json; charset=UTF-8", (code, mime, body)
        records = json.loads(body)
        assert [row["AddTime"] for row in records] == [5000, 4000]
        archive_fields = {"DisplayName": "Archived fixture", "InfoHash": archived_hash.hex().upper(),
                          "SavePath": archived_path, "AddTime": 5000, "CompleteTime": 3100,
                          "Size": 4096, "Tags": ["Archive tag"]}
        assert records[0] == archive_fields, records
        assert "Tags" not in records[1], records
        code, mime, body = simple_api(port, "/?apikey=isolated-profile-token&method=listdownloadhistory")
        assert code == 200 and mime == "application/json; charset=UTF-8", (code, mime, body)
        records = json.loads(body)
        assert records == [
            dict(archive_fields, AddTime=2300, RemoveTime=4200, ArchiveTime=5000, Tags=["History tag"]),
            {"DisplayName": name, "InfoHash": info_hash, "SavePath": str(data_path),
             "AddTime": 1200, "CompleteTime": 0, "RemoveTime": 0, "ArchiveTime": 0, "Size": len(payload), "Tags": []},
        ], records
        assert all(path.read_bytes() == contents for path, contents in saved_sources.items())
        assert not (scratch / name).exists() and data_path.read_bytes() == payload
        category = "/?apikey=isolated-profile-token&method=setcategory&hash="
        assign = category + info_hash
        original = state.read_bytes()
        definitions = profile / "categories.config"
        previous = definitions.read_bytes() if definitions.exists() else None
        assert simple_api(port, assign.replace("isolated-profile-token", "wrong") + "&category=News")[0] == 403
        assert simple_api(port, category + extended_hash.hex() + "&category=Books")[0] == 404
        assert simple_api(port, assign)[0] == 500
        for invalid in ("__all__", "x%00", "%FF", "%GG", "x&category=y", "%20"):
            assert simple_api(port, assign + "&category=" + invalid)[0] == 400
        assert state.read_bytes() == original
        assert (definitions.read_bytes() if definitions.exists() else None) == previous
        alternate = category.replace("setcategory", "AddCategory") + base64.b32encode(hash_bytes).decode().lower()
        code, _, body = simple_api(port, alternate + "&tag=Caf%C3%A9+News&category=Other")
        assert code == 200 and body == b"", (code, body)
        encoded = bencode("Café News")
        assigned = state.read_bytes()
        assert b"8:category" + encoded in assigned and encoded in definitions.read_bytes()
        assert b"Other" not in definitions.read_bytes()
        prior = state.stat().st_ino, definitions.stat().st_ino
        assert simple_api(port, assign + "&category=Caf%C3%A9+News")[0] == 200
        assert prior == (state.stat().st_ino, definitions.stat().st_ino)
        assert simple_api(port, assign + "&category=Books")[0] == 200
        assert b"8:category5:Books" in state.read_bytes()
        assert simple_api(port, assign + "&category=")[0] == 200
        assert state.read_bytes() == original
        assert encoded in definitions.read_bytes() and b"5:Books" in definitions.read_bytes()
        assert data_path.read_bytes() == payload
        add_tag = assign.replace("setcategory", "addtag")
        remove_tag = assign.replace("setcategory", "removetag")
        tag_path = profile / "tag.config"
        original_tags = tag_path.read_bytes()
        assert simple_api(port, add_tag.replace("isolated-profile-token", "wrong") + "&tag=New")[0] == 403
        assert simple_api(port, remove_tag + "&category=Simple+API+tag")[0] == 500
        assert simple_api(port, remove_tag + "&tag=not-found")[0] == 500
        for bad in ("", "%00", "%0A", "%ff", "Hi&tag=Other"):
            assert simple_api(port, add_tag + "&tag=" + bad)[0] == 400
        assert tag_path.read_bytes() == original_tags

        def current_tags():
            status, _, raw = simple_api(port, "/?apikey=isolated-profile-token&method=listdownloads")
            assert status == 200, raw
            return sorted(json.loads(raw)[0]["Tags"])

        label = "&tag=Caf%C3%A9+tag"
        code, _, body = simple_api(port, add_tag + label + "&category=Ignored")
        assert code == 200 and body == b"", (code, body)
        assert current_tags() == ["Café tag", "Simple API tag"], current_tags()
        assert b"Ignored" not in tag_path.read_bytes()
        for url, expected in ((add_tag + label, ["Café tag", "Simple API tag"]),
                              (remove_tag + label, ["Simple API tag"]),
                              (add_tag + "&category=Caf%C3%A9+tag", ["Café tag", "Simple API tag"])):
            assert simple_api(port, url)[0] == 200
            assert current_tags() == expected, current_tags()
            saved_tag_file = tag_path.stat().st_ino, tag_path.read_bytes()
            assert simple_api(port, url)[0] == 200
            assert saved_tag_file == (tag_path.stat().st_ino, tag_path.read_bytes())
        assert state.read_bytes() == original and data_path.read_bytes() == payload
        mark = "/?method=markresultsread&apikey="
        authorized = mark + "isolated-profile-token"
        subscription = "&subscription_id=" + subscription_id
        single = "&subscription_result_id=" + result_ids[0].lower()
        multiple = "&subscription_result_ids=%20" + result_ids[1] + "%20," + result_ids[2] + ",missing"
        assert simple_api(port, mark + "wrong" + subscription + single)[0] == 403
        assert simple_api(port, authorized + single)[0] == 500
        assert simple_api(port, authorized + subscription)[0] == 500
        assert simple_api(port, authorized + "&subscription_id=missing" + single)[0] == 500
        assert result_path.read_bytes() == initial_results
        code, _, body = simple_api(port, authorized + subscription + single + multiple)
        assert code == 200 and body == b"", (code, body)
        rows[0]["read"] = 1
        assert result_path.read_bytes() == bencode({"results": rows})
        assert simple_api(port, authorized + subscription + multiple + "," + result_ids[1])[0] == 200
        rows[1]["read"] = 1
        expected_results = bencode({"results": rows})
        assert result_path.read_bytes() == expected_results
        assert simple_api(port, authorized + subscription + single)[0] == 200
        assert result_path.read_bytes() == expected_results
        assert simple_api(port, "/?apikey=wrong&method=shutdown")[0] == 403
        assert simple_api(port, "/?apikey=isolated-profile-token&method=update")[0] == 501
        code, _, body = simple_api(port, "/?apikey=isolated-profile-token&method=shutdown")
        assert code == 200 and body == b"", (code, body)
        assert process.wait(timeout=15) == 0
    assert result_path.read_bytes() == expected_results
    # Wait for actual ownership so the test cannot pass in the window
    # between opening the listener and admitting a non-stopped download.
    live = scratch / "simple-api-live"
    (live / "active").mkdir(parents=True, mode=0o700)
    (live / "biglybt.config").write_bytes(bencode(settings))
    live_state = live / "active" / (info_hash + ".dat")
    (scratch / name).write_bytes(payload)
    live_state.write_bytes(bencode({
        "info": info, "attributes": {"networks": ["Public"], "storetypes": ["L"]},
        "resume": {"data": {"valid": 1, "blocks": {}, "resume data": b"\x01"}},
    }))
    (live / "downloads.config").write_bytes(bencode({"downloads": [{
        "torrent_hash": hash_bytes, "torrent": str(live_state), "save_dir": str(scratch), "save_file": name,
        "persistent": 1, "state": 0, "forceStart": 1, "position": 1, "file_priorities": [1],
        "completedbytes": len(payload),
    }]}))
    log_path = scratch / "live-category.log"
    with running([app, "--headless-simple-api", str(live)], env, log_path) as process:
        end = time.monotonic() + 15
        while time.monotonic() < end and process.poll() is None:
            if b"torrent.admitted" in log_path.read_bytes():
                try:
                    if simple_api(port, query)[0] == 200:
                        break
                except OSError:
                    pass
            time.sleep(0.05)
        else:
            raise AssertionError("No active Simple API torrent")
        for request, category_name in ((alternate, "Live"), (assign, "Saved")):
            code, _, body = simple_api(port, request + "&category=" + category_name)
            assert code == 200 and not body, (code, body)
            assert b"8:category" + bencode(category_name) in live_state.read_bytes()
        assert simple_api(port, add_tag + "&tag=Live+tag")[0] == 200
        assert current_tags() == ["Live tag"], current_tags()
        assert simple_api(port, "/?apikey=isolated-profile-token&method=shutdown")[0] == 200
        assert process.wait(timeout=15) == 0
    assert b"8:category5:Saved" in live_state.read_bytes()
    assert b"8:Live tag" in (live / "tag.config").read_bytes()
    assert (scratch / name).read_bytes() == payload and b"checkpoint_failure=0" in log_path.read_bytes()
    print("Simple API checked saved results, manual tags and categories through shutdown")


def serve_metadata(peer, info):
    def receive(size):
        data = bytearray()
        while len(data) < size:
            chunk = peer.recv(size - len(data))
            assert chunk, "metadata peer closed early"
            data.extend(chunk)
        return data

    def send(payload):
        peer.sendall(len(payload).to_bytes(4, "big") + payload)

    peer.settimeout(10)
    handshake = receive(68)
    assert handshake[:20] == b"\x13BitTorrent protocol" and handshake[28:48] == hashlib.sha1(info).digest()
    handshake[20:28] = b"\0" * 5 + b"\x10\0\0"
    handshake[48:] = b"-BCMETA-012345678901"
    peer.sendall(handshake)
    send(b"\x14\0" + bencode({"m": {"ut_metadata": 1}, "metadata_size": len(info)}))
    receiver = None
    for _ in range(64):
        length = int.from_bytes(receive(4), "big")
        assert length <= 256 * 1024
        body = receive(length)
        assert body[:1] != b"\x06", "unexpected payload request"
        if body[:2] == b"\x14\0":
            receiver = int(body.split(b"11:ut_metadatai", 1)[1].split(b"e", 1)[0])
        elif body[:2] == b"\x14\x01":
            assert receiver and b"8:msg_typei0e" in body and b"5:piecei0e" in body
            send(bytes([20, receiver]) + bencode({"msg_type": 1, "piece": 0, "total_size": len(info)}) + info)
            return
    raise AssertionError("no metadata request")


def check_magnet(app, scratch, env, port, peer_port, auto_pause=False):
    profile = scratch / "magnet-profile"
    profile.mkdir(mode=0o700)
    destination = scratch / "magnet-payload"
    destination.mkdir()
    settings = profile_settings(port, peer_port)
    settings.update({"Plugin.xmwebui.Password Enable": 1, "Default Start Torrents Stopped Auto Pause": int(auto_pause)})
    config = profile / "biglybt.config"
    config.write_bytes(bencode(settings))
    inventory = profile / "downloads.config"
    inventory.write_bytes(bencode({"downloads": []}))
    info = bencode({"length": 4, "name": "finished.bin", "piece length": 16384, "pieces": hashlib.sha1(b"test").digest()})
    key = hashlib.sha1(info).hexdigest().upper()
    command = [app, "--headless-rpc", str(profile)]
    disabled = dict(settings)
    disabled["Plugin.Magnet URI Handler.MagnetPlugin.recover.magnets"] = 0
    config.write_bytes(bencode(disabled))
    with running(command, env) as process:
        token = wait_for_token(process, port)
        args = {"filename": f"magnet:?xt=urn:btih:{key}", "paused": True, "download-dir": str(destination)}
        status, _, reply = rpc(port, {"method": "torrent-add", "arguments": args}, token)
        assert status == 200 and json.loads(reply)["result"] != "success", reply
        assert b"xmui.next.id" not in config.read_bytes()
        process.terminate()
        assert process.wait(timeout=15) == 0
    config.write_bytes(bencode(settings))
    with socket.socket() as listener, running(command, env) as process:
        listener.bind(("127.0.0.1", 0))
        listener.listen()
        listener.settimeout(12)
        token = wait_for_token(process, port)

        def call(method, args):
            status, _, reply = rpc(port, {"method": method, "arguments": args}, token)
            assert status == 200, reply
            return json.loads(reply)

        uri = f"magnet:?xt=urn:btih:{key}&dn=Fixture&x.pe=127.0.0.1%3A{listener.getsockname()[1]}"
        args = {"filename": uri, "download-dir": str(destination), "paused": True}
        before = inventory.read_bytes()
        for rejected in (dict(args, paused="false"), dict(args, vuze_tags=["Test"]), dict(args, filename="magnet:?xt=bad")):
            assert call("torrent-add", rejected)["result"] != "success"
            assert inventory.read_bytes() == before
        reply = call("torrent-add", args)
        assert reply["result"] == "success", reply
        pending = reply["arguments"]["torrent-added"]
        assert pending["name"] == "Magnet download for 'Fixture'" and pending["hashString"] == key, pending
        assert pending["id"] > 0 and "warning" not in pending, pending
        assert call("torrent-add", args)["arguments"]["torrent-duplicate"] == pending
        assert call("torrent-add", dict(args, paused=False))["arguments"]["torrent-duplicate"] == pending
        assert inventory.read_bytes() == before
        status, _, body = rpc(port, {"jsonrpc": "2.0", "id": 9, "method": "torrent_get",
                                   "params": {"ids": [pending["id"]], "fields": ["id", "metadata_percent_complete", "status"]}}, token)
        assert status == 200 and json.loads(body)["result"]["torrents"] == [
            {"id": pending["id"], "metadata_percent_complete": 0, "status": 4, "status.biglybt": 50}], body
        pending_config = config.read_bytes()
        peer, _ = listener.accept()
        with peer:
            serve_metadata(peer, info)
            deadline = time.monotonic() + 12
            while time.monotonic() < deadline:
                current = call("torrent-get", {"fields": ["id", "name", "status"]})
                rows = current.get("arguments", {}).get("torrents", [])
                if rows and rows[0].get("name") == "finished.bin":
                    break
                time.sleep(0.1)
            else:
                raise AssertionError(current)
        completed = current["arguments"]["torrents"][0]
        stopped = profile / "active" / (key + ".dat")
        assert completed["id"] > pending["id"] and completed["status"] == 0, completed
        recent = {"fields": ["id"], "ids": "recently-active"}
        assert call("torrent-get", recent)["arguments"]["removed"] == [pending["id"]]
        assert "removed" not in call("torrent-get", recent)["arguments"]
        assert not list(destination.iterdir())
        if auto_pause:
            process.terminate()
            assert process.wait(timeout=15) == 0
            pause = b"4:hash" + bencode(bytes.fromhex(key)) + b"5:forcei0e5:owneri1e"
            assert inventory.read_bytes().count(pause) == 1
            # Replay a crash after saving the pause but before retiring the pending entry.
            marker = bencode("BiglyBTC.pending.rpc.autopause") + bencode(1)
            assert bencode("BiglyBTC.pending.version") + bencode(2) in pending_config
            assert marker in pending_config and marker not in config.read_bytes()
            counter = bencode("Plugin.xmwebui.xmui.next.id")
            previous = counter + bencode(completed["id"])
            assert pending_config.count(previous) == 1
            config.write_bytes(pending_config.replace(previous, counter + bencode(completed["id"] + 1)))
            with running(command, env) as recovered:
                token = wait_for_token(recovered, port)
                rows = call("torrent-get", {"fields": ["id", "status"]})["arguments"]["torrents"]
                assert rows == [{"id": completed["id"], "status": 0, "status.biglybt": 70}], rows
                assert marker not in config.read_bytes()
                recovered.terminate()
                assert recovered.wait(timeout=15) == 0
            assert inventory.read_bytes().count(pause) == 1 and not list(destination.iterdir())
            print("Auto-paused RPC magnet retained one pause and the saved ID across recovery")
            return
        assert b"BiglyBTC.pending.rpc.autopause" not in pending_config
        cancel = dict(args, filename="magnet:?xt=urn:btih:" + "b" * 40, paused=False)
        reply = call("torrent-add", cancel)
        assert reply["result"] == "success", reply
        temporary = reply["arguments"]["torrent-added"]
        assert temporary["id"] > completed["id"] and "warning" not in temporary, temporary
        process.terminate()
        assert process.wait(timeout=15) == 0
    with running(command, env) as process:
        token = wait_for_token(process, port)
        restored = call("torrent-get", {"fields": ["id", "name"]})
        assert sorted(restored["arguments"]["torrents"], key=lambda row: row["id"]) == [
            {"id": row["id"], "name": row["name"]} for row in (completed, temporary)
        ], restored
        assert call("torrent-add", cancel)["arguments"]["torrent-duplicate"] == temporary
        assert call("torrent-stop", {"ids": [temporary["id"]]})["result"] == "success"
        deadline = time.monotonic() + 10
        while time.monotonic() < deadline:
            latest = call("torrent-get", recent)
            if latest.get("arguments", {}).get("removed") == [temporary["id"]]:
                break
            time.sleep(0.1)
        else:
            raise AssertionError(latest)
        assert call("torrent-get", {"fields": ["id"]})["arguments"]["torrents"] == [{"id": completed["id"]}]
        process.terminate()
        assert process.wait(timeout=15) == 0
    # A non-paused magnet starts only after the final identity is persisted.
    with socket.socket() as listener, running(command, env) as process:
        listener.bind(("127.0.0.1", 0))
        listener.listen()
        listener.settimeout(12)
        token = wait_for_token(process, port)
        info = bencode({"length": 4, "name": "started.bin", "piece length": 16384, "pieces": hashlib.sha1(b"test").digest()})
        key = hashlib.sha1(info).hexdigest().upper()
        uri = f"magnet:?xt=urn:btih:{key}&dn=Start&x.pe=127.0.0.1%3A{listener.getsockname()[1]}"
        args = {"filename": uri, "download-dir": str(destination), "paused": False}
        reply = call("torrent-add", args)
        assert reply["result"] == "success", reply
        pending = reply["arguments"]["torrent-added"]
        assert pending["id"] > temporary["id"] and "warning" not in pending, pending
        assert call("torrent-add", dict(args, paused=True))["arguments"]["torrent-duplicate"] == pending
        pending_config = config.read_bytes()
        peer, _ = listener.accept()
        with peer:
            serve_metadata(peer, info)
            deadline = time.monotonic() + 12
            while time.monotonic() < deadline:
                current = call("torrent-get", {"fields": ["id", "name", "status"]})
                rows = current.get("arguments", {}).get("torrents", [])
                active = [row for row in rows if row.get("name") == "started.bin" and row.get("status") == 4]
                if active:
                    break
                time.sleep(0.1)
            else:
                raise AssertionError(current)
        assert len(active) == 1 and active[0]["id"] > pending["id"], active
        assert call("torrent-get", recent)["arguments"]["removed"] == [pending["id"]]
        waiting = inventory.read_bytes()
        assert call("torrent-stop", {"ids": [active[0]["id"]]})["result"] == "success"
        process.terminate()
        assert process.wait(timeout=15) == 0
    # Recreate an interrupted import with Waiting already published but no
    # saved ID. A stale sequence must block both startup and manual commands.
    state = profile / "active" / (key + ".dat")
    assigned = bencode("Plugin.xmwebui.xmui.dl.id") + bencode(active[0]["id"])
    assert state.read_bytes().count(assigned) == 1 and b"5:statei0e" in waiting
    state.write_bytes(state.read_bytes().replace(assigned, b""))
    inventory.write_bytes(waiting)
    counter = bencode("Plugin.xmwebui.xmui.next.id")
    assert counter + bencode(active[0]["id"]) in pending_config
    config.write_bytes(pending_config.replace(counter + bencode(active[0]["id"]), counter + bencode(pending["id"])))
    held = subprocess.run([app, "--console", str(profile)], env=env, capture_output=True, text=True,
                          input="sh t started*\nstart 1\nstop 1\nsh t active\nquit\n", timeout=20)
    output = held.stdout + held.stderr
    assert held.returncode == 0 and "stage=applied" not in output and "torrent.admitted" not in output, output
    assert b"5:statei0e" in inventory.read_bytes() and assigned not in state.read_bytes(), output
    # The waiting row is already visible in the library, so its pending
    # magnet is no longer a separate displayed target. Keep its ID reserved.
    original = stopped.read_bytes()
    stopped_id = bencode("Plugin.xmwebui.xmui.dl.id") + bencode(completed["id"])
    assert original.count(stopped_id) == 1
    stopped.write_bytes(original.replace(stopped_id, b""))
    before = [path.read_bytes() for path in (config, inventory, stopped)]
    with running(command, env) as process:
        token = wait_for_token(process, port)
        lookup = call("torrent-get", {"ids": [stopped.stem], "fields": ["id"]})
        assert lookup["result"] != "success", lookup
        other = bencode({"info": {"length": 4, "name": "other.bin", "piece length": 16384,
                                  "pieces": hashlib.sha1(b"test").digest()}})
        added = call("torrent-add", {"metainfo": base64.b64encode(other).decode(),
                                     "download-dir": str(destination), "paused": True})
        assert added["result"] != "success", added
        process.terminate()
        assert process.wait(timeout=15) == 0
    assert before == [path.read_bytes() for path in (config, inventory, stopped)]
    stopped.write_bytes(original)
    config.write_bytes(pending_config)
    recovery_log = scratch / "recovered-magnet.log"
    with running(command, env, recovery_log) as process:
        token = wait_for_token(process, port)
        deadline = time.monotonic() + 12
        while time.monotonic() < deadline:
            current = call("torrent-get", {"ids": [active[0]["id"]], "fields": ["id", "name", "status"]})
            if current.get("arguments", {}).get("torrents") == active:
                break
            time.sleep(0.1)
        else:
            raise AssertionError(current)
        assert assigned in state.read_bytes() and b"BiglyBTC.pending.rpc.id" not in config.read_bytes()
        process.terminate()
        assert process.wait(timeout=15) == 0
    assert b"checkpoint_failure=0" in recovery_log.read_bytes()
    print("Stopped and starting RPC magnets resolved over loopback with distinct pending and saved IDs")


def check_idle_seeds(app, scratch, env, port, peer_port):
    profile = scratch / "idle-seed-profile"
    (profile / "active").mkdir(parents=True, mode=0o700)
    settings = {key: value for key, value in profile_settings(port, peer_port).items() if "xmwebui" not in key}
    (profile / "biglybt.config").write_bytes(bencode(settings))
    day = 86400
    downloads = []
    cases = [
        ("never.bin", 7 * day, -1, True),
        ("quiet.bin", 10 * day, 7 * day, True),
        ("recent.bin", 9 * day, 7 * day - 1, True),
        ("young.bin", 7 * day - 1, -1, True),
        ("incomplete.bin", 10 * day, -1, False),
        ("current.bin", 14 * day, 0, True),
    ]
    for index, (name, seeded, idle, complete) in enumerate(cases, 1):
        info = {"length": 4, "name": name, "piece length": 16384, "pieces": hashlib.sha1(b"test").digest()}
        digest = hashlib.sha1(bencode(info)).digest()
        state = profile / "active" / (digest.hex().upper() + ".dat")
        state.write_bytes(bencode({"info": info, "attributes": {
            "networks": ["Public"], "storetypes": ["L"], "timesinceul": idle,
        }}))
        downloads.append({"torrent_hash": digest, "torrent": str(state), "save_dir": str(scratch),
                          "save_file": name, "persistent": 1, "state": 70, "position": index,
                          "file_priorities": [1], "completedbytes": 4 if complete else 0,
                          "secondsOnlySeeding": seeded})
    inventory = profile / "downloads.config"
    inventory.write_bytes(bencode({"downloads": downloads}))
    commands = ("show t dead\nsh t d 6 *ent.bin\nsh t c D 1 young*\n"
                "sh t d 0\nstart all\nshow t dead -1\nstart all\nsh t d 9999999999999\nstart all\n"
                "show t dead 7 d 0\nstart all\nshow t dead 8\nstart all\nquit\n")
    result = subprocess.run([app, "--console", str(profile)], input=commands, env=env,
                            capture_output=True, text=True, timeout=20)
    output = result.stdout + result.stderr
    assert result.returncode == 0 and "storage_released=1" in output, output
    assert [line.split()[:2] for line in result.stdout.splitlines() if ".bin  " in line] == [
        ["1", "never.bin"], ["2", "quiet.bin"], ["1", "recent.bin"], ["1", "young.bin"],
    ], output
    assert "No torrents." in output and "No matching torrent." in output and "stage=applied" not in output, output
    assert output.count("Invalid dead day count.") == 4, output

    # Interrupted category deletion leaves a readable inventory without a live engine.
    downloads[0]["state"] = 0
    inventory.write_bytes(bencode({"downloads": downloads}))
    compact = next(row for row in downloads if row["save_file"] == "current.bin")
    state = Path(compact["torrent"])
    info = {"length": 4, "name": compact["save_file"], "piece length": 16384, "pieces": hashlib.sha1(b"test").digest()}
    state.write_bytes(bencode({"info": info, "attributes": {
        "networks": ["Public"], "storetypes": ["C"], "timesinceul": 0,
        "filedownloaded": {"downloaded": [0]},
    }}))
    journal = profile / "BiglyBTC.category-delete.config"
    journal.write_bytes(b"pending")
    before = [path.read_bytes() for path in (journal, inventory, state)]
    result = subprocess.run([app, "--console", str(profile)], input="sh t d never*\nsh t current*\nsh 1 PEE pie\nquit\n",
                            env=env, capture_output=True, text=True, timeout=20)
    output = result.stdout + result.stderr
    assert result.returncode == 0 and "1  never.bin" in output and "- Files Info -" in output, output
    assert "1 (!) 000.0%  current.bin" in output and "Peers\nPeer details unavailable." in output, output
    assert "Pieces\nPiece details unavailable." in output, output
    assert before == [path.read_bytes() for path in (journal, inventory, state)]
    print("Console dead filters use seeding uptime and upload idle time at exact day boundaries")


def check_console_archive_changes(app, scratch, env, port, peer_port):
    profile = scratch / "archive-change-profile"
    profile.mkdir(mode=0o700)
    (profile / "active").mkdir()
    default = scratch / "archive files"
    default.mkdir()
    settings = {key: value for key, value in profile_settings(port, peer_port).items() if "xmwebui" not in key}
    (profile / "biglybt.config").write_bytes(bencode(settings))
    archive = profile / "dlarchive.config"
    inventory = profile / "downloads.config"
    inventory.write_bytes(bencode({"downloads": []}))

    def run(commands):
        result = subprocess.run([app, "--console", str(profile)], input=commands, cwd=scratch, env=env,
                                capture_output=True, text=True, timeout=20)
        assert result.returncode == 0 and "storage_released=1" in (result.stdout + result.stderr), result
        return result.stdout + result.stderr

    archive_dir = profile / "dlarchive"
    archive_dir.mkdir()
    stubs = []
    originals = {}
    for name in ("restore.bin", "remove.bin"):
        data = name.encode()
        payload = default / name
        metainfo = default / (name + ".torrent")
        info = {"name": name, "length": len(data), "piece length": 16384, "pieces": hashlib.sha1(data).digest()}
        identity = hashlib.sha1(bencode(info)).digest()
        originals[payload] = data
        originals[metainfo] = bencode({"info": info})
        (archive_dir / (identity.hex().upper() + ".dat")).write_bytes(bencode({
            "info": info, "attributes": {"networks": ["Public"]},
        }))
        downloads_row = {"save_dir": str(default), "save_file": name, "state": 70,
                         "torrent": str(metainfo), "torrent_hash": identity, "persistent": 1}
        stubs.append({"gm": downloads_row, "hash": identity, "name": name,
                      "l": str(payload), "s": len(data), "dt": 5000})
    for path, contents in originals.items():
        path.write_bytes(contents)
    archive.write_bytes(bencode({"stubs": [stubs[0], stubs[0]]}))
    ambiguous = run("archive delete 1\narchive restore 2\nquit\n")
    assert ambiguous.count("Archive entry unavailable for changes.") == 2, ambiguous
    assert archive.read_bytes() == bencode({"stubs": [stubs[0], stubs[0]]})
    archive.write_bytes(bencode({"stubs": stubs}))
    invalid = run("ar del 3\nar res 0\narchive delete 1 extra\nquit\n")
    assert invalid.count("Invalid archive index") == 2 and archive.read_bytes() == bencode({"stubs": stubs}), invalid
    changed = run("ar del 2\nar l\narchive restore 1\nshow torrents\nar l\nquit\n")
    assert "1\trestore.bin" in changed and "1  restore.bin  Stopped" in changed and "remove.bin" not in changed, changed
    assert stubs[0]["hash"] in inventory.read_bytes() and stubs[1]["hash"] not in inventory.read_bytes()
    assert not archive.exists() or all(stub["hash"] not in archive.read_bytes() for stub in stubs)
    assert all(path.read_bytes() == contents for path, contents in originals.items())
    print("Console restored a stopped download and removed only the selected archive stub")


def check_console_add(app, scratch, env, port, peer_port):
    profile = scratch / "console-add-profile"
    profile.mkdir(mode=0o700)
    default = scratch / "console default"
    override = scratch / "console  override"
    source = scratch / "source  directory"
    nested = source / "nested"
    for directory in (default, override, source, nested, profile / "active"):
        directory.mkdir()
    settings = {key: value for key, value in profile_settings(port, peer_port).items() if "xmwebui" not in key}
    alias = scratch / "default-link"
    alias.symlink_to(default, target_is_directory=True)
    settings["Default save path"] = str(alias)
    env = dict(env, HOME=str(scratch))
    (profile / "biglybt.config").write_bytes(bencode(settings))
    inventory = profile / "downloads.config"
    inventory.write_bytes(bencode({"downloads": []}))
    for index, file in enumerate((source / "a.torrent", nested / "b.tor", nested / "c.torrent")):
        data = bytes([index]) * 16384
        info = {"name": f"added-{index}.bin", "length": len(data), "piece length": len(data),
                "pieces": hashlib.sha1(data).digest()}
        file.write_bytes(bencode({"info": info}))
    (source / "ignored.txt").write_bytes(b"ignored")
    (source / "loop").symlink_to(source, target_is_directory=True)
    (source / "link.torrent").symlink_to(source / "a.torrent")
    command = [app, "--console", str(profile)]

    def run(commands):
        result = subprocess.run(command, input=commands, cwd=scratch, env=env, capture_output=True, text=True, timeout=20)
        assert result.returncode == 0 and "storage_released=1" in (result.stdout + result.stderr), result
        return result.stdout

    archive = profile / "dlarchive.config"
    archived = bencode({"stubs": [
        {"hash": b"a" * 20, "name": "First", "s": 4, "l": str(default), "dt": 1},
        {"hash": b"b" * 20, "name": "Second\nline", "s": 9, "l": str(default), "dt": 2,
         "files": [{"rel": "nested/a", "len": 4}, {"file": str(override / "b"), "len": -5}]},
    ]})
    archive.write_bytes(archived)
    shown = run("archive list\nar s 2\narchive show 0\nar show 3\nar l\nquit\n")
    assert shown.count("1\tFirst (4 bytes)") == 2 and shown.count("2\tSecond line (9 bytes)") == 2, shown
    assert "Second line - hash=" + "62" * 20 in shown and "Files: 2" in shown, shown
    assert str(default / "nested/a") + " - 4 bytes" in shown, shown
    assert str(override / "b") + " - Not downloaded" in shown, shown
    assert "Invalid archive index: 0" in shown and "Invalid archive index: 3" in shown, shown
    assert archive.read_bytes() == archived
    print("Console archive list and details preserved the saved stubs")
    found = run(f'add -f "{source}"\nshow files\na -r --find "{source}"\na -l\nsh f\n'
                f'a -f "{source}/missing*"\nadd 0\nshow t\nquit\n')
    assert found.count("a.torrent") == 5 and found.count("b.tor") == 3 and found.count("c.torrent") == 3, found
    assert "link.torrent" not in found and "ignored.txt" not in found and "No such file id" in found, found
    assert "No torrents." in found and b"added-" not in inventory.read_bytes(), found
    added = run(f'a --find "{source}/loop/*.torrent"\na 0\nshow t\nadd --output "~/{override.name}" "{nested}"\n'
                'show 1\nshow t\nquit\n')
    saved = inventory.read_bytes()
    assert "No matching torrent." in added and added.count("added-0.bin") == 2, added
    assert added.count("added-1.bin") == 1 and added.count("added-2.bin") == 1, added
    assert str(default).encode() in saved and str(override).encode() in saved, saved
    uri = "magnet:?xt=urn:btih:" + "b" * 40
    run(f'add -f {uri}\nadd -o "{override}" "unterminated\nquit\n')
    assert uri.removeprefix("magnet:?").encode() not in (profile / "biglybt.config").read_bytes()
    for invalid in ("relative", str(default) + "\n", str(default / "missing")):
        settings["Default save path"] = invalid
        (profile / "biglybt.config").write_bytes(bencode(settings))
        run(f"add {uri}\nquit\n")
        assert uri.removeprefix("magnet:?").encode() not in (profile / "biglybt.config").read_bytes()
    settings["Default save path"] = str(alias)
    (profile / "biglybt.config").write_bytes(bencode(settings))
    run(f'add {uri.replace("magnet:", "MAGNET:")}\nquit\n')
    config = (profile / "biglybt.config").read_bytes()
    assert uri.removeprefix("magnet:?").encode() in config and str(default).encode() in config
    print("Console found torrent files, added by number and imported local files and a magnet")


def check_console(app, scratch, env, port, peer_port):
    profile = scratch / "console-profile"
    profile.mkdir(mode=0o700)
    settings = {key: value for key, value in profile_settings(port, peer_port).items() if "xmwebui" not in key}
    (profile / "biglybt.config").write_bytes(bencode(settings))
    data = bytes(index % 251 for index in range(16384))
    (profile / "active").mkdir()
    downloads = []
    # The public-only console cannot act on the I2P row. It must not block
    # bulk operations on the Public torrent or receive its commands.
    for position, (name, network) in enumerate((("owned-console.bin", "Public"), ("private-console.bin", "I2P")), 1):
        (scratch / name).write_bytes(data)
        info = {"length": len(data), "name": name, "piece length": 16384, "pieces": hashlib.sha1(data).digest()}
        raw_hash = hashlib.sha1(bencode(info)).digest()
        state = profile / "active" / (raw_hash.hex().upper() + ".dat")
        state.write_bytes(bencode({
            "info": info, "created by": "Fixture", "comment": "first\nsecond",
            "attributes": {"networks": [network], "storetypes": ["L"],
                           "filedownloaded": {"downloaded": [len(data) if position == 1 else len(data) // 4]}},
            "resume": {"data": {"valid": 1, "blocks": {}, "resume data": b"\x01"}},
        }))
        downloads.append({
            "torrent_hash": raw_hash, "torrent": str(state), "save_dir": str(scratch), "save_file": name,
            "persistent": 1, "state": 70, "position": position, "file_priorities": [1],
            "completedbytes": len(data) if position == 1 else 0,
        })
    info_hash = downloads[0]["torrent_hash"].hex().upper()
    inventory = profile / "downloads.config"
    inventory.write_bytes(bencode({"downloads": downloads}))
    command = [app, "--console", str(profile)]
    # The displayed number must follow the filtered list. An empty or
    # invalid selection must clear the previous command targets.
    queries = (
        "sh t COMPLETE\nshow t i\nsh t c 1\n"
        "sh t 1-1\nqueue all\nshow torrents 2-8\nshow t 2\n"
        "show t c incomplete PRIV?TE-*.BIN\nsh t [op]*\nstart 1\n"
        "sh t 1-1\nshow t 2-1\nstart 1\nshow t 0\nshow t 9999999999999\n"
        "show t active\nsh t X\nsh t error\nshow t dead\nquit\n"
    )
    filtered = subprocess.run(command, input=queries, env=env, capture_output=True, text=True, timeout=20)
    output = filtered.stdout + filtered.stderr
    assert filtered.returncode == 0 and "storage_released=1" in output, output
    assert filtered.stdout.count("1  private-console.bin") == 4, output
    assert filtered.stdout.count("1  owned-console.bin") == 3, output
    assert filtered.stdout.count("No torrents.") == 6, output
    assert filtered.stdout.count("Invalid torrent range.") == 3, output
    assert filtered.stdout.count("No matching torrent.") == 2, output
    assert "No displayed torrent is eligible" in output, output
    assert "stage=applied" not in output and inventory.read_bytes().count(b"5:statei70e") == 2, output
    # Keep overlaps and argument order for numbering. A bad trailing
    # range must clear both the preceding display and partial matches.
    selectors = ("sh t 1 own* 1-1\nqueue 1\nshow torrents priv* c 2\n"
                 "sh t 1 3\nstart 1\nsh t " + "1 " * 65 + "\nstop all\nquit\n")
    multiple = subprocess.run(command, input=selectors, env=env, capture_output=True, text=True, timeout=20)
    output = multiple.stdout + multiple.stderr
    assert multiple.returncode == 0 and "stage=applied" not in output, output
    rows = [line.split()[:2] for line in multiple.stdout.splitlines() if "-console.bin" in line]
    assert rows == [["1", "private-console.bin"], ["2", "owned-console.bin"],
                    ["3", "private-console.bin"], ["1", "owned-console.bin"]], output
    assert "Invalid torrent range." in output and "Too many torrent filters." in output, output
    assert output.count("No matching torrent.") == 2, output
    # Java numbers incomplete rows first, then orders each group by position.
    # Details use the selected hash even when filters renumber the display.
    details = subprocess.run(command, input="show 1\nsh t 2-\nsh 1 peers\nshow 0\nshow 2\nshow t i\nshow 1\nquit\n",
                             env=env, capture_output=True, text=True, timeout=20)
    assert details.returncode == 0 and details.stdout.count("No matching torrent.") == 3, details
    assert details.stdout.count("Info on Torrent #1") == 2, details
    assert "Info on Torrent #1 (owned-console.bin)" in details.stdout and f"Hash: {info_hash}" in details.stdout, details
    assert "Size (bytes): 16384" in details.stdout and f"Saving to: {scratch / 'owned-console.bin'}" in details.stdout, details
    assert "Info on Torrent #1 (private-console.bin)" in details.stdout, details
    assert f"Hash: {downloads[1]['torrent_hash'].hex().upper()}" in details.stdout, details
    assert details.stdout.count("- Files Info -") == 2, details
    assert details.stdout.count("Peers\nPeer details unavailable.") == 1, details
    assert details.stdout.count("Created by: Fixture") == 2 and "Comment: first second" in details.stdout, details
    assert "1 (+) 100.0%  owned-console.bin" in details.stdout, details
    assert "1 (+) 025.0%  private-console.bin" in details.stdout, details
    # With both downloads incomplete, queue position takes precedence over file order.
    first = dict(downloads[0], position=2, completedbytes=0)
    second = dict(downloads[1], position=1)
    inventory.write_bytes(bencode({"downloads": [first, second]}))
    ordered = subprocess.run(command, input="sh t\nsh 2\nquit\n", env=env,
                             capture_output=True, text=True, timeout=20)
    assert ordered.returncode == 0 and "1  private-console.bin" in ordered.stdout, ordered
    assert "Info on Torrent #2 (owned-console.bin)" in ordered.stdout, ordered
    first["position"] = -1
    inventory.write_bytes(bencode({"downloads": [first, second]}))
    unassigned = subprocess.run(command, input="sh t 1\nquit\n", env=env,
                                capture_output=True, text=True, timeout=20)
    assert unassigned.returncode == 0 and "1  private-console.bin" in unassigned.stdout, unassigned
    # Java tries a comma-joined glob before interpreting individual ranges.
    joined = dict(downloads[1], save_file="2,3")
    inventory.write_bytes(bencode({"downloads": [downloads[0], joined]}))
    combined = subprocess.run(command, input="sh t 2 3\nquit\n", env=env, capture_output=True, text=True, timeout=20)
    assert combined.returncode == 0 and "1  2,3  " in combined.stdout, combined
    assert "Invalid torrent range." not in combined.stdout, combined
    # Restored errors need no errorDetails and can be on private rows.
    downloads[1]["errorType"] = 1
    inventory.write_bytes(bencode({"downloads": downloads}))
    failed = subprocess.run(command, input="sh t e\nquit\n", env=env, capture_output=True, text=True, timeout=20)
    assert failed.returncode == 0 and "1  private-console.bin  Error" in failed.stdout, failed
    assert "owned-console.bin" not in failed.stdout, failed
    del downloads[1]["errorType"]
    inventory.write_bytes(bencode({"downloads": downloads}))
    # Serial input and EOF must wait for the checked piece map to be saved.
    # Bulk checks ignore ineligible private rows and repeated selectors.
    for commands in ("show t 1 2 2\ncheck 1\nc all\nquit\n", f"check hash {info_hash}\n", "sh t c\ncheck 1\n"):
        checked = subprocess.run(command, input=commands, env=env, capture_output=True, text=True, timeout=30)
        output = checked.stdout + checked.stderr
        assert checked.returncode == 0 and "storage_released=1" in output, output
        assert checked.stdout.count(f"Recheck {info_hash} saved") == 1, output
        assert checked.stdout.count("Recheck ") == 1, output
        if "c all" in commands:
            assert "This torrent is ineligible for recheck." in checked.stdout, output
        assert inventory.read_bytes().count(b"5:statei70e") == 2, output
        for entry in downloads:
            assert (scratch / entry["save_file"]).read_bytes() == data
    # The terminal event can arrive before the worker has rebuilt the library.
    # Follow-up selection and actions must see the new revision and action mask.
    chained = subprocess.run(command, input="sh t c\ncheck 1\nshow 1\nc all\nshow t c\nstart all\nstop 1\nquit\n",
                             env=env, capture_output=True, text=True, timeout=30)
    output = chained.stdout + chained.stderr
    assert chained.returncode == 0 and chained.stdout.count(f"Recheck {info_hash} saved") == 2, output
    assert "State: Stopped" in chained.stdout and "State: Force Recheck" not in chained.stdout, output
    for action in (0, 1):
        assert f"stage=applied action={action} targets=1 failures=0" in output, output
    assert "storage_released=1" in output and inventory.read_bytes().count(b"5:statei70e") == 2, output
    # Reopen the stopped profile between cases. A stopped admission can still
    # be retiring when the next line of piped input arrives.
    for commands, action, listings in (
        (f"show torrents\nstart 2\nshow t active\nstop hash {info_hash}\nshow torrents", 0, 3),
        ("sh T\nqueue all\nstop all", 4, 1),
        (f"q hash {info_hash}\nshow t\nh 2", 4, 1),
        ("show torrents\nforcestart all\nstop all", 5, 1),
    ):
        result = subprocess.run(command, input=f"help\n{commands}\nstop all\nquit\n", env=env,
                                capture_output=True, text=True, timeout=20)
        output = result.stdout + result.stderr
        assert result.returncode == 0, output
        assert result.stdout.count("  owned-console.bin  ") == listings, output
        assert result.stdout.count("  private-console.bin  ") == listings - (action == 0), output
        assert "No displayed torrent is eligible" in result.stdout, output
        assert "queue" in result.stdout and "forcestart" in result.stdout, output
        assert "Unknown command" not in output, output
        assert f"stage=applied action={action} targets=1 failures=0" in output, output
        assert "stage=applied action=1 targets=1 failures=0" in output, output
        assert "storage_released=1" in output and inventory.read_bytes().count(b"5:statei70e") == 2, output
        for entry in downloads:
            assert (scratch / entry["save_file"]).read_bytes() == data
    for selector in (["-u", "console"], ["--ui", "console"], ["--ui=console"]):
        selected = subprocess.run([app, *selector, "--profile", str(profile)], input="show torrents\nquit\n",
                                  env=env, capture_output=True, text=True, timeout=15)
        assert selected.returncode == 0 and "owned-console.bin" in selected.stdout, selected
        assert "storage_released=1" in selected.stdout + selected.stderr, selected
    eof = subprocess.run(command, input="", env=env, capture_output=True, text=True, timeout=15)
    assert eof.returncode == 0 and "storage_released=1" in eof.stdout + eof.stderr, eof
    print("Console started, queued, force-started and stopped a saved torrent and released the profile on quit and EOF")


def check_console_peers(app, scratch, env, rpc_port, port):
    # Filter both seeds to ordinal 1 in turn. Only the first hash has a peer.
    scratch = scratch / "loopback"
    profile = scratch / "peer-console-profile"
    (profile / "active").mkdir(parents=True, mode=0o700)
    settings = {k: v for k, v in profile_settings(rpc_port, port).items() if "xmwebui" not in k}
    (profile / "biglybt.config").write_bytes(bencode(settings))
    seeds = []
    for position, name in enumerate(("owned-console.bin", "other-console.bin"), 1):
        count = 1 if position == 1 else 11
        data = bytes(16384 * count)
        (scratch / name).write_bytes(data)
        info = {"name": name, "length": len(data), "piece length": 16384, "pieces": hashlib.sha1(data[:16384]).digest() * count}
        digest = hashlib.sha1(bencode(info)).digest()
        state = profile / "active" / (digest.hex().upper() + ".dat")
        state.write_bytes(bencode({
            "info": info, "attributes": {"networks": ["Public"], "storetypes": ["L"], "timesinceul": -1,
                                         "filedownloaded": {"downloaded": [len(data)]}},
            "resume": {"data": {"valid": 1, "blocks": {}, "resume data": b"\x01" * count}},
        }))
        seeds.append({"torrent_hash": digest, "torrent": str(state), "save_dir": str(scratch), "save_file": name,
                      "persistent": 1, "state": 0, "forceStart": 1, "position": position, "file_priorities": [1],
                      "completedbytes": len(data), "secondsOnlySeeding": 604800})
    (profile / "downloads.config").write_bytes(bencode({"downloads": seeds}))
    command = [app, "--console", str(profile)]
    digest = seeds[0]["torrent_hash"]
    output = scratch / "peers.log"
    with output.open("wb") as log, subprocess.Popen(command, env=env, stdin=subprocess.PIPE, stdout=log,
                                                   stderr=subprocess.STDOUT) as process:
        try:
            deadline = time.monotonic() + 15
            while time.monotonic() < deadline:
                process.stdin.write(b"sh t active\n")
                process.stdin.flush()
                time.sleep(0.2)
                rows = output.read_bytes()
                if b"owned-console.bin  Forced Seeding" in rows and b"other-console.bin  Forced Seeding" in rows:
                    break
            else:
                raise AssertionError(output.read_text())
            with socket.create_connection(("127.0.0.1", port), timeout=5) as peer:
                peer.sendall(b"\x13BitTorrent protocol" + bytes(8) + digest + b"-BCPEER-012345678901")
                with peer.makefile("rb") as stream:
                    handshake = stream.read(68)
                    assert len(handshake) == 68 and handshake[28:48] == digest
                    peer.sendall(b"\x00\x00\x00\x01\x02")
                    # One piped request immediately after handshake, without a polling delay.
                    process.stdin.write(b"sh t owned*\nshow 1 PEE PIE\nsh t other*\nsh 1 pieces peers\n"
                                        b"sh t owned*\n")
                    process.stdin.flush()
                    # The peer inspection above is immediate. Listing totals follow periodic telemetry.
                    deadline = time.monotonic() + 10
                    while time.monotonic() < deadline:
                        if b"Total Connected Peers (seeds/peers): 0 / 1" in output.read_bytes():
                            break
                        process.stdin.write(b"sh t owned*\n")
                        process.stdin.flush()
                        time.sleep(0.2)
                    else:
                        raise AssertionError(output.read_text())
                    process.stdin.write(b"sh t other*\nsh t owned*\nstop 1\nshow 1 peers\nquit\n")
                    process.stdin.flush()
                    assert process.wait(timeout=20) == 0
        finally:
            if process.poll() is None:
                process.kill()
    rows = output.read_text()
    sections = rows.split("Info on Torrent #1 ")[1:]
    assert len(sections) == 3, rows
    totals = [line for line in sections[1].splitlines() if line.startswith("Total Connected Peers")]
    assert totals[-2:] == ["Total Connected Peers (seeds/peers): 0 / 0",
                           "Total Connected Peers (seeds/peers): 0 / 1"], rows
    assert sections[0].startswith("(owned-console.bin)") and "127.0.0.1, in=Y, prot=TCP" in sections[0], rows
    assert sections[1].startswith("(other-console.bin)") and "Connected to 0 peers" in sections[1], rows
    assert sections[0].index("Peers\n") < sections[0].index("Pieces\n")
    assert sections[1].index("Pieces\n") < sections[1].index("Peers\n")
    assert "(1 of 1)" in sections[0] and sections[0].count("pri=") == 1, rows
    assert "(11 of 11)" in sections[1] and sections[1].count("pri=") == 11, rows
    assert "pri=?" not in sections[0] and "pri=?" not in sections[1], rows
    assert "\n0 pri=" in sections[1] and "\n10 pri=" in sections[1] and sections[1].count("avail=") == 11, rows
    assert sections[2].startswith("(owned-console.bin)") and "Connected to" not in sections[2], rows
    assert "Peer details unavailable." in sections[2] or "Current file owner is retiring" in sections[2], rows
    assert all("127.0.0.1, in=" not in part for part in sections[1:]), rows
    assert "storage_released=1" in rows, rows
    print("Console peers followed the selected torrent across filtered lists")


@contextmanager
def running(command, env, log_path=None):
    with (log_path.open("w+b") if log_path else tempfile.TemporaryFile()) as log:
        process = subprocess.Popen(command, env=env, stdout=log, stderr=subprocess.STDOUT)
        try:
            yield process
        except Exception:
            log.seek(0)
            print(log.read().decode(errors="replace"), file=sys.stderr)
            raise
        finally:
            if process.poll() is None:
                process.terminate()
                try:
                    process.wait(timeout=3)
                except subprocess.TimeoutExpired:
                    process.kill()
                    process.wait()


def main(app, *, console_add=False):
    with tempfile.TemporaryDirectory(prefix="biglybtc-headless-rpc-") as temporary:
        scratch = Path(temporary).resolve()
        profile = scratch / "profile"
        profile.mkdir(mode=0o700)
        env = dict(os.environ, QT_QPA_PLATFORM="invalid-for-headless-fixture")
        for key in ("DISPLAY", "WAYLAND_DISPLAY"):
            env.pop(key, None)
        for key in ("XDG_DATA_HOME", "XDG_CONFIG_HOME", "XDG_RUNTIME_DIR"):
            directory = scratch / key.lower()
            directory.mkdir(mode=0o700)
            env[key] = str(directory)
        if console_add:
            rpc_port, peer_port = reserve_port(), reserve_port()
            while peer_port == rpc_port:
                peer_port = reserve_port()
            check_console_archive_changes(app, scratch, env, rpc_port, peer_port)
            check_console_add(app, scratch, env, rpc_port, peer_port)
            return
        for selector in (["-u", "telnet"], ["--ui", "telnet"], ["--ui=console,telnet"],
                         ["--ui", "telnet,console"], ["--ui", "none"]):
            refused = subprocess.run([app, *selector, "--profile", str(profile)], input="", env=env,
                                     capture_output=True, text=True, timeout=5)
            assert refused.returncode == 2 and "Only the local console" in refused.stderr, refused
        for selector in (["-u", "console"], ["--ui=console", "--profile"],
                         ["--ui", "console", "--profile", str(profile), "--ui", "telnet"]):
            refused = subprocess.run([app, *selector], input="", env=env, capture_output=True,
                                     text=True, timeout=5)
            assert refused.returncode == 2 and "Usage:" in refused.stderr, refused
        assert not list(profile.iterdir())
        command = [app, "--headless-rpc", str(profile)]
        rpc_port, peer_port = reserve_port(), reserve_port()
        while peer_port == rpc_port:
            peer_port = reserve_port()
        settings = profile_settings(rpc_port, peer_port)
        config = profile / "biglybt.config"
        config.write_bytes(bencode(settings))

        refused = subprocess.run(command, env=env, capture_output=True, timeout=15)
        assert refused.returncode == 1 and b"password protection must be enabled" in refused.stderr, refused
        assert not (profile / "downloads.config").exists()
        settings["Plugin.xmwebui.Password Enable"] = 1
        config.write_bytes(bencode(settings))

        with running(command, env) as process:
            token = wait_for_token(process, rpc_port)
            assert rpc(rpc_port, {}, auth=False)[0] == 401
            duplicate = subprocess.run(command, env=env, capture_output=True, timeout=15)
            assert duplicate.returncode == 1, duplicate
            assert wait_for_token(process, rpc_port) == token
            status, _, body = rpc(rpc_port, {
                "method": "session-get", "tag": 3, "arguments": {"fields": ["rpc-version", "rpc-version-minimum"]},
            }, token)
            assert status == 200 and json.loads(body) == {
                "tag": 3, "result": "success", "arguments": {"rpc-version": 17, "rpc-version-minimum": 6},
            }, body
            status, _, body = rpc(rpc_port, {
                "jsonrpc": "2.0", "id": 4, "method": "session_get", "params": {"fields": ["rpc_version_semver"]},
            }, token)
            assert status == 200 and json.loads(body) == {
                "jsonrpc": "2.0", "id": 4, "result": {"rpc_version_semver": "6.0.0"},
            }, body
            status, _, body = rpc(rpc_port, {
                "jsonrpc": "2.0", "id": 1, "method": "vuze_lifecycle", "params": {"cmd": "status"},
            }, token)
            assert status == 200 and json.loads(body) == {"jsonrpc": "2.0", "id": 1, "result": {"state": 1}}, body
            status, _, body = rpc(rpc_port, {
                "method": "vuze-lifecycle", "tag": 2, "arguments": {"cmd": "close"},
            }, token)
            assert status == 200 and json.loads(body) == {"tag": 2, "result": "success", "arguments": {}}, body
            assert process.wait(timeout=15) == 0
        print("JSON-RPC2 status and Transmission close passed without a display")

        settings["Plugin.xmwebui.Mode"] = "View"
        config.write_bytes(bencode(settings))
        with running(command, env) as process:
            token = wait_for_token(process, rpc_port)
            status, _, _ = rpc(rpc_port, {
                "jsonrpc": "2.0", "id": 3, "method": "vuze_lifecycle", "params": {"cmd": "close"},
            }, token)
            assert status == 403
            blocked = {"filename": "magnet:?xt=urn:btih:" + "c" * 40, "paused": True, "download-dir": str(scratch)}
            assert rpc(rpc_port, {"method": "torrent-add", "arguments": blocked}, token)[0] == 403
            process.terminate()
            assert process.wait(timeout=15) == 0
        print("View rejected RPC close and SIGTERM checkpointed and released the profile")
        check_simple_api(app, scratch, env, rpc_port, peer_port)
        check_idle_seeds(app, scratch, env, rpc_port, peer_port)
        check_console(app, scratch, env, rpc_port, peer_port)
        check_console_peers(app, scratch, env, rpc_port, peer_port)
        check_magnet(app, scratch, env, rpc_port, peer_port)
        paused = scratch / "auto-pause"
        paused.mkdir()
        check_magnet(app, paused, env, rpc_port, peer_port, auto_pause=True)


if __name__ == "__main__":
    if sys.argv[2:] not in ([], ["--console-add"]):
        raise SystemExit("Expected the application path and optionally --console-add")
    main(sys.argv[1], console_add=len(sys.argv) == 3)
