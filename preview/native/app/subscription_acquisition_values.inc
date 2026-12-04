// Private pure encodings/closed A-R-F derivation; never a storage authority.
constexpr std::size_t AcquisitionBytes=192*1024*1024;
constexpr std::string_view OwnerName="BiglyBTC.subscription-acquire";
struct AcquisitionFailure {storage::Error error;};
[[noreturn]] void fail(storage::ErrorCode code,const char* message){throw AcquisitionFailure{{code,message}};}
void require(bool value,storage::ErrorCode code,const char* message){if(!value){fail(code,message);}}
template<class T>T take(std::expected<T,storage::Error> value){if(!value){throw AcquisitionFailure{value.error()};}return std::move(*value);}
void take(std::expected<void,storage::Error> value){if(!value){throw AcquisitionFailure{value.error()};}}
std::string stringValue(std::string_view value){return std::to_string(value.size())+":"+std::string(value);}
std::string integerValue(std::int64_t value){return "i"+std::to_string(value)+"e";}
std::string dictionaryValue(const std::map<std::string,std::string>& fields){std::string out="d";for(const auto& [key,value]:fields){out+=stringValue(key)+value;}return out+"e";}
bool uniqueValue(const core::Node& node){if(node.type==core::Node::Type::Dictionary){std::set<std::string_view> keys;for(std::size_t i=0;i<node.children.size();i+=2){if(!keys.insert(node.children[i].bytes).second){return false;}}}return std::ranges::all_of(node.children,[](const auto& child){return uniqueValue(child);});}
core::Document document(std::string bytes,std::size_t cap=AcquisitionBytes){auto value=core::Document::parse(std::move(bytes),{cap,cap,500000,64});require(value&&value->root().type==core::Node::Type::Dictionary&&uniqueValue(value->root()),storage::ErrorCode::InvalidFormat,"Malformed bounded acquisition data");return std::move(*value);}
std::string field(const core::Node& node,std::string_view name){const auto* value=node.find(name);require(value&&value->type==core::Node::Type::Bytes,storage::ErrorCode::InvalidFormat,"Acquisition field missing or malformed");return std::string(value->bytes);}
std::int64_t integer(const core::Node& node,std::string_view name){const auto* value=node.find(name);require(value&&value->type==core::Node::Type::Integer,storage::ErrorCode::InvalidFormat,"Acquisition integer missing");return value->integer;}
std::optional<std::string> optionalField(const core::Node& node,std::string_view name){const auto* value=node.find(name);require(value,storage::ErrorCode::InvalidFormat,"Acquisition optional field missing");if(value->type==core::Node::Type::Bytes){return std::string(value->bytes);}require(value->type==core::Node::Type::Integer&&value->integer==0,storage::ErrorCode::InvalidFormat,"Acquisition optional field malformed");return {};}
std::string encodedOptional(const std::optional<std::string>& value){return value?stringValue(*value):"i0e";}
using search::profile_files::scope;
using search::profile_files::stamp;
std::string digest(std::string_view bytes){return QCryptographicHash::hash(QByteArrayView(bytes.data(),static_cast<qsizetype>(bytes.size())),QCryptographicHash::Sha256).toHex().toStdString();}
std::string hex(std::string_view raw){return QByteArray(raw.data(),static_cast<qsizetype>(raw.size())).toHex().toUpper().toStdString();}
std::string selectedBytes(const search::SavedSubscriptionResultSelector& selected){std::map<std::string,std::string> fields{{"index",integerValue(static_cast<std::int64_t>(selected.subscription.sourceIndex))},{"sid",stringValue(selected.subscription.shortId)},{"public_key",stringValue(selected.subscription.publicKey)},{"singleton",encodedOptional(selected.subscription.singletonKey)},{"version",integerValue(selected.subscription.version)},{"result",stringValue(selected.resultKey)}};return dictionaryValue(fields);}
search::SavedSubscriptionResultSelector selectedFrom(std::string bytes){auto root=document(std::move(bytes),65536);search::SavedSubscriptionResultSelector out;const auto index=integer(root.root(),"index");require(index>=0&&index<4096,storage::ErrorCode::InvalidFormat,"Acquisition index invalid");out.subscription={static_cast<std::size_t>(index),field(root.root(),"sid"),field(root.root(),"public_key"),optionalField(root.root(),"singleton"),integer(root.root(),"version")};out.resultKey=field(root.root(),"result");require(out.subscription.shortId.size()==10&&out.resultKey.size()==10&&!out.subscription.publicKey.empty()&&out.subscription.publicKey.size()<=4096&&out.subscription.version>0,storage::ErrorCode::InvalidFormat,"Acquisition identity invalid");return out;}
struct AssociationReadValues {std::string association,results,finalConfiguration;bool newAssociation=false;};
std::string applyAssociation(std::string configuration,std::size_t index,
    const search::detail::SubscriptionAssociationValueChange& change){
  constexpr std::size_t configLimit=4*1024*1024;
  auto root=document(std::move(configuration),configLimit);
  const auto* rows=root.find("subs");
  require(rows&&rows->type==core::Node::Type::List&&index<rows->children.size(),
      storage::ErrorCode::InvalidFormat,"Acquisition subscription list changed");
  const auto& selected=rows->children[index];
  auto row=document(root.originalBytes().substr(selected.begin,selected.end-selected.begin),configLimit);
  if(!change.encodedList.empty()){
    require(bool(row.replaceValue("assoc",change.encodedList)),storage::ErrorCode::InvalidFormat,
        "Cannot prepare association values");
  }
  if(change.localList){
    require(bool(row.replaceValue(search::detail::LocalAssociationKey,*change.localList)),
        storage::ErrorCode::InvalidFormat,"Cannot prepare local association values");
  }
  std::string values="l";
  for(std::size_t i=0;i<rows->children.size();++i){
    const auto& value=rows->children[i];
    values+=i==index?row.serialize():root.originalBytes().substr(value.begin,value.end-value.begin);
  }
  values+='e';
  require(bool(root.replaceValue("subs",values)),storage::ErrorCode::InvalidFormat,
      "Cannot prepare subscription values");
  return root.serialize();
}
AssociationReadValues associationRead(std::string configuration,std::string results,
    const search::SavedSubscriptionResultSelector& selected,const core::TorrentHash& hash,
    std::int64_t when,bool localOnly,search::SubscriptionIndexPurpose purpose=search::SubscriptionIndexPurpose::Manual){
  auto index=search::parseSubscriptionIndex(configuration,purpose);
  auto prior=search::parseSubscriptionResults(std::move(results));
  require(index&&prior&&selected.subscription.sourceIndex<index->rows.size()
      &&index->rows[selected.subscription.sourceIndex].selected==selected.subscription
      &&!index->rows[selected.subscription.sourceIndex].issue&&hash.bytes().size()==20,
      storage::ErrorCode::InvalidFormat,"Acquisition before values invalid");
  const auto found=std::ranges::find(prior->rows,selected.resultKey,&search::SubscriptionResultValue::key);
  require(found!=prior->rows.end()&&!found->read&&!found->deleted,
      storage::ErrorCode::Conflict,"Acquisition result no longer unread");
  const auto& row=index->source->find("subs")->children[selected.subscription.sourceIndex];
  auto associations=search::detail::parseSubscriptionAssociations(
      index->source->originalBytes().substr(row.begin,row.end-row.begin));
  require(bool(associations),storage::ErrorCode::InvalidFormat,"Association values malformed");
  search::detail::SubscriptionAssociationHash full{};
  std::copy(hash.bytes().begin(),hash.bytes().end(),full.begin());
  auto added=search::detail::planSubscriptionAssociationValue(*associations,full,when,localOnly);
  require(bool(added),storage::ErrorCode::Unsupported,"Association eviction is unsupported");
  auto read=search::changeSubscriptionResultState(*index,selected.subscription.sourceIndex,*prior,
      {selected.resultKey},true,false,when);
  require(bool(read),storage::ErrorCode::Conflict,"Cannot prepare result read values");
  return {applyAssociation(configuration,selected.subscription.sourceIndex,*added),
      std::move(read->results),
      applyAssociation(std::move(read->configuration),selected.subscription.sourceIndex,*added),
      added->changed};
}

