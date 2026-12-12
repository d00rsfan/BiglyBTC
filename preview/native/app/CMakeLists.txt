add_library(biglybtc_overall_service STATIC overall_statistics_service.cpp)
target_include_directories(biglybtc_overall_service PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}")
target_link_libraries(biglybtc_overall_service PUBLIC biglybtc_profile)
target_compile_options(biglybtc_overall_service PRIVATE ${BIGLYBTC_WARNINGS})
include(ProfilePreflight.cmake)
biglybtc_add_profile_preflight(biglybtc_profile "${BUILD_TESTING}")

add_executable(BiglyBTC-headless main.cpp)
target_link_libraries(BiglyBTC-headless PRIVATE biglybtc_local_engine biglybtc_profile_path biglybtc_profile_preflight)
if(MINGW)
  target_link_options(BiglyBTC-headless PRIVATE -municode)
endif()
target_compile_options(BiglyBTC-headless PRIVATE ${BIGLYBTC_WARNINGS})
if(BIGLYBTC_DESKTOP)
  find_package(Qt6 ${BIGLYBTC_QT_REQUIREMENT} REQUIRED COMPONENTS Widgets)
  add_subdirectory(../plugins/BiglyBTC-plugin-xmwebui xmwebui)
  add_library(biglybtc_desktop_host STATIC session_bridge.hpp session_bridge.cpp local_media_controls.cpp local_media_identity.cpp media_renderer_session.cpp local_rpc_service.cpp local_rpc_controls.cpp local_rss_publisher.cpp)
  set_target_properties(biglybtc_desktop_host PROPERTIES AUTOMOC ON)
  if(MSVC)
    set_property(SOURCE session_bridge.cpp APPEND PROPERTY COMPILE_OPTIONS /bigobj)
  elseif(MINGW)
    set_property(SOURCE session_bridge.cpp APPEND PROPERTY COMPILE_OPTIONS -Wa,-mbig-obj)
  endif()
  target_include_directories(biglybtc_desktop_host PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}")
  target_link_libraries(biglybtc_desktop_host PUBLIC BiglyBTC::Core biglybtc_ui biglybtc_profile PRIVATE biglybtc_local_engine biglybtc_saved_service_view biglybtc_overall_service biglybtc_torrent_http_body biglybtc_rpc_profile biglybtc_rpc_http)
  target_link_libraries(biglybtc_desktop_host PRIVATE BiglyBTC::PluginAPI biglybtc_java_plugin_inventory)
  target_link_libraries(biglybtc_desktop_host PRIVATE biglybtc_torrent_media_info)
  target_link_libraries(biglybtc_desktop_host PRIVATE biglybtc_pairing_tunnel)
  target_sources(biglybtc_desktop_host PRIVATE local_rpc_pairing.cpp)
  target_sources(biglybtc_desktop_host PRIVATE local_simple_api.cpp)
  if(TARGET biglybtc_plugin_update_workflow)
    target_sources(biglybtc_desktop_host PRIVATE native_plugin_updates.cpp native_plugin_update_controls.cpp)
    target_link_libraries(biglybtc_desktop_host PUBLIC biglybtc_plugin_update_workflow biglybtc_plugin_activation_store)
  endif()
  target_compile_options(biglybtc_desktop_host PRIVATE ${BIGLYBTC_WARNINGS})
  set(BIGLYBTC_MPV_LIBRARY "" CACHE FILEPATH "Absolute libmpv path for non-DEB development builds")
  if(BIGLYBTC_DEB)
    if(BIGLYBTC_MPV_LIBRARY)
      message(FATAL_ERROR "Clear BIGLYBTC_MPV_LIBRARY for a DEB build. Its player uses the system libmpv.so.2.")
    endif()
    set(biglybtc_mpv_runtime "libmpv.so.2")
  elseif(BIGLYBTC_MPV_LIBRARY)
    if(NOT IS_ABSOLUTE "${BIGLYBTC_MPV_LIBRARY}" OR NOT EXISTS "${BIGLYBTC_MPV_LIBRARY}")
      message(FATAL_ERROR "BIGLYBTC_MPV_LIBRARY must name an existing absolute library path")
    endif()
    set(biglybtc_mpv_runtime "${BIGLYBTC_MPV_LIBRARY}")
  endif()
  if(biglybtc_mpv_runtime)
    find_path(BIGLYBTC_MPV_INCLUDE_DIR mpv/render.h REQUIRED)
    add_library(biglybtc_embedded_media_player STATIC embedded_media_player.cpp embedded_media_player.hpp)
    set_target_properties(biglybtc_embedded_media_player PROPERTIES AUTOMOC ON)
    target_include_directories(biglybtc_embedded_media_player PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}")
    target_include_directories(biglybtc_embedded_media_player SYSTEM PRIVATE "${BIGLYBTC_MPV_INCLUDE_DIR}")
    target_compile_features(biglybtc_embedded_media_player PRIVATE cxx_std_23)
    target_compile_options(biglybtc_embedded_media_player PRIVATE ${BIGLYBTC_WARNINGS})
    target_compile_definitions(biglybtc_embedded_media_player PRIVATE "BIGLYBTC_MPV_LIBRARY=\"${biglybtc_mpv_runtime}\"")
    target_link_libraries(biglybtc_embedded_media_player PUBLIC Qt6::Widgets)
    target_compile_definitions(biglybtc_desktop_host PRIVATE BIGLYBTC_EMBEDDED_MEDIA=1)
    target_link_libraries(biglybtc_desktop_host PRIVATE biglybtc_embedded_media_player)
  endif()
  if(TARGET biglybtc_mainline_identity)
    target_link_libraries(biglybtc_desktop_host PRIVATE biglybtc_mainline_identity)
    target_compile_definitions(biglybtc_desktop_host PRIVATE BIGLYBTC_HOST_MAINLINE_IDENTITY=1)
  endif()
  add_library(biglybtc_ndt7 STATIC ndt7_measurement.cpp ndt7_measurement.hpp ndt7_controls.cpp)
  set_target_properties(biglybtc_ndt7 PROPERTIES AUTOMOC ON)
  target_include_directories(biglybtc_ndt7 PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}")
  target_link_libraries(biglybtc_ndt7 PUBLIC biglybtc_media_program Qt6::Widgets)
  target_compile_options(biglybtc_ndt7 PRIVATE ${BIGLYBTC_WARNINGS})

  if(BUILD_TESTING)
    find_package(Qt6 ${BIGLYBTC_QT_REQUIREMENT} REQUIRED COMPONENTS Test)
    foreach(mode RANGE 0 6)
      add_executable(biglybtc-ndt7-fixture-${mode} ../tests/ndt7_fixture.cpp)
      target_compile_features(biglybtc-ndt7-fixture-${mode} PRIVATE cxx_std_17)
      target_compile_definitions(biglybtc-ndt7-fixture-${mode} PRIVATE NDT7_CHILD_MODE=${mode})
      target_compile_options(biglybtc-ndt7-fixture-${mode} PRIVATE ${BIGLYBTC_WARNINGS})
      # The measurement runner copies only the fixture executable and restricts its PATH.
      if(MSVC)
        set_property(TARGET biglybtc-ndt7-fixture-${mode} PROPERTY
          MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
      elseif(MINGW)
        target_link_options(biglybtc-ndt7-fixture-${mode} PRIVATE -static)
      endif()
    endforeach()
    add_executable(biglybtc-ndt7-tests ../tests/ndt7_measurement_tests.cpp)
    set_target_properties(biglybtc-ndt7-tests PROPERTIES AUTOMOC ON)
    target_link_libraries(biglybtc-ndt7-tests PRIVATE biglybtc_ndt7 Qt6::Test)
    target_compile_options(biglybtc-ndt7-tests PRIVATE ${BIGLYBTC_WARNINGS})
    add_dependencies(biglybtc-ndt7-tests biglybtc-ndt7-fixture-0 biglybtc-ndt7-fixture-1
        biglybtc-ndt7-fixture-2 biglybtc-ndt7-fixture-3 biglybtc-ndt7-fixture-4 biglybtc-ndt7-fixture-5 biglybtc-ndt7-fixture-6)
    set(ndt7_test_platform offscreen)
    set(ndt7_test_timeout 30)
    if(WIN32)
      set(ndt7_test_platform windows)
      # Allow for Windows Qt startup and the timeouts of the individual child-process checks.
      set(ndt7_test_timeout 120)
      set(ndt7_test_args -v1 -o -,txt -o local-ndt7-measurement.log,txt)
    endif()
    add_test(NAME local-ndt7-measurement COMMAND biglybtc-ndt7-tests ${ndt7_test_args})
    set_tests_properties(local-ndt7-measurement PROPERTIES TIMEOUT ${ndt7_test_timeout})
    set_property(TEST local-ndt7-measurement PROPERTY ENVIRONMENT
      "QT_QPA_PLATFORM=${ndt7_test_platform}"
      "BIGLYBTC_TEST_NDT7_SUCCESS=$<TARGET_FILE:biglybtc-ndt7-fixture-0>"
      "BIGLYBTC_TEST_NDT7_SLOW=$<TARGET_FILE:biglybtc-ndt7-fixture-1>"
      "BIGLYBTC_TEST_NDT7_OVERSIZE=$<TARGET_FILE:biglybtc-ndt7-fixture-2>"
      "BIGLYBTC_TEST_NDT7_ZERO=$<TARGET_FILE:biglybtc-ndt7-fixture-3>"
      "BIGLYBTC_TEST_NDT7_INCOMPLETE=$<TARGET_FILE:biglybtc-ndt7-fixture-4>"
      "BIGLYBTC_TEST_NDT7_ERROR=$<TARGET_FILE:biglybtc-ndt7-fixture-5>"
      "BIGLYBTC_TEST_NDT7_NONZERO=$<TARGET_FILE:biglybtc-ndt7-fixture-6>")
  endif()

  add_executable(BiglyBTC main_desktop.cpp headless_rpc.cpp headless_console.cpp)
  target_link_libraries(BiglyBTC PRIVATE biglybtc_desktop_host biglybtc_ndt7 biglybtc_profile biglybtc_profile_preflight biglybtc_profile_path)
  target_compile_options(BiglyBTC PRIVATE ${BIGLYBTC_WARNINGS})

  set(biglybtc_icon_sizes 16 32 48 64 128 256)
  foreach(size IN LISTS biglybtc_icon_sizes)
    list(APPEND biglybtc_icons "icons/${size}/biglybtc.png")
  endforeach()
  qt_add_resources(BiglyBTC "biglybtc_application_icon" PREFIX "/biglybtc" FILES ${biglybtc_icons})
  if(APPLE)
    set(bundle_icon "${CMAKE_CURRENT_SOURCE_DIR}/icons/biglybtc.icns")
    set_source_files_properties("${bundle_icon}" PROPERTIES MACOSX_PACKAGE_LOCATION Resources)
    target_sources(BiglyBTC PRIVATE "${bundle_icon}")
    set_target_properties(BiglyBTC PROPERTIES
      MACOSX_BUNDLE TRUE MACOSX_BUNDLE_ICON_FILE biglybtc.icns
      MACOSX_BUNDLE_GUI_IDENTIFIER com.biglybt.BiglyBTC
      MACOSX_BUNDLE_BUNDLE_VERSION "${PROJECT_VERSION}"
      MACOSX_BUNDLE_SHORT_VERSION_STRING "${PROJECT_VERSION}")
    target_compile_definitions(BiglyBTC PRIVATE BIGLYBTC_BUILTIN_DESKTOP_MODULES)
    if(BIGLYBTC_RELEASE_SDK_SOURCE)
      include(../packaging/MacBundle.cmake)
    endif()
  elseif(WIN32)
    enable_language(RC)
    set(windows_icon "${CMAKE_CURRENT_SOURCE_DIR}/icons/biglybtc.ico")
    configure_file("${CMAKE_CURRENT_SOURCE_DIR}/biglybtc.rc.in"
      "${CMAKE_CURRENT_BINARY_DIR}/biglybtc.rc" @ONLY)
    target_sources(BiglyBTC PRIVATE "${CMAKE_CURRENT_BINARY_DIR}/biglybtc.rc")
    target_link_libraries(BiglyBTC PRIVATE shell32)
    set_target_properties(BiglyBTC PROPERTIES WIN32_EXECUTABLE TRUE)
    install(TARGETS BiglyBTC BiglyBTC-headless RUNTIME DESTINATION bin)
  endif()
  if(BIGLYBTC_DEB OR APPLE OR WIN32)
    target_compile_definitions(BiglyBTC PRIVATE BIGLYBTC_DEFAULT_PROFILE)
  endif()
  if(BIGLYBTC_DEB)
    foreach(size IN LISTS biglybtc_icon_sizes)
      install(FILES "icons/${size}/biglybtc.png"
        DESTINATION "share/icons/hicolor/${size}x${size}/apps")
    endforeach()
  endif()

  set(BIGLYBTC_AZLOCPROV_UPDATE_PUBLIC_KEY "" CACHE STRING "Approved release Ed25519 public key as 64 hex digits")
  if(NOT BIGLYBTC_AZLOCPROV_UPDATE_PUBLIC_KEY STREQUAL "")
    string(LENGTH "${BIGLYBTC_AZLOCPROV_UPDATE_PUBLIC_KEY}" key_length)
    if(NOT key_length EQUAL 64 OR NOT BIGLYBTC_AZLOCPROV_UPDATE_PUBLIC_KEY MATCHES "^[0-9a-fA-F]+$"
        OR NOT CMAKE_SYSTEM_NAME STREQUAL "Linux" OR NOT CMAKE_SYSTEM_PROCESSOR MATCHES "^(x86_64|amd64)$")
      message(FATAL_ERROR "Native plugin updates require an approved 32-byte public key and Linux amd64")
    endif()
  endif()
  if(TARGET biglybtc-plugin-release-trial)
    set(plugin_trial_approval "${CMAKE_CURRENT_BINARY_DIR}/generated/plugin_trial_approval.hpp")
    add_custom_command(OUTPUT "${plugin_trial_approval}"
      COMMAND "${CMAKE_COMMAND}" "-DINPUT=$<TARGET_FILE:biglybtc-plugin-release-trial>"
        "-DOUTPUT=${plugin_trial_approval}" "-DPUBLIC_KEY=${BIGLYBTC_AZLOCPROV_UPDATE_PUBLIC_KEY}"
        -P "${CMAKE_CURRENT_SOURCE_DIR}/generate_plugin_trial_approval.cmake"
      DEPENDS biglybtc-plugin-release-trial generate_plugin_trial_approval.cmake VERBATIM)
    target_sources(BiglyBTC PRIVATE "${plugin_trial_approval}")
  endif()
endif()

add_library(biglybtc_source_rate_projection STATIC source_rate_projection.cpp)
target_include_directories(biglybtc_source_rate_projection PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}")
target_link_libraries(biglybtc_source_rate_projection PUBLIC BiglyBTC::Core)
target_compile_options(biglybtc_source_rate_projection PRIVATE ${BIGLYBTC_WARNINGS})
if(TARGET biglybtc_desktop_host)
  target_link_libraries(biglybtc_desktop_host PRIVATE biglybtc_source_rate_projection)
endif()

if(BIGLYBTC_DESKTOP)
  find_path(BIGLYBTC_MAXMIND_INCLUDE_DIR maxminddb.h PATH_SUFFIXES "${CMAKE_LIBRARY_ARCHITECTURE}" REQUIRED)
  find_library(BIGLYBTC_MAXMIND_LIBRARY NAMES maxminddb libmaxminddb REQUIRED)
  find_package(LibArchive 3.8 REQUIRED)
  if(APPLE)
    add_library(biglybtc_country_module STATIC ../plugins/BiglyBTC-plugin-azlocprov/location.cpp)
    target_compile_definitions(biglybtc_country_module PRIVATE biglybtc_plugin_entry=biglybtc_builtin_location_entry)
    target_link_libraries(BiglyBTC PRIVATE biglybtc_country_module)
  else()
    add_library(biglybtc_country_module MODULE ../plugins/BiglyBTC-plugin-azlocprov/location.cpp)
    set_target_properties(biglybtc_country_module PROPERTIES PREFIX "" OUTPUT_NAME "BiglyBTC-plugin-azlocprov"
      BUILD_WITH_INSTALL_RPATH ON INSTALL_RPATH "$ORIGIN")
  endif()
  set_target_properties(biglybtc_country_module PROPERTIES
    CXX_VISIBILITY_PRESET hidden VISIBILITY_INLINES_HIDDEN ON CXX_EXTENSIONS OFF)
  target_compile_features(biglybtc_country_module PRIVATE cxx_std_23)
  target_compile_options(biglybtc_country_module PRIVATE ${BIGLYBTC_WARNINGS})
  target_compile_definitions(biglybtc_country_module PRIVATE BT_NATIVE_VERSION="0.1.0")
  target_include_directories(biglybtc_country_module SYSTEM PRIVATE "${BIGLYBTC_MAXMIND_INCLUDE_DIR}")
  target_link_libraries(biglybtc_country_module PRIVATE BiglyBTC::PluginAPI "${BIGLYBTC_MAXMIND_LIBRARY}" LibArchive::LibArchive)
  if(WIN32)
    target_link_libraries(biglybtc_country_module PRIVATE ws2_32 advapi32)
  endif()
  if(CMAKE_SYSTEM_NAME STREQUAL "Linux" AND (NOT BIGLYBTC_DEB OR BIGLYBTC_BUNDLE_QT))
    get_filename_component(biglybtc_maxmind_actual "${BIGLYBTC_MAXMIND_LIBRARY}" REALPATH)
    get_target_property(biglybtc_archive_actual LibArchive::LibArchive IMPORTED_LOCATION)
    get_filename_component(biglybtc_archive_actual "${biglybtc_archive_actual}" REALPATH)
    add_custom_command(TARGET biglybtc_country_module POST_BUILD
      COMMAND "${CMAKE_COMMAND}" -E copy_if_different "${biglybtc_maxmind_actual}" "$<TARGET_FILE_DIR:biglybtc_country_module>/libmaxminddb.so.0"
      COMMAND "${CMAKE_COMMAND}" -E copy_if_different "${biglybtc_archive_actual}" "$<TARGET_FILE_DIR:biglybtc_country_module>/libarchive.so.13")
    install(FILES "${biglybtc_maxmind_actual}" DESTINATION lib/biglybtc/lib RENAME libmaxminddb.so.0)
    install(FILES "${biglybtc_archive_actual}" DESTINATION lib/biglybtc/lib RENAME libarchive.so.13)
    get_filename_component(biglybtc_maxmind_libdir "${biglybtc_maxmind_actual}" DIRECTORY)
    get_filename_component(biglybtc_archive_libdir "${biglybtc_archive_actual}" DIRECTORY)
    install(FILES "${biglybtc_maxmind_libdir}/../../share/doc/libmaxminddb0/copyright"
      DESTINATION share/doc/biglybtc RENAME libmaxminddb-copyright)
    install(FILES "${biglybtc_archive_libdir}/../../share/doc/libarchive13t64/copyright"
      DESTINATION share/doc/biglybtc RENAME libarchive-copyright)
  endif()
  target_include_directories(BiglyBTC PRIVATE "${CMAKE_CURRENT_BINARY_DIR}/generated")
  if(NOT APPLE)
    set(country_approval "${CMAKE_CURRENT_BINARY_DIR}/generated/country_approval.hpp")
    add_custom_command(OUTPUT "${country_approval}"
      COMMAND "${CMAKE_COMMAND}" "-DINPUT=$<TARGET_FILE:biglybtc_country_module>" "-DOUTPUT=${country_approval}" -DVERSION=0.1.0
        -P "${CMAKE_CURRENT_SOURCE_DIR}/generate_country_approval.cmake"
      DEPENDS biglybtc_country_module generate_country_approval.cmake country_approval.hpp.in VERBATIM)
    target_sources(BiglyBTC PRIVATE "${country_approval}")
    # FILES preserves the bytes authenticated by the compiled approval, even with --strip.
    install(FILES "$<TARGET_FILE:biglybtc_country_module>" DESTINATION lib/biglybtc/lib)
  endif()
endif()

if(BIGLYBTC_DESKTOP)
  add_library(biglybtc_owned_azureus_service STATIC owned_azureus_service.cpp)
  target_include_directories(biglybtc_owned_azureus_service PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}")
  target_link_libraries(biglybtc_owned_azureus_service PUBLIC biglybtc_azureus_owned_udp biglybtc_profile Threads::Threads)
  target_compile_features(biglybtc_owned_azureus_service PUBLIC cxx_std_23)
  target_compile_options(biglybtc_owned_azureus_service PRIVATE ${BIGLYBTC_WARNINGS})
  target_link_libraries(biglybtc_desktop_host PRIVATE biglybtc_owned_azureus_service)
endif()

if(BIGLYBTC_DESKTOP)
  add_library(biglybtc_live_speed_control STATIC live_speed_mapper_binding.cpp)
  target_include_directories(biglybtc_live_speed_control PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}")
  target_link_libraries(biglybtc_live_speed_control PUBLIC
    biglybtc_local_engine biglybtc_owned_azureus_service LibtorrentRasterbar::torrent-rasterbar)
  target_compile_options(biglybtc_live_speed_control PRIVATE ${BIGLYBTC_WARNINGS})
  target_link_libraries(biglybtc_desktop_host PRIVATE biglybtc_live_speed_control)
endif()

if(BIGLYBTC_DESKTOP)
  target_sources(biglybtc_desktop_host PRIVATE owned_dht_accounting.cpp)
endif()

if(BIGLYBTC_DESKTOP)
  target_link_libraries(biglybtc_owned_azureus_service PUBLIC biglybtc_azureus_control)
endif()

if(BIGLYBTC_DESKTOP)
  target_link_libraries(biglybtc_desktop_host PRIVATE LibtorrentRasterbar::torrent-rasterbar)
endif()

if(BIGLYBTC_DESKTOP)
  set(biglybtc_scheduler_source "${CMAKE_CURRENT_SOURCE_DIR}/../plugins/BiglyBTC-plugin-SpeedScheduler")
  add_library(biglybtc_scheduler_policy STATIC "${biglybtc_scheduler_source}/scheduler.cpp"
    "${biglybtc_scheduler_source}/original_xml.cpp" "${biglybtc_scheduler_source}/ownership_file.cpp")
  set_target_properties(biglybtc_scheduler_policy PROPERTIES POSITION_INDEPENDENT_CODE ON)
  target_include_directories(biglybtc_scheduler_policy PUBLIC "${biglybtc_scheduler_source}")
  target_link_libraries(biglybtc_scheduler_policy PRIVATE Qt6::Core)
  target_compile_options(biglybtc_scheduler_policy PRIVATE ${BIGLYBTC_WARNINGS})
  if(APPLE)
    add_library(biglybtc_scheduler_module STATIC "${biglybtc_scheduler_source}/module.cpp")
    target_compile_definitions(biglybtc_scheduler_module PRIVATE biglybtc_plugin_entry=biglybtc_builtin_scheduler_entry)
    target_link_libraries(BiglyBTC PRIVATE biglybtc_scheduler_module)
  else()
    add_library(biglybtc_scheduler_module MODULE "${biglybtc_scheduler_source}/module.cpp")
    set_target_properties(biglybtc_scheduler_module PROPERTIES PREFIX "" OUTPUT_NAME "BiglyBTC-plugin-SpeedScheduler"
      BUILD_WITH_INSTALL_RPATH ON INSTALL_RPATH "$ORIGIN")
  endif()
  set_target_properties(biglybtc_scheduler_module PROPERTIES
    CXX_VISIBILITY_PRESET hidden VISIBILITY_INLINES_HIDDEN ON CXX_EXTENSIONS OFF)
  target_link_libraries(biglybtc_scheduler_module PRIVATE biglybtc_scheduler_policy BiglyBTC::PluginAPI)
  target_compile_options(biglybtc_scheduler_module PRIVATE ${BIGLYBTC_WARNINGS})
  add_library(biglybtc_scheduler_service STATIC ../adapters/scheduler_service.cpp ../adapters/scheduler_xml.cpp
    ../adapters/scheduler_io.cpp ../adapters/scheduler_module.cpp)
  target_include_directories(biglybtc_scheduler_service PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/../adapters")
  target_link_libraries(biglybtc_scheduler_service PUBLIC biglybtc_profile BiglyBTC::PluginHost
    biglybtc_scheduler_policy PRIVATE Qt6::Core OpenSSL::Crypto)
  target_compile_options(biglybtc_scheduler_service PRIVATE ${BIGLYBTC_WARNINGS})
  target_link_libraries(biglybtc_desktop_host PRIVATE biglybtc_scheduler_service)
  target_include_directories(biglybtc_ui PUBLIC "${biglybtc_scheduler_source}")
  target_sources(biglybtc_ui PRIVATE ../ui/scheduler_dialog.cpp ../ui/scheduler_dialog.hpp ../ui/scheduler_presentation.hpp)
  if(NOT APPLE)
    set(scheduler_approval "${CMAKE_CURRENT_BINARY_DIR}/generated/scheduler_approval.hpp")
    add_custom_command(OUTPUT "${scheduler_approval}"
      COMMAND "${CMAKE_COMMAND}" "-DINPUT=$<TARGET_FILE:biglybtc_scheduler_module>" "-DOUTPUT=${scheduler_approval}" -DVERSION=0.1.0
        -P "${CMAKE_CURRENT_SOURCE_DIR}/generate_scheduler_approval.cmake"
      DEPENDS biglybtc_scheduler_module generate_scheduler_approval.cmake scheduler_approval.hpp.in VERBATIM)
    target_sources(BiglyBTC PRIVATE "${scheduler_approval}")
    # FILES preserves the exact artifact authenticated by the compiled approval.
    install(FILES "$<TARGET_FILE:biglybtc_scheduler_module>" DESTINATION lib/biglybtc/lib)
  endif()
  install(FILES "${biglybtc_scheduler_source}/LICENSE" "${biglybtc_scheduler_source}/NOTICE.md"
    "${biglybtc_scheduler_source}/SOURCE_PROVENANCE.json" DESTINATION share/doc/biglybtc/SpeedScheduler)
endif()

if(BIGLYBTC_DESKTOP)
  # Root adoption fragment; no existing CMake file is overwritten by this capsule.
  # Include after profile/plugin/UI targets are declared in a desktop build.
  find_package(OpenSSL REQUIRED COMPONENTS Crypto)
  add_library(biglybtc_local_rating_profile STATIC
    "${PROJECT_SOURCE_DIR}/adapters/local_rating.cpp" "${PROJECT_SOURCE_DIR}/adapters/rating_column_options.cpp" "${PROJECT_SOURCE_DIR}/adapters/rating_column_options.hpp")
  target_sources(biglybtc_local_rating_profile PRIVATE "${PROJECT_SOURCE_DIR}/adapters/download_chat_sources.cpp" "${PROJECT_SOURCE_DIR}/adapters/download_chat_sources.hpp")
  target_include_directories(biglybtc_local_rating_profile PUBLIC "${PROJECT_SOURCE_DIR}/adapters")
  target_link_libraries(biglybtc_local_rating_profile PUBLIC biglybtc_profile biglybtc_rating_data PRIVATE OpenSSL::Crypto)
  target_compile_features(biglybtc_local_rating_profile PUBLIC cxx_std_23)
  target_compile_options(biglybtc_local_rating_profile PRIVATE ${BIGLYBTC_WARNINGS})

  # Adopt after the rating64e Targets.cmake library/UI sources and bulk d569 files.
  if(NOT TARGET biglybtc_local_rating_profile)
    message(FATAL_ERROR "Adopt the exact local rating host library before wiring")
  endif()
  target_link_libraries(biglybtc_desktop_host PRIVATE biglybtc_local_rating_profile)
  target_link_libraries(biglybtc_owned_azureus_service PUBLIC biglybtc_local_rating_profile)
endif()

# Append after biglybtc_owned_azureus_service is defined. Preserve newer appends.
if(BIGLYBTC_DESKTOP)
  target_link_libraries(biglybtc_owned_azureus_service PUBLIC BiglyBTC::Core)
endif()

# The already approved optional provider is a distinct explicit application mode.
# Stock/default builds retain a refusal stub and their unchanged Public owner.
if(TARGET biglybtc_desktop_host)
  target_sources(biglybtc_desktop_host PRIVATE owned_i2p_service.hpp owned_i2p_service.cpp owned_mixed_i2p_service.hpp owned_mixed_i2p_service.cpp i2p_saved_settings.hpp i2p_saved_settings.cpp)
  if(TARGET biglybtc_i2p_provider_owner)
    if(NOT TARGET biglybtc_i2p_profile_bootstrap)
      message(FATAL_ERROR "Adopt the reviewed original I2P profile bootstrap before enabling its Host")
    endif()
    target_sources(biglybtc_desktop_host PRIVATE i2p_discovery_options.hpp i2p_discovery_options.cpp)
    target_compile_definitions(biglybtc_desktop_host PUBLIC BIGLYBTC_HOST_I2P_OWNER=1)
    target_link_libraries(biglybtc_desktop_host PRIVATE biglybtc_i2p_provider_owner)
    target_link_libraries(biglybtc_desktop_host PRIVATE biglybtc_i2p_profile_bootstrap)
  else()
    target_compile_definitions(biglybtc_desktop_host PUBLIC BIGLYBTC_HOST_I2P_OWNER=0)
  endif()
endif()

# Passive owning snapshots only. No Host activation, timer or provider effects.
if(TARGET biglybtc_desktop_host)
  target_sources(biglybtc_desktop_host PRIVATE tag_runtime_facts.hpp tag_runtime_facts.cpp)
endif()

# Real existing Host worker + one retained tag store; no extra timer or pool.
if(TARGET biglybtc_desktop_host)
  target_sources(biglybtc_desktop_host PRIVATE tag_constraint_worker.hpp tag_constraint_worker.cpp tag_constraint_host.inc)
endif()
# Category commands share the existing serialized Host worker and profile store.
if(TARGET biglybtc_desktop_host)
  target_sources(biglybtc_desktop_host PRIVATE category_commands.hpp category_host.inc category_bridge.inc)
endif()

if(TARGET biglybtc_desktop_host)
  target_sources(biglybtc_desktop_host PRIVATE new_download_events.hpp)
endif()

# Owning manual-tag positive witnesses, included by existing runtime-fact source.
if(TARGET biglybtc_desktop_host)
  target_sources(biglybtc_desktop_host PRIVATE tag_membership_facts.inc)
endif()

if(TARGET biglybtc_desktop_host)
  target_sources(biglybtc_desktop_host PRIVATE download_history_commands.hpp
    download_history_view_host.inc download_history_bridge.inc download_history_completion.inc)
endif()

if(TARGET biglybtc_desktop_host)
  if(NOT TARGET biglybtc_rss_http_fetch)
    message(FATAL_ERROR "RSS Sources consumer requires the reviewed concrete RSS HTTP owner")
  endif()
  target_sources(biglybtc_desktop_host PRIVATE rss_sources_catalog.hpp rss_sources_host.inc rss_sources_bridge.inc)
  target_link_libraries(biglybtc_desktop_host PRIVATE biglybtc_rss_http_fetch)
endif()

if(TARGET biglybtc_desktop_host)
  if(NOT TARGET biglybtc_saved_subscription_service)
    message(FATAL_ERROR "Saved subscription Host requires the concrete source-owned service")
  endif()
  target_sources(biglybtc_desktop_host PRIVATE subscriptions_host.inc subscriptions_bridge.inc)
  target_link_libraries(biglybtc_desktop_host PRIVATE biglybtc_saved_subscription_service biglybtc_subscription_platform_fetch)
endif()


if(TARGET biglybtc_desktop_host)
  target_sources(biglybtc_desktop_host PRIVATE subscription_acquisition.cpp subscription_acquisition.hpp
    subscription_acquisition_values.inc subscription_acquisition_io.inc subscription_seeds_host.inc)
  target_link_libraries(biglybtc_desktop_host PRIVATE biglybtc_saved_subscription_source)
endif()
# The existing separate fixture Host copies the production Host source list
# AFTER this append; it compiles this TU with its existing fixture-only macro.


if(TARGET biglybtc_desktop_host)
  target_sources(biglybtc_desktop_host PRIVATE metasearch_host.inc metasearch_bridge.inc
    metasearch_magnet_bridge.inc)
  target_link_libraries(biglybtc_desktop_host PUBLIC biglybtc_saved_metasearch_service
    biglybtc_metasearch_magnet_admission)
endif()

if(TARGET biglybtc_desktop_host)
  if(NOT TARGET biglybtc_saved_sharing OR NOT TARGET biglybtc_embedded_tracker)
    message(FATAL_ERROR "Owned publication Host requires concrete sharing and tracker services")
  endif()
  target_sources(biglybtc_desktop_host PRIVATE publication_host.inc publication_bridge.inc)
  target_link_libraries(biglybtc_desktop_host PUBLIC biglybtc_saved_sharing biglybtc_embedded_tracker)
endif()


if(TARGET biglybtc_desktop_host)
  target_sources(biglybtc_desktop_host PRIVATE recheck_host.inc recheck_bridge.inc)
endif()

if(TARGET biglybtc_msgsync_message_core)
  add_library(biglybtc_chat_profile STATIC chat_profile.cpp)
  target_include_directories(biglybtc_chat_profile PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}")
  target_link_libraries(biglybtc_chat_profile PUBLIC biglybtc_profile biglybtc_msgsync_message_core PRIVATE OpenSSL::Crypto)
  target_compile_options(biglybtc_chat_profile PRIVATE ${BIGLYBTC_WARNINGS})
endif()

if(TARGET biglybtc_chat_profile)
  target_sources(biglybtc_chat_profile PRIVATE chat_profile_io.cpp)
  target_link_libraries(biglybtc_chat_profile PRIVATE Qt6::Core Threads::Threads)
endif()

if(TARGET biglybtc_azureus_identity AND TARGET biglybtc_azureus_owned_udp)
 add_library(biglybtc_azureus_identity_profile STATIC azureus_identity_profile.cpp)
 target_include_directories(biglybtc_azureus_identity_profile PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}")
 target_link_libraries(biglybtc_azureus_identity_profile PUBLIC biglybtc_profile biglybtc_azureus_owned_udp biglybtc_azureus_identity)
 target_compile_features(biglybtc_azureus_identity_profile PUBLIC cxx_std_23)
 target_compile_options(biglybtc_azureus_identity_profile PRIVATE ${BIGLYBTC_WARNINGS} "$<$<CXX_COMPILER_ID:GNU>:-fmax-errors=3>")
endif()

if(TARGET biglybtc_shared_udp AND TARGET biglybtc_chat_profile)
  add_library(biglybtc_general_chats STATIC general_chat_service.cpp)
  target_include_directories(biglybtc_general_chats PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}" "${CMAKE_CURRENT_SOURCE_DIR}/../engine" PRIVATE "${BIGLYBTC_SHARED_UDP_SDK_SOURCE}/include")
  target_link_libraries(biglybtc_general_chats PUBLIC biglybtc_azureus_nat_wire biglybtc_chat_profile biglybtc_msgsync_session biglybtc_shared_udp biglybtc_azureus_torrent biglybtc_local_rating_profile biglybtc_rating_publication_policy biglybtc_azureus_ddb_values PRIVATE Qt6::Network Threads::Threads Boost::headers biglybtc_azureus_identity_profile LibtorrentRasterbar::torrent-rasterbar)
  target_compile_options(biglybtc_general_chats PRIVATE ${BIGLYBTC_WARNINGS})
  if(TARGET biglybtc_saved_subscription_source)
    target_sources(biglybtc_general_chats PRIVATE subscription_seed_ddb.inc)
    target_link_libraries(biglybtc_general_chats PRIVATE biglybtc_saved_subscription_source)
    target_compile_definitions(biglybtc_general_chats PRIVATE BIGLYBTC_PUBLIC_SUBSCRIPTION_DDB=1)
  endif()
  if(MSVC)
    target_compile_options(biglybtc_general_chats PRIVATE /bigobj)
  endif()
endif()

if(TARGET biglybtc_general_chats)
 target_link_libraries(biglybtc_local_engine PRIVATE biglybtc_shared_udp)
 target_compile_definitions(biglybtc_local_engine PRIVATE BIGLYBTC_ENGINE_SHARED_CHAT=1)
 if(TARGET biglybtc_desktop_host)
  target_sources(biglybtc_live_speed_control PRIVATE automatic_speed_control.cpp)
  target_link_libraries(biglybtc_live_speed_control PRIVATE biglybtc_general_chats)
  target_sources(biglybtc_desktop_host PRIVATE general_chat_controller.cpp general_chat_controller.hpp swarm_discovery_controller.cpp swarm_discovery_controller.hpp)
  target_link_libraries(biglybtc_desktop_host PRIVATE biglybtc_general_chats)
  target_compile_definitions(biglybtc_desktop_host PRIVATE BIGLYBTC_HOST_GENERAL_CHATS=1)
 endif()
endif()

option(BIGLYBTC_BUILD_CHAT_NETWORK_CHECK "Explicit disposable-profile Public NODE/receive-only-room diagnostics (never a CTest)" OFF)
if(BIGLYBTC_BUILD_CHAT_NETWORK_CHECK AND TARGET biglybtc_general_chats)
 add_executable(biglybtc-chat-network-check chat_network_check.cpp)
 target_link_libraries(biglybtc-chat-network-check PRIVATE biglybtc_general_chats biglybtc_local_engine Qt6::Network LibtorrentRasterbar::torrent-rasterbar)
 target_compile_options(biglybtc-chat-network-check PRIVATE ${BIGLYBTC_WARNINGS})
endif()

if(TARGET biglybtc_related_content AND TARGET biglybtc_local_engine)
 add_library(biglybtc_swarm_profile STATIC swarm_discovery_profile.cpp)
 target_include_directories(biglybtc_swarm_profile PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}")
 target_link_libraries(biglybtc_swarm_profile PUBLIC biglybtc_related_content biglybtc_profile PRIVATE LibtorrentRasterbar::torrent-rasterbar Qt6::Core OpenSSL::Crypto)
 target_compile_options(biglybtc_swarm_profile PRIVATE ${BIGLYBTC_WARNINGS})
endif()

if(TARGET biglybtc_general_chats AND TARGET biglybtc_swarm_profile)
 target_link_libraries(biglybtc_general_chats PUBLIC biglybtc_swarm_profile)
endif()

if(TARGET biglybtc_desktop_host)
 target_sources(biglybtc_desktop_host PRIVATE network_identity_controller.cpp network_identity_controller.hpp)
 target_link_libraries(biglybtc_desktop_host PUBLIC biglybtc_network_identity)
endif()

if(TARGET biglybtc_desktop_host)
 target_sources(biglybtc_desktop_host PRIVATE all_peers_bridge.inc)
endif()

if(TARGET biglybtc_desktop_host AND TARGET biglybtc_msgsync_message_core)
 add_library(biglybtc_chat_presentation STATIC chat_message_projection.cpp)
 target_include_directories(biglybtc_chat_presentation PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}")
 target_link_libraries(biglybtc_chat_presentation PUBLIC biglybtc_ui biglybtc_msgsync_message_core)
 target_compile_options(biglybtc_chat_presentation PRIVATE ${BIGLYBTC_WARNINGS})
 target_link_libraries(biglybtc_desktop_host PRIVATE biglybtc_chat_presentation)
endif()

if(TARGET biglybtc_profile AND TARGET Qt6::Core)
 add_library(biglybtc_activity_profile STATIC activity_profile.hpp activity_profile.cpp)
 target_include_directories(biglybtc_activity_profile PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}")
 target_link_libraries(biglybtc_activity_profile PUBLIC biglybtc_profile PRIVATE Qt6::Core)
 target_compile_options(biglybtc_activity_profile PRIVATE ${BIGLYBTC_WARNINGS})
endif()

if(TARGET biglybtc_desktop_host)
  target_link_libraries(biglybtc_desktop_host PRIVATE biglybtc_activity_profile)
  if(TARGET biglybtc_chat_profile)
    target_link_libraries(biglybtc_desktop_host PRIVATE biglybtc_chat_profile)
    target_compile_definitions(biglybtc_desktop_host PRIVATE BIGLYBTC_HOST_CHAT_PROFILE=1)
  endif()
endif()

if(TARGET biglybtc_chat_profile AND TARGET biglybtc_activity_profile)
 target_link_libraries(biglybtc_chat_profile PUBLIC biglybtc_activity_profile)
endif()

if(BIGLYBTC_DESKTOP)
 add_library(biglybtc_tag_strip_profile STATIC tag_strip_profile.hpp tag_strip_profile.cpp)
 target_link_libraries(biglybtc_tag_strip_profile PUBLIC biglybtc_profile biglybtc_tag_strip_data)
 target_include_directories(biglybtc_tag_strip_profile PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}")
 target_compile_options(biglybtc_tag_strip_profile PRIVATE ${BIGLYBTC_WARNINGS})
 target_link_libraries(biglybtc_desktop_host PRIVATE biglybtc_tag_strip_profile)
endif()

if(TARGET biglybtc_tag_strip_profile)
 target_sources(biglybtc_tag_strip_profile PRIVATE tag_chip_assignment_profile.hpp tag_chip_assignment_profile.cpp)
endif()

if(TARGET biglybtc_desktop_host)
 target_sources(biglybtc_desktop_host PRIVATE tracker_tag_owner.inc)
endif()

if(TARGET biglybtc_desktop_host)
 target_sources(biglybtc_desktop_host PRIVATE tracker_tag_births.hpp tracker_tag_birth_owner.inc)
endif()

if(TARGET biglybtc_desktop_host)
 target_sources(biglybtc_desktop_host PRIVATE untagged_tag_owner.inc)
endif()

if(TARGET biglybtc_desktop_host)
 target_sources(biglybtc_desktop_host PRIVATE newonly_tag_dependencies.inc)
endif()

if(TARGET biglybtc_desktop_host)
 target_sources(biglybtc_desktop_host PRIVATE peer_set_tag_turn.cpp)
endif()

if(TARGET biglybtc_desktop_host)
 target_sources(biglybtc_desktop_host PRIVATE internal_tag_namespace.cpp
  all_trackers_profile.hpp all_trackers_profile.cpp all_trackers_host.inc)
endif()

if(TARGET biglybtc_desktop_host)
 target_sources(biglybtc_desktop_host PRIVATE tag_assignment_host.inc)
 target_link_libraries(biglybtc_desktop_host PRIVATE biglybtc_tag_assignment_owner)
endif()

# Preserve the selected GCC16 cache policy for inactive optional payload
# diagnostics. Keep the warning visible;all other diagnostics remain fatal.
if(CMAKE_CXX_COMPILER_ID STREQUAL "GNU" AND CMAKE_CXX_COMPILER_VERSION VERSION_GREATER_EQUAL 16 AND CMAKE_CXX_COMPILER_VERSION VERSION_LESS 17)
  set_property(SOURCE session_bridge.cpp APPEND PROPERTY COMPILE_OPTIONS -Wno-error=maybe-uninitialized)
endif()

# The selected GCC16 cache also keeps this existing allocator diagnostic visible.
if(CMAKE_CXX_COMPILER_ID STREQUAL "GNU" AND CMAKE_CXX_COMPILER_VERSION VERSION_GREATER_EQUAL 16 AND CMAKE_CXX_COMPILER_VERSION VERSION_LESS 17)
  set_property(SOURCE subscription_acquisition.cpp APPEND PROPERTY COMPILE_OPTIONS -Wno-error=free-nonheap-object)
endif()
