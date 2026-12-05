find_package(Boost 1.90.0 EXACT REQUIRED CONFIG)
add_library(biglybtc_rpc_http STATIC rpc_contract.cpp rpc_http.cpp)
target_include_directories(biglybtc_rpc_http PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}")
target_link_libraries(biglybtc_rpc_http PUBLIC Qt6::Core Qt6::Network PRIVATE Boost::headers)
target_compile_options(biglybtc_rpc_http PRIVATE ${BIGLYBTC_WARNINGS})
file(GLOB_RECURSE xmwebui_assets CONFIGURE_DEPENDS LIST_DIRECTORIES false "${CMAKE_CURRENT_SOURCE_DIR}/web/*")
qt_add_resources(biglybtc_rpc_http xmwebui_assets PREFIX "/biglybtc/xmwebui"
  BASE "${CMAKE_CURRENT_SOURCE_DIR}/web" FILES ${xmwebui_assets})
