find_package(Qt6 ${BIGLYBTC_QT_REQUIREMENT} REQUIRED COMPONENTS Widgets GLOBAL)
set(BIGLYBTC_QT_RUNTIME_VERSION "${Qt6Core_VERSION}" PARENT_SCOPE)
get_target_property(biglybtc_qt_core_location Qt6::Core IMPORTED_LOCATION_RELEASE)
get_filename_component(biglybtc_qt_library_dir "${biglybtc_qt_core_location}" DIRECTORY)
get_filename_component(BIGLYBTC_QT_RUNTIME_ROOT "${biglybtc_qt_library_dir}/.." ABSOLUTE)
set(BIGLYBTC_QT_RUNTIME_ROOT "${BIGLYBTC_QT_RUNTIME_ROOT}" PARENT_SCOPE)
add_library(biglybtc_ui STATIC library_model.hpp library_model.cpp library_window.hpp library_window.cpp file_model.hpp file_model.cpp classic_filter.hpp classic_filter.cpp classic_columns.hpp classic_columns.cpp saved_service_pages.hpp saved_service_pages.cpp column_layout_presentation.hpp statistics_presentation.hpp engine_statistics_presentation.hpp statistics_page.hpp statistics_page.cpp engine_activity_presentation.hpp engine_activity_history.hpp engine_activity_history.cpp engine_activity_view.hpp engine_activity_view.cpp history_presentation.hpp history_view.hpp history_view.cpp history_week_presentation.hpp history_week_view.hpp history_week_view.cpp history_month_presentation.hpp history_month_view.hpp history_month_view.cpp saved_history_plot.hpp saved_history_plot.cpp history_range_presentation.hpp history_range_view.hpp history_range_view.cpp history_range_plot.hpp history_range_plot.cpp)
set_target_properties(biglybtc_ui PROPERTIES AUTOMOC ON)
target_include_directories(biglybtc_ui PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}")
target_link_libraries(biglybtc_ui PUBLIC Qt6::Widgets BiglyBTC::Core biglybtc_related_content)
if(WIN32)
  target_link_libraries(biglybtc_ui PRIVATE winmm)
endif()
target_sources(biglybtc_ui PRIVATE swarm_discoveries_page.hpp swarm_discoveries_page.cpp swarm_rating_presentation.hpp swarm_rating_presentation.cpp)
target_sources(biglybtc_ui PRIVATE all_trackers_view.hpp all_trackers_view.cpp)
target_sources(biglybtc_ui PRIVATE console_page.hpp console_page.cpp)
target_compile_options(biglybtc_ui PRIVATE ${BIGLYBTC_WARNINGS})

target_sources(biglybtc_ui PRIVATE overall_presentation.hpp overall_view.hpp overall_view.cpp
  native_session_view.hpp native_session_view.cpp
  native_activity_presentation.hpp native_activity_history.hpp native_activity_history.cpp
  native_activity_view.hpp native_activity_view.cpp)

target_sources(biglybtc_ui PRIVATE runtime_metrics_presentation.hpp runtime_metrics_view.hpp runtime_metrics_view.cpp)

target_sources(biglybtc_ui PRIVATE effective_rate_limit_text.hpp)

target_sources(biglybtc_ui PRIVATE manual_tag_presentation.hpp manual_tag_view.hpp manual_tag_view.cpp)

target_sources(biglybtc_ui PRIVATE native_activity_rates.hpp)

target_sources(biglybtc_ui PRIVATE country_statistics_presentation.hpp country_statistics_view.hpp country_statistics_view.cpp)

target_sources(biglybtc_ui PRIVATE tracker_statistics_presentation.hpp tracker_statistics_view.hpp tracker_statistics_view.cpp)

target_sources(biglybtc_ui PRIVATE azureus_statistics_presentation.hpp azureus_statistics_view.hpp azureus_statistics_view.cpp)
target_link_libraries(biglybtc_ui PUBLIC biglybtc_azureus_owned_udp)

target_sources(biglybtc_ui PRIVATE cache_statistics_view.hpp cache_statistics_view.cpp)

target_sources(biglybtc_ui PRIVATE saved_speed_manager_presentation.hpp saved_speed_manager_view.hpp saved_speed_manager_view.cpp)

target_sources(biglybtc_ui PRIVATE saved_speed_map_widget.hpp saved_speed_map_widget.cpp)

target_sources(biglybtc_ui PRIVATE live_speed_manager_view.hpp live_speed_manager_view.cpp
  live_speed_map_widget.hpp live_speed_map_widget.cpp)

target_sources(biglybtc_ui PRIVATE owned_lookup_tree_widget.hpp owned_lookup_tree_widget.cpp)
target_link_libraries(biglybtc_ui PUBLIC biglybtc_azureus_control)

target_sources(biglybtc_ui PRIVATE connections_history_view.cpp connections_history_view.hpp protocol_share.hpp tracker_activity_history.hpp)

target_sources(biglybtc_ui PRIVATE options_presentation.hpp options_dialog.hpp options_dialog.cpp)

target_sources(biglybtc_ui PRIVATE file_operation_presentation.hpp file_operation_dialog.hpp file_operation_dialog.cpp
  torrent_creation_dialog.hpp torrent_creation_dialog.cpp)

target_sources(biglybtc_ui PRIVATE torrent_intake_presentation.hpp
  torrent_intake_dialog.hpp torrent_intake_dialog.cpp)

# Append first block in ui/CMakeLists.txt (AUTOMOC already enabled).
if(BIGLYBTC_DESKTOP)
  target_sources(biglybtc_ui PRIVATE
    file_operation_sequence.hpp
    file_operation_sequence.cpp)
endif()

