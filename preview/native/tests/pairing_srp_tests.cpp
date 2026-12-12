// SPDX-License-Identifier: GPL-2.0-or-later
#include "srp_verifier.hpp"

#include <algorithm>
#include <charconv>
#include <fstream>
#include <iostream>
#include <sstream>

namespace {
std::vector<unsigned char> decodeHex(std::string_view value) {
  std::vector<unsigned char> bytes;
  if (value.size() % 2 != 0) { return bytes; }
  for (std::size_t i = 0; i < value.size(); i += 2) {
    unsigned char byte = 0;
    const auto end = value.data() + i + 2;
    const auto parsed = std::from_chars(value.data() + i, end, byte, 16);
    if (parsed.ec != std::errc{} || parsed.ptr != end) { return {}; }
    bytes.push_back(byte);
  }
  return bytes;
}

bool interoperateWithJava(std::string_view password) {
  using namespace biglybtc::pairing;
  SrpSalt salt{};
  for (std::size_t index = 0; index < salt.size(); ++index) { salt[index] = static_cast<unsigned char>(index); }
  const auto verifier = deriveSrpVerifier(salt, password);
  if (!verifier) { return false; }
  auto session = SrpServerSession::start(*verifier);
  if (!session) { return false; }
  constexpr std::string_view hex = "0123456789abcdef";
  for (const auto byte : session->publicValue()) { std::cout << hex[byte >> 4] << hex[byte & 15]; }
  std::cout << '\n' << std::flush;
  std::string clientValue, expectedKey;
  if (!(std::cin >> clientValue >> expectedKey)) { return false; }
  const auto shared = session->finish(decodeHex(clientValue));
  return shared && std::ranges::equal(*shared, decodeHex(expectedKey)) &&
      session->publicValue().empty() && !session->finish(decodeHex(clientValue));
}
}

int main(int argc, char* argv[]) {
  using namespace biglybtc::pairing;
  if (argc == 3 && std::string_view(argv[1]) == "--java-interop") {
    return interoperateWithJava(argv[2]) ? 0 : 1;
  }
  if (argc != 2) { return 1; }
  std::ifstream input(argv[1]);
  if (!input) { return 1; }
  int checked = 0;
  for (std::string line; std::getline(input, line);) {
    if (line.empty() || line.front() == '#') { continue; }
    std::istringstream row(line);
    std::string hexSalt, hexPassword, hexVerifier;
    if (!(row >> hexSalt >> hexPassword >> hexVerifier)) { return 1; }
    const auto salt = decodeHex(hexSalt);
    const auto password = decodeHex(hexPassword);
    const auto expected = decodeHex(hexVerifier);
    SrpSalt source{};
    if (salt.size() != source.size() || password.empty() || !validSrpVerifier(expected)) { return 1; }
    std::ranges::copy(salt, source.begin());
    const auto result = deriveSrpVerifier(source,
        std::string_view(reinterpret_cast<const char*>(password.data()), password.size()));
    if (result != expected) { return 1; }
    ++checked;
  }
  const auto generated = createSrpCredentials("owned test credential");
  if (checked != 3 || !generated || !validSrpVerifier(generated->verifier) ||
      deriveSrpVerifier(generated->salt, "owned test credential") != generated->verifier ||
      deriveSrpVerifier(generated->salt, "different test credential") == generated->verifier ||
      createSrpCredentials("") ||
      validSrpVerifier({}) || validSrpVerifier(std::array<unsigned char, 1>{1}) ||
      validSrpVerifier(std::array<unsigned char, 1>{0x80}) ||
      validSrpVerifier(std::array<unsigned char, 2>{0, 15}) ||
      validSrpVerifier(std::array<unsigned char, 386>{})) { return 1; }

  auto challenge = SrpServerSession::start(generated->verifier);
  if (!challenge || challenge->publicValue().empty() ||
      challenge->finish(std::array<unsigned char, 1>{0}) ||
      !challenge->publicValue().empty() || challenge->finish(std::array<unsigned char, 1>{5}) ||
      SrpServerSession::start(std::array<unsigned char, 1>{1})) { return 1; }
  std::cout << "Java SRP verifier vectors and native credential validation passed\n";
}
