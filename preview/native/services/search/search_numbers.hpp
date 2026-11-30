// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <algorithm>
#include <bit>
#include <charconv>
#include <cmath>
#include <cstdint>
#include <limits>
#include <optional>
#include <string_view>

namespace biglybtc::search {

// Java Float.parseFloat syntax used by saved engines and RSS rank fields.
inline std::optional<float> parseSearchFloat(std::string_view value) noexcept {
  while(!value.empty()&&static_cast<unsigned char>(value.front())<=32){value.remove_prefix(1);}
  while(!value.empty()&&static_cast<unsigned char>(value.back())<=32){value.remove_suffix(1);}
  if(value.empty()){return {};}
  if(value.front()=='+'){value.remove_prefix(1);if(value.starts_with('-')){return {};}}
  if(value=="NaN"||value=="-NaN"){return std::numeric_limits<float>::quiet_NaN();}
  if(value=="Infinity"){return std::numeric_limits<float>::infinity();}
  if(value=="-Infinity"){return -std::numeric_limits<float>::infinity();}
  const auto magnitude=value.starts_with('-')?value.substr(1):value;
  if(magnitude.empty()||std::string_view("0123456789.").find(magnitude.front())==std::string_view::npos){return {};}
  const auto hex=value.starts_with("0x")||value.starts_with("0X")||value.starts_with("-0x")||value.starts_with("-0X");
  if(hex){
    const auto exponent=value.find_first_of("pP");
    if(exponent==std::string_view::npos){return {};}
    if(value.front()=='-'){
      // from_chars omits the 0x prefix even when the floating-point token is negative.
      if(auto positive=parseSearchFloat(value.substr(1))){return -*positive;}
      return {};
    }
    value.remove_prefix(2);
  }
  if(!value.empty()&&std::string_view("fFdD").find(value.back())!=std::string_view::npos){value.remove_suffix(1);}
  if(value.empty()){return {};}
  const auto format=hex?std::chars_format::hex:std::chars_format::general;
  float number=0;
  const auto end=value.data()+value.size();
  const auto parsed=std::from_chars(value.data(),end,number,format);
  if(parsed.ptr==end&&parsed.ec==std::errc{}){return number;}
  if(parsed.ptr==end&&parsed.ec==std::errc::result_out_of_range){
    double wider=0;
    const auto wide=std::from_chars(value.data(),end,wider,format);
    if(wide.ptr==end&&wide.ec==std::errc{}){
      if(wider>std::numeric_limits<float>::max()){return std::numeric_limits<float>::infinity();}
      if(wider<-std::numeric_limits<float>::max()){return -std::numeric_limits<float>::infinity();}
      return static_cast<float>(wider);
    }
  }
  return {};
}

inline float estimatedResultRank(std::int32_t seeds, std::int32_t peers, std::int32_t superSeeds,
    std::int32_t votes = 0, std::int32_t downvotes = 0) {
  const auto positive = [](std::int32_t value) { return static_cast<std::uint32_t>(std::max(value, 0)); };
  // Java accumulates the virtual peers with signed 32-bit integer wrapping.
  const auto virtualPeers = std::max(std::bit_cast<std::int32_t>(3 * positive(seeds) + positive(peers) + 2
      + 50 * positive(superSeeds) + 5 * positive(std::min(votes, 50)) - 200 * positive(downvotes)), 2);
  return std::min(static_cast<float>(std::log(virtualPeers) / std::log(10.0)) / 5.0f, 2.0f);
}

inline float biasedResultRank(float raw, float bias, float preference) {
  const auto rank = static_cast<float>((raw * bias) * (1.0 + 0.025 * preference));
  return std::clamp(rank, 0.0f, 1.0f);
}

} // namespace biglybtc::search
