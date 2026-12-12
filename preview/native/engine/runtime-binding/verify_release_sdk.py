#!/usr/bin/env python3
"""Bind the daily's source inventory to the native SDK built for a release."""

import argparse
import hashlib
import json
from pathlib import Path
import re
import struct
import subprocess


DAILY_MANIFEST_SHA256 = "a5448526308d37a23afd18464b179e7fee5c36669f7d6353a306fc8c864e9766"
ELF_MACHINE = {"x86_64": 62, "amd64": 62, "aarch64": 183, "arm64": 183}
SONAME = "libtorrent-rasterbar.so.2.0"
MACHO_CPU = {"x86_64": 0x01000007, "amd64": 0x01000007, "aarch64": 0x0100000C, "arm64": 0x0100000C}
MACHO_INSTALL_NAME = "@rpath/libtorrent-rasterbar.2.0.dylib"
LINUX_POP_ALERTS = "_ZN10libtorrent14session_handle10pop_alertsEPSt6vectorIPNS_5alertESaIS3_EE"
MACOS_POP_ALERTS = "_ZN10libtorrent14session_handle10pop_alertsEPNSt3__16vectorIPNS_5alertENS1_9allocatorIS4_EEEE"
PEER_TRANSFER_EXPORT = "_ZNK10libtorrent14torrent_handle35get_biglybtc_peer_transfer_activityEi"
TRACKER_FAILURE_REASON_EXPORT = "_ZNK10libtorrent19tracker_error_alert28biglybtc_failure_reason_sizeEv"
TRACKER_OBSERVATION_EXPORT = "_ZNK10libtorrent13tracker_alert20biglybtc_observationEv"
BOUNDED_PEER_INFO_EXPORT = "_ZNK10libtorrent14torrent_handle30get_biglybtc_bounded_peer_infoEii"
PEX_OBSERVATION_EXPORT = "_ZNK10libtorrent14torrent_handle31get_biglybtc_pex_observation_v2Ei"
MAINLINE_PEERS_EXPORT = "_ZN10libtorrent14session_handle31biglybtc_observe_mainline_peersERKNS_27BiglybtcMainlinePeerRequestE"
MAINLINE_SWARM_EXPORT = "_ZN10libtorrent14session_handle31biglybtc_observe_mainline_swarmERKNS_28BiglybtcMainlineSwarmRequestE"
WINDOWS_DLL = "torrent-rasterbar.dll"
WINDOWS_PEER_CONNECTION_HEADER = "src/biglybtc_tag_gate.hpp"
WINDOWS_PEER_CONNECTION_HEADER_SHA256 = "297790aa93c25f58aaa3ae7b6858c84668c888390b665ea9db7cb6b1a689fb6b"
SUBSCRIPTION_SEED_HEADER = "include/libtorrent/torrent_info.hpp"
SUBSCRIPTION_SEED_HEADER_SHA256 = "afca5f9f1576d0df47bfe3993d010b94a194b78cb80874bb3429f9c6233f4d51"
TRACKER_PEER_SOURCE = {
    "include/libtorrent/torrent_flags.hpp": "651d027d4ffca2423cfd032b95ea49d7548cb1b6e1589df43e2f4505593250d9",
    "include/libtorrent/torrent.hpp": "a95a6921b87e4e5d21851196f5f4f33e2b816ecb2c8843761cfced9d436db1ea",
    "src/torrent.cpp": "9afde9d6e5d49d8d2a2f7127ca506d304be42ef7da42386f6c6593f869dbe146",
}
PEER_TRANSFER_ACTIVITY = {
    "include/libtorrent/torrent.hpp": "ea89c8935fce7a1a440f8d4a0af247b7d72deff8460ba3f82490b97268a1ffa0",
    "include/libtorrent/torrent_handle.hpp": "176751bda7a9af56aca7bb05e793392de366d3e0b6ac2f80a43e75822b0d0b15",
    "src/torrent.cpp": "52d21f05163fe194f20809f865882397e9a1007e0e29e2709cd47e0859937de8",
    "src/torrent_handle.cpp": "e2369ff963b250cd1da136f72582d76093b842110d637feacba88533e70370e8",
}
TRACKER_FAILURE_REASON = {
    "include/libtorrent/alert_types.hpp": "88ecc18b1e96942b521cb68c427fc93360672db7e35e531f938f2c59f1feee01",
    "include/libtorrent/tracker_manager.hpp": "2076eec9b6c3650a84c863b55bef272cba915b1d515cc1890b26b2a77dcd2b4c",
    "src/alert.cpp": "f672b3c72fd74538be67c70ef9beed72f2a8767d83380dadaf5f46ad01f0ead6",
    "src/http_tracker_connection.cpp": "3f06b0d9276713b12a89cd3ca70225b79d552e10e975d298bdf7b2aa6dd3a2ec",
    "src/tracker_manager.cpp": "f6fd36b56b6d9b48e4fb2350b63e28265f4afe702545d878cbe2e533d373aa53",
    "src/torrent.cpp": "32bdbd1631c7f3dc4138c05d7a5301542f2bd72a3fc62fc7bf26015f1138c796",
}
BOUNDED_PEER_INFO = {
    "include/libtorrent/bt_peer_connection.hpp": "6dfc7098284771177ffdb87cf0614300385cc537c9ad464fbd3372df0089aca8",
    "include/libtorrent/peer_connection.hpp": "32675e874d6a326ac251d36d41dbcbadacf479014406362dbf052f58e51a2269",
    "include/libtorrent/torrent.hpp": "8700152148d4bb43cb190e3e7e296d243948f5640f662bafe1d49bd6b782f73d",
    "include/libtorrent/torrent_handle.hpp": "ebbb224b581699a9a9c82e002ebb56bb8daa98e94066a5988d600c54c684cf64",
    "include/libtorrent/torrent_peer.hpp": "ef4df5d5581fb34b38286da847fc05bf1f1517fa798a6f2674ef0e75a1684067",
    "include/libtorrent/web_connection_base.hpp": "03f5204c7982b62ab9456bd765c56a46c5f8b479aa5877f218f5e1ef9ea2c134",
    "src/peer_connection.cpp": "f1bc1cc0e7951fa1ea8c601ba6498cb271c5d4c97351ea8443706411e1e763e8",
    "src/peer_list.cpp": "ac37432058d5c7a594d09f5c16ea0eaa13b4398b81e714107bda2c4b5110f9c6",
    "src/torrent.cpp": "aa6efd312a6ee43128cbbcf54432e6fb9e627bccaefd6b4ce4104420fc71d18a",
    "src/torrent_handle.cpp": "987821050e559913eb164c8a88795a95af35b0117085e4eca9a9b51d9ce4398e",
    "src/torrent_peer.cpp": "24efd0aa983f74eb0f05f9635e9c55171b1c1a40de8cd07b10da0b3d479804ae",
}
RPC_ACTIVITY_EXPORT = "biglybtc_status_with_payload_clock_v3"
RPC_ACTIVITY = {
    "include/libtorrent/aux_/biglybtc_payload_activity.hpp": "8b213c3fa74b48352e77d87481934ca1a2269afec3483ac5b455de4171b05ae7",
    "include/libtorrent/peer_connection.hpp": "5b3d7eef33f2e91f7976f0a2811ed35f3b7dd57342247a492db05ad9887e6d32",
    "include/libtorrent/torrent.hpp": "d70a5980d04354f8956612b2a66419cbfe83b586febb07fd3c6ea3939a6d88ed",
    "include/libtorrent/torrent_handle.hpp": "5e2786b8b0a1b17e255a75ad142e18e35c3e0aab804a32123d24cafe96cfacc6",
    "include/libtorrent/torrent_peer.hpp": "f78997759e760aef17726dfcbd8eaa52b9e459531a9edde0158bab8896ee80a2",
    "src/peer_connection.cpp": "7ce620a29c9b0dea79694440464f0f4b26a7ab70cd2793c6e95cb56070b3d01e",
    "src/torrent.cpp": "d797366efd8c954bc7df58f40eccaeb0699f1fee98a0edbc008bd668a2d0b353",
    "src/torrent_handle.cpp": "c27ef6699c3c9505647f7d1b6a30ee6464a42ab10b6ceb0346adcddf77e0aa65",
}
PEX_OBSERVATION = {
    "include/libtorrent/bt_peer_connection.hpp": "d9511a6c8dd4b2676d0309ef9cee640caa711747ddc9fc1558f73ab2db239fd0",
    "include/libtorrent/extensions/ut_pex.hpp": "a3937bd62874a051ecc271f7c8445144a20fb09a1235690d0e74d3f2f51e18b9",
    "include/libtorrent/peer_list.hpp": "db7c323cb2efefac7b15203a079da4d8a14980f52eeab87df7f25494cc60e0b9",
    "include/libtorrent/torrent.hpp": "2b4290b2ffd0cc729a904f928d5e67e29b2639cda11736b2947ec623aad6d59c",
    "include/libtorrent/torrent_handle.hpp": "7e8966f2992ae3d474acb0f01db6ab96ef57609fe947058409f0aa0b48f2ffca",
    "src/peer_list.cpp": "cac7e4669d147be36db09a4bca984b7d075a39fcdf197e37cb72573e43d7ef84",
    "src/torrent.cpp": "5d499a7f0171196cf71ea7a90b268dc156551c255ffdb4004d51bb698903a30d",
    "src/torrent_handle.cpp": "64db7322abb5d08e721dd8bd18f17cb212eddf386a15264571a922c87017a9bb",
    "src/ut_pex.cpp": "31a7ddef801643ca9dbc0b36cb8dc0b47e79dc4807ee6db33b936bdb331f10a6",
}
MAINLINE_PEERS = {
    "include/libtorrent/aux_/session_impl.hpp": "b07d00441723b0cf5d93d69c147024d920c61da520c438a6f5b3e902ef8e7457",
    "include/libtorrent/biglybtc_mainline_peers.hpp": "46e1e86c4a74486bd128a2db3abd75ee1f0ccd64b3f7e2825e7eb3716bfa1247",
    "include/libtorrent/session_handle.hpp": "fdc7207d69ba1c83712d5929ecfe6103b9caf1a78c19ec153b8e57f724cd1c66",
    "src/session_handle.cpp": "1526bda13abe2c34a3c52aa454724febd57dea298312c2689582aad1b213c911",
    "src/session_impl.cpp": "4a6f8742c040b71f123dad5f44eb4b2c0c8fbf3c698fdb8a22d0adfb915796bc",
}
MAINLINE_SWARM = {
    "include/libtorrent/aux_/session_impl.hpp": "21d925134d502628854a718227eca14e1e8ee0a4144d905e408f54dd6e0e9b45",
    "include/libtorrent/biglybtc_mainline_swarm.hpp": "6a3bfb3138abc257c6b1d508fd43f9d04017e7364559c7122c67850e19189b59",
    "include/libtorrent/kademlia/dht_tracker.hpp": "6d06db6f4e80779b722d5fe539d926e14cc5c4fb5450ba2a4eb0bec1f2fb50b4",
    "include/libtorrent/kademlia/get_peers.hpp": "ca98b850d90e95fbc782923c8e30fcec39244797f1062ecc2455fd61e62df967",
    "include/libtorrent/kademlia/node.hpp": "3b161bcf2a28e028827ded5f6c2bf533a8f1b16859ce2bcff94ff80b5da2ac76",
    "include/libtorrent/session_handle.hpp": "0ce735c9c39d670d227d019bf9eb522a74518b0d84c09ce5d8051055b9685a20",
    "src/kademlia/dht_tracker.cpp": "8878e96c3cb067a7817d3edc82228ec65a3f508679c1eadfea48631cd98e2a50",
    "src/kademlia/get_peers.cpp": "77cb564ec86bb842539a8901b3a4d39a9390c47787c17230e6b934ff3b2180e0",
    "src/kademlia/node.cpp": "e0db209dc11c83dbae3ab5759962947c11a99698c62e7c2814d1a878583cece4",
    "src/session_handle.cpp": "f26ab70f06dda2d225d86566833e1af4ea16a7684702333e936e1bcbc505d1f4",
    "src/session_impl.cpp": "cb13c7a051c8c192d662407086902c7e57d8a2e3a5d0852b0a8df5f73dcec908",
}
WINDOWS_EXPORTS = {
    BOUNDED_PEER_INFO_EXPORT:
        "?get_biglybtc_bounded_peer_info@torrent_handle@libtorrent@@QEBA?AUbiglybtc_bounded_peer_info@2@HH@Z",
    PEX_OBSERVATION_EXPORT:
        "?get_biglybtc_pex_observation_v2@torrent_handle@libtorrent@@QEBA?AUbiglybtc_pex_observation@2@H@Z",
    MAINLINE_PEERS_EXPORT:
        "?biglybtc_observe_mainline_peers@session_handle@libtorrent@@QEAAXAEBUBiglybtcMainlinePeerRequest@2@@Z",
    MAINLINE_SWARM_EXPORT:
        "?biglybtc_observe_mainline_swarm@session_handle@libtorrent@@QEAAXAEBUBiglybtcMainlineSwarmRequest@2@@Z",
    TRACKER_FAILURE_REASON_EXPORT:
        "?biglybtc_failure_reason_size@tracker_error_alert@libtorrent@@QEBA_KXZ",
    TRACKER_OBSERVATION_EXPORT:
        "?biglybtc_observation@tracker_alert@libtorrent@@QEBA?AUbiglybtc_tracker_alert_observation@2@XZ",
    LINUX_POP_ALERTS: "?pop_alerts@session_handle@libtorrent@@",
    PEER_TRANSFER_EXPORT:
        "?get_biglybtc_peer_transfer_activity@torrent_handle@libtorrent@@QEBA?AUbiglybtc_peer_transfer_activity@2@H@Z",
    "_ZN10libtorrent14session_handle14remove_torrentERKNS_14torrent_handleENS_5flags13bitfield_flagIhNS_16remove_flags_tagEvEE":
        "?remove_torrent@session_handle@libtorrent@@",
    "_ZN10libtorrent14session_handle18post_session_statsEv": "?post_session_stats@session_handle@libtorrent@@",
    "_ZN10libtorrent21session_stats_metricsEv": "?session_stats_metrics@libtorrent@@",
    "_ZN10libtorrent7versionEv": "?version@libtorrent@@",
    "_ZNK10libtorrent19session_stats_alert8countersEv": "?counters@session_stats_alert@libtorrent@@",
}


