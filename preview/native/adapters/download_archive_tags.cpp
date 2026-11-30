// SPDX-License-Identifier: GPL-2.0-or-later
#include "download_archive_tags.hpp"
#include "download_archive.hpp"
#include "biglybtc/saved_download_tag_edits.hpp"
#include "biglybtc/stock_tag_names.hpp"
#include "state_file_io.hpp"

#include <algorithm>
#include <bit>
#include <charconv>
#include <deque>
#include <limits>
#include <new>
#include <set>
#include <variant>

namespace biglybtc::storage::detail {
namespace {
constexpr char TagConfiguration[] = "tag.config";

void require(bool condition, ErrorCode code, const char* message) {
  if (!condition) { throw Error{code, message}; }
}

void requireAbsent(const ProfileLease& lease, const char* leaf) {
  const auto candidate = stateStampAt(lease.directoryHandle(), leaf);
  if (!candidate) { throw candidate.error(); }
  require(!*candidate, ErrorCode::Conflict, "Resolve the original tag configuration before restoring archive tags");
}

// Only used with text from the generated original locale table.
std::string utf8(std::u16string_view text) {
  std::string output;
  for (std::size_t index = 0; index < text.size(); ++index) {
    std::uint32_t code = text[index];
    if (code >= 0xd800 && code <= 0xdbff && index + 1 < text.size()) {
      code = 0x10000 + ((code - 0xd800) << 10) + (static_cast<std::uint32_t>(text[++index]) - 0xdc00);
    }
    if (code < 0x80) {
      output += static_cast<char>(code);
    } else if (code < 0x800) {
      output += static_cast<char>(0xc0 | (code >> 6));
      output += static_cast<char>(0x80 | (code & 0x3f));
    } else {
      if (code >= 0x10000) {
        output += static_cast<char>(0xf0 | (code >> 18));
        output += static_cast<char>(0x80 | ((code >> 12) & 0x3f));
      } else {
        output += static_cast<char>(0xe0 | (code >> 12));
      }
      output += static_cast<char>(0x80 | ((code >> 6) & 0x3f));
      output += static_cast<char>(0x80 | (code & 0x3f));
    }
  }
  return output;
}

std::string displayName(const core::SavedDownloadTag& tag, const std::optional<std::string>& locale) {
  if (!tag.rawName) { return {}; }
  if (tag.nameMayRequireLocalization && std::ranges::all_of(*tag.rawName, [](unsigned char ch) { return ch < 0x80; })) {
    const std::u16string key(tag.rawName->begin(), tag.rawName->end());
    if (const auto display = core::tags::stockTagName(locale.value_or(""), key)) { return utf8(*display); }
  }
  return *tag.rawName;
}

std::string restoredName(const std::optional<std::string>& locale) {
  // Non-default MessageText label.restored values from the original 66-locale catalogue.
  constexpr std::pair<std::string_view, std::u16string_view> translations[] = {
    {"es_ES", u"Restablecido"},
    {"es_VE", u"Restaurado"},
    {"eu", u"Leheneratuta"},
    {"fi_FI", u"Palautettu"},
    {"fr_FR", u"Restauré"},
    {"hu_HU", u"Visszaállítva"},
    {"in_ID", u"Dikembalikan"},
    {"ko_KR", u"복원됨"},
    {"no_NO", u"Gjenopprettet"},
    {"pt_BR", u"Restaurado"},
    {"ru_RU", u"Восстановлено"},
    {"sl_SI", u"Obnovljeno"},
    {"sv_SE", u"Återställd"},
    {"tr_TR", u"Geri Yüklendi"},
    {"vls_BE", u"Hersteld"},
    {"yo_NG", u"Awon ti a ti dapada"},
    {"zh_CN", u"已还原"},
  };
  if (locale) {
    const auto found = std::ranges::find_if(translations, [&](const auto& value) { return value.first == *locale; });
    if (found != std::end(translations)) { return utf8(found->second); }
  }
  return "Restored";
}

bool automaticAdded(const core::Node& record) {
  const auto* settings = record.find("c");
  if (!settings) { return false; }
  const auto* tracker = settings->find("pp.trackers");
  const auto* untagged = settings->find("pp.untagged");
  const auto* constraint = settings->find("pp.constraint");
  const auto* enabled = settings->find("pp.enabled.constraint");
  if ((tracker && tracker->type == core::Node::Type::List && !tracker->children.empty())
      || (untagged && untagged->type == core::Node::Type::Integer && untagged->integer == 1)) { return true; }
  if (!constraint || constraint->type != core::Node::Type::List || constraint->children.empty()
      || (enabled && enabled->type == core::Node::Type::Integer && enabled->integer != 1)) { return false; }
  const auto& expression = constraint->children.front();
  if (expression.type != core::Node::Type::Bytes || std::ranges::all_of(expression.bytes,
      [](char ch) { return static_cast<unsigned char>(ch) <= 0x20; })) { return false; }
  if (constraint->children.size() > 1) {
    const auto& options = constraint->children[1];
    if (options.type == core::Node::Type::Bytes && !options.bytes.contains("am=1;")
        && (options.bytes.contains("am=2;") || options.bytes.contains("am=3;"))) { return false; }
  }
  return true;
}
// TagBase encodes the tag type in the upper 32 bits of a decimal UID.
std::optional<std::int32_t> manualTagId(std::string_view uid) {
  if (uid.starts_with('+')) { uid.remove_prefix(1); }
  if (uid.empty()) { return std::nullopt; }
  std::uint64_t value = 0;
  const auto end = uid.data() + uid.size();
  const auto parsed = std::from_chars(uid.data(), end, value);
  if (parsed.ec != std::errc{} || parsed.ptr != end || value >> 32 != 3) { return std::nullopt; }
  const auto id = static_cast<std::uint32_t>(value);
  if (id > std::numeric_limits<std::int32_t>::max()) { return std::nullopt; }
  return static_cast<std::int32_t>(id);
}

const core::Node& savedRecord(const core::SavedDownloadTags& tags, const core::SavedDownloadTag& tag) {
  return tags.source->find("3")->children.at(tag.sourceIndex * 2 + 1);
}

struct MembershipAction {
  std::int32_t id;
  bool add;
};

ArchiveTagOptions readOptionsTemplate(const core::Node& record) {
  const auto* settings = record.find("c");
  const auto* values = settings ? settings->find("eos.ot") : nullptr;
  ArchiveTagOptions options;
  if (!values || values->type != core::Node::Type::Dictionary) { return options; }
  const auto javaInt = [](const core::Node& value) -> std::int32_t {
    if (value.type != core::Node::Type::Integer) { return 0; }
    return std::bit_cast<std::int32_t>(static_cast<std::uint32_t>(value.integer));
  };
  if (const auto* up = values->find("gen_up")) { options.uploadRate = javaInt(*up); }
  if (const auto* down = values->find("gen_down")) { options.downloadRate = javaInt(*down); }
  // DownloadManagerState.PARAMETERS determines which template keys Java applies.
  constexpr std::string_view integerParameters[] = {
    "max.peers", "max.peers.when.seeding", "max.seeds", "max.uploads", "max.uploads.when.seeding",
    "stats.download.added.time", "stats.download.file.completed.time", "stats.download.completed.time",
    "stats.download.last.active.time", "max.upload.when.busy", "dndflags", "rand", "up.pri", "sr.min", "sr.max",
  };
  for (const auto name : integerParameters) {
    if (const auto* value = values->find(name)) { options.parameters.emplace(name, javaInt(*value)); }
  }
  for (const auto* name : {"max.peers.when.seeding.enabled", "max.uploads.when.seeding.enabled", "stats.counted"}) {
    if (const auto* value = values->find(name)) {
      options.parameters.emplace(name, value->type == core::Node::Type::Integer && value->integer == 1 ? 1 : 0);
    }
  }
  return options;
}

} // namespace

std::expected<std::optional<ArchiveTagRestore>, Error> prepareArchiveTagRestore(const ProfileLease& lease,
    const TagManagerStartupMode& mode, const core::TorrentHash& hash, std::span<const std::string> names,
    std::int64_t addedSeconds, bool markRestored, std::optional<ArchiveTagLifecycle> lifecycle, std::stop_token stop) try {
  require(mode.matches(lease), ErrorCode::Conflict, "Archive tag startup settings belong to another profile");
  if (!mode.enabled() || (names.empty() && !markRestored)) { return std::nullopt; }
  require(names.size() <= 4096 && addedSeconds > 0, ErrorCode::InvalidFormat, "Invalid archived manual tag list");
  auto access = lease.sourceAccess(false, stop);
  if (!access) { return std::unexpected(access.error()); }
  requireAbsent(lease, "tag.config.saving");
  auto config = ConfigFile::load(lease, TagConfiguration, core::Limits{});
  if (!config && config.error().code != ErrorCode::Missing) { return std::unexpected(config.error()); }
  if (!config) {
    requireAbsent(lease, "tag.config");
    requireAbsent(lease, "tag.config.bak");
  }
  require(!config || config->recoverySource() == RecoverySource::Primary, ErrorCode::Conflict,
      "Resolve manual tag recovery before restoring archive tags");
  const auto original = config ? config->document().originalBytes() : std::string("de");
  auto current = original;
  std::set<std::string_view> restoredNames;
  const auto& locale = mode.stockTagLocale();
  std::optional<std::int32_t> allocationCounter;
  namespace assignment = core::tags::assignment;
  const auto initialLifecycle = lifecycle;
  std::deque<std::variant<assignment::Effect, ArchiveTagOptions, MembershipAction>> pending;
  ArchiveTagOptions options;
  std::vector<ArchiveTagMove> moves;
  std::vector<ArchiveTrackerAction> tracker;
  // Cyclic assignment and removal can keep re-adding the same member.
  std::size_t remainingActions = 32768;
  const auto readTags = [&] {
    require(!stop.stop_requested(), ErrorCode::Cancelled, "Archive tag restoration cancelled");
    auto parsed = core::readSavedDownloadTags(current);
    require(parsed && parsed->issues.empty(), ErrorCode::InvalidFormat, "Original manual tag index is incomplete");
    return std::move(*parsed);
  };
  const auto changeMembership = [&](const core::SavedTagEdit& edit) {
    auto updated = core::editSavedDownloadTags(current, edit);
    require(updated.has_value(), ErrorCode::InvalidFormat, "Cannot restore an original archived tag membership");
    current = updated->value.source->originalBytes();
  };
  const auto scheduleMembershipActions = [&](const core::SavedDownloadTags& tags, const core::Node& record,
      std::uint32_t enabled) {
    const auto* settings = record.find("c");
    if (!settings) { return; }
    for (const auto add : {true, false}) {
      if (!(enabled & (add ? assignment::AssignTags : assignment::RemoveTags))) { continue; }
      const auto* list = settings->find(add ? "eos.at" : "eos.rt");
      if (!list) { continue; }
      for (const auto& entry : list->children) {
        require(remainingActions != 0, ErrorCode::Unsupported, "The archived tag action sequence did not settle within its limit");
        --remainingActions;
        const auto id = manualTagId(entry.bytes);
        if (id && std::ranges::find(tags.tags, id, &core::SavedDownloadTag::id) != tags.tags.end()) {
          pending.emplace_back(MembershipAction{*id, add});
        }
      }
    }
  };
  const auto scheduleActions = [&](const core::SavedDownloadTags& tags, const core::Node& record) {
    const auto enabled = assignment::readSaved(record, 3).enabled;
    if (lifecycle && (enabled & assignment::LifecycleMask)) {
      const auto flags = enabled & assignment::LifecycleMask;
      const auto plan = assignment::plan(flags, static_cast<std::int32_t>(lifecycle->startup), false, false);
      require(plan.has_value(), ErrorCode::InvalidFormat, "Cannot schedule the archived tag lifecycle actions");
      for (const auto task : plan->tasks()) {
        const auto effects = assignment::resolve(task, flags);
        require(effects.has_value(), ErrorCode::InvalidFormat, "Cannot restore the archived tag lifecycle actions");
        pending.insert(pending.end(), effects->effects().begin(), effects->effects().end());
      }
    }
    if (enabled & assignment::ApplyOptionsTemplate) {
      auto applied = readOptionsTemplate(record);
      if (!applied.empty()) { pending.emplace_back(std::move(applied)); }
    }
    if (enabled & assignment::MoveInitialSaveLocation) {
      const auto* settings = record.find("c");
      const auto* path = settings->find("fl.init");
      const auto* flags = settings->find("fl.init.o");
      if (path && !path->bytes.empty()) {
        const auto options = flags ? flags->integer : 1;
        for (const auto bit : {1, 2}) {
          if (options & bit) {
            require(moves.size() < 4096, ErrorCode::Unsupported, "Too many archived tag move actions");
            moves.push_back({std::string(path->bytes), bit == 2});
          }
        }
      }
    }
    // Host precedes Publish within one assignment. The original tracker keeps
    // the first host or publish record for the same restored torrent object.
    for (const auto& [flag, action] : {std::pair{assignment::Host, ArchiveTrackerAction::Host},
                                    std::pair{assignment::Publish, ArchiveTrackerAction::Publish}}) {
      if ((enabled & flag) && std::ranges::find(tracker, action) == tracker.end()) { tracker.push_back(action); }
    }
    scheduleMembershipActions(tags, record, enabled);
  };
  const auto restoreName = [&](std::string_view name, bool marker, bool allocateOnly = false) {
    const auto parsed = readTags();
    const auto found = std::ranges::find_if(parsed.tags, [&](const auto& tag) { return tag.rawName && displayName(tag, locale) == name; });
    std::int32_t id;
    if (found == parsed.tags.end()) {
      const auto created = core::editSavedDownloadTags(current, core::SavedTagCreate{std::string(name), allocationCounter,
          std::nullopt, marker ? std::optional<bool>{false} : std::nullopt});
      require(created && created->createdId && created->allocationCounter, ErrorCode::InvalidFormat,
          "Cannot create the original archived tag");
      allocationCounter = created->allocationCounter;
      current = created->value.source->originalBytes();
      id = *created->createdId;
    } else {
      require(found->id.has_value(), ErrorCode::InvalidFormat, "Original manual tag has no identity");
      id = *found->id;
      const auto& record = savedRecord(parsed, *found);
      if ((!marker && automaticAdded(record)) || std::ranges::find(found->uniqueHashes, hash) != found->uniqueHashes.end()) { return; }
      if (!allocateOnly) {
        if (!core::archiveSavedTagMembershipEffects(parsed, record, lifecycle.has_value())) { return; }
        scheduleActions(parsed, record);
      }
    }
    if (allocateOnly) { return; }
    changeMembership(core::SavedTagAddMember{id, hash, addedSeconds});
  };
  const auto marker = markRestored ? archiveRestoredTagName(mode) : std::string{};
  if (markRestored) { restoreName(marker, true, true); }
  for (const auto& name : names) {
    if (restoredNames.insert(name).second) { restoreName(name, false); }
  }
  if (markRestored) { restoreName(marker, true); }

  // The original dispatcher queues actions from a cascaded add after the
  // assignments and removals it has already received from other tags.
  while (!pending.empty()) {
    require(!stop.stop_requested(), ErrorCode::Cancelled, "Archive tag restoration cancelled");
    auto next = std::move(pending.front());
    pending.pop_front();
    if (const auto* effect = std::get_if<assignment::Effect>(&next)) {
      lifecycle->apply(*effect);
      continue;
    }
    if (const auto* applied = std::get_if<ArchiveTagOptions>(&next)) {
      if (applied->uploadRate) { options.uploadRate = applied->uploadRate; }
      if (applied->downloadRate) { options.downloadRate = applied->downloadRate; }
      for (const auto& [name, value] : applied->parameters) { options.parameters.insert_or_assign(name, value); }
      continue;
    }
    const auto action = std::get<MembershipAction>(next);
    const auto parsed = readTags();
    const auto found = std::ranges::find(parsed.tags, std::optional{action.id}, &core::SavedDownloadTag::id);
    if (found == parsed.tags.end()) { continue; }
    const bool member = std::ranges::find(found->uniqueHashes, hash) != found->uniqueHashes.end();
    if (member == action.add) { continue; }
    const auto& record = savedRecord(parsed, *found);
    if (!core::archiveSavedTagMembershipEffects(parsed, record, !action.add || lifecycle.has_value())) { continue; }
    if (action.add) {
      if (automaticAdded(record)) { continue; }
      changeMembership(core::SavedTagAddMember{action.id, hash, addedSeconds});
      scheduleActions(parsed, record);
    } else {
      changeMembership(core::SavedTagRemoveMember{action.id, hash});
    }
  }
  if (lifecycle == initialLifecycle) { lifecycle.reset(); }
  if (current == original && !lifecycle && options.empty() && moves.empty() && tracker.empty()) { return std::nullopt; }
  return ArchiveTagRestore{config ? std::optional<ConfigFile>{std::move(*config)} : std::nullopt,
      std::move(current), lifecycle, std::move(options), std::move(moves), std::move(tracker)};
} catch (const Error& error) {
  return std::unexpected(error);
} catch (const std::bad_alloc&) {
  return std::unexpected(Error{ErrorCode::Io, "Insufficient memory to restore archived tags"});
}

} // namespace biglybtc::storage::detail

namespace biglybtc::storage {
std::string archiveRestoredTagName(const TagManagerStartupMode& mode) {
  return detail::restoredName(mode.stockTagLocale());
}
} // namespace biglybtc::storage