struct ResolvedSubscriptionTag {
  std::int32_t id;
  bool alreadyMember;
  core::SavedDownloadTags before;
};
std::optional<ResolvedSubscriptionTag> resolveSubscriptionTag(const core::Node& source,const core::Node& metadata,
    const core::TorrentHash& hash){
  const auto* configured=metadata.find("tag");
  const auto* disabled=source.find("tag_manager_disabled");
  const auto* files=source.find("tag_files");
  if(configured){require(configured->type==core::Node::Type::Integer,storage::ErrorCode::InvalidFormat,
      "Subscription tag UID is malformed");}
  if(!configured||configured->integer<0){
    require(!disabled&&!files,storage::ErrorCode::Conflict,"Unexpected frozen subscription tag source");
    return {};
  }
  if(disabled){
    require(!files&&disabled->type==core::Node::Type::Integer&&disabled->integer==1,
        storage::ErrorCode::Conflict,"Invalid disabled subscription tag source");
    return {};
  }
  const auto uid=static_cast<std::uint64_t>(configured->integer);
  require((uid>>32)==3U&&files&&files->type==core::Node::Type::Dictionary&&files->children.size()==6U,
      storage::ErrorCode::Conflict,"Missing frozen manual subscription tag source");
  const auto* primary=files->find("tag.config");
  const auto* backup=files->find("tag.config.bak");
  const auto absent=[](const core::Node* node){return node&&node->type==core::Node::Type::Integer&&node->integer==0;};
  const auto present=[](const core::Node* node){return node&&node->type==core::Node::Type::Dictionary&&node->children.size()==4U;};
  require((present(primary)||absent(primary))&&(present(backup)||absent(backup))&&
      (present(primary)||absent(backup))&&absent(files->find("tag.config.saving")),
      storage::ErrorCode::Conflict,"Invalid frozen subscription tag files");
  if(!present(primary)){return {};}
  auto saved=core::readSavedDownloadTags(field(*primary,"bytes"));
  require(bool(saved),storage::ErrorCode::InvalidFormat,"Saved manual tags are malformed");
  const auto id=static_cast<std::uint32_t>(uid);
  const auto matchesId=[id](const auto& row){
    return row.id&&static_cast<std::uint32_t>(*row.id)==id;
  };
  const auto tag=std::ranges::find_if(saved->tags,matchesId);
  if(tag==saved->tags.end()){return {};}
  require(tag->uid==configured->integer&&!tag->membersMalformed&&std::ranges::count_if(saved->tags,matchesId)==1,
      storage::ErrorCode::Conflict,"Subscription tag cannot be resolved unambiguously");
  return ResolvedSubscriptionTag{*tag->id,std::ranges::find(tag->uniqueHashes,hash)!=tag->uniqueHashes.end(),
      std::move(*saved)};
}

