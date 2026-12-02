// SPDX-License-Identifier: GPL-2.0-or-later
constexpr std::string_view DiscoverySchema="BiglyBTC.Subscription.Discovery.V1";
constexpr std::string_view PlatformDiscoverySchema="BiglyBTC.Subscription.Discovery.V2";
constexpr std::string_view PublicDiscoverySchema="BiglyBTC.Subscription.Discovery.V3";
constexpr std::string_view SingletonDiscoverySchema="BiglyBTC.Subscription.Discovery.V4";
struct LocalSingletonIdentity {
  std::array<char,10> shortId;
  std::string privateKey;
};
using DiscoveryPublication=std::variant<DiscoveredSubscriptionPublication,LocalSingletonIdentity>;

struct DiscoveryIntent {
  DiscoveryPublication publication;
  std::string definition;
  std::optional<std::string> oldConfiguration,configurationBackup;
  std::string directoryIdentity;
  std::int64_t added;
  std::int32_t random;
  std::optional<std::int32_t> platformPopularity;
  bool anonymous=true;
};

struct DiscoveryPlan {
  std::string definitionName,configuration;
  bool alreadyPresent=false;
};

std::string discoveryDirectoryIdentity(const StateStamp& directory) {
  return std::to_string(directory.device)+":"+std::to_string(directory.inode);
}

std::expected<DiscoveryPlan,E> planDiscovery(const DiscoveryIntent& intent) {
  const auto* singleton=std::get_if<LocalSingletonIdentity>(&intent.publication);
  const auto* publication=std::get_if<DiscoveredSubscriptionPublication>(&intent.publication);
  const auto publicKey=singleton ? verifySingletonSubscription(singleton->shortId,intent.definition,singleton->privateKey,intent.anonymous) :
      publication->verifyPayload(intent.definition,intent.anonymous);
  if (!publicKey) { return std::unexpected(E::Malformed); }
  const auto identity=singleton ? SubscriptionAssociationHint{singleton->shortId,1,0} : publication->associationIdentity();
  const std::string sid(identity.shortId.data(),identity.shortId.size());
  const auto stem=QByteArray::fromStdString(sid).toHex().toUpper().toStdString();
  const auto body=core::Document::parse(intent.definition,ConfigLimits);
  if (!body) { return std::unexpected(E::Malformed); }
  const auto* vuze=body->find("vuze");
  const auto* components=vuze?vuze->find("components"):nullptr;
  if (!components||components->children.size()!=1) { return std::unexpected(E::Malformed); }
  const auto* content=components->children.front().find("content");
  const auto* details=content?content->find("details"):nullptr;
  const auto* name=details?details->find("name"):nullptr;
  const auto* format=details?details->find("az_version"):nullptr;
  const auto* singletonDetails=details?details->find("sin_details"):nullptr;
  const auto* key=singletonDetails?singletonDetails->find("key"):nullptr;
  const auto* signature=content?content->find("sig"):nullptr;
  const auto* hash=content?content->find("hash"):nullptr;
  const auto* signedSize=content?content->find("size"):nullptr;
  if (!bytes(name,MetaBytes)||!bytes(signature,64,true)||!bytes(hash,20)||!signedSize||bool(singleton)!=bool(singletonDetails)
      ||(singleton&&!bytes(key,2048,true))) { return std::unexpected(E::Malformed); }
  const auto index=parseSubscriptionIndex(intent.oldConfiguration.value_or("d4:subslee"));
  if (!index) { return std::unexpected(valueError(index.error())); }
  const auto& entries=*index->source->find("subs");
  bool installed=false;
  for (const auto& row:index->rows) {
    const auto& selected=row.selected;
    const auto& entry=entries.children[selected.sourceIndex];
    const auto* stored=entry.find("hash");
    const bool sameKey=selected.publicKey==*publicKey;
    const bool sameDefinition=singleton ? selected.singletonKey==key->bytes : sameKey&&!selected.singletonKey;
    if (!sameKey&&selected.shortId!=sid&&(!bytes(stored,20)||stored->bytes!=hash->bytes)) { continue; }
    if (installed||!sameDefinition||selected.shortId!=sid||row.anonymous!=intent.anonymous||
        (row.issue&&*row.issue!=SubscriptionValueError::Unsupported)) { return std::unexpected(E::Ambiguous); }
    installed=true;
  }
  if (installed) { return DiscoveryPlan{stem+".biglybt",{},true}; }
  if (entries.children.size()>=4096) { return std::unexpected(E::Limit); }
  const auto utfName=QString::fromUtf8(name->bytes.data(),static_cast<qsizetype>(name->bytes.size())).toUtf8();
  // SubscriptionImpl.toMap for ADD_TYPE_LOOKUP. Java lists the result before
  // the user subscribes. Download associations are recorded independently.
  std::map<std::string,std::string> row{{"name",bString({utfName.data(),static_cast<std::size_t>(utfName.size())})},
      {"public_key",bString(*publicKey)},{"version",bInteger(identity.version)},
      {"az_version",bInteger(format?format->integer:1)},{"is_public","i1e"},{"is_anonymous",bInteger(intent.anonymous?1:0)},
      {"hash",bString(hash->bytes)},{"sig",bString(signature->bytes)},{"sig_data_size",bInteger(signedSize->integer)},
      {"add_type","i3e"},{"add_time",bInteger(intent.added)},{"subscribed","i0e"},
      {"pop",bInteger(intent.platformPopularity.value_or(-1))},
      {"rand",bInteger(intent.random)},{"hupv","i0e"},{"sp","i0e"},{"spo","i0e"},{"history","de"}};
  if (singleton) {
    const auto encoded=core::encodeValue(*singletonDetails);
    if (!encoded) { return std::unexpected(E::Malformed); }
    row["sin_details"]=*encoded;
    row["private_key"]=bString(singleton->privateKey);
    row["spa"]="i0e";
  }
  auto configuration=*index->source;
  auto list=configuration.originalBytes().substr(entries.begin,entries.end-entries.begin-1);
  list+=bDictionary(row);
  list+='e';
  if (list.size()>MetaBytes||!configuration.replaceValue("subs",list)) {
    return std::unexpected(E::Limit);
  }
  auto changed=configuration.serialize();
  if (changed.size()>MetaBytes) { return std::unexpected(E::Limit); }
  return DiscoveryPlan{stem+".biglybt",std::move(changed)};
}

