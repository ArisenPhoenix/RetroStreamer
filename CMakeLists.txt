cmake_minimum_required(VERSION 3.20)

project(ArchStreamer LANGUAGES C CXX)

# Without a build type the compiler does not optimize at all.
# CMakePresets.json has a runtime and a debug build.
if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
    set(CMAKE_BUILD_TYPE Release CACHE STRING "Build type" FORCE)
endif()

include(FetchContent)
include(GNUInstallDirs)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

set(CMAKE_EXPORT_COMPILE_COMMANDS ON CACHE BOOL
  "Export compile_commands.json in this build directory."
  FORCE
)

set(FETCHCONTENT_BASE_DIR "${CMAKE_CURRENT_SOURCE_DIR}/_dependencies")

# Call before FetchContent_MakeAvailable(NAME).
# CMake chmods the files it generates in <name>-subbuild and <name>-build, which
# only their owner may do. In a checkout shared by several accounts the configure
# fails with "Operation not permitted" for everyone but the last one to fetch.
# Both directories are generated, so drop them when another account made them.
function(archstreamer_drop_foreign_fetch NAME)
    if(WIN32)
        return()
    endif()
    string(TOLOWER "${NAME}" _name)
    foreach(_dir IN ITEMS
            "${FETCHCONTENT_BASE_DIR}/${_name}-subbuild"
            "${FETCHCONTENT_BASE_DIR}/${_name}-build")
        if(NOT IS_DIRECTORY "${_dir}")
            continue()
        endif()
        execute_process(
            COMMAND sh -c "find \"$1\" ! -user \"$(id -u)\" -print | head -n 1" sh "${_dir}"
            OUTPUT_VARIABLE _foreign
            OUTPUT_STRIP_TRAILING_WHITESPACE
        )
        if(_foreign STREQUAL "")
            continue()
        endif()
        message(STATUS "Regenerating ${_dir} (made by another account)")
        execute_process(COMMAND "${CMAKE_COMMAND}" -E rm -rf "${_dir}" ERROR_QUIET)
        if(EXISTS "${_dir}")
            message(FATAL_ERROR
                "${_dir} was made by another account and cannot be removed.\n"
                "Run the update as the account that owns it, or have that account delete it.")
        endif()
    endforeach()
endfunction()

if(WIN32)
    option(ARCHSTREAMER_BUILD_HOST "Build host runtime (Windows: Yuzu + DXGI/WASAPI/ViGEm)" OFF)
else()
    if (ARCHSTREAMER_BUILD_HOST)
        option(ARCHSTREAMER_BUILD_HOST "Build host runtime (Linux)" ON)
    else()
        option(ARCHSTREAMER_BUILD_HOST "Build host runtime (Linux)" OFF)
    endif()
endif()
if(MSVC)
    # Source/u8 literals are UTF-8; without this MSVC uses the system code page.
    add_compile_options(/utf-8)
endif()
option(ARCHSTREAMER_REQUIRE_GUI "Fail configure if Qt6 Widgets is missing" OFF)
option(ARCHSTREAMER_BUILD_CONTROLLER_PROBE "Build controller probe tool" ON)
option(ARCHSTREAMER_BUILD_TESTS "Build focused regression tests" OFF)
# Experimental DoubleCherryGB dual-machine cable (no GB/GBC saves to test with yet).
option(ARCHSTREAMER_DEBUG_GB_LINK "Enable experimental GB/GBC dual-GB link backend" OFF)

function(archstreamer_require_pkgconfig_module RESULT_PREFIX MODULE_NAME)
    pkg_check_modules(${RESULT_PREFIX} IMPORTED_TARGET ${MODULE_NAME})
    if(NOT ${RESULT_PREFIX}_FOUND)
        set(_hint "")
        foreach(_part IN LISTS ARGN)
            string(APPEND _hint "${_part}")
        endforeach()
        message(FATAL_ERROR
            "Missing dependency: pkg-config module '${MODULE_NAME}'.\n"
            "${_hint}\n"
            "After installing, clear the build dir and re-run cmake.")
    endif()
    message(STATUS "Found ${MODULE_NAME}: ${${RESULT_PREFIX}_VERSION}")
endfunction()

find_package(PkgConfig)
if(NOT PkgConfig_FOUND AND NOT WIN32)
    message(FATAL_ERROR
        "Missing dependency: PkgConfig (pkg-config).\n"
        "  Fedora/Bazzite (distrobox): sudo dnf install pkgconf-pkg-config\n"
        "  Debian/Ubuntu:              sudo apt install pkg-config\n"
        "  Arch:                       sudo pacman -S pkgconf")
endif()

# Prefer a preinstalled package (Flatpak module / distro). FetchContent needs
# network and fails in sandboxed builds that cannot git-clone at configure time.
find_package(nlohmann_json 3.11.0 QUIET)
if(nlohmann_json_FOUND)
    message(STATUS "Found nlohmann_json: ${nlohmann_json_VERSION}")
else()
    message(STATUS "nlohmann_json not found; fetching v3.12.0 via FetchContent")
    FetchContent_Declare(
      nlohmann_json
      GIT_REPOSITORY https://github.com/nlohmann/json.git
      GIT_TAG v3.12.0
      GIT_SHALLOW TRUE
    )
    archstreamer_drop_foreign_fetch(nlohmann_json)
    FetchContent_MakeAvailable(nlohmann_json)
endif()

find_package(Qt6 COMPONENTS Widgets Network QUIET)
if(Qt6Widgets_FOUND)
    message(STATUS "Found Qt6 Widgets: ${Qt6Widgets_VERSION}")
else()
    set(_qt_hint
        "Qt6 Widgets not found; archstreamer_gui will be skipped.\n"
        "  Fedora/Bazzite (distrobox): sudo dnf install qt6-qtbase-devel\n"
        "  Debian/Ubuntu:              sudo apt install qt6-base-dev\n"
        "  Arch:                       sudo pacman -S qt6-base\n"
        "  Or build the Flatpak under deploy/flatpak/.")
    if(ARCHSTREAMER_REQUIRE_GUI)
        message(FATAL_ERROR ${_qt_hint})
    else()
        message(WARNING ${_qt_hint})
    endif()
endif()