struct FrozenPreparation {
  storage::FixedSubscriptionDownloadPreparation download;
  std::optional<ResolvedSubscriptionTag> tag;
};
FrozenPreparation frozenPreparation(const core::Node& source,
    const search::SavedSubscriptionResultSelector& selected,const core::TorrentHash& hash,
    search::SubscriptionIndexPurpose purpose,search::detail::SubscriptionRawScrapeCounts counts,
    bool currentAdmissionPolicy,bool replaceSavedMember=false){
  auto index=search::parseSubscriptionIndex(field(source,"configuration"),purpose);
  const auto position=selected.subscription.sourceIndex;
  require(index&&position<index->rows.size()&&index->rows[position].selected==selected.subscription&&
      !index->rows[position].issue&&hash.bytes().size()==20,storage::ErrorCode::Conflict,"Acquisition association source invalid");
  const auto& row=index->source->find("subs")->children[position];
  auto tag=resolveSubscriptionTag(source,row,hash);
  std::optional<storage::SubscriptionTagActions> tagActions;
  if(tag&&(!tag->alreadyMember||replaceSavedMember)){
    const auto* record=tag->before.source->find("3")->find(std::to_string(tag->id));
    require(record,storage::ErrorCode::Conflict,"Subscription tag record is not canonical");
    const auto actions=core::tags::assignment::readSaved(*record,3);
    require(actions.lifecycleOnly(),storage::ErrorCode::Unsupported,"Subscription tag requires other assignment effects");
    if(actions.enabled){tagActions=storage::SubscriptionTagActions{actions.enabled,false};}
  }
  const bool manual=purpose==search::SubscriptionIndexPurpose::Manual;
  bool pauseFresh=false;
  if(currentAdmissionPolicy||tagActions){
    const auto* roots=source.find("roots");
    require(roots&&roots->type==core::Node::Type::Dictionary,storage::ErrorCode::Conflict,"Subscription settings witness is missing");
    const auto* settings=roots->find("biglybt.config");
    constexpr std::size_t settingsBytes=1024*1024;
    if(currentAdmissionPolicy){
      const auto absent=[](const core::Node* node){return node&&node->type==core::Node::Type::Integer&&node->integer==0;};
      const auto present=[](const core::Node* node){
        if(!node||node->type!=core::Node::Type::Dictionary||node->children.size()!=4U){return false;}
        const auto* bytes=node->find("bytes"),*stamp=node->find("stamp");
        return bytes&&bytes->type==core::Node::Type::Bytes&&bytes->bytes.size()<=settingsBytes
            &&stamp&&stamp->type==core::Node::Type::Bytes&&!stamp->bytes.empty();
      };
      const auto* backup=roots->find("biglybt.config.bak");
      require((present(settings)||absent(settings))&&(present(backup)||absent(backup))
          &&(present(settings)||absent(backup))&&absent(roots->find("biglybt.config.saving")),
          storage::ErrorCode::Conflict,"Invalid frozen settings for subscription admission");
    }
    if(settings&&settings->type==core::Node::Type::Dictionary){
      const auto config=document(field(*settings,"bytes"),currentAdmissionPolicy?settingsBytes:4*1024*1024);
      if(const auto* pause=config.find("Default Start Torrents Stopped Auto Pause")){
        require(pause->type==core::Node::Type::Integer,storage::ErrorCode::InvalidFormat,"Invalid default pause for subscription acquisition");
        pauseFresh=currentAdmissionPolicy?static_cast<std::uint32_t>(pause->integer)!=0:pause->integer!=0;
      }
    }
    if(tagActions){tagActions->pauseFresh=pauseFresh;}
  }
  auto values=search::detail::parseSubscriptionAssociations(index->source->originalBytes().substr(row.begin,row.end-row.begin));
  require(bool(values),storage::ErrorCode::InvalidFormat,"Acquisition association values malformed");
  search::detail::SubscriptionAssociationHash actual{};
  std::copy(hash.bytes().begin(),hash.bytes().end(),actual.begin());
  const auto capacity=search::detail::subscriptionAssociationCapacity(*values,actual);
  require(capacity!=search::detail::SubscriptionAssociationCapacity::OriginalRandomEvictionRequired,
      storage::ErrorCode::Unsupported,"Association eviction is unsupported");
  const auto& metadata=index->rows[position];
  const auto* definitions=source.find("category_files");
  require(bool(definitions)==metadata.category.has_value(),storage::ErrorCode::Conflict,
      "Frozen subscription category source is absent or unexpected");
  std::optional<storage::SubscriptionCategoryPreparation> category;
  if(definitions){
    require(definitions->type==core::Node::Type::Dictionary&&definitions->children.size()==8U,
        storage::ErrorCode::InvalidFormat,"Frozen subscription category files are invalid");
    const auto* primary=definitions->find("categories.config");
    const auto* backup=definitions->find("categories.config.bak");
    const auto absent=[](const core::Node* node){return node&&node->type==core::Node::Type::Integer&&node->integer==0;};
    const auto present=[](const core::Node* node){return node&&node->type==core::Node::Type::Dictionary&&node->children.size()==4U;};
    require((present(primary)||absent(primary))&&(present(backup)||absent(backup))
        &&(present(primary)||absent(backup))&&absent(definitions->find("categories.config.new"))
        &&absent(definitions->find("categories.config.saving")),storage::ErrorCode::Conflict,
        "Frozen subscription category recovery inputs are invalid");
    category.emplace(storage::SubscriptionCategoryPreparation{*metadata.category,
        present(primary)?field(*primary,"bytes"):std::string("de")});
  }
  std::optional<bool> stoppedForPreparation;
  if(currentAdmissionPolicy&&!manual){
    // The scheduler selects the stopped-add path before looking up the tag.
    const auto* configuredTag=row.find("tag");
    stoppedForPreparation=(configuredTag&&configuredTag->integer>=0)||metadata.downloadNetwork.has_value();
  }
  return {{selected.subscription.shortId,capacity!=search::detail::SubscriptionAssociationCapacity::AlreadyPresent,
      std::move(counts),metadata.downloadNetwork,std::move(category),tagActions,stoppedForPreparation,
      currentAdmissionPolicy&&manual?std::optional{pauseFresh}:std::nullopt},std::move(tag)};
}
