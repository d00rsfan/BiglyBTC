// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include "rpc_profile.hpp"

namespace biglybtc::storage {

// Stage the sequence change in the same primary document as the pending row.
std::expected<std::int64_t, Error> prepareMagnetRpcIdentity(const ProfileLease&, core::Document&,
    std::string originalPluginDirectory, const core::TorrentHash&, std::int64_t lastTemporaryId);

// Like xmwebui MagnetDownload, a pending magnet owns an in-memory ID.
// Reserve its number durably without assigning it to the eventual download.
// The owner supplies the greatest temporary ID issued in this session.
std::expected<std::int64_t, Error> reserveMagnetRpcIdentity(const ProfileLease&,
    std::string originalPluginDirectory, const core::TorrentHash&, std::int64_t lastTemporaryId);

// Preflight before a new magnet import, without publishing the counter.
std::expected<void, Error> checkMagnetRpcCompletion(const ProfileLease&,
    std::string originalPluginDirectory, const core::TorrentHash&, std::int64_t pendingId);

// Called only by pending magnet completion after matching the imported
// destination, before admitting its first payload handle.
std::expected<std::int64_t, Error> allocateWaitingMagnetRpcIdentity(const ProfileLease&,
    std::string originalPluginDirectory, const core::TorrentHash&, std::int64_t pendingId);

// Require the single PS_GENERAL pause published with the stopped row.
std::expected<std::int64_t, Error> allocateAutoPausedMagnetRpcIdentity(const ProfileLease&,
    std::string originalPluginDirectory, const core::TorrentHash&, std::int64_t pendingId);

enum class RpcIdentityMember { Stopped, Archived };

// Worker-only publication for one selected identity. An archive selection can
// repair duplicate successors in one archive document. The application owner
// excludes retained selected handles, pending magnets and profile recovery.
std::expected<std::int64_t, Error> allocateRpcIdentity(const ProfileLease&,
    std::string originalPluginDirectory, const core::TorrentHash&, RpcIdentityMember);

}