# Optional: in-process GstVideoOverlay into Qt (required for GStreamer 1.24+ embed;
# gst-launch xid= was removed from ximagesink).
set(ARCHSTREAMER_HAS_GST_LIBS OFF)
if(PkgConfig_FOUND AND NOT WIN32)
    pkg_check_modules(ARCHSTREAMER_GST IMPORTED_TARGET
        gstreamer-1.0
        gstreamer-app-1.0
        gstreamer-video-1.0)
    if(ARCHSTREAMER_GST_FOUND)
        set(ARCHSTREAMER_HAS_GST_LIBS ON)
        message(STATUS "Found GStreamer libs: ${ARCHSTREAMER_GST_gstreamer-1.0_VERSION} (in-process video enabled)")
    else()
        message(STATUS "GStreamer devel not found; Qt video embed unavailable (standalone gst-launch only)")
    endif()
endif()

set(ARCHSTREAMER_CORE_SOURCES
    src/common/addresses.cpp
    src/common/art_transfer.cpp
    src/common/catalog_presenter.cpp
    src/common/cli_common.cpp
    src/common/client_debug_log.cpp
    src/common/client_logs.cpp
    src/common/controller_button_map.cpp
    src/common/controller_normalization.cpp
    src/common/controls_db_pack.cpp
    src/common/discovery.cpp
    src/common/dlc_paths.cpp
    src/common/game_assets.cpp
    src/common/game_identity.cpp
    src/common/m3m_playlist.cpp
    src/common/pairing.cpp
    src/common/uri_query.cpp
    src/common/steam_art_import.cpp
    src/common/participant_role.cpp
    src/common/protocol.cpp
    src/common/serialization.cpp
    src/common/sha256.cpp
    src/common/time.cpp
)

if(WIN32)
    list(APPEND ARCHSTREAMER_CORE_SOURCES
        src/common/platform/windows_discovery_net.cpp
        src/common/platform/windows_paths.cpp
        src/common/platform/windows_process.cpp
        src/common/platform/windows_process_utils.cpp
        src/common/platform/windows_socket.cpp
    )
else()
    list(APPEND ARCHSTREAMER_CORE_SOURCES
        src/common/platform/posix_discovery_net.cpp
        src/common/platform/posix_paths.cpp
        src/common/platform/posix_process.cpp
        src/common/platform/posix_process_utils.cpp
        src/common/platform/posix_socket.cpp
    )
endif()

add_library(archstreamer_core ${ARCHSTREAMER_CORE_SOURCES})
target_include_directories(archstreamer_core PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/include)
if(ARCHSTREAMER_DEBUG_GB_LINK)
    target_compile_definitions(archstreamer_core PUBLIC ARCHSTREAMER_DEBUG_GB_LINK=1)
endif()
target_link_libraries(archstreamer_core PUBLIC nlohmann_json::nlohmann_json)
if(WIN32)
    target_link_libraries(archstreamer_core PUBLIC ws2_32 iphlpapi)
endif()

# Control-plane user/event store (file JSONL default, optional SQLite sidecar).
set(ARCHSTREAMER_RUNTIME_CADENCE "file" CACHE STRING "Runtime cadence backend (file|db)")
set_property(CACHE ARCHSTREAMER_RUNTIME_CADENCE PROPERTY STRINGS file db)
add_subdirectory(runtime_cadence)

set(ARCHSTREAMER_CONTROLLER_BACKEND "sdl2" CACHE STRING "Controller backend implementation")
set_property(CACHE ARCHSTREAMER_CONTROLLER_BACKEND PROPERTY STRINGS sdl2)

if(ARCHSTREAMER_CONTROLLER_BACKEND STREQUAL "sdl2")
    set(ARCHSTREAMER_SDL2_TARGET "")
    if(WIN32)
        find_package(SDL2 QUIET)
        if(SDL2_FOUND)
            if(TARGET SDL2::SDL2)
                set(ARCHSTREAMER_SDL2_TARGET SDL2::SDL2)
            elseif(TARGET SDL2::SDL2-static)
                set(ARCHSTREAMER_SDL2_TARGET SDL2::SDL2-static)
            endif()
            if(DEFINED SDL2_VERSION)
                message(STATUS "Found SDL2 via CMake: ${SDL2_VERSION}")
            else()
                message(STATUS "Found SDL2 via CMake")
            endif()
        endif()
    endif()

    if(NOT ARCHSTREAMER_SDL2_TARGET)
        if(NOT PkgConfig_FOUND)
            message(FATAL_ERROR
                "SDL2 not found.\n"
                "  Windows: install SDL2 and set SDL2_DIR, or provide pkg-config.\n"
                "  Linux:   sudo install SDL2 devel packages (see hints below).")
        endif()
        archstreamer_require_pkgconfig_module(
            SDL2
            sdl2
            "  Fedora/Bazzite (distrobox): sudo dnf install SDL2-devel\n"
            "  Debian/Ubuntu:              sudo apt install libsdl2-dev\n"
            "  Arch:                       sudo pacman -S sdl2\n"
            "  Verify:                     pkg-config --exists sdl2 && pkg-config --modversion sdl2")
        set(ARCHSTREAMER_SDL2_TARGET PkgConfig::SDL2)
    endif()

    add_library(archstreamer_controller
        src/client/sdl2_controller_backend.cpp
    )
    target_compile_definitions(archstreamer_controller
        PUBLIC
            ARCHSTREAMER_CONTROLLER_BACKEND_SDL2
    )
    target_link_libraries(archstreamer_controller
        PUBLIC
            archstreamer_core
            ${ARCHSTREAMER_SDL2_TARGET}
    )
else()
    message(FATAL_ERROR "Unsupported ARCHSTREAMER_CONTROLLER_BACKEND: ${ARCHSTREAMER_CONTROLLER_BACKEND}")
endif()

if(ARCHSTREAMER_BUILD_TESTS)
    enable_testing()
    add_executable(controller_hotplug_test tests/controller_hotplug_test.cpp)
    target_link_libraries(controller_hotplug_test PRIVATE archstreamer_controller)
    add_test(NAME controller_hotplug COMMAND controller_hotplug_test)
    set_tests_properties(controller_hotplug PROPERTIES TIMEOUT 15)
    add_executable(steam_art_import_test tests/steam_art_import_test.cpp)
    target_link_libraries(steam_art_import_test PRIVATE archstreamer_core)
    add_test(NAME steam_art_import COMMAND steam_art_import_test)
    set_tests_properties(steam_art_import PROPERTIES TIMEOUT 15)
    add_executable(controller_button_map_test tests/controller_button_map_test.cpp)
    target_link_libraries(controller_button_map_test PRIVATE archstreamer_core)
    add_test(NAME controller_button_map COMMAND controller_button_map_test)
    set_tests_properties(controller_button_map PROPERTIES TIMEOUT 15)
    find_package(Python3 COMPONENTS Interpreter)
    if(Python3_Interpreter_FOUND)
        add_test(NAME library_layers
            COMMAND ${Python3_EXECUTABLE} -B ${CMAKE_CURRENT_SOURCE_DIR}/scripts/check_layers.py)
        if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
            add_test(NAME linux_launcher
                COMMAND ${Python3_EXECUTABLE} -B ${CMAKE_CURRENT_SOURCE_DIR}/tests/linux_launcher_test.py)
        endif()
    endif()
