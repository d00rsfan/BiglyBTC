// SPDX-License-Identifier: GPL-2.0-or-later
#include "download_archive_tags.hpp"
#include "category_store.hpp"
#include "download_archive.hpp"
#include "encoded_document.hpp"
#include "biglybtc/saved_download_tag_edits.hpp"
#include "biglybtc/stock_tag_names.hpp"
#include "original_filename_policy.hpp"
#include "state_file_io.hpp"

#include <algorithm>
#include <bit>
#include <charconv>
#include <deque>
#include <limits>
#include <new>
#include <set>
#include <utility>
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
  if (!std::in_range<std::int32_t>(id)) { return std::nullopt; }
  return static_cast<std::int32_t>(id);
}

const core::Node& savedRecord(const core::SavedDownloadTags& tags, const core::SavedDownloadTag& tag) {
  return tags.source->find("3")->children.at(tag.sourceIndex * 2 + 1);
}

struct MembershipAction {
  std::int32_t id;
  bool add;
};

struct ArchiveScript {
  std::string text;
  std::string tagName;
};

struct ScriptAction {
  std::int32_t tagId;
};

std::string_view javaTrim(std::string_view value) {
  while (!value.empty() && static_cast<unsigned char>(value.front()) <= 0x20) { value.remove_prefix(1); }
  while (!value.empty() && static_cast<unsigned char>(value.back()) <= 0x20) { value.remove_suffix(1); }
  return value;
}

std::string lowerAscii(std::string_view value) {
  std::string result(value);
  for (auto& letter : result) {
    if (letter >= 'A' && letter <= 'Z') { letter = static_cast<char>(letter - 'A' + 'a'); }
  }
  return result;
}

std::string_view takeField(std::string_view& value, char delimiter) {
  const auto position = value.find(delimiter);
  const auto field = value.substr(0, position);
  value.remove_prefix(position == std::string_view::npos ? value.size() : position + 1);
  return field;
}

std::string simpleApiScriptBody(std::string_view source) {
  source = javaTrim(source);
  const auto type = lowerAscii(source.substr(0, 10));
  require(type.starts_with("plugin"), ErrorCode::Unsupported, "No provider for the archived tag script type");
  const auto open = source.find('(');
  const auto close = source.rfind(')');
  require(source.size() >= 10 && open < close && close != std::string_view::npos, ErrorCode::InvalidFormat,
      "Malformed archived plugin script");
  auto arguments = javaTrim(source.substr(open + 1, close - open - 1));
  if (arguments.size() >= 2 && arguments.front() == '"' && arguments.back() == '"') {
    arguments.remove_prefix(1);
    arguments.remove_suffix(1);
  }
  std::string unescaped;
  unescaped.reserve(arguments.size());
  for (std::size_t i = 0; i < arguments.size(); ++i) {
    if (arguments[i] == '\\' && i + 1 < arguments.size() && arguments[i + 1] == '"') { ++i; }
    unescaped.push_back(arguments[i]);
  }
  std::string_view pluginAndBody = unescaped;
  require(pluginAndBody.contains(','), ErrorCode::InvalidFormat, "Archived plugin script has no command");
  auto plugin = javaTrim(takeField(pluginAndBody, ','));
  if (plugin.ends_with('+')) { plugin.remove_suffix(1); }
  require(plugin == "simpleapi" || plugin == "azintsimpleapi", ErrorCode::Unsupported,
      "The archived script's plugin provider is unavailable");
  auto body = javaTrim(pluginAndBody);
  // SimpleAPI also accepts an independently quoted command list.
  constexpr std::string_view quotes[] = {"\"", "“", "”"};
  for (const auto first : quotes) {
    if (!body.starts_with(first)) { continue; }
    for (const auto last : quotes) {
      if (body.size() > first.size() + last.size() && body.ends_with(last)) {
        return std::string(javaTrim(body.substr(first.size(), body.size() - first.size() - last.size())));
      }
    }
  }
  return std::string(body);
}

std::string decodeSimpleApiArgument(std::string_view value) {
  std::string decoded;
  decoded.reserve(value.size());
  for (std::size_t pos = 0; pos < value.size(); ++pos) {
    const auto letter = value[pos];
    if (letter != '%') {
      decoded.push_back(letter == '+' ? ' ' : letter);
      continue;
    }
    // UrlUtils.decode drops an incomplete trailing escape.
    if (value.size() - pos < 3) { break; }
    const auto* first = value.data() + pos + 1;
    unsigned byte = 0;
    const auto parsed = std::from_chars(first, first + 2, byte, 16);
    require(parsed.ec == std::errc{} && parsed.ptr == first + 2, ErrorCode::InvalidFormat,
        "Invalid URL encoding in archived Simple API script");
    decoded.push_back(static_cast<char>(byte));
    pos += 2;
  }
  return decoded;
}

