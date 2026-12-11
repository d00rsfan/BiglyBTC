set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
if(MSVC)
  set(BIGLYBTC_WARNINGS /W4)
else()
  set(BIGLYBTC_WARNINGS -Wall -Wextra -Wpedantic -Werror)
endif()

if(WIN32 OR APPLE)
  include(CheckCXXSourceCompiles)
  check_cxx_source_compiles([=[
    #include <condition_variable>
    #include <expected>
    #include <mutex>
    #include <thread>
    int main() {
      std::mutex mutex;
      std::condition_variable_any cv;
      std::jthread worker([&](std::stop_token stop) {
        std::unique_lock lock(mutex);
        cv.wait(lock, stop, [] { return false; });
      });
      worker.request_stop();
      std::expected<int, int> answer{0};
      return *answer;
    }
  ]=] BIGLYBTC_PORTABLE_CXX23)
  if(NOT BIGLYBTC_PORTABLE_CXX23)
    message(FATAL_ERROR "BiglyBTC requires C++23 std::expected and a stop-aware C++ thread library")
  endif()
  return()
endif()

if(CMAKE_CXX_COMPILER_ID STREQUAL "GNU")
  if(CMAKE_CXX_COMPILER_VERSION VERSION_LESS 16 OR
     CMAKE_CXX_COMPILER_VERSION VERSION_GREATER_EQUAL 17)
    message(FATAL_ERROR "BiglyBTC requires GCC 16")
  endif()
elseif(CMAKE_CXX_COMPILER_ID STREQUAL "Clang")
  execute_process(COMMAND "${CMAKE_CXX_COMPILER}" --version
    OUTPUT_VARIABLE compiler_identity COMMAND_ERROR_IS_FATAL ANY)
  if(NOT compiler_identity MATCHES "24.0.0.*20260911085248\\+58c46bae2118")
    message(FATAL_ERROR "BiglyBTC requires the pinned Clang 24 snapshot")
  endif()
else()
  message(FATAL_ERROR "Unqualified compiler for this Linux feasibility probe")
endif()

include(CheckCXXSourceCompiles)
check_cxx_source_compiles("#include <bits/c++config.h>
  #if _GLIBCXX_RELEASE != 16 || (defined(__clang__) && __GLIBCXX__ != 20260322)
  #error Unqualified standard library
  #endif
  int main() {}" BIGLYBTC_LIBSTDCXX16)
if(NOT BIGLYBTC_LIBSTDCXX16)
  message(FATAL_ERROR "BiglyBTC requires libstdc++ 16 headers (dated 20260322 with Clang)")
endif()
