// SPDX-License-Identifier: GPL-2.0-or-later
#include "tracker_protocol.hpp"
#include <algorithm>
#include <bit>
#include <charconv>
#include <limits>
#include <set>
namespace biglybtc::tracker::detail {
namespace {
struct Invalid{std::string text;};
void need(bool condition,const char* text){if(!condition){throw Invalid{text};}}
std::string lower(std::string_view s){std::string out(s);for(auto& c:out){if(c>='A'&&c<='Z'){c=static_cast<char>(c-'A'+'a');}}return out;}
bool headerName(std::string_view name) {
  return !name.empty() && std::ranges::all_of(name, [](unsigned char c) {
    return (c >= '0' && c <= '9') || (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z')
        || std::string_view("!#$%&'*+-.^_`|~").contains(c);
  });
}
int hex(char c){if(c>='0'&&c<='9'){return c-'0';}if(c>='a'&&c<='f'){return c-'a'+10;}if(c>='A'&&c<='F'){return c-'A'+10;}return -1;}
std::string decoded(std::string_view raw){std::string out;need(raw.size()<=4096,"Tracker field exceeds bound");for(std::size_t i=0;i<raw.size();++i){char c=raw[i];if(c=='%'){need(i+2<raw.size()&&hex(raw[i+1])>=0&&hex(raw[i+2])>=0,"Malformed percent escape");c=static_cast<char>((hex(raw[i+1])<<4)|hex(raw[i+2]));i+=2;}else if(c=='+'){c=' ';}out+=c;}return out;}
std::int64_t number(std::string_view value){need(!value.empty()&&value.size()<=20,"Malformed tracker integer");if(value.starts_with('+')){value.remove_prefix(1);need(!value.empty(),"Malformed tracker integer");}std::int64_t out=0;const auto p=std::from_chars(value.data(),value.data()+value.size(),out);need(p.ec==std::errc{}&&p.ptr==value.data()+value.size(),"Malformed tracker integer");return out;}
std::string bytes(std::string_view s){return std::to_string(s.size())+':'+std::string(s);}
std::string integer(std::int64_t n){return 'i'+std::to_string(n)+'e';}
std::string dictionary(const std::map<std::string,std::string>& values){std::string out="d";for(const auto& [key,value]:values){out+=bytes(key)+value;}return out+'e';}
void add(std::int64_t& value,std::int64_t amount){need(value>=0&&amount>=0&&amount<=std::numeric_limits<std::int64_t>::max()-value,"Tracker counter exceeds bound");value+=amount;}
void counts(WireTorrent& torrent){torrent.stats.seeds=torrent.stats.leechers=0;for(const auto& [id,p]:torrent.peers){(void)id;if(p.left==0){++torrent.stats.seeds;}else{++torrent.stats.leechers;}}}
std::string scrapeEntry(const WireTorrent* torrent){return dictionary({{"complete",integer(torrent?torrent->stats.seeds:0)},{"downloaded",integer(torrent?torrent->stats.completed:0)},{"incomplete",integer(torrent?torrent->stats.leechers:0)}});}
constexpr std::uint64_t TrackerConnectMagic = 0x41727101980;
std::uint64_t networkInteger(std::string_view bytes,std::size_t offset,std::size_t width) {
  std::uint64_t value=0;
  for (const unsigned char byte:bytes.substr(offset,width)) { value=(value<<8)|byte; }
  return value;
}
void appendNetworkInteger(std::string& out,std::uint64_t value,int bytes) {
  for (int position=bytes-1;position>=0;--position) { out.push_back(static_cast<char>((value>>(position*8))&0xff)); }
}
void appendCompactPeer(std::string& out, const WirePeer& peer) {
  if (peer.address.protocol() == QAbstractSocket::IPv6Protocol) {
    const auto address = peer.address.toIPv6Address();
    out.append(reinterpret_cast<const char*>(address.c), sizeof(address.c));
  } else {
    appendNetworkInteger(out, peer.address.toIPv4Address(), 4);
  }
  appendNetworkInteger(out, peer.port, 2);
}

std::string udpHeader(UdpAction action,std::uint32_t transaction) {
  std::string out;
  appendNetworkInteger(out,static_cast<std::uint32_t>(action),4);
  appendNetworkInteger(out,transaction,4);
  return out;
}
std::int64_t delta(std::int64_t value,std::int64_t previous,std::chrono::steady_clock::duration elapsed){if(value<previous){return 0;}const auto amount=value-previous;const auto millis=std::max<std::int64_t>(25,std::chrono::duration_cast<std::chrono::milliseconds>(elapsed).count());const auto limit=(std::int64_t{3*1024*1024}+1)*std::min<std::int64_t>(millis,10800000);return amount<=(limit-1)/1000?amount:0;}
}
std::expected<WireRequest,std::string> parseTrackerRequest(std::string_view raw){try{
  need(raw.size() <= 8192, "Tracker request exceeds bound");
  const auto end = raw.find("\r\n\r\n");
  need(end != raw.npos && end + 4 == raw.size(), "One complete bodyless tracker request required");
  const auto line = raw.find("\r\n");
  need(line != raw.npos && line <= 4096, "Tracker request line exceeds bound");
  const auto first = raw.substr(0, line);
  const bool head = first.starts_with("HEAD ");
  need(head || first.starts_with("GET "), "Tracker requires GET or HEAD");
  const auto methodSize = head ? 5U : 4U;
  const auto version = first.rfind(' ');
  need(version > methodSize && (first.substr(version + 1) == "HTTP/1.0" || first.substr(version + 1) == "HTTP/1.1"),
      "Unsupported HTTP version");
  const auto target = first.substr(methodSize, version - methodSize);
  need(target.starts_with('/') && std::ranges::all_of(target, [](unsigned char c) { return c >= 33 && c <= 126; })
      && !target.contains('#'), "Invalid tracker request target");
  const bool announce = target.starts_with("/announce?");
  const bool scrape = target.starts_with("/scrape?");
  const bool fullScrape = target == "/scrape";
  need(!target.starts_with("/query?"), "Tracker query is unsupported");
  const bool web = !announce && !scrape && !fullScrape;

  WireRequest out;
  std::set<std::string> headerKeys;
  std::map<std::string, std::string> webHeaders;
  for (std::size_t at = line + 2; at < end;) {
    const auto next = raw.find("\r\n", at);
    need(next != raw.npos, "Malformed HTTP header");
    const auto header = raw.substr(at, next - at);
    const auto colon = header.find(':');
    need(colon != header.npos && headerName(header.substr(0, colon)), "Malformed HTTP header");
    const auto key = lower(header.substr(0, colon));
    need(headerKeys.insert(key).second, "Duplicate HTTP header");
    auto value = header.substr(colon + 1);
    const auto begin = value.find_first_not_of(" \t");
    value = begin == value.npos ? std::string_view{} : value.substr(begin, value.find_last_not_of(" \t") - begin + 1);
    need(validTrackerWebHeaderValue(value), "Malformed HTTP header value");
    need(key != "transfer-encoding" && (key != "content-length" || value == "0"), "Tracker request bodies unsupported");
    if (key == "authorization") { out.authorization = value; }
    else if (web) { webHeaders.emplace(key, value); }
    at = next + 2;
  }
  if (web) {
    out.web.emplace();
    out.web->target = target;
    out.web->headers = std::move(webHeaders);
    out.web->head = head;
    return out;
  }
  out.announce = announce;
  out.fullScrape = fullScrape;
  if (fullScrape) { return out; }
  const auto query = target.substr(announce ? 10 : 8);
  std::set<std::string> seen;unsigned fields=0;for(std::size_t at=0;at<query.size();){need(++fields<=64,"Too many tracker fields");const auto amp=query.find('&',at);const auto field=query.substr(at,amp==query.npos?amp:amp-at);const auto equal=field.find('=');need(equal!=field.npos&&equal>0,"Malformed tracker query field");const auto key=lower(field.substr(0,equal));const auto value=decoded(field.substr(equal+1));if(key=="info_hash"){need(value.size()==20&&out.hashes.size()<32,"Tracker requires a20-byte info_hash");out.hashes.push_back(value);}else{
    need(seen.insert(key).second,"Duplicate tracker field");
    if(key=="peer_id"){need(value.size()==20,"Tracker requires a20-byte peer_id");out.peerId=value;}
    else if(key=="port"){const auto n=number(value);need(n>0&&n<=65535,"Invalid tracker peer port");out.port=static_cast<std::uint16_t>(n);}
    else if(key=="uploaded"||key=="downloaded"||key=="left"){const auto n=number(value);need(n>=0,"Negative tracker counter unsupported");if(key=="uploaded"){out.uploaded=n;}else if(key=="downloaded"){out.downloaded=n;}else{out.left=n;}}
    else if(key=="numwant"){out.numWant=number(value);need(out.numWant>=-1&&out.numWant<=10000,"Tracker numwant exceeds bound");}
    else if(key=="event"){need(value.empty()||value=="started"||value=="completed"||value=="stopped","Unsupported tracker event");out.event=value;}
    else if(key=="compact"||key=="no_peer_id"){need(value=="0"||value=="1","Unsupported compact tracker mode");if(key=="compact"){out.compact=value=="1";}else{out.noPeerId=value=="1";}}
    else if(key=="key"){need(value.size()<=128&&std::ranges::all_of(value,[](unsigned char c){return c>=32&&c<127;}),"Invalid tracker peer key");out.key=value;}
    else if(key=="ip"){out.ip=value;}
    else if(key=="ipv6"||key=="ipv4"||key=="cryptoport"||key=="azudp"||key=="azhttp"||key=="azq"||(key=="requirecrypto"&&value!="0")){throw Invalid{"Advanced tracker routing unsupported"};}
  }if(amp==query.npos){break;}at=amp+1;}
  need(!out.hashes.empty(),"Hash missing from request");if(out.announce){need(out.hashes.size()==1&&!out.peerId.empty()&&out.port,"Announce requires one hash, peer_id and port");for(const auto* key:{"uploaded","downloaded","left"}){need(seen.contains(key),"Announce counters missing");}}return out;
}catch(const Invalid& e){return std::unexpected(e.text);}}
bool validTrackerWebHeaderValue(std::string_view value) {
  return std::ranges::all_of(value, [](unsigned char c) { return c == '\t' || (c >= 32 && c != 127); });
}

std::optional<std::string> trackerWebHttpResponse(const TrackerWebResponse& response, bool head) {
  constexpr std::size_t maxBody = 1024 * 1024;
  constexpr std::size_t maxHeaders = 8192;
  const bool noContent = response.status == 204 || response.status == 304;
  if (response.status < 200 || response.status > 599 || response.body.size() > maxBody
      || (noContent && !response.body.empty())) { return std::nullopt; }
  const char* reason = "BAD";
  switch (response.status) {
    case 200: reason = "OK"; break;
    case 204: reason = "No Content"; break;
    case 206: reason = "Partial Content"; break;
    case 301: reason = "Moved Permanently"; break;
    case 304: reason = "Not Modified"; break;
    case 401: reason = "Unauthorized"; break;
    case 404: reason = "Not Found"; break;
    case 500: reason = "Internal Server Error"; break;
    case 501: reason = "Not Implemented"; break;
    default: break;
  }
  std::string out = "HTTP/1.1 " + std::to_string(response.status) + ' ' + reason + "\r\nConnection: close\r\n";
  std::set<std::string> fields;
  for (const auto& [name, value] : response.headers) {
    if (name.size() > maxHeaders || value.size() > maxHeaders || out.size() + name.size() + value.size() + 4 > maxHeaders
        || !headerName(name) || !validTrackerWebHeaderValue(value)) { return std::nullopt; }
    const auto key = lower(name);
    if (key == "connection" || key == "content-length" || key == "transfer-encoding" || key == "keep-alive"
        || key == "trailer" || key == "upgrade" || !fields.insert(key).second) { return std::nullopt; }
    out += name + ": " + value + "\r\n";
  }
  if (!noContent) {
    if (!response.body.empty() && !fields.contains("content-type")) { out += "Content-Type: text/html\r\n"; }
    out += "Content-Length: " + std::to_string(response.body.size()) + "\r\n";
  }
  out += "\r\n";
  if (!head) { out += response.body; }
  return out;
}

std::optional<UdpRequest> parseUdpTrackerRequest(std::string_view raw) {
  if (raw.size()<16||raw.size()>2048) { return {}; }
  const auto action=networkInteger(raw,8,4);
  if (action>static_cast<std::uint32_t>(UdpAction::Scrape)) { return {}; }
  UdpRequest result{static_cast<UdpAction>(action),static_cast<std::uint32_t>(networkInteger(raw,12,4)),
      networkInteger(raw,0,8),{}};
  if (result.action==UdpAction::Connect) {
    return raw.size()==16&&result.connection==TrackerConnectMagic?std::optional{std::move(result)}:std::nullopt;
  }
  auto& request=result.wire;
  request.udp=true;
  if (result.action==UdpAction::Scrape) {
    const auto hashes=raw.substr(16);
    if (hashes.empty()||hashes.size()%20||hashes.size()/20>32) { return {}; }
    for (std::size_t offset=0;offset<hashes.size();offset+=20) { request.hashes.emplace_back(hashes.substr(offset,20)); }
    return result;
  }
  if (raw.size()<98) { return {}; }
  request.announce=true;
  request.compact=true;
  request.hashes.emplace_back(raw.substr(16,20));
  request.peerId=raw.substr(36,20);
  request.downloaded=std::bit_cast<std::int64_t>(networkInteger(raw,56,8));
  request.left=std::bit_cast<std::int64_t>(networkInteger(raw,64,8));
  request.uploaded=std::bit_cast<std::int64_t>(networkInteger(raw,72,8));
  const auto event=networkInteger(raw,80,4);
  if (event>3||request.downloaded<0||request.left<0||request.uploaded<0) { return {}; }
  constexpr std::array<std::string_view,4> events{"","completed","started","stopped"};
  request.event=events[event];
  const auto overridden=networkInteger(raw,84,4);
  if (overridden) { request.ip = QHostAddress(static_cast<quint32>(overridden)).toString().toStdString(); }
  request.key=std::to_string(std::bit_cast<std::int32_t>(static_cast<std::uint32_t>(networkInteger(raw,88,4))));
  request.numWant=std::bit_cast<std::int32_t>(static_cast<std::uint32_t>(networkInteger(raw,92,4)));
  request.port=static_cast<std::uint16_t>(networkInteger(raw,96,2));
  if (request.numWant< -1||request.numWant>10000||!request.port) { return {}; }
  return result;
}
std::string udpConnectResponse(std::uint32_t transaction,std::uint64_t connection) {
  auto out=udpHeader(UdpAction::Connect,transaction);
  appendNetworkInteger(out,connection,8);
  return out;
}
std::string udpTrackerResponse(const UdpRequest& request,const WireResponse& values) {
  if (!values.udpFailure.empty()) { return udpHeader(UdpAction::Error,request.transaction)+values.udpFailure; }
  auto out=udpHeader(request.action,request.transaction);
  if (request.action==UdpAction::Announce&&values.udpAnnounce) {
    const auto& announce=*values.udpAnnounce;
    appendNetworkInteger(out,announce.interval,4);
    appendNetworkInteger(out,announce.leechers,4);
    appendNetworkInteger(out,announce.seeds,4);
    out+=announce.peers;
  }else if (request.action==UdpAction::Scrape) {
    for (const auto& hash:request.wire.hashes) {
      const auto found=values.udpScrape.find(hash);
      const auto stats=found==values.udpScrape.end()?std::array<std::uint32_t,3>{}:found->second;
      for(const auto value:stats){appendNetworkInteger(out,value,4);}
    }
  }
  return out;
}
std::string trackerFailure(std::string_view reason){return dictionary({{"failure reason",bytes(reason.substr(0,256))}});}
std::string trackerHttpResponse(std::string_view body, bool head) {
  std::string result = "HTTP/1.1 200 OK\r\nContent-Type: text/plain\r\nContent-Length: " + std::to_string(body.size())
      + "\r\nConnection: close\r\n\r\n";
  if (!head) { result += body; }
  return result;
}
WireResponse trackerResponse(const WireRequest& request,const QHostAddress& address,std::map<std::string,WireTorrent>& registry,const WirePolicy& policy,std::chrono::steady_clock::time_point now){try{
  need(!request.web, "A web request cannot read tracker state");
  need(policy.interval>=60&&policy.interval<=3600&&policy.maxPeers<=200,"Unsupported tracker response policy");for(auto& [hash,t]:registry){(void)hash;for(auto i=t.peers.begin();i!=t.peers.end();){if(now-i->second.seen>std::chrono::seconds(policy.interval*3)){i=t.peers.erase(i);}else{++i;}}counts(t);}
  if(request.fullScrape||!request.announce){need(!request.fullScrape||policy.fullScrape,"Full scrape disabled");std::string files="d";std::set<std::string> hashes(request.hashes.begin(),request.hashes.end());if(request.fullScrape){for(const auto& [hash,t]:registry){if(t.serving){hashes.insert(hash);}}}need(hashes.size()<=128,"Scrape exceeds tracker bound");std::optional<std::string> account;
    WireResponse output;
    for (const auto& hash:hashes) {
      const auto found=registry.find(hash);
      WireTorrent* torrent=found!=registry.end()&&found->second.serving?&found->second:nullptr;
      if (torrent) { add(torrent->stats.scrapes,1);if(hashes.size()==1){account=hash;} }
      if (request.udp) {
        if (torrent) {
          output.udpScrape.emplace(hash,std::array<std::uint32_t,3>{torrent->stats.seeds,
              static_cast<std::uint32_t>(torrent->stats.completed),torrent->stats.leechers});
        }
      }else{files+=bytes(hash)+scrapeEntry(torrent);}
    }
    if (!request.udp) {
      files+='e';
      output.body=dictionary({{"files",files},{"flags",dictionary({{"min_request_interval",integer(policy.scrapeInterval)}})}});
    }
    output.accountingHash=std::move(account);
    return output;
  }
  const auto found=registry.find(request.hashes.front());need(found!=registry.end()&&found->second.serving,"Torrent unauthorised");auto& actual=found->second;auto next=actual;need(!request.ip||QHostAddress(QString::fromStdString(*request.ip))==address,"IP override unsupported");need(!request.compact||policy.compact||request.udp,"Compact replies disabled");auto old=next.peers.find(request.peerId);
  if(old!=next.peers.end()){need(old->second.address==address&&(!policy.keyEnabled||old->second.key==request.key),"Peer identity or key changed");}
  const bool existed=old!=next.peers.end();const bool completed=existed&&old->second.completed;
  if(existed){add(next.stats.uploaded,delta(request.uploaded,old->second.uploaded,now-old->second.seen));add(next.stats.downloaded,delta(request.downloaded,old->second.downloaded,now-old->second.seen));}
  add(next.stats.announces,1);
  if(request.event=="stopped"){next.peers.erase(request.peerId);}else{
    need(existed||next.peers.size()<4096,"Tracker peer bound reached");
    for(auto i=next.peers.begin();i!=next.peers.end();){if(i->first!=request.peerId&&i->second.address==address&&i->second.port==request.port){i=next.peers.erase(i);}else{++i;}}
    const bool isComplete=completed||request.event=="completed";if(request.event=="completed"&&!completed){add(next.stats.completed,1);}next.peers.insert_or_assign(request.peerId,WirePeer{request.peerId,request.key,address,request.port,request.uploaded,request.downloaded,request.left,isComplete,now});
  }
  counts(next);
  std::string peers = request.compact ? "" : "l";
  std::string peers6;
  const auto wanted = request.event == "stopped" ? 0 : std::min<unsigned>(
      policy.maxPeers, request.numWant < 0 ? policy.maxPeers : static_cast<unsigned>(request.numWant));
  unsigned sent = 0;
  for (const auto& [id, peer] : next.peers) {
    if (sent == wanted) { break; }
    const auto family = peer.address.protocol();
    if (id == request.peerId || (request.udp && family != address.protocol())) { continue; }
    if (request.compact) {
      appendCompactPeer(!request.udp && family == QAbstractSocket::IPv6Protocol ? peers6 : peers, peer);
    } else {
      std::map<std::string, std::string> fields{
          {"ip", bytes(peer.address.toString().toStdString())}, {"port", integer(peer.port)}};
      if (policy.sendPeerIds && !request.noPeerId) { fields.emplace("peer id", bytes(peer.id)); }
      peers += dictionary(fields);
    }
    ++sent;
  }
  if (request.udp) {
    const auto leechers=next.stats.leechers;
    const auto seeders=next.stats.seeds;
    actual=std::move(next);
    WireResponse output{{},request.hashes.front()};
    output.udpAnnounce=UdpAnnounceValues{policy.interval,leechers,seeders,std::move(peers)};
    return output;
  }
  if (request.compact) { peers = bytes(peers); }
  else { peers += 'e'; }
  actual = std::move(next);
  std::map<std::string, std::string> fields{
      {"complete", integer(actual.stats.seeds)}, {"incomplete", integer(actual.stats.leechers)},
      {"interval", integer(policy.interval)}, {"min interval", integer(policy.minInterval)}, {"peers", std::move(peers)}};
  if (!peers6.empty()) { fields.emplace("peers6", bytes(peers6)); }
  return {dictionary(fields), request.hashes.front()};
}catch(const Invalid& e){
  if (request.udp) { WireResponse output;output.udpFailure=e.text;return output; }
  return {trackerFailure(e.text),std::nullopt};
}}
} // namespace biglybtc::tracker::detail
