// SPDX-License-Identifier: GPL-2.0-or-later
#include "subscription_seed_values.hpp"
#include "biglybtc/bencode.hpp"
#include "biglybtc/library.hpp"

#include <openssl/core_names.h>
#include <openssl/bn.h>
#include <openssl/evp.h>
#include <openssl/param_build.h>
#include <zlib.h>

#include <algorithm>
#include <charconv>
#include <limits>
#include <memory>
#include <numeric>
#include <optional>
#include <span>
#include <utility>
#include <vector>

namespace biglybtc::search {
namespace {
using core::Node;
using Error=SubscriptionSeedError;
template<class T,void(*Release)(T*)>
using Owned=std::unique_ptr<T,decltype(Release)>;

constexpr std::size_t MaxBytes=4*1024*1024, PieceBytes=256*1024;
constexpr std::size_t MaxPresenceWire=512, MaxPresenceBody=1024;
constexpr std::int64_t MaxVersion=std::numeric_limits<std::int32_t>::max();
constexpr std::uint32_t MaxAssociationVersion=0x00ffffff;
using Hash=std::array<char,20>;

std::optional<std::int64_t> integer(const Node& row,std::string_view key) {
  const auto* node=row.find(key);
  if(!node||node->type!=Node::Type::Integer) { return {}; }
  return node->integer;
}

std::optional<std::string_view> bytes(const Node& row,std::string_view key) {
  const auto* node=row.find(key);
  if(!node||node->type!=Node::Type::Bytes) { return {}; }
  return node->bytes;
}

std::optional<Hash> sha1(std::string_view value) {
  Hash hash;
  std::size_t size=0;
  if(!EVP_Q_digest(nullptr,"SHA1",nullptr,value.data(),value.size(),
      reinterpret_cast<unsigned char*>(hash.data()),&size)||size!=hash.size()) { return {}; }
  return hash;
}

std::string_view hashBytes(const Hash& hash) { return {hash.data(),hash.size()}; }

Node sorted(const Node& source,bool omitAzVersion=false) {
  Node result(source.type);
  result.bytes=source.bytes;result.integer=source.integer;
  result.children.reserve(source.children.size());
  if(source.type==Node::Type::List) {
    for(const auto& child:source.children){result.children.push_back(sorted(child));}
  }else if(source.type==Node::Type::Dictionary){
    std::vector<std::size_t> order(source.children.size()/2);
    std::iota(order.begin(),order.end(),0);
    std::ranges::sort(order,{},[&](std::size_t index){return source.children[2*index].bytes;});
    for(const auto index:order){
      const auto& key=source.children[2*index];
      if(omitAzVersion&&key.bytes=="az_version"){continue;}
      result.children.push_back(key);
      result.children.push_back(sorted(source.children[2*index+1]));
    }
  }
  return result;
}

std::string byteString(std::string_view value) { return std::to_string(value.size())+":"+std::string(value); }
std::string intValue(std::int64_t value) { return "i"+std::to_string(value)+"e"; }

std::string signatureInput(const Hash& hash,std::uint32_t version,std::uint32_t size) {
  std::string input(hashBytes(hash));
  for (const auto value:{version,size}) {
    for (int shift=24;shift>=0;shift-=8) { input.push_back(static_cast<char>((value>>shift)&255)); }
  }
  return input;
}

bool verify(const Hash& hash,std::string_view pub,std::string_view sig,std::uint32_t version,std::uint32_t size) {
  Owned<OSSL_PARAM_BLD,OSSL_PARAM_BLD_free> builder(OSSL_PARAM_BLD_new(),OSSL_PARAM_BLD_free);
  Owned<EVP_PKEY_CTX,EVP_PKEY_CTX_free> import(EVP_PKEY_CTX_new_from_name(nullptr,"EC",nullptr),EVP_PKEY_CTX_free);
  if(!builder||!import||!OSSL_PARAM_BLD_push_utf8_string(builder.get(),OSSL_PKEY_PARAM_GROUP_NAME,"prime192v2",0)
      ||!OSSL_PARAM_BLD_push_octet_string(builder.get(),OSSL_PKEY_PARAM_PUB_KEY,pub.data(),pub.size())) { return false; }
  Owned<OSSL_PARAM,OSSL_PARAM_free> parameters(OSSL_PARAM_BLD_to_param(builder.get()),OSSL_PARAM_free);
  EVP_PKEY* raw=nullptr;
  if(!parameters||EVP_PKEY_fromdata_init(import.get())!=1) { return false; }
  const auto loaded=EVP_PKEY_fromdata(import.get(),&raw,EVP_PKEY_PUBLIC_KEY,parameters.get());
  Owned<EVP_PKEY,EVP_PKEY_free> key(raw,EVP_PKEY_free);
  if(loaded!=1||!key) { return false; }
  Owned<EVP_MD_CTX,EVP_MD_CTX_free> digest(EVP_MD_CTX_new(),EVP_MD_CTX_free);
  if(!digest||EVP_DigestVerifyInit(digest.get(),nullptr,EVP_sha1(),nullptr,key.get())!=1) { return false; }
  const auto signedValue=signatureInput(hash,version,size);
  return EVP_DigestVerify(digest.get(),reinterpret_cast<const unsigned char*>(sig.data()),sig.size(),
      reinterpret_cast<const unsigned char*>(signedValue.data()),signedValue.size())==1;
}

std::string shortSubscriptionId(std::span<const char,10> shortHash) {
  constexpr std::string_view hex="0123456789ABCDEF";
  std::string result;
  for (const auto byte:shortHash) {
    const auto value=static_cast<unsigned char>(byte);
    result.push_back(hex[value/16]);result.push_back(hex[value%16]);
  }
  return result;
}

std::string shortSubscriptionId(const Hash& publicKeyHash) {
  return shortSubscriptionId(std::span(publicKeyHash).first<10>());
}

const Node* subscriptionBodyContent(const core::Document& body) {
  const auto* vuze=body.find("vuze");
  const auto* components=vuze?vuze->find("components"):nullptr;
  if (!components||components->type!=Node::Type::List||components->children.size()!=1) { return nullptr; }
  const auto& component=components->children.front();
  const auto* content=component.find("content");
  return integer(component,"type")==16&&content&&content->type==Node::Type::Dictionary?content:nullptr;
}

std::optional<Hash> signedDetailsHash(const Node& details,std::string_view hash,std::size_t size) {
  for (const bool omitAzVersion:{false,true}) {
    const auto encoded=core::encodeValue(sorted(details,omitAzVersion));
    if (!encoded||encoded->size()!=size) { continue; }
    const auto actual=sha1(*encoded);
    if (actual&&hashBytes(*actual)==hash) { return actual; }
  }
  return {};
}

std::string presenceKey(std::string_view shortId,std::uint32_t version) {
  return "subscription:publish:"+std::string(shortId)+':'+std::to_string(version);
}

std::expected<SignedSubscriptionPresence,Error> signedPresence(std::string_view shortId,
    std::string_view signature,const Hash& publication,std::uint32_t version,std::uint32_t signedSize) {
  auto applicationKey=presenceKey(shortId,version);
  const auto dhtKey=sha1(applicationKey);
  if (!dhtKey) { return std::unexpected(Error::Crypto); }
  return SignedSubscriptionPresence{std::move(applicationKey),std::string(signature),publication,version,signedSize,*dhtKey};
}

std::expected<std::string,Error> presenceBody(std::string_view wire) {
  if (wire.size()<2 || wire.size()>=MaxPresenceWire) { return std::unexpected(Error::Limit); }
  const char kind=wire.front();
  wire.remove_prefix(1);
  if (kind==0) { return std::string(wire); }
  if (kind!=1) { return std::unexpected(Error::Malformed); }

  z_stream stream{};
  if (inflateInit2(&stream,MAX_WBITS+16)!=Z_OK) { return std::unexpected(Error::Limit); }
  struct EndInflate {
    z_stream& stream;
    ~EndInflate() { inflateEnd(&stream); }
  } end{stream};
  std::array<unsigned char,MaxPresenceBody> output{};
  stream.next_in=reinterpret_cast<unsigned char*>(const_cast<char*>(wire.data()));
  stream.avail_in=static_cast<uInt>(wire.size());
  stream.next_out=output.data();
  stream.avail_out=output.size();
  if (inflate(&stream,Z_FINISH)!=Z_STREAM_END || stream.avail_in) {
    return std::unexpected(stream.avail_out?Error::Malformed:Error::Limit);
  }
  return std::string(reinterpret_cast<const char*>(output.data()),stream.total_out);
}

struct PresenceFields {
  Hash hash{};
  std::string signature;
  std::uint32_t version,size;
};

std::expected<core::Document,Error> readPresenceRecord(std::string_view wire) {
  auto body=presenceBody(wire);
  if (!body) { return std::unexpected(body.error()); }
  auto record=core::Document::parse(std::move(*body),{MaxPresenceBody,MaxPresenceBody,32,4});
  if (!record||record->root().type!=Node::Type::Dictionary) { return std::unexpected(Error::Malformed); }
  return std::move(*record);
}

std::expected<PresenceFields,Error> readPresenceFields(const Node& fields) {
  const auto hash=bytes(fields,"h"),signature=bytes(fields,"s");
  const auto version=integer(fields,"v"),size=integer(fields,"z");
  if (fields.find("x")||!hash||hash->size()!=Hash{}.size()||!signature||signature->empty()||signature->size()>64||
      !version||*version<=0||*version>MaxVersion||!size||*size<=0||*size>static_cast<std::int64_t>(MaxBytes)) {
    return std::unexpected(Error::Malformed);
  }
  PresenceFields result{{},std::string(*signature),static_cast<std::uint32_t>(*version),static_cast<std::uint32_t>(*size)};
  std::ranges::copy(*hash,result.hash.begin());
  return result;
}

std::expected<std::string,Error> cryptMetainfo(const Hash& hash,std::string_view input,bool encrypt) {
  std::array<unsigned char,24> key{};
  std::ranges::copy(hash,key.begin());
  Owned<EVP_CIPHER_CTX,EVP_CIPHER_CTX_free> cipher(EVP_CIPHER_CTX_new(),EVP_CIPHER_CTX_free);
  if (!cipher||EVP_CipherInit_ex(cipher.get(),EVP_des_ede3_ecb(),nullptr,key.data(),nullptr,encrypt)!=1) {
    return std::unexpected(Error::Crypto);
  }
  std::string output(input.size()+static_cast<std::size_t>(EVP_MAX_BLOCK_LENGTH),'\0');
  auto* decoded=reinterpret_cast<unsigned char*>(output.data());
  int length=0,tail=0;
  if (EVP_CipherUpdate(cipher.get(),decoded,&length,reinterpret_cast<const unsigned char*>(input.data()),
          static_cast<int>(input.size()))!=1||EVP_CipherFinal_ex(cipher.get(),decoded+length,&tail)!=1) {
    return std::unexpected(Error::Crypto);
  }
  output.resize(static_cast<std::size_t>(length+tail));
  return output;
}

std::expected<SingletonSubscriptionPublication,Error> readSingletonSubscriptionFields(
    const SubscriptionAssociationHint& association,const Node& record) {
  const auto version=integer(record,"v");
  const auto* details=record.find("x");
  if (!details) { return std::unexpected(Error::Ineligible); }
  if (!version||*version!=association.version||!association.version||association.version>MaxAssociationVersion
      ||details->type!=Node::Type::Dictionary||record.find("h")||record.find("s")||record.find("z")) {
    return std::unexpected(Error::Malformed);
  }
  const auto unique=[](const Node& dictionary) {
    std::vector<std::string_view> fields;
    for (std::size_t i=0;i<dictionary.children.size();i+=2) {
      const auto field=dictionary.children[i].bytes;
      if (std::ranges::find(fields,field)!=fields.end()) { return false; }
      fields.push_back(field);
    }
    return true;
  };
  if (!unique(record)||!unique(*details)) { return std::unexpected(Error::Malformed); }
  const auto key=bytes(*details,"key");
  const auto name=bytes(*details,"name");
  const auto interval=integer(*details,"ci");
  const auto anonymous=integer(*details,"a");
  if (!key||key->empty()||!key->contains(':')||key->find_first_of(std::string_view("\0\r\n",3))!=key->npos
      ||(details->find("name")&&(!name||name->size()>256))||(details->find("ci")&&!interval)
      ||(details->find("a")&&!anonymous)) {
    return std::unexpected(Error::Malformed);
  }
  // The original singleton SID derives from the exact saved URL bytes.
  const auto hash=sha1(*key);
  if (!hash) { return std::unexpected(Error::Crypto); }
  if (!std::ranges::equal(std::span(*hash).first<10>(),association.shortId)) { return std::unexpected(Error::Malformed); }
  return SingletonSubscriptionPublication{std::string(*key),std::string(name.value_or("(Anonymous)")),
      static_cast<std::int32_t>(static_cast<std::uint32_t>(interval.value_or(-1))),anonymous.value_or(0)!=0,association.shortId};
}
} // namespace

std::expected<SingletonSubscriptionPublication,SubscriptionSeedError> readSingletonSubscriptionPublication(
    const SubscriptionAssociationHint& association,std::string_view wire) try {
  const auto record=readPresenceRecord(wire);
  if (!record) { return std::unexpected(record.error()); }
  return readSingletonSubscriptionFields(association,record->root());
} catch (const std::bad_alloc&) { return std::unexpected(Error::Limit); }

bool canDecodeSubscriptionPresence(std::string_view wire) try {
  return readPresenceRecord(wire).has_value();
} catch (const std::bad_alloc&) { return false; }

namespace {
std::string singletonDetails(const SingletonSubscriptionPublication& source) {
  auto details=std::string("d");
  if (source.anonymous) { details+="1:ai1e"; }
  if (source.checkIntervalMinutes!=-1) { details+="2:ci"+intValue(source.checkIntervalMinutes); }
  return details+"3:key"+byteString(source.url)+"4:name"+byteString(source.name)+'e';
}
} // namespace

std::expected<std::string,SubscriptionSeedError> encodeSingletonSubscriptionPublication(
    const SingletonSubscriptionPublication& source,std::int64_t publicationNonce) try {
  if (source.url.size()>MaxPresenceBody||source.name.size()>256) { return std::unexpected(Error::Limit); }
  auto body="d1:!"+intValue(publicationNonce)+"1:vi1e1:x"+singletonDetails(source)+'e';
  if (body.size()>MaxPresenceBody) { return std::unexpected(Error::Limit); }
  const auto record=core::Document::parse(body,{MaxPresenceBody,MaxPresenceBody,32,4});
  if (!record||!readSingletonSubscriptionFields({source.shortId,1,0},record->root())) {
    return std::unexpected(Error::Malformed);
  }
  z_stream stream{};
  if (deflateInit2(&stream,Z_DEFAULT_COMPRESSION,Z_DEFLATED,MAX_WBITS+16,8,Z_DEFAULT_STRATEGY)!=Z_OK) {
    return std::unexpected(Error::Limit);
  }
  struct EndDeflate {
    z_stream& stream;
    ~EndDeflate() { deflateEnd(&stream); }
  } end{stream};
  std::array<unsigned char,MaxPresenceWire-1> output{};
  stream.next_in=reinterpret_cast<unsigned char*>(body.data());
  stream.avail_in=static_cast<uInt>(body.size());
  stream.next_out=output.data();
  stream.avail_out=output.size();
  if (deflate(&stream,Z_FINISH)==Z_STREAM_END&&stream.total_out<body.size()&&stream.total_out+1<MaxPresenceWire) {
    return std::string(1,'\1')+std::string(reinterpret_cast<const char*>(output.data()),stream.total_out);
  }
  if (body.size()+1>=MaxPresenceWire) { return std::unexpected(Error::Limit); }
  body.insert(body.begin(),'\0');
  return body;
} catch (const std::bad_alloc&) { return std::unexpected(Error::Limit); }

std::expected<SignedSingletonSubscription,SubscriptionSeedError> signSingletonSubscription(
    const SingletonSubscriptionPublication& source,std::string_view engineJson) try {
  if (source.url.empty()||source.name.size()>256||engineJson.empty()||engineJson.size()>MaxBytes/2) {
    return std::unexpected(Error::Malformed);
  }
  const auto urlHash=sha1(source.url);
  Owned<EVP_PKEY,EVP_PKEY_free> key(EVP_PKEY_Q_keygen(nullptr,nullptr,"EC","prime192v2"),EVP_PKEY_free);
  if (!urlHash||!key) { return std::unexpected(Error::Crypto); }
  if (!std::ranges::equal(std::span(*urlHash).first<10>(),source.shortId)) { return std::unexpected(Error::Malformed); }
  std::array<char,49> publicKey{};
  std::size_t publicSize=0;
  BIGNUM* rawPrivate=nullptr;
  if (EVP_PKEY_get_octet_string_param(key.get(),OSSL_PKEY_PARAM_PUB_KEY,
          reinterpret_cast<unsigned char*>(publicKey.data()),publicKey.size(),&publicSize)!=1||
      publicSize!=publicKey.size()||EVP_PKEY_get_bn_param(key.get(),OSSL_PKEY_PARAM_PRIV_KEY,&rawPrivate)!=1) {
    return std::unexpected(Error::Crypto);
  }
  Owned<BIGNUM,BN_clear_free> privatePart(rawPrivate,BN_clear_free);
  const auto privateSize=BN_num_bytes(privatePart.get());
  std::string privateKey(static_cast<std::size_t>(privateSize)+1,'\0');
  if (!privateSize||privateSize>24||BN_bn2binpad(privatePart.get(),
          reinterpret_cast<unsigned char*>(privateKey.data()),static_cast<int>(privateKey.size()))!=privateSize+1) {
    return std::unexpected(Error::Crypto);
  }
  // Java stores the private scalar as a positive BigInteger.toByteArray().
  if (!(static_cast<unsigned char>(privateKey[1])&0x80)) { privateKey.erase(0,1); }
  const auto details="d10:az_versioni1e12:is_anonymous"+intValue(source.anonymous?1:0)+"9:is_publici1e4:json"+byteString(engineJson)
      +"4:name"+byteString(source.name)+"10:public_key"+byteString({publicKey.data(),publicKey.size()})
      +"11:sin_details"+singletonDetails(source)+"7:versioni1ee";
  const auto hash=sha1(details);
  Owned<EVP_MD_CTX,EVP_MD_CTX_free> digest(EVP_MD_CTX_new(),EVP_MD_CTX_free);
  if (!hash||!digest||EVP_DigestSignInit(digest.get(),nullptr,EVP_sha1(),nullptr,key.get())!=1) {
    return std::unexpected(Error::Crypto);
  }
  const auto size=static_cast<std::uint32_t>(details.size());
  const auto input=signatureInput(*hash,1,size);
  std::array<unsigned char,64> signature{};
  std::size_t signatureSize=signature.size();
  if (EVP_DigestSign(digest.get(),signature.data(),&signatureSize,
          reinterpret_cast<const unsigned char*>(input.data()),input.size())!=1||!signatureSize) {
    return std::unexpected(Error::Crypto);
  }
  const auto signatureBytes=std::string_view(reinterpret_cast<const char*>(signature.data()),signatureSize);
  SignedSingletonSubscription result{{},"d4:vuzed10:componentsld7:contentd7:details"+details+"4:hash"+
      byteString(hashBytes(*hash))+"3:sig"+byteString(signatureBytes)+"4:size"+intValue(size)+"e4:typei16eeeee",std::move(privateKey)};
  std::ranges::copy(std::span(*urlHash).first<10>(),result.shortId.begin());
  return result;
} catch (const std::bad_alloc&) { return std::unexpected(Error::Limit); }

std::expected<std::string,SubscriptionSeedError> verifySingletonSubscription(const std::array<char,10>& shortId,
    std::string_view definition,std::string_view privateKey,bool anonymous) try {
  if (privateKey.empty()||privateKey.size()>25||(static_cast<unsigned char>(privateKey.front())&0x80)) {
    return std::unexpected(Error::Malformed);
  }
  const auto document=core::Document::parse(std::string(definition),{MaxBytes,MaxBytes,4096,32});
  const auto* content=document?subscriptionBodyContent(*document):nullptr;
  const auto* details=content?content->find("details"):nullptr;
  const auto* singleton=details?details->find("sin_details"):nullptr;
  if (!singleton||singleton->type!=Node::Type::Dictionary||integer(*details,"version")!=1||
      integer(*details,"is_anonymous")!=int(anonymous)||integer(*details,"is_public")!=1||
      bool(integer(*singleton,"a").value_or(0))!=anonymous) { return std::unexpected(Error::Malformed); }
  const auto key=bytes(*singleton,"key"),publicKey=bytes(*details,"public_key"),signature=bytes(*content,"sig");
  const auto hash=bytes(*content,"hash");
  const auto size=integer(*content,"size");
  if (!key||!publicKey||publicKey->size()!=49||!hash||hash->size()!=20||!signature||signature->empty()||signature->size()>64
      ||!size||*size<=0||*size>static_cast<std::int64_t>(MaxBytes)) { return std::unexpected(Error::Malformed); }
  const auto identity=sha1(*key);
  const auto signedHash=signedDetailsHash(*details,*hash,static_cast<std::size_t>(*size));
  if (!identity||!std::ranges::equal(std::span(*identity).first<10>(),shortId)||!signedHash||
      !verify(*signedHash,*publicKey,*signature,1,static_cast<std::uint32_t>(*size))) {
    return std::unexpected(Error::Signature);
  }
  Owned<BIGNUM,BN_clear_free> scalar(BN_bin2bn(reinterpret_cast<const unsigned char*>(privateKey.data()),
      static_cast<int>(privateKey.size()),nullptr),BN_clear_free);
  Owned<OSSL_PARAM_BLD,OSSL_PARAM_BLD_free> builder(OSSL_PARAM_BLD_new(),OSSL_PARAM_BLD_free);
  Owned<EVP_PKEY_CTX,EVP_PKEY_CTX_free> importer(EVP_PKEY_CTX_new_from_name(nullptr,"EC",nullptr),EVP_PKEY_CTX_free);
  if (!scalar||!builder||!importer||!OSSL_PARAM_BLD_push_utf8_string(builder.get(),OSSL_PKEY_PARAM_GROUP_NAME,"prime192v2",0)
      ||!OSSL_PARAM_BLD_push_BN(builder.get(),OSSL_PKEY_PARAM_PRIV_KEY,scalar.get())||
      !OSSL_PARAM_BLD_push_octet_string(builder.get(),OSSL_PKEY_PARAM_PUB_KEY,publicKey->data(),publicKey->size())) {
    return std::unexpected(Error::Crypto);
  }
  Owned<OSSL_PARAM,OSSL_PARAM_free> params(OSSL_PARAM_BLD_to_param(builder.get()),OSSL_PARAM_free);
  EVP_PKEY* raw=nullptr;
  if (!params||EVP_PKEY_fromdata_init(importer.get())!=1||
      EVP_PKEY_fromdata(importer.get(),&raw,EVP_PKEY_KEYPAIR,params.get())!=1) { return std::unexpected(Error::Crypto); }
  Owned<EVP_PKEY,EVP_PKEY_free> pair(raw,EVP_PKEY_free);
  Owned<EVP_PKEY_CTX,EVP_PKEY_CTX_free> check(EVP_PKEY_CTX_new_from_pkey(nullptr,pair.get(),nullptr),EVP_PKEY_CTX_free);
  if (!check||EVP_PKEY_pairwise_check(check.get())!=1) { return std::unexpected(Error::Signature); }
  return std::string(*publicKey);
} catch (const std::bad_alloc&) { return std::unexpected(Error::Limit); }

std::expected<SubscriptionAssociationKey,SubscriptionSeedError> subscriptionAssociationKey(
    const core::TorrentHash& torrent) try {
  if (torrent.bytes().empty()) { return std::unexpected(Error::Malformed); }
  auto application="subscription:assoc:"+torrent.hex();
  const auto dht=sha1(application);
  if (!dht) { return std::unexpected(Error::Crypto); }
  return SubscriptionAssociationKey{std::move(application),*dht};
} catch (const std::bad_alloc&) {
  return std::unexpected(Error::Limit);
}

std::expected<std::array<char,20>,SubscriptionSeedError> subscriptionAssociationDhtKey(
    const core::TorrentHash& torrent) {
  return subscriptionAssociationKey(torrent).transform([](const auto& key) { return key.dht; });
}

std::expected<std::array<char,14>,SubscriptionSeedError> encodeSubscriptionAssociationHint(
    const SubscriptionAssociationHint& hint) noexcept {
  if (!hint.version||hint.version>MaxAssociationVersion) { return std::unexpected(Error::Malformed); }
  std::array<char,14> wire{};
  wire[0]=static_cast<char>((hint.version>>16)&0xff);
  wire[1]=static_cast<char>((hint.version>>8)&0xff);
  wire[2]=static_cast<char>(hint.version&0xff);
  wire[3]=static_cast<char>(hint.fixedRandom);
  std::ranges::copy(hint.shortId,wire.begin()+4);
  return wire;
}

std::expected<SubscriptionAssociationHint,SubscriptionSeedError> decodeSubscriptionAssociationHint(
    std::string_view wire) noexcept {
  if (wire.size()!=14) { return std::unexpected(Error::Malformed); }
  const auto byte=[wire](std::size_t index) { return static_cast<std::uint32_t>(static_cast<unsigned char>(wire[index])); };
  SubscriptionAssociationHint hint;
  hint.version=(byte(0)<<16)|(byte(1)<<8)|byte(2);
  if (!hint.version) { return std::unexpected(Error::Malformed); }
  hint.fixedRandom=static_cast<std::uint8_t>(byte(3));
  std::ranges::copy(wire.substr(4),hint.shortId.begin());
  return hint;
}

std::expected<SubscriptionSeed,SubscriptionSeedError> makeSubscriptionSeed(
    const Node& row,std::string vuzeBytes,std::int64_t creationSeconds) try {
  const auto version=integer(row,"version");
  const auto subscribed=integer(row,"subscribed");
  const auto anonymous=integer(row,"is_anonymous").value_or(0);
  if(subscribed!=1||!version||*version<=0||*version>MaxVersion||row.find("sin_details")){
    return std::unexpected(Error::Ineligible);
  }
  if(vuzeBytes.empty()||vuzeBytes.size()>MaxBytes||creationSeconds<0) { return std::unexpected(Error::Limit); }
  auto body=core::Document::parse(std::move(vuzeBytes));
  const auto* content=body?subscriptionBodyContent(*body):nullptr;
  const auto* details=content?content->find("details"):nullptr;
  const auto pub=bytes(row,"public_key"), hash=bytes(row,"hash"), sig=bytes(row,"sig");
  const auto size=integer(row,"sig_data_size");
  if(!details||details->type!=Node::Type::Dictionary||details->find("sin_details")
      ||!pub||(pub->size()!=25&&pub->size()!=49)||!hash||hash->size()!=20||!sig||sig->empty()||sig->size()>64
      ||!size||*size<=0||*size>static_cast<std::int64_t>(MaxBytes)
      ||body->originalBytes().size()>static_cast<std::size_t>(*size)+10*1024
      ||(anonymous!=0&&anonymous!=1)||(row.find("is_anonymous")&&!integer(row,"is_anonymous"))
      ||(details->find("is_anonymous")&&!integer(*details,"is_anonymous"))
      ||integer(*details,"is_anonymous").value_or(0)!=anonymous
      ||bytes(*details,"public_key")!=pub||integer(*details,"version")!=version
      ||bytes(*content,"hash")!=hash||bytes(*content,"sig")!=sig||integer(*content,"size")!=size
      ||!core::encodeValue(body->root())||!core::encodeValue(row)) { return std::unexpected(Error::Malformed); }

  const auto signedHash=signedDetailsHash(*details,*hash,static_cast<std::size_t>(*size));
  if(!signedHash||!verify(*signedHash,*pub,*sig,static_cast<std::uint32_t>(*version),static_cast<std::uint32_t>(*size))){
    return std::unexpected(Error::Signature);
  }

  const auto pubHash=sha1(*pub), lookup=sha1(*hash);
  if(!pubHash||!lookup) { return std::unexpected(Error::Crypto); }
  SubscriptionSeed seed;
  seed.publicationHash=*signedHash;seed.lookupKey=*lookup;seed.anonymous=anonymous==1;
  const auto id=shortSubscriptionId(*pubHash);
  seed.fileName=id+".biglybt."+std::to_string(*version);
  // Presence is advertised only for a public definition that also remains
  // public in the held subscription catalog.
  if (integer(*details,"is_public")==1 && (!row.find("is_public") || integer(row,"is_public")==1)) {
    auto presence=signedPresence(id,*sig,*signedHash,static_cast<std::uint32_t>(*version),static_cast<std::uint32_t>(*size));
    if (!presence) { return std::unexpected(presence.error()); }
    seed.presence=std::move(*presence);
  }
  const std::string_view payload=body->originalBytes();
  std::string pieces;
  for(std::size_t offset=0;offset<payload.size();offset+=PieceBytes){
    const auto piece=sha1(payload.substr(offset,PieceBytes));
    if(!piece) { return std::unexpected(Error::Crypto); }
    pieces.append(hashBytes(*piece));
  }
  const auto leaf=byteString(seed.fileName);
  seed.metainfo="d8:announce4:dht:18:azureus_propertiesd20:dht_backup_requestedi1ee13:creation date"
      +intValue(creationSeconds)+"4:infod13:hash-override"+byteString(*hash)+"6:length"
      +intValue(static_cast<std::int64_t>(payload.size()))+"4:name"+leaf+"10:name.utf-8"+leaf
      +"12:piece length"+intValue(PieceBytes)+"6:pieces"+byteString(pieces)+"ee";
  return seed;
} catch(const std::bad_alloc&) { return std::unexpected(Error::Limit); }

std::expected<std::string,SubscriptionSeedError> encodeSubscriptionPresence(const SignedSubscriptionPresence& presence,
    std::int64_t publicationNonce) try {
  if (!presence.version || presence.version > MaxVersion || !presence.signedSize || presence.signedSize>MaxBytes
      || presence.signature.empty() || presence.signature.size()>64) {
    return std::unexpected(Error::Malformed);
  }
  auto body="d1:!"+intValue(publicationNonce)+"1:h"+byteString(hashBytes(presence.publicationHash))
      +"1:s"+byteString(presence.signature)+"1:v"+intValue(presence.version)+"1:z"+intValue(presence.signedSize)+'e';
  if (body.size()+1>=MaxPresenceWire) { return std::unexpected(Error::Limit); }
  body.insert(body.begin(),'\0');
  return body;
} catch (const std::bad_alloc&) {
  return std::unexpected(Error::Limit);
}

std::expected<SignedSubscriptionPresence,SubscriptionSeedError> verifySubscriptionPresence(
    std::string_view wire,std::string_view expectedPublicKey,std::uint32_t expectedVersion) try {
  if ((expectedPublicKey.size()!=25 && expectedPublicKey.size()!=49)
      || !expectedVersion || expectedVersion>MaxVersion) {
    return std::unexpected(Error::Malformed);
  }
  const auto record=readPresenceRecord(wire);
  if (!record) { return std::unexpected(record.error()); }
  const auto fields=readPresenceFields(record->root());
  if (!fields) { return std::unexpected(fields.error()); }
  if (fields->version!=expectedVersion) { return std::unexpected(Error::Malformed); }
  if (!verify(fields->hash,expectedPublicKey,fields->signature,expectedVersion,fields->size)) {
    return std::unexpected(Error::Signature);
  }
  const auto publicHash=sha1(expectedPublicKey);
  if (!publicHash) { return std::unexpected(Error::Crypto); }
  return signedPresence(shortSubscriptionId(*publicHash),fields->signature,fields->hash,expectedVersion,fields->size);
} catch (const std::bad_alloc&) {
  return std::unexpected(Error::Limit);
}

std::expected<Hash,SubscriptionSeedError> subscriptionBridgeDhtKey(
    std::string_view applicationKey,std::string_view wire) try {
  constexpr std::string_view association="subscription:assoc:",publication="subscription:publish:";
  const auto hex=[](std::string_view value) {
    return value.find_first_not_of("0123456789ABCDEF")==std::string_view::npos;
  };
  if (applicationKey.starts_with(association)) {
    const auto hash=applicationKey.substr(association.size());
    if (hash.size()!=40||!hex(hash)||!decodeSubscriptionAssociationHint(wire)) {
      return std::unexpected(Error::Malformed);
    }
  } else if (applicationKey.starts_with(publication)) {
    auto suffix=applicationKey.substr(publication.size());
    if (suffix.size()<22||suffix[20]!=':'||!hex(suffix.substr(0,20))) { return std::unexpected(Error::Malformed); }
    const auto id=suffix.substr(0,20);
    suffix.remove_prefix(21);
    std::uint32_t version=0;
    const auto parsed=std::from_chars(suffix.data(),suffix.data()+suffix.size(),version);
    if (parsed.ec!=std::errc{}||parsed.ptr!=suffix.data()+suffix.size()||suffix.starts_with('0')||version>MaxVersion) {
      return std::unexpected(Error::Malformed);
    }
    const auto record=readPresenceRecord(wire);
    if (!record) { return std::unexpected(record.error()); }
    if (record->find("x")) {
      if (version!=1) { return std::unexpected(Error::Malformed); }
      const auto nibble=[](char ch) { return ch<='9'?ch-'0':ch-'A'+10; };
      SubscriptionAssociationHint hint;
      hint.version=version;
      for (std::size_t i=0;i<hint.shortId.size();++i) {
        hint.shortId[i]=static_cast<char>(nibble(id[2*i])*16+nibble(id[2*i+1]));
      }
      const auto singleton=readSingletonSubscriptionFields(hint,record->root());
      if (!singleton) { return std::unexpected(singleton.error()); }
      if (!singleton->anonymous) { return std::unexpected(Error::Ineligible); }
    } else {
      const auto fields=readPresenceFields(record->root());
      if (!fields) { return std::unexpected(fields.error()); }
      if (fields->version!=version) { return std::unexpected(Error::Malformed); }
    }
  } else { return std::unexpected(Error::Ineligible); }
  const auto key=sha1(applicationKey);
  if (!key) { return std::unexpected(Error::Crypto); }
  return *key;
} catch (const std::bad_alloc&) {
  return std::unexpected(Error::Limit);
}

std::expected<std::string,SubscriptionSeedError> subscriptionSeedDdbResponse(const SubscriptionSeed& seed) try {
  if(seed.metainfo.empty()||seed.metainfo.size()>65536) { return std::unexpected(Error::Limit); }
  auto response=cryptMetainfo(seed.publicationHash,seed.metainfo,true);
  if (response) { response->insert(0,2,'\x01'); }
  return response;
} catch(const std::bad_alloc&) { return std::unexpected(Error::Limit); }

std::expected<std::string,SubscriptionSeedError> openSubscriptionSeedDdbResponse(
    std::string_view wire,const SignedSubscriptionPresence& expected) try {
  if (wire.size()<3||wire.size()>4096) { return std::unexpected(Error::Limit); }
  if (wire[0]!=1||(wire[1]!=0&&wire[1]!=1)||!expected.signedSize||expected.signedSize>MaxBytes) {
    return std::unexpected(Error::Malformed);
  }
  auto body=wire[1]?cryptMetainfo(expected.publicationHash,wire.substr(2),false)
      :std::expected<std::string,Error>{std::string(wire.substr(2))};
  if (!body) { return std::unexpected(body.error()); }
  return validateSubscriptionSeedMetainfo(std::move(*body),expected);
} catch (const std::bad_alloc&) {
  return std::unexpected(Error::Limit);
}

std::expected<std::string,SubscriptionSeedError> validateSubscriptionSeedMetainfo(
    std::string metainfo,const SignedSubscriptionPresence& expected) try {
  if (!expected.signedSize||expected.signedSize>MaxBytes) { return std::unexpected(Error::Malformed); }
  const auto doc=core::Document::parse(std::move(metainfo),{4096,4096,256,16});
  const auto* info=doc?doc->find("info"):nullptr;
  if (!info||info->type!=Node::Type::Dictionary) { return std::unexpected(Error::Malformed); }
  constexpr std::string_view prefix="subscription:publish:";
  const std::string_view applicationKey=expected.applicationKey;
  if (!applicationKey.starts_with(prefix)||applicationKey.size()<=prefix.size()+20
      ||applicationKey.substr(prefix.size()+20)!=":"+std::to_string(expected.version)) {
    return std::unexpected(Error::Malformed);
  }
  const auto id=applicationKey.substr(prefix.size(),20);
  if (id.find_first_not_of("0123456789ABCDEF")!=std::string_view::npos) {
    return std::unexpected(Error::Malformed);
  }
  const auto file=std::string(id)+".biglybt."+std::to_string(expected.version);
  const auto length=integer(*info,"length");
  const auto pieces=bytes(*info,"pieces");
  if (bytes(doc->root(),"announce")!="dht:"||doc->find("announce-list")||doc->find("url-list")
      ||doc->find("httpseeds")||doc->find("nodes")||info->find("files")||info->find("meta version")
      ||(info->find("private")&&integer(*info,"private")!=0)||bytes(*info,"hash-override")!=hashBytes(expected.publicationHash)
      ||bytes(*info,"name")!=file||(info->find("name.utf-8")&&bytes(*info,"name.utf-8")!=file)
      ||!length||*length<expected.signedSize||*length>static_cast<std::int64_t>(MaxBytes)||*length>expected.signedSize+10*1024
      ||integer(*info,"piece length")!=PieceBytes||!pieces
      ||pieces->size()!=(static_cast<std::size_t>(*length)+PieceBytes-1)/PieceBytes*Hash{}.size()) {
    return std::unexpected(Error::Malformed);
  }
  // The signed body is verified again after download. Its torrent piece
  // hashes are supplied by this transport and do not sign the subscription.
  return doc->originalBytes();
} catch (const std::bad_alloc&) { return std::unexpected(Error::Limit); }

namespace {
std::expected<void,Error> checkSubscriptionPayload(std::string_view payload,
    const SignedSubscriptionPresence& expected,std::optional<std::string_view> pinnedKey,bool anonymous,
    std::string* discoveredKey = nullptr) {
  if (payload.empty()||payload.size()>MaxBytes||!expected.signedSize||expected.signedSize>MaxBytes
      ||payload.size()<expected.signedSize||payload.size()>expected.signedSize+10*1024) {
    return std::unexpected(Error::Limit);
  }
  if ((pinnedKey&&pinnedKey->size()!=25&&pinnedKey->size()!=49)||!expected.version||expected.version>MaxVersion
      ||expected.signature.empty()||expected.signature.size()>64) {
    return std::unexpected(Error::Malformed);
  }
  const auto doc=core::Document::parse(std::string(payload),{MaxBytes,MaxBytes,4096,32});
  const auto* content=doc?subscriptionBodyContent(*doc):nullptr;
  const auto* details=content?content->find("details"):nullptr;
  const auto* format=details?details->find("az_version"):nullptr;
  const auto publicKey=details?bytes(*details,"public_key"):std::nullopt;
  if (!details||details->type!=Node::Type::Dictionary||details->find("sin_details")
      ||(format&&(format->type!=Node::Type::Integer||format->integer<0||format->integer>1))
      ||!bytes(*details,"name")||!bytes(*details,"json")
      ||!publicKey||(publicKey->size()!=25&&publicKey->size()!=49)||(pinnedKey&&*publicKey!=*pinnedKey)
      ||integer(*details,"version")!=expected.version
      ||integer(*details,"is_public")!=1||(details->find("is_anonymous")&&!integer(*details,"is_anonymous"))
      ||integer(*details,"is_anonymous").value_or(0)!=(anonymous?1:0)
      ||bytes(*content,"hash")!=hashBytes(expected.publicationHash)||bytes(*content,"sig")!=expected.signature
      ||integer(*content,"size")!=expected.signedSize) {
    return std::unexpected(Error::Malformed);
  }
  const auto publicHash=sha1(*publicKey);
  if (!publicHash) { return std::unexpected(Error::Crypto); }
  const auto versionKey=signedPresence(shortSubscriptionId(*publicHash),expected.signature,expected.publicationHash,
      expected.version,expected.signedSize);
  if (!versionKey) { return std::unexpected(versionKey.error()); }
  if (versionKey->applicationKey!=expected.applicationKey||versionKey->dhtKey!=expected.dhtKey
      ||!signedDetailsHash(*details,hashBytes(expected.publicationHash),expected.signedSize)
      ||!verify(expected.publicationHash,*publicKey,expected.signature,expected.version,expected.signedSize)) {
    return std::unexpected(Error::Signature);
  }
  if (discoveredKey) { discoveredKey->assign(*publicKey); }
  return {};
}
} // namespace

std::expected<void,SubscriptionSeedError> validateSubscriptionSeedPayload(std::string_view payload,
    const SignedSubscriptionPresence& expected,std::string_view publicKey,bool anonymous) try {
  return checkSubscriptionPayload(payload,expected,publicKey,anonymous);
} catch (const std::bad_alloc&) { return std::unexpected(Error::Limit); }

std::expected<std::string,SubscriptionSeedError> verifyDiscoveredSubscriptionPayload(std::string_view payload,
    const SubscriptionAssociationHint& association,std::string_view publication,bool anonymous) try {
  const auto candidate=DiscoveredSubscriptionPublication::parse(association,publication);
  if (!candidate) { return std::unexpected(candidate.error()); }
  return candidate->verifyPayload(payload,anonymous);
} catch (const std::bad_alloc&) { return std::unexpected(Error::Limit); }

std::expected<Hash,SubscriptionSeedError> subscriptionPublicationDhtKey(const SubscriptionAssociationHint& association) try {
  if (!association.version||association.version>MaxAssociationVersion) { return std::unexpected(Error::Malformed); }
  const auto key=sha1(presenceKey(shortSubscriptionId(std::span(association.shortId)),association.version));
  return key?std::expected<Hash,Error>{*key}:std::unexpected(Error::Crypto);
} catch (const std::bad_alloc&) { return std::unexpected(Error::Limit); }

DiscoveredSubscriptionPublication::DiscoveredSubscriptionPublication(
    std::array<char,10> shortId,SignedSubscriptionPresence presence)
    :shortId_(shortId),presence_(std::move(presence)) {}

std::expected<DiscoveredSubscriptionPublication,SubscriptionSeedError> DiscoveredSubscriptionPublication::parse(
    const SubscriptionAssociationHint& association,std::string_view publication) try {
  if (!association.version||association.version>MaxAssociationVersion) { return std::unexpected(Error::Malformed); }
  const auto record=readPresenceRecord(publication);
  if (!record) { return std::unexpected(record.error()); }
  const auto fields=readPresenceFields(record->root());
  if (!fields) { return std::unexpected(fields.error()); }
  if (fields->version!=association.version||std::ranges::all_of(fields->hash,[](char value){return value==0;})) {
    return std::unexpected(Error::Malformed);
  }
  auto candidate=signedPresence(shortSubscriptionId(std::span(association.shortId)),fields->signature,
      fields->hash,fields->version,fields->size);
  if (!candidate) { return std::unexpected(candidate.error()); }
  return DiscoveredSubscriptionPublication(association.shortId,std::move(*candidate));
} catch (const std::bad_alloc&) { return std::unexpected(Error::Limit); }

std::expected<std::string,SubscriptionSeedError> DiscoveredSubscriptionPublication::encodePublication() const {
  return encodeSubscriptionPresence(presence_,0);
}

std::expected<DiscoveredSubscriptionPublication,SubscriptionSeedError>
DiscoveredSubscriptionPublication::verifyDefinition(
    const std::array<char,10>& shortId,std::string_view definition,bool anonymous) try {
  if (definition.size()>MaxBytes) { return std::unexpected(Error::Limit); }
  const core::Limits limits{MaxBytes,MaxBytes,4096,32};
  const auto body=core::Document::parse(std::string(definition),limits);
  const auto* content=body?subscriptionBodyContent(*body):nullptr;
  const auto* details=content?content->find("details"):nullptr;
  if (!details) { return std::unexpected(Error::Malformed); }
  const auto hash=bytes(*content,"hash");
  const auto signature=bytes(*content,"sig");
  const auto size=integer(*content,"size").value_or(0);
  const auto version=integer(*details,"version").value_or(0);
  if (!hash||hash->size()!=Hash{}.size()||!signature||size<=0||
      size>static_cast<std::int64_t>(MaxBytes)||version<=0||version>MaxVersion) {
    return std::unexpected(Error::Malformed);
  }
  Hash publicationHash;
  std::ranges::copy(*hash,publicationHash.begin());
  auto presence=signedPresence(shortSubscriptionId(std::span(shortId)),*signature,publicationHash,
      static_cast<std::uint32_t>(version),static_cast<std::uint32_t>(size));
  if (!presence) { return std::unexpected(presence.error()); }
  DiscoveredSubscriptionPublication publication(shortId,std::move(*presence));
  const auto verified=publication.verifyPayload(definition,anonymous);
  if (!verified) { return std::unexpected(verified.error()); }
  return publication;
} catch (const std::bad_alloc&) { return std::unexpected(Error::Limit); }

bool DiscoveredSubscriptionPublication::matchesAssociation(const SubscriptionAssociationHint& hint) const noexcept {
  return shortId_==hint.shortId&&presence_.version==hint.version;
}

std::expected<Hash,SubscriptionSeedError> DiscoveredSubscriptionPublication::torrentLookupKey() const {
  const auto key=sha1(hashBytes(presence_.publicationHash));
  return key?std::expected<Hash,Error>{*key}:std::unexpected(Error::Crypto);
}

std::expected<std::string,SubscriptionSeedError> DiscoveredSubscriptionPublication::validateMetainfo(std::string metainfo) const {
  return validateSubscriptionSeedMetainfo(std::move(metainfo),presence_);
}

std::expected<std::string,SubscriptionSeedError> DiscoveredSubscriptionPublication::openMetainfo(std::string_view wire) const {
  return openSubscriptionSeedDdbResponse(wire,presence_);
}

std::expected<std::string,SubscriptionSeedError> DiscoveredSubscriptionPublication::verifyPayload(
    std::string_view payload,bool anonymous) const try {
  std::string publicKey;
  const auto verified=checkSubscriptionPayload(payload,presence_,std::nullopt,anonymous,&publicKey);
  if (!verified) { return std::unexpected(verified.error()); }
  return publicKey;
} catch (const std::bad_alloc&) { return std::unexpected(Error::Limit); }

bool DiscoveredSubscriptionPublication::operator==(const DiscoveredSubscriptionPublication& other) const noexcept {
  return presence_.applicationKey==other.presence_.applicationKey && presence_.publicationHash==other.presence_.publicationHash
      && presence_.signedSize==other.presence_.signedSize && presence_.signature==other.presence_.signature;
}
} // namespace biglybtc::search