target_sources(biglybtc_ui PRIVATE
  "${PROJECT_SOURCE_DIR}/ui/local_rating_dialog.cpp"
  "${PROJECT_SOURCE_DIR}/ui/local_rating_dialog.hpp")

target_sources(biglybtc_ui PRIVATE i2p_presentation.hpp i2p_statistics_view.hpp i2p_statistics_view.cpp)

# Saved manual tag manager/menu; intentions only, Host owns worker/CAS.
target_sources(biglybtc_ui PRIVATE manual_tag_editor.hpp manual_tag_editor.cpp manual_tag_window.inc)
# Intent-only category manager and selected-download menu.
target_sources(biglybtc_ui PRIVATE category_editor.hpp category_editor.cpp category_window.inc)

target_sources(biglybtc_ui PRIVATE download_history_page.hpp download_history_page.cpp download_history_window.inc
  "${PROJECT_SOURCE_DIR}/app/download_history_commands.hpp")
target_sources(biglybtc_ui PRIVATE download_archive_dialog.cpp download_archive_dialog.hpp download_archive_presentation.hpp)

if(TARGET biglybtc_ui)
  target_sources(biglybtc_ui PRIVATE rss_sources_presentation.hpp rss_sources_page.hpp rss_sources_page.cpp rss_sources_window.inc)
endif()

if(TARGET biglybtc_ui)
  target_sources(biglybtc_ui PRIVATE subscriptions_presentation.hpp subscriptions_page.hpp subscriptions_page.cpp subscriptions_window.inc)
endif()


target_sources(biglybtc_ui PRIVATE metasearch_presentation.hpp metasearch_page.hpp metasearch_page.cpp metasearch_window.inc)


target_sources(biglybtc_ui PRIVATE metasearch_magnet_dialog.hpp metasearch_magnet_dialog.cpp metasearch_magnet_window.inc)

if(TARGET biglybtc_ui)
  target_sources(biglybtc_ui PRIVATE publication_presentation.hpp
    publication_controls.hpp publication_controls.cpp
    publication_review_dialog.hpp publication_review_dialog.cpp publication_window.inc)
endif()


if(TARGET biglybtc_ui)
  target_sources(biglybtc_ui PRIVATE recheck_presentation.hpp recheck_dialog.hpp recheck_dialog.cpp recheck_window.inc)
endif()

target_sources(biglybtc_ui PRIVATE chat_page.hpp chat_page.cpp)

target_sources(biglybtc_ui PRIVATE network_identity_view.cpp network_identity_view.hpp)
target_link_libraries(biglybtc_ui PUBLIC biglybtc_network_identity)

target_sources(biglybtc_ui PRIVATE all_peers_presentation.hpp all_peers_page.hpp all_peers_page.cpp)

target_sources(biglybtc_ui PRIVATE all_peers_window.cpp)

target_sources(biglybtc_ui PRIVATE tracker_status_text.cpp tracker_status_text.hpp)

target_sources(biglybtc_ui PRIVATE torrent_detail_presentation.hpp torrent_detail_pages.hpp torrent_detail_pages.cpp)

target_sources(biglybtc_ui PRIVATE classic_status_bar.hpp classic_status_bar.cpp classic_status_settings.hpp)

target_sources(biglybtc_ui PRIVATE file_merge_view.cpp file_merge_view.hpp file_merge_presentation.hpp)

add_library(biglybtc_rating_stars STATIC rating_stars.hpp rating_stars.cpp)
target_include_directories(biglybtc_rating_stars PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}")
target_link_libraries(biglybtc_rating_stars PUBLIC Qt6::Gui)
target_compile_options(biglybtc_rating_stars PRIVATE ${BIGLYBTC_WARNINGS})
qt_add_resources(biglybtc_rating_stars "rating_icons" PREFIX "/biglybtc/rating" BASE "${CMAKE_CURRENT_SOURCE_DIR}/assets/rating" FILES assets/rating/rated.png assets/rating/unrated.png)
target_sources(biglybtc_ui PRIVATE rating_delegate.hpp rating_delegate.cpp)
target_link_libraries(biglybtc_ui PUBLIC biglybtc_rating_stars)

target_sources(biglybtc_ui PRIVATE chat_transcript.hpp chat_transcript.cpp)

target_sources(biglybtc_ui PRIVATE chat_notifications.hpp chat_notifications.cpp activity_centre.hpp activity_centre.cpp)
qt_add_resources(biglybtc_ui "chat_notifications" PREFIX "/biglybtc/chat" BASE "${CMAKE_CURRENT_SOURCE_DIR}/assets/chat" FILES
 assets/chat/notification.wav
 assets/chat/dchat_gray.png assets/chat/dchat_gray-dark.png
 assets/chat/dchat_gray_text.png assets/chat/dchat_gray_text-dark.png
 assets/chat/dchat_green.png assets/chat/dchat_green-dark.png
 assets/chat/dchat_red.png assets/chat/dchat_red-dark.png)

target_sources(biglybtc_ui PRIVATE chat_windows.hpp chat_windows.cpp)

add_library(biglybtc_tag_strip_data STATIC tag_strip_settings.hpp tag_strip_data.hpp tag_strip_data.cpp)
target_include_directories(biglybtc_tag_strip_data PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}")
target_link_libraries(biglybtc_tag_strip_data PUBLIC BiglyBTC::Core Qt6::Core)
target_compile_options(biglybtc_tag_strip_data PRIVATE ${BIGLYBTC_WARNINGS})

target_sources(biglybtc_ui PRIVATE tag_strip.hpp tag_strip.cpp)
target_link_libraries(biglybtc_ui PUBLIC biglybtc_tag_strip_data)
