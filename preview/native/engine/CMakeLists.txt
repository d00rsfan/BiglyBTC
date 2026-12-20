if(POLICY CMP0167)
  cmake_policy(SET CMP0167 NEW)
endif()
find_package(LibtorrentRasterbar 2.0.12 EXACT CONFIG REQUIRED GLOBAL)
target_sources(biglybtc_profile PRIVATE ../adapters/torrent_options.hpp ../adapters/torrent_options.cpp)
add_library(biglybtc_local_engine STATIC local_session.cpp multifile_session.cpp engine_statistics_sampler.cpp persistent_session.cpp)
# The persistent owner can exceed the standard PE/COFF section limit.
if(MSVC)
  set_property(SOURCE persistent_session.cpp APPEND PROPERTY COMPILE_OPTIONS /bigobj)
elseif(MINGW)
  set_property(SOURCE persistent_session.cpp APPEND PROPERTY COMPILE_OPTIONS -Wa,-mbig-obj)
endif()
target_include_directories(biglybtc_local_engine PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}")
target_link_libraries(biglybtc_local_engine PUBLIC biglybtc_profile PRIVATE LibtorrentRasterbar::torrent-rasterbar biglybtc_network_interfaces)
target_compile_options(biglybtc_local_engine PRIVATE ${BIGLYBTC_WARNINGS})

include("${CMAKE_CURRENT_SOURCE_DIR}/runtime-binding/PersistentRuntimeBinding.cmake")

target_sources(biglybtc_local_engine PRIVATE runtime_metrics_sampler.cpp)
target_sources(biglybtc_local_engine PRIVATE subscription_seed_owner.cpp)

target_sources(biglybtc_local_engine PRIVATE effective_rate_limits.cpp)

target_sources(biglybtc_local_engine PRIVATE peer_payload_observer.cpp)

target_sources(biglybtc_local_engine PRIVATE tracker_statistics_sampler.cpp)

target_sources(biglybtc_local_engine PRIVATE network_policy.cpp managed_storage.cpp mainline_dht.cpp)
target_link_libraries(biglybtc_local_engine PRIVATE biglybtc_plugin_settings)

# Intake validates metadata against the same exact engine dependency. The
# profile library remains independent of the native engine owner and all UI.
target_sources(biglybtc_profile PRIVATE ../adapters/torrent_intake.cpp)
target_link_libraries(biglybtc_profile PRIVATE LibtorrentRasterbar::torrent-rasterbar)

target_sources(biglybtc_local_engine PRIVATE magnet_intake.cpp metadata_disk_router.cpp)
target_link_libraries(biglybtc_local_engine PRIVATE biglybtc_rpc_profile)

# The reviewed provider owns all private layout/stat reads. This TU uses only
# public handles and a fixed supported export: keep ALL sanitizer checks enabled.
target_sources(biglybtc_local_engine PRIVATE managed_payload_counters.cpp)
target_sources(biglybtc_local_engine PRIVATE managed_tag_state.cpp)
target_link_libraries(biglybtc_local_engine PRIVATE ${CMAKE_DL_LIBS})

target_sources(biglybtc_local_engine PRIVATE live_settings.cpp live_settings.hpp)

target_sources(biglybtc_local_engine PRIVATE torrent_creator.cpp)
if(WIN32)
  target_link_libraries(biglybtc_local_engine PRIVATE bcrypt)
endif()
find_package(OpenSSL 3.0 REQUIRED COMPONENTS Crypto)
target_link_libraries(biglybtc_local_engine PRIVATE OpenSSL::Crypto)
target_sources(biglybtc_profile PRIVATE ../adapters/file_operations.cpp ../adapters/original_selection_group.cpp)
target_link_libraries(biglybtc_profile PRIVATE OpenSSL::Crypto)

target_sources(biglybtc_local_engine PRIVATE original_disk_io.cpp)

target_sources(biglybtc_profile PRIVATE ../adapters/linear_to_compact.cpp ../adapters/profile_backup.cpp
  ../adapters/profile_backup_relocation.cpp ../adapters/profile_backup_scheduler.cpp ../adapters/profile_restore_journal.cpp)