struct ScriptTagChange {
  std::string name;
  bool add;
};

struct ScriptCategoryChange {
  std::string name;
};

struct ScriptNetworkChange {
  std::vector<std::string> networks;
};

struct ScriptAttributeChanges {
  std::vector<std::string> names, values;
};

struct ScriptFileAttributes {
  std::vector<std::string> indexes, names, values;
};

struct ScriptPeerSources {
  std::string expression;
};

std::optional<std::variant<ScriptTagChange, ScriptCategoryChange, ScriptNetworkChange, ScriptAttributeChanges,
    ScriptPeerSources, ScriptFileAttributes, core::ArchiveAlert, core::ArchiveSound>>
simpleApiArchiveCommand(
    std::string_view command) {
  std::map<std::string, std::vector<std::string>> arguments;
  while (!command.empty()) {
    auto entry = takeField(command, '&');
    // Java's split drops trailing empty fields and looks for exactly one value.
    while (entry.ends_with('=')) { entry.remove_suffix(1); }
    const auto name = lowerAscii(takeField(entry, '='));
    arguments[name].push_back(entry.contains('=') ? std::string{} : decodeSimpleApiArgument(entry));
  }
  const auto methodArg = arguments.find("method");
  const auto method = methodArg == arguments.end() ? std::string{} : lowerAscii(methodArg->second.back());
  if (method == "test") { return std::nullopt; }
  if (method == "setnetworks") {
    const auto found = arguments.find("networks");
    require(found != arguments.end(), ErrorCode::InvalidFormat,
        "Archived Simple API network command has no network list");
    auto names = javaTrim(found->second.back());
    while (names.ends_with(',')) { names.remove_suffix(1); }
    ScriptNetworkChange change;
    while (!names.empty()) {
      const auto name = lowerAscii(javaTrim(takeField(names, ',')));
      if (name == "public") { change.networks.emplace_back("Public"); }
      else if (name == "i2p") { change.networks.emplace_back("I2P"); }
      else if (name == "tor") { change.networks.emplace_back("Tor"); }
      else { throw Error{ErrorCode::InvalidFormat, "Invalid network in archived Simple API command"}; }
    }
    return change;
  }
  if (method == "setdownloadattribute") {
    auto names = arguments.find("name");
    auto values = arguments.find("value");
    require(names != arguments.end() && values != arguments.end() && names->second.size() == values->second.size(),
        ErrorCode::InvalidFormat, "Archived Simple API attribute command requires a value for each name");
    return ScriptAttributeChanges{std::move(names->second), std::move(values->second)};
  }
  if (method == "setdownloadfileattribute") {
    auto indexes = arguments.find("index");
    auto names = arguments.find("name");
    auto values = arguments.find("value");
    require(indexes != arguments.end() && names != arguments.end() && values != arguments.end() &&
        names->second.size() == values->second.size() && names->second.size() == indexes->second.size(),
        ErrorCode::InvalidFormat, "Archived file attribute command requires an index, name and value for each assignment");
    return ScriptFileAttributes{std::move(indexes->second), std::move(names->second), std::move(values->second)};
  }
  if (method == "setpeersources") {
    auto value = arguments.find("peersources");
    require(value != arguments.end(), ErrorCode::InvalidFormat,
        "Archived Simple API peer source command has no source list");
    return ScriptPeerSources{std::move(value->second.back())};
  }
  if (method=="alert") {
    const auto read=[&](std::string_view key) -> std::optional<std::string> {
      const auto found=arguments.find(std::string(key));
      return found==arguments.end()?std::nullopt:std::optional{std::move(found->second.back())};
    };
    const auto type=read("type").value_or("info");
    require(type=="info"||type=="error",ErrorCode::InvalidFormat,"Invalid type in archived Simple API alert");
    return core::ArchiveAlert{read("caption").value_or(""),read("details").value_or(""),type=="error"};
  }
  if (method=="playsound") {
    auto file=arguments.find("file");
    return core::ArchiveSound{file==arguments.end()?std::string{}:std::move(file->second.back())};
  }
  const bool category = method == "addcategory" || method == "setcategory";
  const bool add = method == "addtag";
  require(category || add || method == "removetag", ErrorCode::Unsupported, "Archived Simple API method is unavailable");
  auto name = arguments.find("tag");
  if ((add || category) && name == arguments.end()) { name = arguments.find("category"); }
  require(name != arguments.end(), ErrorCode::InvalidFormat, "Archived Simple API tag command has no tag name");
  if (category) { return ScriptCategoryChange{std::move(name->second.back())}; }
  return ScriptTagChange{std::move(name->second.back()), add};
}

