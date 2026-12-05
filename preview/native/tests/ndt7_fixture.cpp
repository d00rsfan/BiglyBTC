// SPDX-License-Identifier: GPL-2.0-or-later
#include <array>
#include <chrono>
#include <cstdlib>
#include <iostream>
#include <string>
#include <string_view>
#include <thread>

int main(int argc, char** argv) {
  constexpr std::array<std::string_view,5> expected{
      "-format=json","-quiet=true","-scheme=wss","-timeout=55s","-client-name=BiglyBTC"};
  if (argc != 6 || std::getenv("BIGLYBTC_TEST_DENIED_CHILD_ENV")) { return 4; }
  for (std::size_t index=0; index<expected.size(); ++index) {
    if (argv[index+1] != expected[index]) { return 5; }
  }
  if (NDT7_CHILD_MODE == 1) { std::this_thread::sleep_for(std::chrono::seconds(15)); }
  else if (NDT7_CHILD_MODE == 2) { std::cout << std::string(32768,'x') << std::endl; }
  else if (NDT7_CHILD_MODE == 4) {
    std::cout << R"({"Download":{"Throughput":{"Value":0,"Unit":""}},"Upload":{"Throughput":{"Value":12.25,"Unit":"Mbit/s"}}})" << std::endl;
  } else {
    if (NDT7_CHILD_MODE == 5) {
      std::cout << R"({"Key":"error","Value":{"Failure":"test-private-server-detail","Test":"upload"}})" << std::endl;
    }
    std::cout << "{\"ClientIP\":\"192.0.2.1\",\"Download\":{\"Throughput\":{\"Value\":"
              << (NDT7_CHILD_MODE == 3 ? 0.0 : 123.5)
              << R"(,"Unit":"Mbit/s"}},"Upload":{"Throughput":{"Value":12.25,"Unit":"Mbit/s"}}})" << std::endl;
    if (NDT7_CHILD_MODE == 5 || NDT7_CHILD_MODE == 6) { return 1; }
  }
  return 0;
}