def sha256(path):
    with path.open("rb") as stream:
        return hashlib.file_digest(stream, "sha256").hexdigest()


def verify_tree(root, expected):
    files = {}
    for path in root.rglob("*"):
        if path.is_symlink():
            raise ValueError(f"Unexpected symlink in SDK inputs: {path}")
        if path.is_file():
            files[path.relative_to(root).as_posix()] = path
    if files.keys() != expected.keys():
        raise ValueError(f"Unexpected SDK input inventory: {sorted(files.keys() ^ expected.keys())}")
    for name, path in files.items():
        if sha256(path) != expected[name]:
            raise ValueError(f"Unexpected SDK input contents: {name}")


def verify_source(args, daily):
    expected = daily["source_inputs_sha256"]
    installed = daily["headers_sha256"]
    def matches(hashes, overlay=None):
        return all((args.source / path).is_file()
                   and sha256(args.source / path) == (overlay or {}).get(path, digest)
                   for path, digest in hashes.items())

    pex_observation = matches(PEX_OBSERVATION)
    mainline_swarm = matches(MAINLINE_SWARM)
    mainline_peers = matches(MAINLINE_PEERS, MAINLINE_SWARM if mainline_swarm else {})
    if mainline_peers:
        expected = expected | MAINLINE_PEERS
    if mainline_swarm:
        if not mainline_peers:
            raise ValueError("Mainline swarm observation requires the prepared peer source")
        expected = expected | MAINLINE_SWARM
    pex_overlay = PEX_OBSERVATION if pex_observation else {}
    rpc_activity = matches(RPC_ACTIVITY, pex_overlay)
    activity_overlay = (RPC_ACTIVITY if rpc_activity else {}) | pex_overlay
    bounded_peers = matches(BOUNDED_PEER_INFO, activity_overlay)
    latest = (BOUNDED_PEER_INFO if bounded_peers else {}) | activity_overlay
    tracker_reason = matches(TRACKER_FAILURE_REASON, latest)
    peer_source = PEER_TRANSFER_ACTIVITY | ({"src/torrent.cpp": TRACKER_FAILURE_REASON["src/torrent.cpp"]}
                                           if tracker_reason else {})
    peer_activity = matches(peer_source, latest)
    tracker_peers = peer_activity or matches(TRACKER_PEER_SOURCE)
    if tracker_peers:
        expected = expected | TRACKER_PEER_SOURCE
    if peer_activity:
        expected = expected | PEER_TRANSFER_ACTIVITY
    if tracker_reason:
        if not peer_activity:
            raise ValueError("Tracker observations require the prepared peer transfer source")
        expected = expected | TRACKER_FAILURE_REASON
    if bounded_peers:
        if not tracker_reason:
            raise ValueError("Bounded peer inspection requires the prepared tracker observation source")
        expected = expected | BOUNDED_PEER_INFO
    if rpc_activity:
        if not bounded_peers:
            raise ValueError("RPC payload activity requires the prepared peer inspection source")
        expected = expected | RPC_ACTIVITY
    if pex_observation:
        if not rpc_activity:
            raise ValueError("PEX observations require the prepared RPC payload activity source")
        expected = expected | PEX_OBSERVATION
    seed_header = args.source / SUBSCRIPTION_SEED_HEADER
    seed_method = seed_header.is_file() and not seed_header.is_symlink() and sha256(seed_header) == SUBSCRIPTION_SEED_HEADER_SHA256
    if seed_method:
        expected = expected | {SUBSCRIPTION_SEED_HEADER: SUBSCRIPTION_SEED_HEADER_SHA256}
    header = args.source / WINDOWS_PEER_CONNECTION_HEADER
    if args.platform == "windows":
        corrected = (header.is_file() and not header.is_symlink()
                     and sha256(header) == WINDOWS_PEER_CONNECTION_HEADER_SHA256)
        if args.prepare_windows_source and not corrected:
            verify_tree(args.source, expected)
            # MSVC encodes the class or struct tag in the name of these functions.
            contents = header.read_bytes().replace(b"class peer_connection;", b"struct peer_connection;")
            if hashlib.sha256(contents).hexdigest() != WINDOWS_PEER_CONNECTION_HEADER_SHA256:
                raise ValueError("Unexpected result of the Windows peer connection declaration fix")
            header.write_bytes(contents)
            corrected = True
        if corrected:
            expected = expected | {WINDOWS_PEER_CONNECTION_HEADER: WINDOWS_PEER_CONNECTION_HEADER_SHA256}
    verify_tree(args.source, expected)
    if args.prepare_subscription_seed_source and not seed_method:
        marker = b"\t\tinfo_hash_t const& info_hashes() const { return m_info_hash; }\n"
        method = Path(__file__).with_name("sdk-subscription-seed-method.inc").read_bytes()
        patched = seed_header.read_bytes().replace(marker, marker + method, 1)
        if hashlib.sha256(patched).hexdigest() != SUBSCRIPTION_SEED_HEADER_SHA256:
            raise ValueError("Unexpected result adding the signed subscription seed method")
        seed_header.write_bytes(patched)
        expected = expected | {SUBSCRIPTION_SEED_HEADER: SUBSCRIPTION_SEED_HEADER_SHA256}
        seed_method = True
    if seed_method:
        installed = installed | {SUBSCRIPTION_SEED_HEADER.removeprefix("include/"): SUBSCRIPTION_SEED_HEADER_SHA256}
    if args.prepare_tracker_peer_source and not tracker_peers:
        patch = Path(__file__).with_name("sdk-tracker-peer-source.patch")
        subprocess.run(["patch", "--batch", "--forward", "--fuzz=0", "-p1", "-d", str(args.source)],
                       input=patch.read_bytes(), check=True)
        expected = expected | TRACKER_PEER_SOURCE
        verify_tree(args.source, expected)
        tracker_peers = True
    if tracker_peers:
        installed = installed | {name.removeprefix("include/"): digest
                                 for name, digest in TRACKER_PEER_SOURCE.items() if name.startswith("include/")}
    if args.prepare_peer_transfer_source and not peer_activity:
        if not tracker_peers:
            raise ValueError("Peer transfer activity requires the prepared tracker peer source")
        patch = Path(__file__).with_name("sdk-peer-transfer-activity.patch")
        subprocess.run(["patch", "--batch", "--forward", "--fuzz=0", "-p1", "-d", str(args.source)],
                       input=patch.read_bytes(), check=True)
        expected = expected | PEER_TRANSFER_ACTIVITY
        verify_tree(args.source, expected)
        peer_activity = True
    if peer_activity:
        installed = installed | {name.removeprefix("include/"): digest
                                 for name, digest in PEER_TRANSFER_ACTIVITY.items() if name.startswith("include/")}
    if args.prepare_tracker_failure_reason_source and not tracker_reason:
        if not peer_activity:
            raise ValueError("Tracker observations require the prepared peer transfer source")
        patch = Path(__file__).with_name("sdk-tracker-failure-reason.patch")
        subprocess.run(["patch", "--batch", "--forward", "--fuzz=0", "-p1", "-d", str(args.source)],
                       input=patch.read_bytes(), check=True)
        expected = expected | TRACKER_FAILURE_REASON
        verify_tree(args.source, expected)
        tracker_reason = True
    if tracker_reason:
        installed = installed | {name.removeprefix("include/"): digest
                                 for name, digest in TRACKER_FAILURE_REASON.items() if name.startswith("include/")}
    if args.prepare_bounded_peer_info_source and not bounded_peers:
        if not tracker_reason:
            raise ValueError("Bounded peer inspection requires the prepared tracker observation source")
        patch = Path(__file__).with_name("sdk-bounded-peer-info.patch")
        subprocess.run(["patch", "--batch", "--forward", "--fuzz=0", "-p1", "-d", str(args.source)],
                       input=patch.read_bytes(), check=True)
        expected = expected | BOUNDED_PEER_INFO
        verify_tree(args.source, expected)
        bounded_peers = True
    if bounded_peers:
        installed = installed | {name.removeprefix("include/"): digest
                                 for name, digest in BOUNDED_PEER_INFO.items() if name.startswith("include/")}
    if args.prepare_rpc_activity_source and not rpc_activity:
        if not bounded_peers:
            raise ValueError("RPC payload activity requires the prepared peer inspection source")
        patch = Path(__file__).with_name("sdk-rpc-activity.patch")
        subprocess.run(["patch", "--batch", "--forward", "--fuzz=0", "-p1", "-d", str(args.source)],
                       input=patch.read_bytes(), check=True)
        expected = expected | RPC_ACTIVITY
        verify_tree(args.source, expected)
        rpc_activity = True
    if rpc_activity:
        installed = installed | {name.removeprefix("include/"): digest
                                 for name, digest in RPC_ACTIVITY.items() if name.startswith("include/")}
    if args.prepare_pex_observation_source and not pex_observation:
        if not rpc_activity:
            raise ValueError("PEX observations require the prepared RPC payload activity source")
        patch = Path(__file__).with_name("sdk-pex-observation.patch")
        subprocess.run(["patch", "--batch", "--forward", "--fuzz=0", "-p1", "-d", str(args.source)],
                       input=patch.read_bytes(), check=True)
        expected = expected | PEX_OBSERVATION
        verify_tree(args.source, expected)
        pex_observation = True
    if pex_observation:
        installed = installed | {name.removeprefix("include/"): digest
                                 for name, digest in PEX_OBSERVATION.items() if name.startswith("include/")}
    if args.prepare_mainline_peers_source and not mainline_peers:
        patch = Path(__file__).with_name("sdk-mainline-peer-observation.patch")
        subprocess.run(["patch", "--batch", "--forward", "--fuzz=0", "-p1", "-d", str(args.source)],
                       input=patch.read_bytes(), check=True)
        expected = expected | MAINLINE_PEERS
        verify_tree(args.source, expected)
        mainline_peers = True
    if mainline_peers:
        installed = installed | {name.removeprefix("include/"): digest
                                 for name, digest in MAINLINE_PEERS.items() if name.startswith("include/")}
    if args.prepare_mainline_swarm_source and not mainline_swarm:
        if not mainline_peers:
            raise ValueError("Mainline swarm observation requires the prepared peer source")
        patch = Path(__file__).with_name("sdk-mainline-swarm-observation.patch")
        subprocess.run(["patch", "--batch", "--forward", "--fuzz=0", "-p1", "-d", str(args.source)],
                       input=patch.read_bytes(), check=True)
        expected = expected | MAINLINE_SWARM
        verify_tree(args.source, expected)
        mainline_swarm = True
    if mainline_swarm:
        installed = installed | {name.removeprefix("include/"): digest
                                 for name, digest in MAINLINE_SWARM.items() if name.startswith("include/")}
    exports = list(daily["required_exports"])
    if peer_activity:
        exports.append(PEER_TRANSFER_EXPORT)
    if tracker_reason:
        exports.extend((TRACKER_FAILURE_REASON_EXPORT, TRACKER_OBSERVATION_EXPORT))
    if bounded_peers:
        exports.append(BOUNDED_PEER_INFO_EXPORT)

    if rpc_activity:
        exports.append(RPC_ACTIVITY_EXPORT)
    if pex_observation:
        exports.append(PEX_OBSERVATION_EXPORT)
    if mainline_peers:
        exports.append(MAINLINE_PEERS_EXPORT)
    if mainline_swarm:
        exports.append(MAINLINE_SWARM_EXPORT)

    def digest(inventory):
        return hashlib.sha256(json.dumps(inventory, sort_keys=True, separators=(",", ":")).encode()).hexdigest()
    daily = daily | {
        "source_inventory_sha256": digest(expected), "headers_sha256": installed,
        "sdk_tree_sha256": digest(installed),
        "required_exports": exports,
    }
    return daily