ArchiveCategoryEdit readArchiveCategories(const ProfileLease& lease, std::stop_token stop) {
  require(!hasPendingCategoryDeletion(lease), ErrorCode::Conflict, "Resolve saved category recovery before restoring a category");
  const auto store = CategoryStore::open(lease, stop);
  if (!store) { throw store.error(); }
  const auto snapshot = (*store)->snapshot();
  if (!snapshot) { throw snapshot.error(); }
  require(snapshot->writable() && snapshot->categories(), ErrorCode::Conflict,
      "Resolve saved category definitions before restoring a category");
  const auto& source = snapshot->categories()->source->originalBytes();
  return {snapshot->missing() ? std::optional<std::string>{} : std::optional{source}, source};
}

constexpr std::string_view OriginalPeerSources[] = {
  "Tracker", "DHT", "PeerExchange", "Plugin", "Incoming", "HolePunch"
};

struct ArchivedPeerSourcePolicy {
  ArchivePeerSources initial;
  std::vector<std::string> denied;
  bool privateTorrent = false;
  bool dhtBackup = true;

  bool permits(std::string_view name) const {
    return (name != "DHT" || (!privateTorrent && dhtBackup)) &&
        (name != "PeerExchange" || !privateTorrent) &&
        std::ranges::find(denied, name) == denied.end();
  }
};

std::vector<std::string> archivedPeerSourceList(const core::Node* attributes, std::string_view key) {
  const auto* list = attributes ? attributes->find(key) : nullptr;
  if (!list) { return {}; }
  require(list->type == core::Node::Type::List, ErrorCode::InvalidFormat, "Invalid archived peer source list");
  std::vector<std::string> names;
  for (const auto& value : list->children) {
    if (value.type == core::Node::Type::Bytes) { names.emplace_back(value.bytes); }
  }
  return names;
}

ArchivedPeerSourcePolicy archivedPeerSourcePolicy(const ProfileLease& lease, std::string_view archivedState) {
  const auto state = EncodedDocument::parse(std::string(archivedState), compatibleConfigLimits());
  require(state.has_value(), ErrorCode::InvalidFormat, "Cannot read archived state for peer sources");
  const auto* attributes = state->document().find("attributes");
  const auto* info = state->document().find("info");
  const auto* properties = state->document().find("azureus_properties");
  const auto* isPrivate = info ? info->find("private") : nullptr;
  const auto* dhtBackup = properties ? properties->find("dht_backup_enable") : nullptr;
  const auto* version = attributes ? attributes->find("version") : nullptr;
  ArchivedPeerSourcePolicy policy;
  policy.initial.enabled = archivedPeerSourceList(attributes, "peersources");
  policy.denied = archivedPeerSourceList(attributes, "peersourcesdenied");
  policy.privateTorrent = isPrivate && isPrivate->type == core::Node::Type::Integer &&
      static_cast<std::uint32_t>(isPrivate->integer) != 0;
  policy.dhtBackup = !dhtBackup || dhtBackup->type != core::Node::Type::Integer || dhtBackup->integer == 1;
  policy.initial.upgradeVersion = !version || version->type != core::Node::Type::Integer ||
      std::bit_cast<std::int32_t>(static_cast<std::uint32_t>(version->integer)) < 2;
  if (!policy.initial.upgradeVersion) { return policy; }

  const auto config = ConfigFile::load(lease, "biglybt.config", compatibleConfigLimits());
  if (!config && config.error().code != ErrorCode::Missing) { throw config.error(); }
  require(!config || config->recoverySource() == RecoverySource::Primary, ErrorCode::Conflict,
      "Resolve the saved peer source defaults before restoring archived options");
  const auto defaultEnabled = [&](std::string_view name) {
    const auto setting = "Peer Source Selection Default." + std::string(name);
    const auto* value = config ? config->document().find(setting) : nullptr;
    return !value || (value->type == core::Node::Type::Integer && value->integer != 0);
  };
  auto& enabled = policy.initial.enabled;
  const bool hasKnownSource = std::ranges::any_of(OriginalPeerSources, [&](std::string_view name) {
    return std::ranges::find(enabled, name) != enabled.end();
  });
  if (!hasKnownSource) {
    enabled.clear();
    for (const auto name : OriginalPeerSources) {
      if (policy.permits(name) && defaultEnabled(name)) { enabled.emplace_back(name); }
    }
  } else if (policy.permits("HolePunch") && defaultEnabled("HolePunch") &&
      std::ranges::find(enabled, "HolePunch") == enabled.end()) {
    enabled.emplace_back("HolePunch");
  }
  return policy;
}

