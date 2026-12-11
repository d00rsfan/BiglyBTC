set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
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