def write_header(path, flags, namespace, values, size, exports=()):
    lines = ["#pragma once", *(f"#define BIGLYBTC_{flag} 1" for flag in flags),
             f"namespace {namespace} {{"]
    lines.extend(f"inline constexpr char {key}[] = {json.dumps(value)};" for key, value in values.items())
    lines.append(f"inline constexpr unsigned long long bytes = {size}ULL;")
    if exports:
        lines.append("inline constexpr const char* exports[] = {")
        lines.extend(f"    {json.dumps(name)}," for name in exports)
        lines.append("};")
    lines.extend(("}", ""))
    path.write_text("\n".join(lines))


def elf_details(library, header, processor):
    machine = ELF_MACHINE[processor]
    if header[:7] != b"\x7fELF\x02\x01\x01" or struct.unpack_from("<HH", header, 16) != (3, machine):
        raise ValueError("The release SDK must be a native little-endian ELF64 shared library")
    dynamic = subprocess.check_output(["readelf", "--dynamic", str(library)], text=True)
    if re.findall(r"\(SONAME\).*\[([^\]]+)\]", dynamic) != [SONAME] or re.search(r"\((?:RPATH|RUNPATH)\)", dynamic):
        raise ValueError("Unexpected release SDK loader metadata")
    symbols = subprocess.check_output(["readelf", "--dyn-syms", "--wide", str(library)], text=True)
    exports = {fields[7].split("@")[0] for line in symbols.splitlines() if len(fields := line.split()) >= 8
               and fields[0].rstrip(":").isdigit() and fields[6] != "UND"}
    return SONAME, machine, exports