void applyScriptPeerSources(const ScriptPeerSources& change, const ArchivedPeerSourcePolicy& policy,
    std::optional<ArchivePeerSources>& staged) {
  auto expression = javaTrim(change.expression);
  if (lowerAscii(expression) == "all") {
    ArchivePeerSources replacement{{}, policy.initial.upgradeVersion};
    for (const auto name : OriginalPeerSources) {
      if (policy.permits(name)) { replacement.enabled.emplace_back(name); }
    }
    staged = std::move(replacement);
    return;
  }

  while (expression.ends_with(',')) { expression.remove_suffix(1); }
  bool toggled = false;
  std::vector<std::string> replacement;
  while (!expression.empty()) {
    auto field = javaTrim(takeField(expression, ','));
    const bool enable = field.starts_with('+');
    const bool disable = field.starts_with('-');
    if (enable || disable) { field.remove_prefix(1); }
    const auto canonical = lowerAscii(field);
    const auto source = std::ranges::find_if(OriginalPeerSources, [&](std::string_view name) {
      return canonical == lowerAscii(name);
    });
    require(source != std::end(OriginalPeerSources), ErrorCode::InvalidFormat,
        "Invalid source in archived Simple API peer source command");
    if (enable || disable) {
      toggled = true;
      if (enable && !policy.permits(*source)) { continue; }
      const auto& current = staged ? staged->enabled : policy.initial.enabled;
      const auto at = std::ranges::find(current, *source);
      if ((enable && at != current.end()) || (disable && at == current.end())) { continue; }
      const auto index = at - current.begin();
      if (!staged) { staged = policy.initial; }
      if (enable) { staged->enabled.emplace_back(*source); }
      else { staged->enabled.erase(staged->enabled.begin() + index); }
    } else {
      replacement.emplace_back(*source);
    }
  }
  if (toggled) {
    require(replacement.empty(), ErrorCode::InvalidFormat,
        "Archived Simple API peer source command mixes replacement and toggles");
    if (!staged && policy.initial.upgradeVersion) { staged = policy.initial; }
  } else {
    std::erase_if(replacement, [&](const auto& name) { return !policy.permits(name); });
    staged = ArchivePeerSources{std::move(replacement), policy.initial.upgradeVersion};
  }
}

template<class Integer>
Integer scriptInteger(std::string_view value) {
  if (value.starts_with('+')) {
    value.remove_prefix(1);
    require(!value.empty() && value.front() >= '0' && value.front() <= '9', ErrorCode::InvalidFormat,
        "Invalid number in archived Simple API command");
  }
  require(!value.empty(), ErrorCode::InvalidFormat, "Invalid number in archived Simple API command");
  Integer result = 0;
  const auto* end = value.data() + value.size();
  const auto parsed = std::from_chars(value.data(), end, result);
  require(parsed.ec == std::errc{} && parsed.ptr == end, ErrorCode::InvalidFormat,
      "Invalid number in archived Simple API command");
  return result;
}

bool scriptBoolean(std::string_view value) {
  const auto text = lowerAscii(value);
  if (text == "true" || text == "1" || text == "y") { return true; }
  require(text == "false" || text == "0" || text == "n", ErrorCode::InvalidFormat,
      "Invalid boolean in archived Simple API command");
  return false;
}

std::pair<std::string,bool> scriptPluginAnnounce(const ProfileLease& lease, std::string_view archivedState,
    std::string_view value) {
  std::optional<std::string> plugin;
  std::optional<bool> enable;
  while (!value.empty()) {
    auto field = takeField(value, '&');
    while (field.ends_with('=')) { field.remove_suffix(1); }
    const auto name = lowerAscii(takeField(field, '='));
    const auto setting = field.contains('=') ? std::string{} : decodeSimpleApiArgument(field);
    if (name == "id") { plugin = lowerAscii(setting); }
    if (name == "enableannounce") { enable = scriptBoolean(setting); }
  }
  require(plugin.has_value(), ErrorCode::InvalidFormat, "Archived plugin option has no plugin ID");
  if (*plugin == "dht") { *plugin = "azbpdhdtracker"; }
  if (*plugin == "i2p") { *plugin = "azneti2phelper"; }
  require(*plugin == "azbpdhdtracker" || *plugin == "azneti2phelper" || *plugin == "mldht", ErrorCode::Unsupported,
      "Archived plugin option provider is unavailable");
  require(enable.has_value(), ErrorCode::InvalidFormat, "Archived plugin option has no enableannounce value");

  const auto settings = ConfigFile::load(lease, "biglybt.config", compatibleConfigLimits());
  if (!settings && settings.error().code != ErrorCode::Missing) { throw settings.error(); }
  require(!settings || settings->recoverySource() == RecoverySource::Primary, ErrorCode::Conflict,
      "Resolve the saved tracker plugin settings first");
  const auto* enabled = settings ? settings->document().find("PluginInfo." + *plugin + ".enabled") : nullptr;
  require(!enabled || (enabled->type == core::Node::Type::Integer && static_cast<std::uint32_t>(enabled->integer) != 0),
      ErrorCode::Unsupported, "The selected tracker plugin is disabled");

  const auto saved = EncodedDocument::parse(std::string(archivedState), compatibleConfigLimits());
  require(saved.has_value(), ErrorCode::InvalidFormat, "Cannot read the archived tracker plugin option");
  const auto* attributes = saved->document().find("attributes");
  const auto* options = attributes ? attributes->find("pluginoptions") : nullptr;
  const auto* tracker = options ? options->find(*plugin) : nullptr;
  require((!options || options->type == core::Node::Type::Dictionary) &&
      (!tracker || tracker->type == core::Node::Type::Dictionary), ErrorCode::InvalidFormat,
      "Invalid archived tracker plugin options dictionary");
  return {std::move(*plugin),*enable};
}