endif()

add_library(archstreamer_client
    src/client/catalog_cache.cpp
    src/client/catalog_blocks_cache.cpp
    src/client/client_app.cpp
    src/client/client_media_playback.cpp
    src/client/controller_manager.cpp
    src/client/connection_settings.cpp
    src/client/controls_sync.cpp
    src/client/game_filter.cpp
    src/client/gstreamer_probe.cpp
    src/client/audio_playback_device.cpp
    src/client/gstreamer_media_pipeline.cpp
    src/client/gstreamer_media_receiver.cpp
    src/client/gstreamer_overlay_video.cpp
    src/client/gstreamer_synced_media_session.cpp
    src/client/host_connection.cpp
    src/client/input_sender.cpp
    src/client/keyboard_poller.cpp
    src/client/remoted_keyboard_source.cpp
    src/client/session_client.cpp
    src/client/session_service.cpp
)
if(ARCHSTREAMER_HAS_GST_LIBS)
    target_compile_definitions(archstreamer_client PUBLIC ARCHSTREAMER_HAS_GST_LIBS=1)
    target_link_libraries(archstreamer_client PUBLIC PkgConfig::ARCHSTREAMER_GST)
endif()
if(WIN32)
    target_sources(archstreamer_client PRIVATE
        src/client/windows_audio_playback_device.cpp
        src/client/windows_gstreamer_media_platform.cpp
        src/client/windows_video_window_geometry.cpp
        src/client/win32_remoted_keyboard_source.cpp
    )
else()
    target_sources(archstreamer_client PRIVATE
        src/client/posix_audio_playback_device.cpp
        src/client/posix_gstreamer_media_platform.cpp
        src/client/posix_video_window_geometry.cpp
        src/client/evdev_remoted_keyboard_source.cpp
        src/client/x11_keymap_remoted_keyboard_source.cpp
    )
    find_package(X11 REQUIRED)
    target_link_libraries(archstreamer_client PUBLIC X11::X11)
endif()
target_link_libraries(archstreamer_client
    PUBLIC
        archstreamer_controller
)
if(ARCHSTREAMER_SQLITE_TARGET)
    # Set after add_subdirectory(runtime_cadence), so it cannot be linked where
    # archstreamer_core is declared. controls_db_pack.cpp needs sqlite3.h.
    target_link_libraries(archstreamer_core PRIVATE ${ARCHSTREAMER_SQLITE_TARGET})
    target_link_libraries(archstreamer_client PRIVATE ${ARCHSTREAMER_SQLITE_TARGET})
endif()

set(ARCHSTREAMER_INSTALL_TARGETS
    session_client
    client_catalog_probe
)