target_sources(biglybtc_local_engine PRIVATE network_binding.cpp)

# Verified optional SOCKS4 capability, retained for the current owner.
target_sources(biglybtc_local_engine PRIVATE network_proxy_capability.cpp)

target_sources(biglybtc_local_engine PRIVATE disk_latency.cpp)

# Original saved group-position normalization under profile authority.
target_sources(biglybtc_profile PRIVATE ../adapters/queue_positions.cpp)

# Original descriptor linkage >=100 leaves uses its source-defined gzip envelope.
find_package(ZLIB REQUIRED)
target_link_libraries(biglybtc_local_engine PRIVATE ZLIB::ZLIB)

add_library(biglybtc_subscription_seed_values STATIC
  ../services/search/subscription_seed_values.cpp ../services/search/subscription_upgrade_values.cpp)
target_include_directories(biglybtc_subscription_seed_values PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/../services/search")
target_link_libraries(biglybtc_subscription_seed_values PUBLIC BiglyBTC::Core PRIVATE OpenSSL::Crypto ZLIB::ZLIB)
if(WIN32)
  target_link_libraries(biglybtc_subscription_seed_values PRIVATE ws2_32 crypt32)
endif()
target_compile_features(biglybtc_subscription_seed_values PUBLIC cxx_std_23)
target_compile_options(biglybtc_subscription_seed_values PRIVATE ${BIGLYBTC_WARNINGS})
target_link_libraries(biglybtc_local_engine PRIVATE "$<LINK_ONLY:biglybtc_subscription_seed_values>")

target_link_libraries(biglybtc_local_engine PRIVATE biglybtc_mainline_checkpoint)

# Queued BEP33 uses the same frozen codec in desktop and headless owners.
add_library(biglybtc_mainline_scrape STATIC ../services/mainline_scrape.cpp)
target_include_directories(biglybtc_mainline_scrape PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/../services")
target_link_libraries(biglybtc_mainline_scrape PUBLIC BiglyBTC::Core PRIVATE OpenSSL::Crypto)
target_compile_features(biglybtc_mainline_scrape PUBLIC cxx_std_23)
target_compile_options(biglybtc_mainline_scrape PRIVATE ${BIGLYBTC_WARNINGS})
target_sources(biglybtc_local_engine PRIVATE queued_mainline_scrape.cpp)
target_link_libraries(biglybtc_local_engine PRIVATE biglybtc_mainline_scrape)

# Explicit optional original-root source reader, absent on stock/default builds.
if(TARGET biglybtc_mainline_identity)
  target_link_libraries(biglybtc_local_engine PRIVATE biglybtc_mainline_identity)
  target_compile_definitions(biglybtc_local_engine PRIVATE BIGLYBTC_ORIGINAL_MLDHT_IDENTITY_READER=1)
else()
  target_compile_definitions(biglybtc_local_engine PRIVATE BIGLYBTC_ORIGINAL_MLDHT_IDENTITY_READER=0)
endif()

# Append under preview/native/engine after profile/plugin_settings/LT targets.
# Owner activation consumes this component; no provider build or policy permission change.
add_library(biglybtc_mainline_bind_plan STATIC mainline_bind_plan.hpp mainline_bind_plan.cpp)
target_include_directories(biglybtc_mainline_bind_plan PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}")
target_link_libraries(biglybtc_mainline_bind_plan PUBLIC biglybtc_profile PRIVATE biglybtc_plugin_settings LibtorrentRasterbar::torrent-rasterbar biglybtc_network_interfaces)
target_compile_features(biglybtc_mainline_bind_plan PUBLIC cxx_std_23)
target_compile_options(biglybtc_mainline_bind_plan PRIVATE ${BIGLYBTC_WARNINGS})
target_link_libraries(biglybtc_local_engine PRIVATE biglybtc_mainline_bind_plan)


# Worker-owned direct tracker stats; private Qt event loop, no GUI dependency.
find_package(Qt6 ${BIGLYBTC_QT_REQUIREMENT} REQUIRED COMPONENTS Network)
target_sources(biglybtc_local_engine PRIVATE library_http_tracker.cpp library_http_protocol.cpp)
target_link_libraries(biglybtc_local_engine PRIVATE Qt6::Network)

# Separate explicit I2P-only preparation path; existing Public policy unchanged.
target_sources(biglybtc_local_engine PRIVATE owned_i2p_policy.cpp mixed_i2p_source.cpp mixed_i2p_transport.cpp)

# Optional discovery types are available only in the separately reviewed SDK.
# Probe the selected headers; old/default SDKs keep the code compiled out.
include(CheckCXXSourceCompiles)
set(CMAKE_REQUIRED_LIBRARIES LibtorrentRasterbar::torrent-rasterbar)
unset(BIGLYBTC_HAS_I2P_DISCOVERY_SDK CACHE)
check_cxx_source_compiles("#include <libtorrent/biglybtc_private_i2p_owner.hpp>
static_assert(libtorrent::BiglybtcI2pDiscoveryAbiV1 == 0x42494401);
static_assert(sizeof(libtorrent::BiglybtcI2pDiscoveredPeerV1) == 128);
int main() { return 0; }" BIGLYBTC_HAS_I2P_DISCOVERY_SDK)
unset(BIGLYBTC_HAS_TRACKER_PEER_SOURCE_SDK CACHE)
check_cxx_source_compiles("#include <libtorrent/torrent_flags.hpp>
int main() { return bool(libtorrent::torrent_flags::biglybtc_disable_tracker_peers) ? 0 : 1; }
" BIGLYBTC_HAS_TRACKER_PEER_SOURCE_SDK)
unset(BIGLYBTC_HAS_PEER_TRANSFER_ACTIVITY_SDK CACHE)
check_cxx_source_compiles("#include <libtorrent/torrent_handle.hpp>
int main() { return libtorrent::torrent_handle{}.get_biglybtc_peer_transfer_activity(0).connections; }
" BIGLYBTC_HAS_PEER_TRANSFER_ACTIVITY_SDK)
unset(BIGLYBTC_HAS_TRACKER_FAILURE_REASON_SDK CACHE)
check_cxx_source_compiles("#include <libtorrent/alert_types.hpp>
auto volatile reasonSize = &libtorrent::tracker_error_alert::biglybtc_failure_reason_size;
int main() { return reasonSize == nullptr; }
" BIGLYBTC_HAS_TRACKER_FAILURE_REASON_SDK)
unset(BIGLYBTC_HAS_TRACKER_OBSERVATION_SDK CACHE)
check_cxx_source_compiles("#include <libtorrent/alert_types.hpp>
auto volatile observation = &libtorrent::tracker_alert::biglybtc_observation;
int main() { return observation == nullptr; }
" BIGLYBTC_HAS_TRACKER_OBSERVATION_SDK)
unset(BIGLYBTC_HAS_BOUNDED_PEER_INFO_SDK CACHE)
check_cxx_source_compiles("#include <libtorrent/torrent_handle.hpp>
int main() { return libtorrent::torrent_handle{}.get_biglybtc_bounded_peer_info(0, 0).valid ? 0 : 1; }
" BIGLYBTC_HAS_BOUNDED_PEER_INFO_SDK)
unset(BIGLYBTC_HAS_RPC_PAYLOAD_CLOCK_SDK CACHE)
check_cxx_source_compiles("#include <libtorrent/torrent_handle.hpp>
auto volatile activity = &libtorrent::biglybtc_status_with_payload_clock_v3;
int main() { return activity == nullptr; }
" BIGLYBTC_HAS_RPC_PAYLOAD_CLOCK_SDK)
unset(BIGLYBTC_HAS_PEX_OBSERVATION_SDK CACHE)
check_cxx_source_compiles("#include <libtorrent/torrent_handle.hpp>
#ifdef TORRENT_DISABLE_EXTENSIONS
#error The PEX observer requires libtorrent extensions
#endif
int main() { return libtorrent::torrent_handle{}.get_biglybtc_pex_observation_v2(0).valid ? 0 : 1; }
" BIGLYBTC_HAS_PEX_OBSERVATION_SDK)
unset(BIGLYBTC_HAS_MAINLINE_PEERS_SDK CACHE)
check_cxx_source_compiles("#include <libtorrent/session_handle.hpp>
#include <libtorrent/biglybtc_mainline_peers.hpp>
#if TORRENT_BIGLYBTC_MAINLINE_PEERS_ABI != 1 || defined(TORRENT_DISABLE_DHT)
#error The Mainline observer requires the matching DHT SDK
#endif
auto volatile observe = &libtorrent::session_handle::biglybtc_observe_mainline_peers;
int main() { return observe == nullptr; }
" BIGLYBTC_HAS_MAINLINE_PEERS_SDK)
unset(BIGLYBTC_HAS_MAINLINE_SWARM_SDK CACHE)
check_cxx_source_compiles("#include <libtorrent/session_handle.hpp>
#include <libtorrent/biglybtc_mainline_swarm.hpp>
#if TORRENT_BIGLYBTC_MAINLINE_SWARM_ABI != 1 || defined(TORRENT_DISABLE_DHT)
#error The Mainline swarm observer requires the matching DHT SDK
#endif
auto volatile observe = &libtorrent::session_handle::biglybtc_observe_mainline_swarm;
int main() { return observe == nullptr; }
" BIGLYBTC_HAS_MAINLINE_SWARM_SDK)
unset(CMAKE_REQUIRED_LIBRARIES)
if(BIGLYBTC_HAS_I2P_DISCOVERY_SDK)
  target_compile_definitions(biglybtc_local_engine PUBLIC BIGLYBTC_I2P_DISCOVERY_ABI_V1=1)
endif()
if(BIGLYBTC_HAS_TRACKER_PEER_SOURCE_SDK)
  target_compile_definitions(biglybtc_local_engine PUBLIC BIGLYBTC_TRACKER_PEER_SOURCE_SDK=1)
endif()
if(BIGLYBTC_HAS_PEER_TRANSFER_ACTIVITY_SDK)
  target_compile_definitions(biglybtc_local_engine PUBLIC BIGLYBTC_PEER_TRANSFER_ACTIVITY_SDK=1)
endif()
if(BIGLYBTC_HAS_TRACKER_FAILURE_REASON_SDK)
  target_compile_definitions(biglybtc_local_engine PUBLIC BIGLYBTC_TRACKER_FAILURE_REASON_SDK=1)
endif()
if(BIGLYBTC_HAS_TRACKER_OBSERVATION_SDK)
  target_compile_definitions(biglybtc_local_engine PUBLIC BIGLYBTC_TRACKER_OBSERVATION_SDK=1)
endif()

if(BIGLYBTC_HAS_BOUNDED_PEER_INFO_SDK)
  target_compile_definitions(biglybtc_local_engine PUBLIC BIGLYBTC_BOUNDED_PEER_INFO_SDK=1)
endif()

if(BIGLYBTC_HAS_RPC_PAYLOAD_CLOCK_SDK)
  target_compile_definitions(biglybtc_local_engine PUBLIC BIGLYBTC_RPC_PAYLOAD_CLOCK_SDK=1)
endif()

if(BIGLYBTC_HAS_PEX_OBSERVATION_SDK)
  target_compile_definitions(biglybtc_local_engine PUBLIC BIGLYBTC_PEX_OBSERVATION_SDK=1)
endif()
if(BIGLYBTC_HAS_MAINLINE_PEERS_SDK)
  target_compile_definitions(biglybtc_local_engine PUBLIC BIGLYBTC_MAINLINE_PEERS_SDK=1)
endif()
if(BIGLYBTC_HAS_MAINLINE_PEERS_SDK AND BIGLYBTC_HAS_MAINLINE_SWARM_SDK)
  target_compile_definitions(biglybtc_local_engine PUBLIC BIGLYBTC_MAINLINE_SWARM_SDK=1)
endif()

# Shared owning HTTP values only. Socket/route/source authority stays in its owner.
add_library(biglybtc_http_response STATIC ../services/http/http_response.cpp)
target_include_directories(biglybtc_http_response PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/../services/http")
target_link_libraries(biglybtc_http_response PUBLIC Qt6::Core PRIVATE ZLIB::ZLIB)
target_compile_features(biglybtc_http_response PUBLIC cxx_std_23)
target_compile_options(biglybtc_http_response PRIVATE ${BIGLYBTC_WARNINGS})
set_target_properties(biglybtc_http_response PROPERTIES POSITION_INDEPENDENT_CODE ON)
target_link_libraries(biglybtc_local_engine PRIVATE biglybtc_http_response)

# Intake.cpp is added to profile by this module only when LOCAL_ENGINE exists.
# The fixed codec is Qt-free and links only Core, including headless builds.
if(TARGET biglybtc_profile AND TARGET biglybtc_local_engine)
  if(NOT TARGET biglybtc_subscription_download_values)
    add_library(biglybtc_subscription_download_values STATIC ../services/search/subscription_download_values.cpp)
    target_include_directories(biglybtc_subscription_download_values PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/../services/search")
    target_link_libraries(biglybtc_subscription_download_values PUBLIC BiglyBTC::Core)
    target_compile_features(biglybtc_subscription_download_values PUBLIC cxx_std_23)
    target_compile_options(biglybtc_subscription_download_values PRIVATE ${BIGLYBTC_WARNINGS})
  endif()
  target_link_libraries(biglybtc_profile PUBLIC biglybtc_subscription_download_values)
  target_sources(biglybtc_profile PRIVATE ../adapters/subscription_download_preparation.hpp
    ../adapters/subscription_state_images.inc ../adapters/existing_subscription_target.hpp ../adapters/existing_subscription_target.inc)
endif()

# SDK-public metadata/peer codec, independent of the engine/GUI owner.
add_library(biglybtc_azureus_torrent STATIC azureus_torrent.cpp azureus_torrent_sources.cpp)
target_include_directories(biglybtc_azureus_torrent PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}")
target_link_libraries(biglybtc_azureus_torrent PUBLIC biglybtc_profile PRIVATE LibtorrentRasterbar::torrent-rasterbar)
target_compile_options(biglybtc_azureus_torrent PRIVATE ${BIGLYBTC_WARNINGS})
target_link_libraries(biglybtc_local_engine PRIVATE biglybtc_azureus_torrent)

target_sources(biglybtc_local_engine PRIVATE file_merge_io.hpp file_merge_io.cpp)

# Distro headers expose declarations even when the library hides these symbols.
set(CMAKE_REQUIRED_LIBRARIES LibtorrentRasterbar::torrent-rasterbar)
unset(BIGLYBTC_HAS_SDK_TAG_RATE_GROUP CACHE)
check_cxx_source_compiles([=[
  #include <libtorrent/peer_class_set.hpp>
  int main() {
    libtorrent::peer_class_set classes{};
    return classes.has_class(libtorrent::peer_class_t{0});
  }
]=] BIGLYBTC_HAS_SDK_TAG_RATE_GROUP)
unset(CMAKE_REQUIRED_LIBRARIES)
if(BIGLYBTC_HAS_SDK_TAG_RATE_GROUP)
  target_sources(biglybtc_local_engine PRIVATE sdk_tag_rate_group.cpp)
elseif(BIGLYBTC_PERSISTENT_TAG_RATE_RUNTIME)
  message(FATAL_ERROR "The selected persistent tag-rate provider must export its peer-class API")
else()
  target_sources(biglybtc_local_engine PRIVATE sdk_tag_rate_group_unavailable.cpp)
endif()
target_sources(biglybtc_local_engine PRIVATE sdk_tag_rate_group.hpp
 sdk_shared_tag_budget.hpp sdk_shared_tag_budget.cpp)

target_sources(biglybtc_local_engine PRIVATE profile_tag_rates.hpp profile_tag_rates.cpp)

target_sources(biglybtc_local_engine PRIVATE sdk_network_rates.hpp sdk_network_rates.cpp)