void applyScriptAttributes(const ProfileLease& lease, std::string_view archivedState,
    const ScriptAttributeChanges& changes, ArchiveTagOptions& options,
    std::vector<ArchivePostRestoreAction>& actions) {
  for (std::size_t index = 0; index < changes.names.size(); ++index) {
    const auto name = lowerAscii(changes.names[index]);
    const auto& value = changes.values[index];
    if (name == "displayname" || name == "usercomment") {
      options.textAttributes.insert_or_assign(name == "displayname" ? "displayname" : "comment", value);
    } else if (name == "ipfilterenable") {
      options.ipFilterEnabled=scriptBoolean(value);
    } else if (name == "uploadspeedlimit") {
      options.uploadRate = scriptInteger<std::int32_t>(value);
    } else if (name == "downloadspeedlimit") {
      options.downloadRate = scriptInteger<std::int32_t>(value);
    } else if (name == "completedon") {
      const auto seconds = scriptInteger<std::int64_t>(value);
      const auto millis = std::bit_cast<std::int64_t>(static_cast<std::uint64_t>(seconds) * 1000u);
      options.parameters.insert_or_assign("stats.download.completed.time", millis);
      options.lastCompleted = millis;
    } else if (name == "pluginoption") {
      auto [plugin,enable]=scriptPluginAnnounce(lease,archivedState,value);
      options.pluginAnnounces.insert_or_assign(std::move(plugin),enable);
    } else if (name == "torrentname" || name == "savepath") {
#ifdef _WIN32
      constexpr char pathListSeparator=';';
#else
      constexpr char pathListSeparator=':';
#endif
      require(!value.contains(pathListSeparator),ErrorCode::UnsafePath,"The archived name contains a path separator");
      const auto conversion=readOriginalFilenameConversions(lease);
      if (!conversion) { throw conversion.error(); }
      auto stem=compat::originalFilenameComponent(value,*conversion);
      require(stem.has_value(),ErrorCode::UnsafePath,"The original download name is unsafe");
      require(actions.size()<MaximumArchivePostRestoreActions,ErrorCode::InvalidFormat,"Too many archive tag actions");
      if (name=="torrentname") { actions.emplace_back(ArchiveMetainfoRename{std::move(*stem)}); }
      else { actions.emplace_back(ArchiveDataRename{std::move(*stem)}); }
    } else {
      throw Error{ErrorCode::Unsupported, "Archived Simple API download attribute is unavailable"};
    }
  }
}

struct ArchiveScriptFileState {
  std::vector<compat::FilePolicy> values;
  std::vector<bool> padding;
  bool changed = false;
  bool deferred = false;
};

ArchiveScriptFileState archiveFilePolicies(const ProfileLease& lease, std::string_view state,
    const core::Node& savedDownload) {
  const auto document = EncodedDocument::parse(std::string(state), compatibleConfigLimits());
  require(document.has_value(), ErrorCode::InvalidFormat, "Cannot read archived metadata for file priorities");
  const auto layout = readOriginalLayout(lease, document->document());
  if (!layout) { throw layout.error(); }
  auto policies = compat::originalFilePolicy(savedDownload, layout->files.size());
  require(policies.has_value(), ErrorCode::InvalidFormat, "Cannot read archived file priorities");
  ArchiveScriptFileState result{std::move(*policies), {}};
  result.padding.reserve(layout->files.size());
  for (const auto& file : layout->files) { result.padding.push_back(file.padding); }
  return result;
}