if(ARCHSTREAMER_BUILD_HOST)
    if(NOT WIN32 AND ARCHSTREAMER_HAS_GST_LIBS)
        find_package(Threads REQUIRED)
        add_library(archstreamer_gst
            src/host/video/gst/gst_element.cpp
            src/host/video/gst/gst_video_command.cpp
            src/host/video/gst/gst_video_codec.cpp
            src/host/video/gst/gst_video_pipeline.cpp
            src/host/video/gst/gst_video_engine.cpp
            src/host/video/gst/gst_video_worker_client.cpp
        )
        target_include_directories(archstreamer_gst PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/include)
        target_compile_definitions(archstreamer_gst PUBLIC ARCHSTREAMER_HAS_GST_LIBS=1)
        target_link_libraries(archstreamer_gst
            PRIVATE
                PkgConfig::ARCHSTREAMER_GST
                Threads::Threads
            INTERFACE
                $<LINK_ONLY:PkgConfig::ARCHSTREAMER_GST>
                $<LINK_ONLY:Threads::Threads>
        )
        add_executable(archstreamer_gst_worker
            src/host/video/gst/gst_video_worker.cpp
        )
        target_link_libraries(archstreamer_gst_worker PRIVATE archstreamer_gst)
    endif()

    if(NOT WIN32)
        add_library(archstreamer_pad_access SHARED src/host/input/linux_pad_access.c)
        set_target_properties(archstreamer_pad_access PROPERTIES
            PREFIX "lib"
            OUTPUT_NAME "archstreamer_pad_access"
            LIBRARY_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}"
            RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}"
        )
        target_link_libraries(archstreamer_pad_access PRIVATE ${CMAKE_DL_LIBS})
    endif()

    # Host libraries, lowest first. Each may link only the ones listed for it in
    # docs/library-split-plan.md, and has a test below that links nothing else.
    add_library(archstreamer_contracts
        src/host/contracts/process_environment.cpp
    )
    target_link_libraries(archstreamer_contracts PUBLIC archstreamer_core)

    add_library(archstreamer_emulator_ipc
        src/host/emulator_ipc/melonds_ctrl_client.cpp
        src/host/emulator_ipc/retroarch_netcmd.cpp
    )
    target_link_libraries(archstreamer_emulator_ipc PUBLIC archstreamer_core)

    add_library(archstreamer_gpu
        src/host/gpu/gpu_select.cpp
        src/host/gpu/gpu_selection.cpp
    )
    target_link_libraries(archstreamer_gpu PUBLIC archstreamer_contracts)

    if(WIN32)
        add_library(archstreamer_audio
            src/host/audio/windows_audio_launch_environment.cpp
            src/host/audio/windows_streaming_audio_sink.cpp
        )
        target_link_libraries(archstreamer_audio PRIVATE ole32 uuid)
        add_library(archstreamer_video
            src/host/video/windows_capture_launch_environment.cpp
            src/host/video/windows_capture_platform.cpp
            src/host/video/windows_media_server.cpp
            src/host/video/windows_x_display_number.cpp
        )
    else()
        add_library(archstreamer_audio
            src/host/audio/gstreamer_audio_fanout.cpp
            src/host/audio/posix_audio_launch_environment.cpp
            src/host/audio/streaming_audio_sink.cpp
        )
        add_library(archstreamer_video
            src/host/video/gamescope_pipewire_node.cpp
            src/host/video/gst_engine_pipelines.cpp
            src/host/video/gst_launch_pipeline.cpp
            src/host/video/gstreamer_media_server.cpp
            src/host/video/gstreamer_video_fanout.cpp
            src/host/video/linux_capture_platform.cpp
            src/host/video/posix_capture_launch_environment.cpp
            src/host/video/posix_x_display_number.cpp
            src/host/video/rtp_frame_pace_debug.cpp
            src/host/video/video_pipeline.cpp
            src/host/video/virtual_display.cpp
        )
    endif()
    target_link_libraries(archstreamer_audio PUBLIC archstreamer_contracts)
    target_link_libraries(archstreamer_video
        PUBLIC
            archstreamer_audio
            archstreamer_contracts
            archstreamer_gpu
    )
    if(TARGET archstreamer_gst)
        # Also carries ARCHSTREAMER_HAS_GST_LIBS, which both test for.
        target_link_libraries(archstreamer_audio PRIVATE archstreamer_gst)
        target_link_libraries(archstreamer_video PRIVATE archstreamer_gst)
    endif()

    add_library(archstreamer_input
        src/host/input/device_plan.cpp
        src/host/input/emulator_control_plane.cpp
        src/host/input/host_pad_platform_match.cpp
        src/host/input/input_router.cpp
        src/host/input/input_router_demux.cpp
        src/host/input/network_input_receiver.cpp
        src/host/input/pad_plan.cpp
        src/host/input/seat_manager.cpp
        src/host/input/virtual_joypad_resolve.cpp
    )
    if(WIN32)
        target_sources(archstreamer_input PRIVATE
            src/host/input/windows_soft_keyboard.cpp
            src/host/input/windows_vigem_gamepad.cpp
            src/host/input/windows_virtual_keyboard.cpp
        )
    else()
        target_sources(archstreamer_input PRIVATE
            src/host/input/linux_uinput_gamepad.cpp
            src/host/input/linux_uinput_isolation.cpp
            src/host/input/virtual_keyboard.cpp
        )
        find_package(X11 REQUIRED)
        if(NOT TARGET X11::Xtst AND NOT X11_Xtst_FOUND)
            find_path(X11_Xtst_INCLUDE_PATH NAMES X11/extensions/XTest.h)
            find_library(X11_Xtst_LIB NAMES Xtst)
        endif()
        target_link_libraries(archstreamer_input PRIVATE X11::X11)
        if(TARGET X11::Xtst)
            target_link_libraries(archstreamer_input PRIVATE X11::Xtst)
        elseif(X11_Xtst_LIB)
            target_link_libraries(archstreamer_input PRIVATE ${X11_Xtst_LIB})
            if(X11_Xtst_INCLUDE_PATH)
                target_include_directories(archstreamer_input PRIVATE ${X11_Xtst_INCLUDE_PATH})
            endif()
        else()
            message(FATAL_ERROR "libXtst required for host virtual keyboard (apt: libxtst-dev)")
        endif()
    endif()
    target_link_libraries(archstreamer_input
        PUBLIC
            archstreamer_contracts
            archstreamer_emulator_ipc
        PRIVATE
            archstreamer_controller
    )

    add_library(archstreamer_emulators
        src/host/emulators/libretro_core_registry.cpp
        src/host/emulators/nds/melonds_backend.cpp
        src/host/emulators/nds/melonds_touchscreen.cpp
        src/host/emulators/nds/melonds_user_profile.cpp
        src/host/emulators/nds_display_layout.cpp
        src/host/emulators/ps2_memcard.cpp
        src/host/emulators/retroarch_config_writer.cpp
        src/host/emulators/save_profile.cpp
        src/host/emulators/standalone_emulator.cpp
        src/host/emulators/switch/qt_ini_editor.cpp
        src/host/emulators/switch/ryujinx_backend.cpp
        src/host/emulators/switch/ryujinx_controls.cpp
        src/host/emulators/switch/ryujinx_game_cache.cpp
        src/host/emulators/switch/ryujinx_launch_env.cpp
        src/host/emulators/switch/ryujinx_startup_watchdog.cpp
        src/host/emulators/archive_tool.cpp
        src/host/emulators/switch/ryujinx_title_updates.cpp
        src/host/emulators/switch/ryujinx_user_profile.cpp
        src/host/emulators/switch/switch_backend.cpp
        src/host/emulators/switch/switch_content_format.cpp
        src/host/emulators/switch/switch_fs.cpp
        src/host/emulators/switch/switch_runtime.cpp
        src/host/emulators/switch/switch_system_defaults.cpp
        src/host/emulators/switch/switch_title_id.cpp
        src/host/emulators/switch/yuzu_backend.cpp
        src/host/emulators/switch/yuzu_controls.cpp
        src/host/emulators/switch/yuzu_launch_env.cpp
        src/host/emulators/switch/yuzu_user_profile.cpp
    )
    if(WIN32)
        target_sources(archstreamer_emulators PRIVATE
            src/host/emulators/nds/windows_melonds_runtime.cpp
            src/host/emulators/switch/windows_ryujinx_runtime.cpp
            src/host/emulators/switch/windows_switch_paths.cpp
            src/host/emulators/switch/windows_yuzu_runtime.cpp
            src/host/emulators/windows_emulator_orphan_reaper.cpp
            src/host/emulators/windows_retroarch_process.cpp
            src/host/emulators/windows_retroarch_resolve.cpp
            src/host/emulators/windows_save_profile_paths.cpp
        )
    else()
        target_sources(archstreamer_emulators PRIVATE
            src/host/emulators/linux_emulator_orphan_reaper.cpp
            src/host/emulators/linux_process_snapshot.cpp
            src/host/emulators/nds/posix_melonds_runtime.cpp
            src/host/emulators/posix_retroarch_process.cpp
            src/host/emulators/retroarch_resolve.cpp
            src/host/emulators/switch/ldn_net_isolation.cpp
            src/host/emulators/switch/posix_ryujinx_runtime.cpp
            src/host/emulators/switch/posix_switch_paths.cpp
            src/host/emulators/switch/posix_yuzu_runtime.cpp
        )
    endif()
    target_link_libraries(archstreamer_emulators
        PUBLIC
            archstreamer_contracts
            archstreamer_emulator_ipc
            archstreamer_gpu
            archstreamer_input
    )

    add_library(archstreamer_catalog
        src/host/catalog/catalog_ops.cpp
        src/host/catalog/catalog_repair.cpp
        src/host/catalog/disc_convert.cpp
        src/host/catalog/file_undo.cpp
        src/host/catalog/game_catalog.cpp
        src/host/catalog/game_catalog_scanner.cpp
        src/host/catalog/game_import.cpp
        src/host/catalog/game_recognition.cpp
        src/host/catalog/game_meta_edit_log.cpp
        src/host/catalog/game_meta_store.cpp
        src/host/catalog/save_entry.cpp
        src/host/catalog/save_manager.cpp
        src/host/catalog/save_users.cpp
        src/host/catalog/saves/dolphin_saves.cpp
        src/host/catalog/saves/file_saves.cpp
        src/host/catalog/saves/gamecube_saves.cpp
        src/host/catalog/saves/ps2_saves.cpp
        src/host/catalog/saves/save_helpers.cpp
        src/host/catalog/saves/save_store.cpp
        src/host/catalog/saves/save_tree.cpp
        src/host/catalog/saves/switch_live_saves.cpp
        src/host/catalog/saves/switch_saves.cpp
        src/host/catalog/saves/switch_title_lookup.cpp
        src/host/catalog/saves/wii_saves.cpp
        src/host/catalog/user_credentials.cpp
    )
    target_link_libraries(archstreamer_catalog
        PUBLIC
            archstreamer_contracts
            archstreamer_emulators
        PRIVATE
            ${ARCHSTREAMER_CADENCE_LINK_TARGET}
            ${ARCHSTREAMER_SQLITE_TARGET}
    )

    # What other processes need from a host: its settings, live sessions and profiles.
    add_library(archstreamer_admin
        src/host/admin/cadence_session_events.cpp
        src/host/admin/host_admin.cpp
        src/host/admin/host_app_config.cpp
        src/host/admin/save_active_sessions.cpp
        src/host/admin/user_controls_db.cpp
    )
    if(WIN32)
        target_sources(archstreamer_admin PRIVATE
            src/host/admin/windows_host_runner_process.cpp
        )
    else()
        target_sources(archstreamer_admin PRIVATE
            src/host/admin/linux_host_runner_process.cpp
        )
    endif()
    target_link_libraries(archstreamer_admin
        PUBLIC
            archstreamer_audio
            archstreamer_catalog
            archstreamer_contracts
            archstreamer_emulators
            archstreamer_gpu
            archstreamer_input
            archstreamer_video
            ${ARCHSTREAMER_CADENCE_LINK_TARGET}
        PRIVATE
            ${ARCHSTREAMER_SQLITE_TARGET}
    )

    add_library(archstreamer_session
        src/host/client/client_stream_policy.cpp
        src/host/client/session_video_ceiling.cpp
        src/host/client/stream_adaptation.cpp
        src/host/console/launch_content.cpp
        src/host/db/cadence_resource_lease.cpp
        src/host/db/cadence_session_tracker.cpp
        src/host/hardware/launch_environment.cpp
        src/host/hardware/local_controller_bridge.cpp
        src/host/host_launch_planner.cpp
        src/host/link_cable_backend.cpp
        src/host/link_coordinator.cpp
        src/host/pair_form_relay.cpp
        src/host/session/active_session_slot.cpp
        src/host/session/backend_state.cpp
        src/host/session/control_monitor.cpp
        src/host/session/direct_session_launch.cpp
        src/host/session/emulator_backend.cpp
        src/host/session/host_session_hub.cpp
        src/host/session/launch_assemble.cpp
        src/host/session/launch_types.cpp
        src/host/session/live_session_join.cpp
        src/host/session/lobby.cpp
        src/host/session/manager.cpp
        src/host/session/run_helpers.cpp
        src/host/session/runtime.cpp
        src/host/session/session_join_queue.cpp
        src/host/session/session_link_relaunch.cpp
        src/host/session/session_link_requests.cpp
        src/host/session/session_video_controller.cpp
        src/host/session/slot_launch.cpp
        src/host/session/slot_lease.cpp
        src/host/session/touch_area_tracker.cpp
        src/host/user/controls_db_sync.cpp
    )
    if(WIN32)
        target_sources(archstreamer_session PRIVATE
            src/host/session/windows_session_slot_lease.cpp
        )
    else()
        target_sources(archstreamer_session PRIVATE
            src/host/session/posix_session_slot_lease.cpp
        )
    endif()
    target_link_libraries(archstreamer_session
        PUBLIC
            archstreamer_admin
            archstreamer_audio
            archstreamer_catalog
            archstreamer_contracts
            archstreamer_emulator_ipc
            archstreamer_emulators
            archstreamer_gpu
            archstreamer_input
            archstreamer_video
            ${ARCHSTREAMER_CADENCE_LINK_TARGET}
        PRIVATE
            archstreamer_controller
            ${ARCHSTREAMER_SQLITE_TARGET}
    )

    add_library(archstreamer_lobby
        src/host/lobby/control_accept.cpp
        src/host/lobby/host_concurrent_lobby.cpp
        src/host/lobby/lobby.cpp
    )
    target_link_libraries(archstreamer_lobby PUBLIC archstreamer_session)

    # Startup: the one place that puts the parts together.
    add_library(archstreamer_host
        src/host/host_app.cpp
    )
    target_link_libraries(archstreamer_host
        PUBLIC
            archstreamer_lobby
        PRIVATE
            archstreamer_controller
    )

    if(ARCHSTREAMER_BUILD_TESTS)
        enable_testing()
        add_executable(lobby_rejection_test tests/lobby_rejection_test.cpp)
        target_link_libraries(lobby_rejection_test PRIVATE archstreamer_session archstreamer_client)
        add_test(NAME lobby_rejection COMMAND lobby_rejection_test)
        set_tests_properties(lobby_rejection PROPERTIES TIMEOUT 15)
        add_executable(control_accept_test tests/control_accept_test.cpp)
        target_link_libraries(control_accept_test PRIVATE archstreamer_lobby)
        add_test(NAME control_accept COMMAND control_accept_test)
        set_tests_properties(control_accept PROPERTIES TIMEOUT 15)
        add_executable(host_connection_test tests/host_connection_test.cpp)
        target_link_libraries(host_connection_test PRIVATE archstreamer_client)
        add_test(NAME host_connection COMMAND host_connection_test)
        set_tests_properties(host_connection PROPERTIES TIMEOUT 30)
        if(NOT WIN32)
            add_executable(client_connect_test tests/client_connect_test.cpp)
            target_link_libraries(client_connect_test PRIVATE archstreamer_client)
            add_test(NAME client_connect COMMAND client_connect_test)
            set_tests_properties(client_connect PROPERTIES TIMEOUT 30)
        endif()
        add_executable(lobby_cancellation_test tests/lobby_cancellation_test.cpp)
        target_link_libraries(lobby_cancellation_test PRIVATE archstreamer_session archstreamer_client)
        add_test(NAME lobby_cancellation COMMAND lobby_cancellation_test)
        set_tests_properties(lobby_cancellation PROPERTIES TIMEOUT 15)
        add_executable(switch_launch_guard_test tests/switch_launch_guard_test.cpp)
        target_link_libraries(switch_launch_guard_test PRIVATE archstreamer_emulators)
        add_test(NAME switch_launch_guard COMMAND switch_launch_guard_test)
        set_tests_properties(switch_launch_guard PROPERTIES TIMEOUT 30)
        add_executable(switch_saves_test tests/switch_saves_test.cpp)
        target_link_libraries(switch_saves_test PRIVATE archstreamer_catalog)
        add_test(NAME switch_saves COMMAND switch_saves_test)
        set_tests_properties(switch_saves PROPERTIES TIMEOUT 30)
        add_executable(process_environment_test tests/process_environment_test.cpp)
        target_link_libraries(process_environment_test PRIVATE archstreamer_contracts)
        add_test(NAME process_environment COMMAND process_environment_test)
        set_tests_properties(process_environment PROPERTIES TIMEOUT 15)
        add_executable(host_admin_test tests/host_admin_test.cpp)
        target_link_libraries(host_admin_test PRIVATE archstreamer_admin)
        # Away from archstreamer_cadence, which it would otherwise start and leave running.
        set_target_properties(host_admin_test PROPERTIES
            RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/tests")
        add_test(NAME host_admin COMMAND host_admin_test)
        set_tests_properties(host_admin PROPERTIES TIMEOUT 60)
        add_executable(gpu_selection_test tests/gpu_selection_test.cpp)
        target_link_libraries(gpu_selection_test PRIVATE archstreamer_gpu)
        add_test(NAME gpu_selection COMMAND gpu_selection_test)
        set_tests_properties(gpu_selection PROPERTIES TIMEOUT 120)
        if(NOT WIN32)
            add_executable(emulator_ipc_test tests/emulator_ipc_test.cpp)
            target_link_libraries(emulator_ipc_test PRIVATE archstreamer_emulator_ipc)
            add_test(NAME emulator_ipc COMMAND emulator_ipc_test)
            set_tests_properties(emulator_ipc PROPERTIES TIMEOUT 15)
            add_executable(save_manager_test tests/save_manager_test.cpp)
            target_link_libraries(save_manager_test PRIVATE archstreamer_catalog)
            # Away from archstreamer_cadence, which it would otherwise start and leave running.
            set_target_properties(save_manager_test PROPERTIES
                RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/tests")
            add_test(NAME save_manager COMMAND save_manager_test)
            set_tests_properties(save_manager PROPERTIES TIMEOUT 30)
            add_executable(game_import_test tests/game_import_test.cpp)
            target_link_libraries(game_import_test PRIVATE archstreamer_catalog)
            # Same reason as save_manager_test.
            set_target_properties(game_import_test PROPERTIES
                RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/tests")
            add_test(NAME game_import COMMAND game_import_test)
            set_tests_properties(game_import PROPERTIES TIMEOUT 30)
            add_executable(disc_convert_test tests/disc_convert_test.cpp)
            target_link_libraries(disc_convert_test PRIVATE archstreamer_catalog)
            # Same reason as save_manager_test.
            set_target_properties(disc_convert_test PROPERTIES
                RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/tests")
            add_test(NAME disc_convert COMMAND disc_convert_test)
            set_tests_properties(disc_convert PROPERTIES TIMEOUT 60)
            add_executable(user_login_test tests/user_login_test.cpp)
            target_link_libraries(user_login_test PRIVATE
                archstreamer_catalog archstreamer_admin ${ARCHSTREAMER_CADENCE_LINK_TARGET})
            add_test(NAME user_login COMMAND user_login_test)
            set_tests_properties(user_login PROPERTIES TIMEOUT 15)
            add_executable(touchscreen_test tests/touchscreen_test.cpp)
            target_link_libraries(touchscreen_test PRIVATE archstreamer_emulators)
            add_test(NAME touchscreen COMMAND touchscreen_test)
            set_tests_properties(touchscreen PROPERTIES TIMEOUT 15)
            add_executable(audio_launch_environment_test tests/audio_launch_environment_test.cpp)
            target_link_libraries(audio_launch_environment_test PRIVATE archstreamer_audio)
            add_test(NAME audio_launch_environment COMMAND audio_launch_environment_test)
            set_tests_properties(audio_launch_environment PROPERTIES TIMEOUT 15)
            if(TARGET archstreamer_gst)
                add_executable(video_encoder_fallback_test tests/video_encoder_fallback_test.cpp)
                target_link_libraries(video_encoder_fallback_test PRIVATE archstreamer_video archstreamer_gst)
                add_test(NAME video_encoder_fallback COMMAND video_encoder_fallback_test)
                set_tests_properties(video_encoder_fallback PROPERTIES TIMEOUT 60)
            endif()
            add_executable(launch_environment_test tests/launch_environment_test.cpp)
            target_link_libraries(launch_environment_test PRIVATE archstreamer_session)
            add_test(NAME launch_environment COMMAND launch_environment_test)
            set_tests_properties(launch_environment PROPERTIES TIMEOUT 15)
            add_executable(session_video_test tests/session_video_test.cpp)
            target_link_libraries(session_video_test PRIVATE archstreamer_session)
            add_test(NAME session_video COMMAND session_video_test)
            set_tests_properties(session_video PROPERTIES TIMEOUT 15)
            add_executable(player_dropout_test tests/player_dropout_test.cpp)
            target_link_libraries(player_dropout_test PRIVATE archstreamer_session)
            # Away from archstreamer_cadence, which it would otherwise start and leave running.
            set_target_properties(player_dropout_test PROPERTIES
                RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/tests")
            add_test(NAME player_dropout COMMAND player_dropout_test)
            set_tests_properties(player_dropout PROPERTIES TIMEOUT 15)
            add_executable(pad_isolation_test tests/pad_isolation_test.cpp)
            target_link_libraries(pad_isolation_test PRIVATE archstreamer_input)
            add_test(NAME pad_isolation COMMAND pad_isolation_test)
            set_tests_properties(pad_isolation PROPERTIES TIMEOUT 15)
        endif()
    endif()
    add_executable(game_catalog_probe
        src/tools/game_catalog_probe.cpp
    )
    target_link_libraries(game_catalog_probe PRIVATE archstreamer_catalog)

    add_executable(asset_probe
        src/tools/asset_probe.cpp
    )
    target_link_libraries(asset_probe PRIVATE archstreamer_catalog)

    add_executable(steam_art_import
        src/tools/steam_art_import.cpp
    )
    target_link_libraries(steam_art_import PRIVATE archstreamer_catalog)

    add_executable(catalog_repair
        src/tools/catalog_repair_tool.cpp
    )
    target_link_libraries(catalog_repair PRIVATE archstreamer_catalog)

    if(NOT WIN32)
        add_executable(uinput_probe
            src/tools/uinput_probe.cpp
        )
        target_link_libraries(uinput_probe PRIVATE archstreamer_input)
        list(APPEND ARCHSTREAMER_INSTALL_TARGETS uinput_probe)
    endif()

    add_executable(host_runner
        src/tools/cli_host.cpp
        src/tools/host_runner.cpp
        src/tools/host_runner_main.cpp
    )
    target_link_libraries(host_runner PRIVATE archstreamer_host)
    if(NOT WIN32)
        add_dependencies(host_runner archstreamer_pad_access)
    endif()

    if(NOT WIN32)
        add_executable(host_runner_logged
            src/tools/host_runner_logged.cpp
        )
        target_link_libraries(host_runner_logged PRIVATE archstreamer_host)
        add_dependencies(host_runner_logged archstreamer_pad_access)
    endif()

    list(APPEND ARCHSTREAMER_INSTALL_TARGETS
        game_catalog_probe
        asset_probe
        steam_art_import
        catalog_repair
        host_runner
    )
    if(NOT WIN32)
        list(APPEND ARCHSTREAMER_INSTALL_TARGETS host_runner_logged archstreamer_pad_access)
        if(ARCHSTREAMER_HAS_GST_LIBS)
            list(APPEND ARCHSTREAMER_INSTALL_TARGETS archstreamer_gst_worker)
        endif()
    endif()
    if(ARCHSTREAMER_CADENCE_SIDECAR_TARGET)
        list(APPEND ARCHSTREAMER_INSTALL_TARGETS archstreamer_cadence)
    endif()
endif()

if(ARCHSTREAMER_BUILD_CONTROLLER_PROBE)
    add_executable(controller_probe
        src/tools/controller_probe.cpp
    )
    target_link_libraries(controller_probe
        PRIVATE
            archstreamer_controller
    )
    list(APPEND ARCHSTREAMER_INSTALL_TARGETS controller_probe)
endif()

add_executable(session_client
    src/tools/cli_client.cpp
    src/tools/session_client_app.cpp
    src/tools/session_client_main.cpp
)
target_link_libraries(session_client
    PRIVATE
        archstreamer_client
)

add_executable(client_catalog_probe
    src/tools/client_catalog_probe.cpp
)
target_link_libraries(client_catalog_probe
    PRIVATE
        archstreamer_client
)

# Client GUI always when Qt is present; Host tab only when ARCHSTREAMER_BUILD_HOST=ON.
if(Qt6Widgets_FOUND)
    set(CMAKE_AUTOMOC ON)
    set(CMAKE_AUTORCC ON)
    # WIN32 = Windows GUI subsystem (no console window). Logs still go to
    # %TEMP%\archstreamer-logs\gui.log. Omit WIN32 only if you need stdout.
    set(ARCHSTREAMER_GUI_SOURCES
        src/gui/game_picker_widget.cpp
        src/gui/game_picker_widget.hpp
        src/gui/game_selection_dialog.cpp
        src/gui/game_selection_dialog.hpp
        src/gui/host_picker_widget.cpp
        src/gui/host_picker_widget.hpp
        src/gui/host_search_dialog.cpp
        src/gui/host_search_dialog.hpp
        src/gui/pad_on_screen_keyboard.cpp
        src/gui/pad_on_screen_keyboard.hpp
        src/gui/archstreamer_video_surface.cpp
        src/gui/archstreamer_video_surface.hpp
        src/gui/client_video_controller.cpp
        src/gui/client_video_controller.hpp
        src/gui/gui_logging.cpp
        src/gui/gui_logging.hpp
        src/gui/gui_util.cpp
        src/gui/gui_util.hpp
        src/gui/main_window.hpp
        src/gui/main_window.cpp
        src/gui/main_window_client.cpp
        src/gui/main_window_connection.cpp
        src/gui/main_window_paths.cpp
        src/gui/main_window_remote.cpp
        src/gui/main_window_settings.cpp
        src/gui/main_window_game_options.cpp
        src/gui/main_window_update.cpp
        src/gui/paths_panel.cpp
        src/gui/paths_panel.hpp
        src/gui/profile_controls.hpp
        src/gui/remote_ssh.cpp
        src/gui/remote_ssh.hpp
        src/gui/wireguard_tunnels.cpp
        src/gui/wireguard_tunnels.hpp
        src/tools/archstreamer_gui.cpp
    )
    # Host-dependent halves of the portable GUI headers above; CMake picks one
    # side so the window code never tests ARCHSTREAMER_HAS_HOST itself.
    if(ARCHSTREAMER_BUILD_HOST)
        list(APPEND ARCHSTREAMER_GUI_SOURCES
            src/gui/add_games_dialog.cpp
            src/gui/add_games_dialog.hpp
            src/gui/convert_discs_dialog.cpp
            src/gui/convert_discs_dialog.hpp
            src/gui/gui_host_runner.cpp
            src/gui/gui_host_runner.hpp
            src/gui/main_window_host.cpp
            src/gui/main_window_saves.cpp
            src/gui/main_window_catalog.cpp
            src/gui/paths_panel_host.cpp
            src/gui/profile_controls_host.cpp
            src/gui/steam_rom_manager.cpp
            src/gui/steam_rom_manager.hpp
        )
    else()
        list(APPEND ARCHSTREAMER_GUI_SOURCES
            src/gui/paths_panel_client.cpp
            src/gui/profile_controls_client.cpp
        )
    endif()
    list(APPEND ARCHSTREAMER_GUI_SOURCES branding/archstreamer.qrc)
    add_executable(archstreamer_gui ${ARCHSTREAMER_GUI_SOURCES})
    if(WIN32)
        set_target_properties(archstreamer_gui PROPERTIES WIN32_EXECUTABLE TRUE)
        # Embed branding .ico as the EXE icon (shortcuts use TargetPath,0).
        set(ARCHSTREAMER_WIN_ICO "${CMAKE_SOURCE_DIR}/branding/archstreamer-icon.ico")
        file(TO_CMAKE_PATH "${ARCHSTREAMER_WIN_ICO}" ARCHSTREAMER_WIN_ICO)
        configure_file(
            "${CMAKE_SOURCE_DIR}/branding/archstreamer_gui.rc.in"
            "${CMAKE_BINARY_DIR}/archstreamer_gui_icon.rc"
            @ONLY
        )
        target_sources(archstreamer_gui PRIVATE "${CMAKE_BINARY_DIR}/archstreamer_gui_icon.rc")
    endif()
    target_include_directories(archstreamer_gui PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src/gui)
    target_link_libraries(archstreamer_gui
        PRIVATE
            archstreamer_client
            ${ARCHSTREAMER_CADENCE_LINK_TARGET}
            Qt6::Widgets
            Qt6::Network
    )
    if(ARCHSTREAMER_BUILD_HOST)
        # The GUI runs host_runner as its own process, so it links only what it
        # needs to configure and watch one.
        target_compile_definitions(archstreamer_gui PRIVATE ARCHSTREAMER_HAS_HOST=1)
        target_link_libraries(archstreamer_gui PRIVATE archstreamer_admin)
    endif()
    if(WIN32)
        # Asking for admin rights, and encrypting the wstunnel secret.
        target_link_libraries(archstreamer_gui PRIVATE shell32 crypt32 advapi32 ole32)
    endif()
    include(cmake/FetchWstunnel.cmake)
    if(WIN32)
        # Keep SDL2 next to the GUI for controller listing / sessions.
        if(TARGET SDL2::SDL2)
            add_custom_command(TARGET archstreamer_gui POST_BUILD
                COMMAND ${CMAKE_COMMAND} -E copy_if_different
                    $<TARGET_FILE:SDL2::SDL2>
                    $<TARGET_FILE_DIR:archstreamer_gui>
                VERBATIM
            )
        endif()
    endif()
    list(APPEND ARCHSTREAMER_INSTALL_TARGETS archstreamer_gui)

    # Windows OpenSSH requires a real PE for SSH_ASKPASS (shell scripts → CreateProcess 193).
    add_executable(archstreamer_ssh_askpass src/tools/archstreamer_ssh_askpass.cpp)
    set_target_properties(archstreamer_ssh_askpass PROPERTIES AUTOMOC OFF AUTOUIC OFF AUTORCC OFF)
    if(WIN32)
        # Console subsystem + FreeConsole: stdout still works for OpenSSH pipes, no flash window.
        add_custom_command(TARGET archstreamer_gui POST_BUILD
            COMMAND ${CMAKE_COMMAND} -E copy_if_different
                $<TARGET_FILE:archstreamer_ssh_askpass>
                $<TARGET_FILE_DIR:archstreamer_gui>
            VERBATIM
        )
    endif()
    list(APPEND ARCHSTREAMER_INSTALL_TARGETS archstreamer_ssh_askpass)
endif()

install(TARGETS ${ARCHSTREAMER_INSTALL_TARGETS}
    RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR}
    LIBRARY DESTINATION ${CMAKE_INSTALL_LIBDIR}
)

# Desktop entry + hicolor icons (native Linux; Flatpak installs the same branding assets).
if(TARGET archstreamer_gui AND UNIX AND NOT APPLE)
    install(FILES deploy/flatpak/io.github.ArisenPhoenix.ArchStreamer.desktop
        DESTINATION ${CMAKE_INSTALL_DATAROOTDIR}/applications
    )
    install(FILES branding/archstreamer-icon.svg
        DESTINATION ${CMAKE_INSTALL_DATAROOTDIR}/icons/hicolor/scalable/apps
        RENAME io.github.ArisenPhoenix.ArchStreamer.svg
    )
    foreach(_as_icon_size IN ITEMS 128 256 512)
        install(FILES branding/archstreamer-icon-${_as_icon_size}.png
            DESTINATION ${CMAKE_INSTALL_DATAROOTDIR}/icons/hicolor/${_as_icon_size}x${_as_icon_size}/apps
            RENAME io.github.ArisenPhoenix.ArchStreamer.png
        )
    endforeach()
endif()

# Optional standalone .ico for Windows tooling / shortcuts that don't use the EXE icon.
if(TARGET archstreamer_gui AND WIN32)
    install(FILES branding/archstreamer-icon.ico
        DESTINATION ${CMAKE_INSTALL_DATADIR}/archstreamer
    )
endif()

message(STATUS "")
message(STATUS "ArchStreamer dependency summary")
message(STATUS "  C++ standard:     ${CMAKE_CXX_STANDARD}")
message(STATUS "  Build host:       ${ARCHSTREAMER_BUILD_HOST}")
message(STATUS "  Runtime cadence:  ${ARCHSTREAMER_RUNTIME_CADENCE}")
message(STATUS "  Debug GB link:    ${ARCHSTREAMER_DEBUG_GB_LINK}")
message(STATUS "  Controller:       ${ARCHSTREAMER_CONTROLLER_BACKEND}")
if(DEFINED SDL2_VERSION)
    message(STATUS "  SDL2:             ${SDL2_VERSION}")
else()
    message(STATUS "  SDL2:             found")
endif()
if(Qt6Widgets_FOUND)
    message(STATUS "  Qt6 Widgets:      ${Qt6Widgets_VERSION}")
    if(ARCHSTREAMER_BUILD_HOST)
        message(STATUS "  GUI target:       yes (archstreamer_gui, client+host tabs)")
    else()
        message(STATUS "  GUI target:       yes (archstreamer_gui, client-only)")
    endif()
else()
    message(STATUS "  Qt6 Widgets:      not found")
    message(STATUS "  GUI target:       no")
endif()
message(STATUS "  Require GUI:      ${ARCHSTREAMER_REQUIRE_GUI}")
if(ARCHSTREAMER_HAS_GST_LIBS)
    message(STATUS "  GStreamer libs:   yes (archstreamer_gst + worker; Qt overlay available)")
else()
    message(STATUS "  GStreamer libs:   no (Qt embed disabled; standalone gst-launch only)")
endif()
message(STATUS "")