std::expected<std::string,E> serializeDiscovery(const DiscoveryIntent& intent) {
  std::map<std::string,std::string> fields{{"definition",bString(intent.definition)},
      {"configuration",intent.oldConfiguration?bString(*intent.oldConfiguration):"i0e"},
      {"configuration_backup",intent.configurationBackup?bString(*intent.configurationBackup):"i0e"},
      {"directory",bString(intent.directoryIdentity)},{"added",bInteger(intent.added)},
      {"random",bInteger(intent.random)}};
  if (const auto* singleton=std::get_if<LocalSingletonIdentity>(&intent.publication)) {
    fields["schema"]=bString(SingletonDiscoverySchema);
    fields["short_id"]=bString({singleton->shortId.data(),singleton->shortId.size()});
    fields["private_key"]=bString(singleton->privateKey);
    fields["anonymous"]=bInteger(intent.anonymous?1:0);
    return bDictionary(fields);
  }
  const auto& publication=std::get<DiscoveredSubscriptionPublication>(intent.publication);
  const auto identity=publication.associationIdentity();
  if (intent.anonymous&&intent.platformPopularity) {
    fields["schema"]=bString(PlatformDiscoverySchema);
    fields["short_id"]=bString({identity.shortId.data(),identity.shortId.size()});
    fields["popularity"]=bInteger(*intent.platformPopularity);
  } else {
    const auto association=encodeSubscriptionAssociationHint(identity);
    const auto wire=publication.encodePublication();
    if (!association||!wire) { return std::unexpected(E::Malformed); }
    fields["schema"]=bString(intent.anonymous?DiscoverySchema:PublicDiscoverySchema);
    fields["association"]=bString({association->data(),association->size()});
    fields["publication"]=bString(*wire);
    if (intent.platformPopularity) { fields["popularity"]=bInteger(*intent.platformPopularity); }
  }
  return bDictionary(fields);
}