void deferArchiveFileActions(ArchiveScriptFileState& files, std::optional<std::vector<compat::FilePolicy>>& staged) {
  if (!files.deferred && files.changed) {
    // Priorities set while a file is skipped only survive within this dispatcher run.
    staged = files.values;
    for (auto& file : *staged) { if (file.skipped) { file.priority = 0; } }
  }
  files.deferred = true;
}

void applyScriptFileAttributes(const ScriptFileAttributes& changes, ArchiveScriptFileState& files,
    std::optional<std::vector<compat::FilePolicy>>& staged, std::vector<ArchivePostRestoreAction>& actions) {
  const auto enqueue = [&](ArchivePostRestoreAction action) {
    require(actions.size() < MaximumArchivePostRestoreActions, ErrorCode::Unsupported, "Too many archived file actions");
    actions.push_back(std::move(action));
  };
  for (std::size_t i = 0; i < changes.indexes.size(); ++i) {
    const auto number = scriptInteger<std::int32_t>(changes.indexes[i]);
    const auto index = static_cast<std::size_t>(number);
    require(number >= 0 && index < files.values.size(), ErrorCode::InvalidFormat,
        "Archived file attribute index is outside the torrent's file list");
    const auto name = lowerAscii(changes.names[i]);
    auto& current = files.values[index];
    if (name == "skipped") {
      const auto skipped = scriptBoolean(changes.values[i]);
      require(!files.padding[index], ErrorCode::Unsupported, "Archived script cannot select a padding file");
      deferArchiveFileActions(files, staged);
      enqueue(ArchiveFileAction{index, skipped ? 0 : current.priority, skipped});
      current.skipped = skipped;
      continue;
    }
    if (name == "datapath") {
      require(!files.padding[index], ErrorCode::Unsupported, "Archived script cannot move a padding file");
      require(changes.values[i].size() <= 32768, ErrorCode::Unsupported, "Archived data path exceeds its bound");
      deferArchiveFileActions(files, staged);
      enqueue(ArchiveFilePathAction{index, changes.values[i]});
      continue;
    }
    if (name != "priority") { continue; }
    auto priority = scriptInteger<std::int32_t>(changes.values[i]);
    // Original stores MIN_VALUE as MIN_VALUE, which reopens as MIN_VALUE+1.
    if (priority == std::numeric_limits<std::int32_t>::min()) { ++priority; }
    if (current.priority == priority) { continue; }
    if (!current.skipped) {
      if (files.deferred) { enqueue(ArchiveFileAction{index, priority, std::nullopt}); }
      else { files.changed = true; }
    }
    current.priority = priority;
  }
}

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
    std::string_view archivedState, const core::Node& archivedDownload, std::int64_t addedSeconds, bool markRestored,
    std::optional<ArchiveTagLifecycle> lifecycle, std::stop_token stop) try {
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
  std::deque<std::variant<assignment::Effect, ArchiveTagOptions, MembershipAction, ScriptAction>> pending;
  // A tag can be added repeatedly by cascades. Its script definition stays
  // fixed during restore, so queue only its identity on each assignment.
  std::map<std::int32_t, ArchiveScript> scripts;
  ArchiveTagOptions options;
  std::vector<ArchivePostRestoreAction> actions;
  std::vector<ArchiveTrackerAction> tracker;
  std::vector<Error> warnings;
  std::vector<core::ArchiveNotification> notifications;
  std::optional<std::string> archivedDisplayName;
  std::optional<bool> simpleApiEnabled;
  std::optional<ArchivedPeerSourcePolicy> peerSourcePolicy;
  std::optional<ArchiveScriptFileState> filePolicies;
  std::optional<ArchiveCategoryEdit> categories;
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
  const auto consumeAction = [&] {
    require(remainingActions != 0, ErrorCode::Unsupported, "The archived tag action sequence did not settle within its limit");
    --remainingActions;
  };
  const auto createTag = [&](std::string_view name, bool marker) {
    const auto created = core::editSavedDownloadTags(current, core::SavedTagCreate{std::string(name), allocationCounter,
        std::nullopt, marker ? std::optional<bool>{false} : std::nullopt});
    require(created && created->createdId && created->allocationCounter, ErrorCode::InvalidFormat,
        "Cannot create the original archived tag");
    allocationCounter = created->allocationCounter;
    current = created->value.source->originalBytes();
    return *created->createdId;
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
        consumeAction();
        const auto id = manualTagId(entry.bytes);
        if (id && std::ranges::find(tags.tags, id, &core::SavedDownloadTag::id) != tags.tags.end()) {
          pending.emplace_back(MembershipAction{*id, add});
        }
      }
    }
  };
  const auto scheduleActions = [&](const core::SavedDownloadTags& tags, const core::SavedDownloadTag& tag) {
    const auto& record = savedRecord(tags, tag);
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
        const auto moveFlags = flags ? flags->integer : 1;
        for (const auto bit : {1, 2}) {
          if (moveFlags & bit) {
            require(actions.size() < MaximumArchivePostRestoreActions, ErrorCode::Unsupported, "Too many archived tag actions");
            actions.emplace_back(ArchiveTagMove{std::string(path->bytes), bit == 2});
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
    if (enabled & assignment::Script) {
      const auto* settings = record.find("c");
      const auto* script = settings ? settings->find("eos.scr") : nullptr;
      if (script && !script->bytes.empty()) {
        consumeAction();
        const auto id = *tag.id;
        if (!scripts.contains(id)) {
          scripts.emplace(id, ArchiveScript{std::string(script->bytes), displayName(tag, locale)});
        }
        pending.emplace_back(ScriptAction{id});
      }
    }
  };
  const auto applyMembership = [&](const core::SavedDownloadTags& tags, const core::SavedDownloadTag& tag,
      bool add, bool scripted) {
    const bool member = std::ranges::find(tag.uniqueHashes, hash) != tag.uniqueHashes.end();
    if (member == add) { return true; }
    const auto& record = savedRecord(tags, tag);
    if (!tag.id || !core::archiveSavedTagMembershipEffects(tags, record, !add || lifecycle.has_value())) { return false; }
    if (add) {
      if (!scripted && automaticAdded(record)) { return false; }
      changeMembership(core::SavedTagAddMember{*tag.id, hash, addedSeconds});
      scheduleActions(tags, tag);
    } else {
      changeMembership(core::SavedTagRemoveMember{*tag.id, hash});
    }
    return true;
  };
  const auto tagByName = [&](const core::SavedDownloadTags& tags, std::string_view name) {
    return std::ranges::find_if(tags.tags, [&](const auto& tag) { return tag.rawName && displayName(tag, locale) == name; });
  };
  const auto restoreName = [&](std::string_view name, bool marker, bool allocateOnly = false) {
    const auto parsed = readTags();
    const auto found = tagByName(parsed, name);
    std::int32_t id;
    if (found == parsed.tags.end()) {
      id = createTag(name, marker);
    } else {
      require(found->id.has_value(), ErrorCode::InvalidFormat, "Original manual tag has no identity");
      id = *found->id;
      const auto& record = savedRecord(parsed, *found);
      if ((!marker && automaticAdded(record)) || std::ranges::find(found->uniqueHashes, hash) != found->uniqueHashes.end()) { return; }
      if (!allocateOnly) {
        if (!core::archiveSavedTagMembershipEffects(parsed, record, lifecycle.has_value())) { return; }
        scheduleActions(parsed, *found);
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
    if (const auto* invocation = std::get_if<ScriptAction>(&next)) {
      const auto& script = scripts.at(invocation->tagId);
      try {
        const auto body = simpleApiScriptBody(script.text);
        if (!simpleApiEnabled) {
          const auto settings = ConfigFile::load(lease, "biglybt.config", compatibleConfigLimits());
          if (!settings && settings.error().code != ErrorCode::Missing) { throw settings.error(); }
          require(!settings || settings->recoverySource() == RecoverySource::Primary, ErrorCode::Conflict,
              "Resolve the saved Simple API plugin settings first");
          const auto* enabled = settings ? settings->document().find("PluginInfo.azintsimpleapi.enabled") : nullptr;
          simpleApiEnabled = !enabled ||
              (enabled->type == core::Node::Type::Integer && static_cast<std::uint32_t>(enabled->integer) != 0);
        }
        require(*simpleApiEnabled, ErrorCode::Unsupported, "The Simple API plugin is disabled in the saved profile");
        std::string_view commands = body;
        while (!commands.empty()) {
          require(!stop.stop_requested(), ErrorCode::Cancelled, "Archive tag restoration cancelled");
          const auto command = javaTrim(takeField(commands, ';'));
          if (command.empty()) { continue; }
          consumeAction();
          auto action = simpleApiArchiveCommand(command);
          if (!action) { continue; }
          if (auto* networks = std::get_if<ScriptNetworkChange>(&*action)) {
            options.networks = std::move(networks->networks);
            continue;
          }
          if (const auto* attributes = std::get_if<ScriptAttributeChanges>(&*action)) {
            applyScriptAttributes(lease, archivedState, *attributes, options, actions);
            continue;
          }
          if (const auto* peerSources = std::get_if<ScriptPeerSources>(&*action)) {
            if (!peerSourcePolicy) { peerSourcePolicy = archivedPeerSourcePolicy(lease, archivedState); }
            applyScriptPeerSources(*peerSources, *peerSourcePolicy, options.peerSources);
            continue;
          }
          if (const auto* attributes = std::get_if<ScriptFileAttributes>(&*action)) {
            if (!filePolicies) { filePolicies = archiveFilePolicies(lease, archivedState, archivedDownload); }
            applyScriptFileAttributes(*attributes, *filePolicies, options.filePolicies, actions);
            continue;
          }
          if (auto* alert=std::get_if<core::ArchiveAlert>(&*action)) {
            const auto currentName=options.textAttributes.find("displayname");
            if (currentName==options.textAttributes.end()&&!archivedDisplayName) {
              const auto source=EncodedDocument::parse(std::string(archivedState),compatibleConfigLimits());
              require(source.has_value(),ErrorCode::InvalidFormat,"Cannot read the archived alert display name");
              const auto* attributes=source->document().find("attributes");
              const auto* name=attributes?attributes->find("displayname"):nullptr;
              if (name&&name->type==core::Node::Type::Bytes) {
                archivedDisplayName=std::string(name->bytes);
              } else {
                const auto layout=readOriginalLayout(lease,source->document());
                archivedDisplayName=layout?layout->name:hash.hex();
              }
            }
            const auto& display=currentName==options.textAttributes.end()?*archivedDisplayName:currentName->second;
            alert->details=alert->details.empty()?display:display+"\n\n"+alert->details;
            notifications.emplace_back(std::move(*alert));
            continue;
          }
          if (auto* sound=std::get_if<core::ArchiveSound>(&*action)) {
            notifications.emplace_back(std::move(*sound));
            continue;
          }
          if (const auto* choice = std::get_if<ScriptCategoryChange>(&*action)) {
            if (!categories) { categories = readArchiveCategories(lease, stop); }
            if (!choice->name.empty()) {
              auto edit = core::editSavedCategories(categories->after, core::SavedCategoryCreate{choice->name});
              require(edit.has_value(), ErrorCode::InvalidFormat, "Cannot create the category requested by an archived script");
              if (edit->changed) { categories->after = edit->value.source->originalBytes(); }
            } else if (!options.category) {
              const auto source = EncodedDocument::parse(std::string(archivedState), compatibleConfigLimits());
              require(source.has_value(), ErrorCode::InvalidFormat, "Cannot inspect the archived category assignment");
              const auto assigned = core::readSavedCategoryAssignment(categories->after, source->document().originalBytes());
              require(assigned.has_value(), ErrorCode::InvalidFormat, "Cannot inspect the archived category assignment");
              if (!assigned->resolved) { continue; }
            }
            options.category = choice->name;
            continue;
          }
          const auto& change = std::get<ScriptTagChange>(*action);
          const auto parsed = readTags();
          const auto tag = tagByName(parsed, change.name);
          if (tag == parsed.tags.end()) {
            require(change.add, ErrorCode::Missing, "Script could not find the tag to remove");
            changeMembership(core::SavedTagAddMember{createTag(change.name, false), hash, addedSeconds});
          } else {
            require(applyMembership(parsed, *tag, change.add, true), ErrorCode::Unsupported,
                "Script target has unsupported tag effects");
          }
        }
      } catch (const Error& error) {
        if (error.code == ErrorCode::Cancelled || remainingActions == 0) { throw; }
        warnings.push_back({error.code, "Script on tag " + script.tagName + " failed. " + error.message});
      }
      continue;
    }
    const auto action = std::get<MembershipAction>(next);
    const auto parsed = readTags();
    const auto found = std::ranges::find(parsed.tags, std::optional{action.id}, &core::SavedDownloadTag::id);
    if (found != parsed.tags.end()) { applyMembership(parsed, *found, action.add, false); }
  }
  if (lifecycle == initialLifecycle) { lifecycle.reset(); }
  if (categories && (!options.category || options.category->empty()) &&
      categories->after == categories->before.value_or("de")) { categories.reset(); }
  if (filePolicies && filePolicies->changed && !filePolicies->deferred) {
    options.filePolicies = std::move(filePolicies->values);
    for (auto& file : *options.filePolicies) { if (file.skipped) { file.priority = 0; } }
  }
  if (current == original && !lifecycle && options.empty() && actions.empty() && tracker.empty() && warnings.empty() && notifications.empty()) {
    return std::nullopt;
  }
  return ArchiveTagRestore{config ? std::optional<ConfigFile>{std::move(*config)} : std::nullopt,
      std::move(current), lifecycle, std::move(options), std::move(actions), std::move(tracker), std::move(warnings),
      std::move(categories),std::move(notifications)};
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
