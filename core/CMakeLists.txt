add_library(vise_offline_core STATIC
    src/anim_pose.cpp
    src/call_hook.cpp
    src/code_locator.cpp
    src/core_config.cpp
    src/dev_bridge.cpp
    src/shop_catalog.cpp
    src/entry_hook.cpp
    src/fault_guard.cpp
    src/fiber_scheduler.cpp
    src/game_files.cpp
    src/kit_atlas.cpp
    src/log_history.cpp
    src/log_writer.cpp
    src/map_shapes.cpp
    src/perf_budget.cpp
    src/swf_raster.cpp
    src/game_ui.cpp
    src/map_rows.cpp
    src/game_watchdog.cpp
    src/frag_breaking.cpp
    src/gps_route.cpp
    src/cash.cpp
    src/clothing_inventory.cpp
    src/native_items.cpp
    src/native_store.cpp
    src/native_counter.cpp
    src/save_blob.cpp
    src/story_flow.cpp
    src/hud_hint.cpp
    src/hook_memory.cpp
    src/interaction_text.cpp
    src/item_give.cpp
    src/item_catalog.cpp
    src/outfit_collections.cpp
    src/model_outfits.cpp
    src/outfit_items.cpp
    src/vehicle_create.cpp
    src/vehicle_mod_shop.cpp
    src/timecycle_vars.cpp
    src/inline_hook.cpp
    src/jump_hook.cpp
    src/near_hook.cpp
    src/objective_text.cpp
    src/native_registry.cpp
    src/native_stub.cpp
    src/native_tracer.cpp
    src/object_spawn.cpp
    src/offline_core.cpp
    src/offline_plugin_manager.cpp
    src/plugin_binary.cpp
    src/pattern_scanner.cpp
    src/ped_spawn.cpp
    src/process_scanner.cpp
    src/profile.cpp
    src/spawn_intercept.cpp
    src/subtitle.cpp
    src/text_labels.cpp
    src/text_messages.cpp
    src/thread_suspend.cpp
    "${PROJECT_SOURCE_DIR}/compat/scripthookvi/src/shvi_bridge.cpp"
)
add_library(vise::offline_core ALIAS vise_offline_core)
set_target_properties(vise_offline_core PROPERTIES POSITION_INDEPENDENT_CODE ON)
target_include_directories(vise_offline_core PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/include")
target_link_libraries(vise_offline_core PUBLIC vise::sdk vise::compat_shvi_headers)
if(WIN32)
    # WIC decodes picture_load's PNG/JPEG/BMP/GIF; ws2_32 powers DevBridge loopback HTTP.
    target_link_libraries(vise_offline_core PUBLIC windowscodecs ole32 ws2_32)
endif()
if(NOT WIN32)
    find_package(Threads REQUIRED)
    target_link_libraries(vise_offline_core PUBLIC ${CMAKE_DL_LIBS} Threads::Threads)
    if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
        # musl exposes the ucontext declarations but needs a separate implementation.
        include(CheckCXXSymbolExists)
        check_cxx_symbol_exists(swapcontext "ucontext.h" VISE_LIBC_HAS_SWAPCONTEXT)
        if(NOT VISE_LIBC_HAS_SWAPCONTEXT)
            find_library(VISE_UCONTEXT_LIBRARY NAMES ucontext REQUIRED)
            target_link_libraries(vise_offline_core PUBLIC "${VISE_UCONTEXT_LIBRARY}")
        endif()
    endif()
endif()
target_compile_features(vise_offline_core PUBLIC cxx_std_20)

if(MSVC)
    target_compile_options(vise_offline_core PRIVATE /W4 /permissive- /utf-8)
else()
    target_compile_options(vise_offline_core PRIVATE -Wall -Wextra -Wpedantic)
endif()

if(WIN32)
    option(VISE_ENABLE_IMGUI_OVERLAY "Build Dear ImGui DX12 in-game overlay renderer" ON)

    add_library(vise_dx12_overlay STATIC
        src/dx12_hook_discovery.cpp
        src/dx12_imgui_overlay.cpp
        src/dx12_overlay_host.cpp
        src/vtable_hook.cpp
    )
    add_library(vise::dx12_overlay ALIAS vise_dx12_overlay)
    target_link_libraries(vise_dx12_overlay PUBLIC vise::offline_core d3d12 dxgi user32 windowscodecs ole32)
    target_compile_features(vise_dx12_overlay PUBLIC cxx_std_20)

    if(VISE_ENABLE_IMGUI_OVERLAY)
        include(FetchContent)
        FetchContent_Declare(vise_imgui
            URL "https://github.com/ocornut/imgui/archive/refs/tags/v1.91.6.zip"
            URL_HASH SHA256=549963a124817c03514ceb9d3f49d4a5a4c10bdc747fdc62d3797b9b2030135f
            DOWNLOAD_EXTRACT_TIMESTAMP FALSE
            SOURCE_SUBDIR vise-populate-only
        )
        FetchContent_MakeAvailable(vise_imgui)

        add_library(vise_imgui STATIC
            "${vise_imgui_SOURCE_DIR}/imgui.cpp"
            "${vise_imgui_SOURCE_DIR}/imgui_draw.cpp"
            "${vise_imgui_SOURCE_DIR}/imgui_tables.cpp"
            "${vise_imgui_SOURCE_DIR}/imgui_widgets.cpp"
            "${vise_imgui_SOURCE_DIR}/backends/imgui_impl_win32.cpp"
            "${vise_imgui_SOURCE_DIR}/backends/imgui_impl_dx12.cpp"
        )
        target_include_directories(vise_imgui SYSTEM PUBLIC
            "${vise_imgui_SOURCE_DIR}"
            "${vise_imgui_SOURCE_DIR}/backends"
        )
        target_compile_definitions(vise_imgui PRIVATE IMGUI_IMPL_WIN32_DISABLE_GAMEPAD)
        target_link_libraries(vise_imgui PUBLIC d3d12 dxgi user32 d3dcompiler dwmapi)
        target_compile_features(vise_imgui PUBLIC cxx_std_11)
        set_target_properties(vise_imgui PROPERTIES COMPILE_WARNING_AS_ERROR OFF)
        if(MSVC)
            target_compile_options(vise_imgui PRIVATE /W0 /utf-8)
        else()
            target_compile_options(vise_imgui PRIVATE -w)
        endif()

        target_link_libraries(vise_dx12_overlay PUBLIC vise_imgui)
        target_compile_definitions(vise_dx12_overlay PUBLIC VISE_HAS_IMGUI_OVERLAY=1)
    else()
        target_compile_definitions(vise_dx12_overlay PUBLIC VISE_HAS_IMGUI_OVERLAY=0)
    endif()

    if(MSVC)
        target_compile_options(vise_dx12_overlay PRIVATE /W4 /permissive- /utf-8)
    else()
        target_compile_options(vise_dx12_overlay PRIVATE -Wall -Wextra -Wpedantic)
    endif()
endif()

if(WIN32 AND (VISE_BUILD_ADAPTERS OR (VISE_BUILD_HOSTS AND VISE_BUILD_PLUGINS)))
    add_library(vise_core_dll SHARED
        src/core_dll.cpp
    )
    set_target_properties(vise_core_dll PROPERTIES
        OUTPUT_NAME "vise_core"
        PREFIX ""
        SUFFIX ".dll"
    )
    target_compile_definitions(vise_core_dll PRIVATE VISE_BUILDING_CORE_DLL)
    target_link_libraries(vise_core_dll PRIVATE
        vise::offline_core
        vise::compat_vicehook_headers
        vise::luau_host_api
    )
    if(VISE_ENABLE_IMGUI_OVERLAY)
        target_link_libraries(vise_core_dll PRIVATE vise::dx12_overlay)
        target_compile_definitions(vise_core_dll PRIVATE VISE_CORE_HAS_DX12_OVERLAY=1)
    else()
        target_compile_definitions(vise_core_dll PRIVATE VISE_CORE_HAS_DX12_OVERLAY=0)
    endif()
    target_compile_features(vise_core_dll PRIVATE cxx_std_20)

    if(MSVC)
        target_compile_options(vise_core_dll PRIVATE /W4 /permissive- /utf-8)
    else()
        target_compile_options(vise_core_dll PRIVATE -Wall -Wextra -Wpedantic)
    endif()
endif()

if(BUILD_TESTING)
    add_subdirectory(tests)
endif()