def macho_details(library, header, processor):
    machine = MACHO_CPU[processor]
    if header[:4] != b"\xcf\xfa\xed\xfe" or struct.unpack_from("<I", header, 4)[0] != machine \
            or struct.unpack_from("<I", header, 12)[0] != 6:  # MH_DYLIB
        raise ValueError("The release SDK must be a native little-endian Mach-O 64-bit dylib")
    names = subprocess.check_output(["otool", "-D", str(library)], text=True).splitlines()[1:]
    commands = subprocess.check_output(["otool", "-l", str(library)], text=True)
    if names != [MACHO_INSTALL_NAME] or re.search(r"^\s*cmd LC_RPATH\s*$", commands, re.MULTILINE):
        raise ValueError("Unexpected Mach-O release SDK loader metadata")
    symbols = subprocess.check_output(["nm", "-gjU", str(library)], text=True)
    exports = {name.removeprefix("_") for line in symbols.splitlines() if (name := line.strip()).startswith("_")}
    return MACHO_INSTALL_NAME, machine, exports


def verify_sdk(args, daily):
    library = args.library.resolve(strict=True)
    size = library.stat().st_size
    with library.open("rb") as stream:
        header = stream.read(64)
    if size > 64 * 1024 * 1024 or len(header) != 64:
        raise ValueError("Unexpected release SDK file size")
    if args.platform == "windows":
        from pe_exports import dll_exports

        name, machine, exports = dll_exports(library, args.processor)
        if name.casefold() != WINDOWS_DLL or library.name.casefold() != WINDOWS_DLL:
            raise ValueError("Unexpected torrent SDK DLL name")
    else:
        inspect = macho_details if args.platform == "macos" else elf_details
        name, machine, exports = inspect(library, header, args.processor)
    verify_tree(args.include / "libtorrent",
                {name.removeprefix("libtorrent/"): sha for name, sha in daily["headers_sha256"].items()})
    required = daily["required_exports"]
    if RPC_ACTIVITY_EXPORT in exports and RPC_ACTIVITY_EXPORT not in required:
        raise ValueError("The payload activity SDK binary requires its matching prepared source and headers")
    for symbol, feature in ((BOUNDED_PEER_INFO_EXPORT, "bounded-peer"), (PEX_OBSERVATION_EXPORT, "PEX-observation"),
                            (MAINLINE_PEERS_EXPORT, "Mainline-peer-observation"),
                            (MAINLINE_SWARM_EXPORT, "Mainline-swarm-observation")):
        if symbol not in required and (symbol in exports or
                                       (args.platform == "windows" and
                                        any(name.startswith(WINDOWS_EXPORTS[symbol]) for name in exports))):
            raise ValueError(f"The {feature} SDK binary requires its matching prepared source and headers")
    if args.platform == "macos":
        # The installed Apple SDK uses libc++ for its public vector argument.
        required = [MACOS_POP_ALERTS if name == LINUX_POP_ALERTS else name for name in required]
    if args.platform == "windows":
        selected = []
        for symbol in required:
            prefix = WINDOWS_EXPORTS.get(symbol)
            if prefix is None or symbol in exports:
                selected.append(symbol)
                continue
            matches = sorted(name for name in exports if name.startswith(prefix))
            if len(matches) != 1:
                raise ValueError(f"Missing or ambiguous MSVC export: {prefix}")
            selected.append(matches[0])
        required = selected
    missing = set(required) - exports
    if missing:
        raise ValueError(f"Missing daily SDK exports: {sorted(missing)}")

    digest = sha256(library)
    values = dict(artifact=str(library), sha256=digest, manifest=DAILY_MANIFEST_SHA256,
                  source_capsule_sha256=daily["source_inventory_sha256"], sdk_tree_sha256=daily["sdk_tree_sha256"])
    write_header(args.header, (
        "RELEASE_RUNTIME_BOUND", "PERSISTENT_RUNTIME_BOUND", "PUBLIC_SHARED_CHAT_BOUND",
        "PUBLIC_TAG_RATES_BOUND", "PUBLIC_SHARED_QUOTA_BOUND", "SHARED_QUOTA_ALL_ROLES_BOUND",
        "PERSISTENT_MIXED_I2P_BOUND", "ORIGINAL_RATE_POLICY_BOUND",
    ), "biglybtc::engine::runtime_binding", values, size, required if args.platform == "windows" else ())
    write_header(args.private_header, (
        "PRIVATE_RELEASE_RUNTIME_BOUND", "PRIVATE_MIXED_ROLE_BOUND",
        "PRIVATE_SHARED_QUOTA_BOUND", "PRIVATE_ORIGINAL_RATE_POLICY_BOUND",
    ), "biglybtc::services::i2p::provider::private_i2p_runtime_binding", {"sha256": digest}, size)

    args.receipt.write_text(json.dumps(dict(
        soname=name, sha256=digest, bytes=size, machine=machine,
        source_manifest_sha256=DAILY_MANIFEST_SHA256, source_inventory_sha256=daily["source_inventory_sha256"],
        sdk_tree_sha256=daily["sdk_tree_sha256"], roles=daily["roles"], required_exports=required,
    ), indent=2) + "\n")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--source", required=True, type=Path)
    parser.add_argument("--library", type=Path)
    parser.add_argument("--processor", choices=ELF_MACHINE)
    parser.add_argument("--platform", choices=("linux", "macos", "windows"), default="linux")
    parser.add_argument("--prepare-windows-source", action="store_true")
    parser.add_argument("--prepare-subscription-seed-source", action="store_true")
    parser.add_argument("--prepare-tracker-peer-source", action="store_true")
    parser.add_argument("--prepare-peer-transfer-source", action="store_true")
    parser.add_argument("--prepare-tracker-failure-reason-source", action="store_true")
    parser.add_argument("--prepare-bounded-peer-info-source", action="store_true")
    parser.add_argument("--prepare-rpc-activity-source", action="store_true")
    parser.add_argument("--prepare-pex-observation-source", action="store_true")
    parser.add_argument("--prepare-mainline-peers-source", action="store_true")
    parser.add_argument("--prepare-mainline-swarm-source", action="store_true")
    for name in ("include", "header", "private-header", "receipt"):
        parser.add_argument(f"--{name}", type=Path)
    args = parser.parse_args()
    if args.prepare_windows_source and (args.platform != "windows" or args.library):
        parser.error("Windows source preparation requires --platform windows and no library")
    if args.prepare_subscription_seed_source and args.library:
        parser.error("Subscription seed source preparation must precede building the library")
    if args.prepare_tracker_peer_source and args.library:
        parser.error("Tracker peer source preparation must precede building the library")
    if args.prepare_peer_transfer_source and args.library:
        parser.error("Peer transfer source preparation must precede building the library")
    if args.prepare_tracker_failure_reason_source and args.library:
        parser.error("Tracker failure reason source preparation must precede building the library")
    if args.prepare_bounded_peer_info_source and args.library:
        parser.error("Bounded peer inspection source preparation must precede building the library")
    if args.prepare_rpc_activity_source and args.library:
        parser.error("RPC payload activity source preparation must precede building the library")
    if args.prepare_pex_observation_source and args.library:
        parser.error("PEX observation source preparation must precede building the library")
    if args.prepare_mainline_peers_source and args.library:
        parser.error("Mainline peer observation source preparation must precede building the library")
    if args.prepare_mainline_swarm_source and args.library:
        parser.error("Mainline swarm observation source preparation must precede building the library")
    manifest = Path(__file__).with_name("provider-original-rate-policy-runtime.json")
    if sha256(manifest) != DAILY_MANIFEST_SHA256:
        raise ValueError("Unexpected daily SDK source manifest")
    daily = verify_source(args, json.loads(manifest.read_text()))
    if args.library:
        if not all((args.processor, args.include, args.header, args.private_header, args.receipt)):
            parser.error("SDK binding requires target, include directory and output paths")
        verify_sdk(args, daily)


if __name__ == "__main__":
    main()