std::expected<DiscoveryIntent,E> parseDiscovery(const core::Document& document,std::string_view schema) {
  const bool singleton=schema==SingletonDiscoverySchema;
  bool anonymous=schema!=PublicDiscoverySchema;
  const bool platform=schema==PlatformDiscoverySchema;
  const bool hasPopularity=platform||(!anonymous&&document.find("popularity"));
  const auto fields=(singleton||(!anonymous&&hasPopularity))?20u:18u;
  if (document.root().type!=core::Node::Type::Dictionary||document.root().children.size()!=fields||
      !unique(document.root())) { return std::unexpected(E::Malformed); }
  const auto* definition=document.find("definition");
  const auto* directory=document.find("directory");
  const auto* added=document.find("added");
  const auto* random=document.find("random");
  if (!bytes(definition,MetaBytes,true)||!bytes(directory,41,true)||!integer(document.root(),"added",0,INT64_MAX,-1)||
      !integer(document.root(),"random",INT32_MIN,INT32_MAX,INT64_MAX)) {
    return std::unexpected(E::Malformed);
  }
  std::optional<std::int32_t> popularity;
  if (hasPopularity) {
    if (!integer(document.root(),"popularity",-1,INT32_MAX,INT64_MAX)) { return std::unexpected(E::Malformed); }
    popularity=static_cast<std::int32_t>(document.find("popularity")->integer);
  }
  auto candidate=[&]()->std::expected<DiscoveryPublication,SubscriptionSeedError> {
    if (singleton) {
      LocalSingletonIdentity identity{};
      const auto* id=document.find("short_id");
      const auto* privateKey=document.find("private_key");
      const auto* route=document.find("anonymous");
      if (!bytes(id,identity.shortId.size())||id->bytes.size()!=identity.shortId.size()||!bytes(privateKey,25,true)||
          !route||route->type!=core::Node::Type::Integer||(route->integer!=0&&route->integer!=1)) {
        return std::unexpected(SubscriptionSeedError::Malformed);
      }
      std::ranges::copy(id->bytes,identity.shortId.begin());
      identity.privateKey=privateKey->bytes;
      anonymous=route->integer!=0;
      return DiscoveryPublication{std::move(identity)};
    }
    if (platform) {
      std::array<char,10> shortId;
      const auto* id=document.find("short_id");
      if (!bytes(id,shortId.size())||id->bytes.size()!=shortId.size()) {
        return std::unexpected(SubscriptionSeedError::Malformed);
      }
      std::ranges::copy(id->bytes,shortId.begin());
      return DiscoveredSubscriptionPublication::verifyDefinition(shortId,definition->bytes,true)
          .transform([](auto&& value)->DiscoveryPublication { return std::move(value); });
    }
    const auto* association=document.find("association");
    const auto* publication=document.find("publication");
    if (!bytes(association,14,true)||!bytes(publication,512,true)) {
      return std::unexpected(SubscriptionSeedError::Malformed);
    }
    const auto hint=decodeSubscriptionAssociationHint(association->bytes);
    if (!hint) { return std::unexpected(hint.error()); }
    return DiscoveredSubscriptionPublication::parse(*hint,publication->bytes)
        .transform([](auto&& value)->DiscoveryPublication { return std::move(value); });
  }();
  if (!candidate) { return std::unexpected(E::Malformed); }
  DiscoveryIntent intent{std::move(*candidate),std::string(definition->bytes),{},{},std::string(directory->bytes),
      added->integer,static_cast<std::int32_t>(random->integer),popularity,anonymous};
  const auto readOptional=[&](std::string_view key,std::optional<std::string>& value) {
    const auto* encoded=document.find(key);
    if (bytes(encoded,MetaBytes,true)) {
      value=std::string(encoded->bytes);
      return true;
    }
    return encoded&&encoded->type==core::Node::Type::Integer&&encoded->integer==0;
  };
  if (!readOptional("configuration",intent.oldConfiguration)||!readOptional("configuration_backup",intent.configurationBackup)||
      (intent.configurationBackup&&(!intent.oldConfiguration||intent.configurationBackup->size()!=64||
          intent.configurationBackup->find_first_not_of("0123456789abcdef")!=std::string::npos))) {
    return std::unexpected(E::Malformed);
  }
  return intent;
}

auto discoveryPreimage(std::string_view desired) {
  return [desired](const File& primary,const File& backup,const File& saving) {
    return !backup.present&&(!primary.present||primary.bytes==desired)&&(!saving.present||saving.bytes==desired);
  };
}

std::expected<void,E> recoverDiscovery(const storage::ProfileLease& lease,const DiscoveryIntent& intent,File& journal) {
  const auto plan=planDiscovery(intent);
  if (!plan) { return std::unexpected(plan.error()); }
  if (plan->alreadyPresent) { return std::unexpected(E::Malformed); }
  StateStamp stamp;
  auto subs=subscriptionDirectory(lease,stamp);
  if (!subs||discoveryDirectoryIdentity(stamp)!=intent.directoryIdentity) { return std::unexpected(E::SourceChanged); }
  const auto root=lease.directoryHandle();
  const auto definition=discoveryPreimage(intent.definition);
  const auto configuration=[&](const File& primary,const File& backup,const File& saving) {
    return intent.oldConfiguration?upgradePreimage(*intent.oldConfiguration,plan->configuration,intent.configurationBackup)(primary,backup,saving)
        :discoveryPreimage(plan->configuration)(primary,backup,saving);
  };
  if (!checkUpgradeFile(subs->get(),plan->definitionName,definition)||
      !checkUpgradeFile(root,"subscriptions.config",configuration)||!stillNamed(root,journal)) {
    return std::unexpected(E::SourceChanged);
  }
  const auto directoryCurrent=[&] {
    const auto observed=state::stateStampAt(root,"subs");
    return observed&&*observed&&sameDirectory(**observed,stamp);
  };
  const auto bodyCommitted=[&](const File& primary,const File& backup,const File& saving) {
    return primary.present&&primary.bytes==intent.definition&&!backup.present&&!saving.present;
  };
  if (!directoryCurrent()||!writeAt(subs->get(),plan->definitionName,std::optional{intent.definition},definition)) {
    return std::unexpected(E::SourceChanged);
  }
  if (!directoryCurrent()||!checkUpgradeFile(subs->get(),plan->definitionName,bodyCommitted)||
      !writeAt(root,"subscriptions.config",std::optional{plan->configuration},configuration)) {
    return std::unexpected(E::SourceChanged);
  }
  if (!directoryCurrent()||!unlinkOwned(root,journal)||!state::syncStateDirectory(root)) {
    return std::unexpected(E::SourceChanged);
  }
  return {};
}
