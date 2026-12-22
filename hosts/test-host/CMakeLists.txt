function(vise_offline_warnings target)
    if(MSVC)
        target_compile_options(${target} PRIVATE /W4 $<$<COMPILE_LANGUAGE:CXX>:/permissive-> /utf-8)
    else()
        target_compile_options(${target} PRIVATE -Wall -Wextra -Wpedantic)
    endif()
endfunction()

if(BUILD_TESTING)
    add_executable(vise_offline_core_tests core_tests.cpp)
    target_link_libraries(vise_offline_core_tests PRIVATE vise::offline_core)
    vise_offline_warnings(vise_offline_core_tests)

    foreach(scenario IN ITEMS registration dispatch lifecycle shutdown deferred_stop diagnostics ui_overlay natives_abi events_abi sdk_14 callback_drain pause_menu_abi log_read_abi)
        add_test(NAME vise.offline.core.${scenario}
                 COMMAND vise_offline_core_tests ${scenario})
        set_tests_properties(vise.offline.core.${scenario} PROPERTIES TIMEOUT 15)
    endforeach()

    add_executable(vise_ped_holder_tests ped_holder_tests.cpp)
    target_link_libraries(vise_ped_holder_tests PRIVATE vise::offline_core)
    vise_offline_warnings(vise_ped_holder_tests)
    add_test(NAME vise.offline.core.ped_holders COMMAND vise_ped_holder_tests)

    add_executable(vise_scanner_tests scanner_tests.cpp)
    target_link_libraries(vise_scanner_tests PRIVATE vise::offline_core)
    vise_offline_warnings(vise_scanner_tests)
    add_test(NAME vise.offline.core.scanner COMMAND vise_scanner_tests)
    set_tests_properties(vise.offline.core.scanner PROPERTIES TIMEOUT 15)

    file(GENERATE OUTPUT "${CMAKE_CURRENT_BINARY_DIR}/$<CONFIG>/profile_fixture_config.hpp"
        CONTENT "#pragma once\nconstexpr auto sample_profile_path = u8R\"vise(${PROJECT_SOURCE_DIR}/profiles/1.0.2.1.json)vise\";\n")

    add_executable(vise_profile_tests profile_tests.cpp)
    target_include_directories(vise_profile_tests PRIVATE "${CMAKE_CURRENT_BINARY_DIR}/$<CONFIG>")
    target_link_libraries(vise_profile_tests PRIVATE vise::offline_core)
    vise_offline_warnings(vise_profile_tests)
    add_test(NAME vise.offline.core.profiles COMMAND vise_profile_tests)
    set_tests_properties(vise.offline.core.profiles PROPERTIES TIMEOUT 15)

    add_executable(vise_game_watchdog_tests game_watchdog_tests.cpp)
    target_include_directories(vise_game_watchdog_tests PRIVATE "${CMAKE_CURRENT_BINARY_DIR}/$<CONFIG>")
    target_link_libraries(vise_game_watchdog_tests PRIVATE vise::offline_core)
    vise_offline_warnings(vise_game_watchdog_tests)
    add_test(NAME vise.offline.core.game_watchdog COMMAND vise_game_watchdog_tests)
    set_tests_properties(vise.offline.core.game_watchdog PROPERTIES TIMEOUT 15)

    add_executable(vise_core_config_tests core_config_tests.cpp)
    target_link_libraries(vise_core_config_tests PRIVATE vise::offline_core)
    vise_offline_warnings(vise_core_config_tests)
    add_test(NAME vise.offline.core.config COMMAND vise_core_config_tests)
    set_tests_properties(vise.offline.core.config PROPERTIES TIMEOUT 15)

    add_executable(vise_dev_bridge_tests dev_bridge_tests.cpp)
    target_link_libraries(vise_dev_bridge_tests PRIVATE vise::offline_core)
    vise_offline_warnings(vise_dev_bridge_tests)
    add_test(NAME vise.offline.core.dev_bridge COMMAND vise_dev_bridge_tests)
    set_tests_properties(vise.offline.core.dev_bridge PROPERTIES TIMEOUT 20)

    add_executable(vise_shop_catalog_tests shop_catalog_tests.cpp)
    target_link_libraries(vise_shop_catalog_tests PRIVATE vise::offline_core)
    vise_offline_warnings(vise_shop_catalog_tests)
    add_test(NAME vise.offline.core.shop_catalog COMMAND vise_shop_catalog_tests)
    set_tests_properties(vise.offline.core.shop_catalog PROPERTIES TIMEOUT 15)

    file(GENERATE OUTPUT "${CMAKE_CURRENT_BINARY_DIR}/$<CONFIG>/native_map_fixture_config.hpp"
        CONTENT "#pragma once\nconstexpr auto natives_1021_path = u8R\"vise(${PROJECT_SOURCE_DIR}/profiles/natives.1.0.2.1.json)vise\";\n")

    add_executable(vise_native_tracer_tests native_tracer_tests.cpp)
    target_link_libraries(vise_native_tracer_tests PRIVATE vise::offline_core)
    vise_offline_warnings(vise_native_tracer_tests)
    add_test(NAME vise.offline.core.native_tracer COMMAND vise_native_tracer_tests)
    set_tests_properties(vise.offline.core.native_tracer PROPERTIES TIMEOUT 30)

    add_executable(vise_native_registry_tests native_registry_tests.cpp)
    target_include_directories(vise_native_registry_tests PRIVATE "${CMAKE_CURRENT_BINARY_DIR}/$<CONFIG>")
    target_link_libraries(vise_native_registry_tests PRIVATE vise::offline_core)
    vise_offline_warnings(vise_native_registry_tests)
    add_test(NAME vise.offline.core.natives COMMAND vise_native_registry_tests)
    set_tests_properties(vise.offline.core.natives PROPERTIES TIMEOUT 15)

    if(TARGET vise_linux_preload_portable)
        add_executable(vise_native_abi_regression_tests native_abi_regression_tests.cpp)
        target_link_libraries(vise_native_abi_regression_tests PRIVATE
            vise::offline_core
            vise::sdk_cpp
            vise::linux_preload_portable
        )
    else()
        add_executable(vise_native_abi_regression_tests
            native_abi_regression_tests.cpp
            "${PROJECT_SOURCE_DIR}/adapters/linux_preload/linux_pdata_scanner.cpp"
        )
        target_include_directories(vise_native_abi_regression_tests PRIVATE
            "${PROJECT_SOURCE_DIR}/adapters/linux_preload"
        )
        target_link_libraries(vise_native_abi_regression_tests PRIVATE
            vise::offline_core
            vise::sdk_cpp
        )
    endif()
    target_include_directories(vise_native_abi_regression_tests PRIVATE
        "${CMAKE_CURRENT_BINARY_DIR}/$<CONFIG>"
    )
    vise_offline_warnings(vise_native_abi_regression_tests)
    add_test(NAME vise.offline.core.native_abi_regression COMMAND vise_native_abi_regression_tests)
    set_tests_properties(vise.offline.core.native_abi_regression PROPERTIES TIMEOUT 20)

    foreach(hook IN ITEMS call_hook entry_hook jump_hook plugin_hook)
        add_executable(vise_${hook}_tests ${hook}_tests.cpp)
        target_link_libraries(vise_${hook}_tests PRIVATE vise::offline_core)
        vise_offline_warnings(vise_${hook}_tests)
        add_test(NAME vise.offline.core.${hook} COMMAND vise_${hook}_tests)
        set_tests_properties(vise.offline.core.${hook} PROPERTIES TIMEOUT 15)
    endforeach()
    # Each patch snapshots system threads before suspending the other threads
    # in the test process. Repeated patches take longer on hosts with many threads.
    set_tests_properties(vise.offline.core.call_hook vise.offline.core.jump_hook
                         vise.offline.core.plugin_hook PROPERTIES TIMEOUT 90)
    set_tests_properties(vise.offline.core.entry_hook PROPERTIES TIMEOUT 150)

    add_executable(vise_inline_hook_tests inline_hook_tests.cpp)
    target_link_libraries(vise_inline_hook_tests PRIVATE vise::offline_core)
    vise_offline_warnings(vise_inline_hook_tests)
    add_test(NAME vise.offline.core.inline_hook COMMAND vise_inline_hook_tests)
    set_tests_properties(vise.offline.core.inline_hook PROPERTIES TIMEOUT 90)

    add_executable(vise_vtable_hook_portable_tests vtable_hook_portable_tests.cpp)
    target_link_libraries(vise_vtable_hook_portable_tests PRIVATE vise::offline_core)
    vise_offline_warnings(vise_vtable_hook_portable_tests)
    add_test(NAME vise.offline.core.vtable_hook COMMAND vise_vtable_hook_portable_tests)
    set_tests_properties(vise.offline.core.vtable_hook PROPERTIES TIMEOUT 15)

    add_executable(vise_game_ui_tests game_ui_tests.cpp)
    target_link_libraries(vise_game_ui_tests PRIVATE vise::offline_core)
    vise_offline_warnings(vise_game_ui_tests)
    add_test(NAME vise.offline.core.game_ui COMMAND vise_game_ui_tests)

    add_executable(vise_map_shapes_tests map_shapes_tests.cpp)
    target_link_libraries(vise_map_shapes_tests PRIVATE vise::offline_core)
    vise_offline_warnings(vise_map_shapes_tests)
    add_test(NAME vise.offline.core.map_shapes COMMAND vise_map_shapes_tests)
    set_tests_properties(vise.offline.core.map_shapes PROPERTIES TIMEOUT 15)
    set_tests_properties(vise.offline.core.game_ui PROPERTIES TIMEOUT 15)

    add_executable(vise_swf_raster_tests swf_raster_tests.cpp)
    target_link_libraries(vise_swf_raster_tests PRIVATE vise::offline_core)
    vise_offline_warnings(vise_swf_raster_tests)
    add_test(NAME vise.offline.core.swf_raster COMMAND vise_swf_raster_tests)
    set_tests_properties(vise.offline.core.swf_raster PROPERTIES TIMEOUT 60)

    add_executable(vise_swf_dump swf_dump.cpp)
    target_link_libraries(vise_swf_dump PRIVATE vise::offline_core)
    vise_offline_warnings(vise_swf_dump)

    add_executable(vise_game_files_tests game_files_tests.cpp)
    target_link_libraries(vise_game_files_tests PRIVATE vise::offline_core)
    vise_offline_warnings(vise_game_files_tests)
    add_test(NAME vise.offline.core.game_files COMMAND vise_game_files_tests)
    set_tests_properties(vise.offline.core.game_files PROPERTIES TIMEOUT 15)

    add_executable(vise_hud_hint_tests hud_hint_tests.cpp)
    target_link_libraries(vise_hud_hint_tests PRIVATE vise::offline_core)
    vise_offline_warnings(vise_hud_hint_tests)
    add_test(NAME vise.offline.core.hud_hint COMMAND vise_hud_hint_tests)
    set_tests_properties(vise.offline.core.hud_hint PROPERTIES TIMEOUT 15)

    add_executable(vise_interaction_text_tests interaction_text_tests.cpp)
    target_link_libraries(vise_interaction_text_tests PRIVATE vise::offline_core)
    vise_offline_warnings(vise_interaction_text_tests)
    add_test(NAME vise.offline.core.interaction_text COMMAND vise_interaction_text_tests)
    set_tests_properties(vise.offline.core.interaction_text PROPERTIES TIMEOUT 15)

    add_executable(vise_outfit_collections_tests outfit_collections_tests.cpp)
    target_link_libraries(vise_outfit_collections_tests PRIVATE vise::offline_core)
    vise_offline_warnings(vise_outfit_collections_tests)
    add_test(NAME vise.offline.core.outfit_collections COMMAND vise_outfit_collections_tests)
    set_tests_properties(vise.offline.core.outfit_collections PROPERTIES TIMEOUT 15)

    add_executable(vise_model_outfits_tests model_outfits_tests.cpp)
    target_link_libraries(vise_model_outfits_tests PRIVATE vise::offline_core)
    vise_offline_warnings(vise_model_outfits_tests)
    add_test(NAME vise.offline.core.model_outfits COMMAND vise_model_outfits_tests)
    set_tests_properties(vise.offline.core.model_outfits PROPERTIES TIMEOUT 15)
    add_executable(vise_outfit_items_tests outfit_items_tests.cpp)
    target_link_libraries(vise_outfit_items_tests PRIVATE vise::offline_core)
    vise_offline_warnings(vise_outfit_items_tests)
    add_test(NAME vise.offline.core.outfit_items COMMAND vise_outfit_items_tests)
    set_tests_properties(vise.offline.core.outfit_items PROPERTIES TIMEOUT 15)

    add_executable(vise_timecycle_vars_tests timecycle_vars_tests.cpp)
    target_link_libraries(vise_timecycle_vars_tests PRIVATE vise::offline_core)

    add_executable(vise_anim_pose_tests anim_pose_tests.cpp)
    target_link_libraries(vise_anim_pose_tests PRIVATE vise::offline_core)
    vise_offline_warnings(vise_anim_pose_tests)
    add_test(NAME vise.offline.core.anim_pose COMMAND vise_anim_pose_tests)
    set_tests_properties(vise.offline.core.anim_pose PROPERTIES TIMEOUT 15)

    add_executable(vise_perf_budget_tests perf_budget_tests.cpp)
    target_link_libraries(vise_perf_budget_tests PRIVATE vise::offline_core)
    vise_offline_warnings(vise_perf_budget_tests)
    add_test(NAME vise.offline.core.perf_budget COMMAND vise_perf_budget_tests)
    set_tests_properties(vise.offline.core.perf_budget PROPERTIES TIMEOUT 15)
    vise_offline_warnings(vise_timecycle_vars_tests)
    add_test(NAME vise.offline.core.timecycle_vars COMMAND vise_timecycle_vars_tests)
    set_tests_properties(vise.offline.core.timecycle_vars PROPERTIES TIMEOUT 15)

    add_executable(vise_vehicle_create_tests vehicle_create_tests.cpp)
    target_link_libraries(vise_vehicle_create_tests PRIVATE vise::offline_core)
    vise_offline_warnings(vise_vehicle_create_tests)
    add_test(NAME vise.offline.core.vehicle_create COMMAND vise_vehicle_create_tests)
    set_tests_properties(vise.offline.core.vehicle_create PROPERTIES TIMEOUT 15)

    add_executable(vise_spawn_intercept_tests spawn_intercept_tests.cpp)
    target_link_libraries(vise_spawn_intercept_tests PRIVATE vise::offline_core)
    vise_offline_warnings(vise_spawn_intercept_tests)
    add_test(NAME vise.offline.core.spawn_intercept COMMAND vise_spawn_intercept_tests)
    set_tests_properties(vise.offline.core.spawn_intercept PROPERTIES TIMEOUT 15)

    add_executable(vise_objective_text_tests objective_text_tests.cpp)
    target_link_libraries(vise_objective_text_tests PRIVATE vise::offline_core)
    vise_offline_warnings(vise_objective_text_tests)
    add_test(NAME vise.offline.core.objective_text COMMAND vise_objective_text_tests)
    set_tests_properties(vise.offline.core.objective_text PROPERTIES TIMEOUT 15)
    add_executable(vise_gps_route_tests gps_route_tests.cpp)
    target_link_libraries(vise_gps_route_tests PRIVATE vise::offline_core)
    vise_offline_warnings(vise_gps_route_tests)
    add_test(NAME vise.offline.core.gps_route COMMAND vise_gps_route_tests)
    set_tests_properties(vise.offline.core.gps_route PROPERTIES TIMEOUT 15)
    add_executable(vise_frag_breaking_tests frag_breaking_tests.cpp)
    target_link_libraries(vise_frag_breaking_tests PRIVATE vise::offline_core)
    vise_offline_warnings(vise_frag_breaking_tests)
    add_test(NAME vise.offline.core.frag_breaking COMMAND vise_frag_breaking_tests)
    set_tests_properties(vise.offline.core.frag_breaking PROPERTIES TIMEOUT 15)
    add_executable(vise_cash_tests cash_tests.cpp)
    target_link_libraries(vise_cash_tests PRIVATE vise::offline_core)
    vise_offline_warnings(vise_cash_tests)
    add_test(NAME vise.offline.core.cash COMMAND vise_cash_tests)
    set_tests_properties(vise.offline.core.cash PROPERTIES TIMEOUT 15)
    add_executable(vise_save_blob_tests save_blob_tests.cpp)
    target_link_libraries(vise_save_blob_tests PRIVATE vise::offline_core)
    vise_offline_warnings(vise_save_blob_tests)
    add_test(NAME vise.offline.core.save_blob COMMAND vise_save_blob_tests)
    set_tests_properties(vise.offline.core.save_blob PROPERTIES TIMEOUT 15)

    add_executable(vise_text_labels_tests text_labels_tests.cpp)
    target_link_libraries(vise_text_labels_tests PRIVATE vise::offline_core)
    vise_offline_warnings(vise_text_labels_tests)
    add_test(NAME vise.offline.core.text_labels COMMAND vise_text_labels_tests)
    set_tests_properties(vise.offline.core.text_labels PROPERTIES TIMEOUT 15)

    add_executable(vise_text_messages_tests text_messages_tests.cpp)
    target_link_libraries(vise_text_messages_tests PRIVATE vise::offline_core)
    vise_offline_warnings(vise_text_messages_tests)
    add_test(NAME vise.offline.core.text_messages COMMAND vise_text_messages_tests)
    # Every call walks the whole 4 MiB fake heap, word by word, a few times:
    # under a second in Release, but over 11 s in an MSVC Debug build.
    set_tests_properties(vise.offline.core.text_messages PROPERTIES TIMEOUT 60)

    add_executable(vise_code_locator_tests code_locator_tests.cpp)
    target_include_directories(vise_code_locator_tests PRIVATE "${CMAKE_CURRENT_BINARY_DIR}/$<CONFIG>")
    target_link_libraries(vise_code_locator_tests PRIVATE vise::offline_core)
    vise_offline_warnings(vise_code_locator_tests)
    add_test(NAME vise.offline.core.code_locator COMMAND vise_code_locator_tests)
    set_tests_properties(vise.offline.core.code_locator PROPERTIES TIMEOUT 15)

    add_executable(vise_near_hook_tests near_hook_tests.cpp)
    target_link_libraries(vise_near_hook_tests PRIVATE vise::offline_core)
    vise_offline_warnings(vise_near_hook_tests)
    add_test(NAME vise.offline.core.near_hook COMMAND vise_near_hook_tests)
    # 50 install/uninstall cycles, each suspending the process's other threads
    # and waiting for a hooked call: 7-14 s in Debug on 1-2 CPUs, up to 38 s
    # when other processes keep them busy, so leave room for slow CI runners.
    set_tests_properties(vise.offline.core.near_hook PROPERTIES TIMEOUT 120)

    add_executable(vise_fiber_scheduler_tests fiber_scheduler_tests.cpp)
    target_link_libraries(vise_fiber_scheduler_tests PRIVATE vise::offline_core)
    vise_offline_warnings(vise_fiber_scheduler_tests)
    add_test(NAME vise.offline.core.fibers COMMAND vise_fiber_scheduler_tests)
    set_tests_properties(vise.offline.core.fibers PROPERTIES TIMEOUT 15)

    add_executable(vise_fault_guard_tests fault_guard_tests.cpp)
    target_link_libraries(vise_fault_guard_tests PRIVATE vise::offline_core)
    vise_offline_warnings(vise_fault_guard_tests)
    add_test(NAME vise.offline.core.fault_guard COMMAND vise_fault_guard_tests)
    set_tests_properties(vise.offline.core.fault_guard PROPERTIES TIMEOUT 15)

    add_executable(vise_sorted_table_tests sorted_table_tests.cpp)
    target_link_libraries(vise_sorted_table_tests PRIVATE vise::offline_core)
    vise_offline_warnings(vise_sorted_table_tests)
    add_test(NAME vise.offline.core.sorted_table COMMAND vise_sorted_table_tests)
    set_tests_properties(vise.offline.core.sorted_table PROPERTIES TIMEOUT 15)

    add_executable(vise_native_stub_tests native_stub_tests.cpp)
    target_link_libraries(vise_native_stub_tests PRIVATE vise::offline_core)
    vise_offline_warnings(vise_native_stub_tests)
    add_test(NAME vise.offline.core.native_stub COMMAND vise_native_stub_tests)
    set_tests_properties(vise.offline.core.native_stub PROPERTIES TIMEOUT 15)

    add_executable(vise_hardening_regression_tests hardening_regression_tests.cpp)
    target_link_libraries(vise_hardening_regression_tests PRIVATE vise::offline_core ${CMAKE_DL_LIBS})
    vise_offline_warnings(vise_hardening_regression_tests)
    add_test(NAME vise.offline.hardening_regression COMMAND vise_hardening_regression_tests)
    set_tests_properties(vise.offline.hardening_regression PROPERTIES TIMEOUT 15)

    if(TARGET vise_linux_preload_portable)
        add_executable(vise_runtime_stress_tests runtime_stress_tests.cpp)
        target_link_libraries(vise_runtime_stress_tests PRIVATE
            vise::offline_core
            vise::sdk_cpp
            vise::linux_preload_portable
        )
    else()
        add_executable(vise_runtime_stress_tests
            runtime_stress_tests.cpp
            "${PROJECT_SOURCE_DIR}/adapters/linux_preload/proc_maps_parser.cpp"
            "${PROJECT_SOURCE_DIR}/adapters/linux_preload/linux_pdata_scanner.cpp"
            "${PROJECT_SOURCE_DIR}/adapters/linux_preload/linux_inline_hook.cpp"
        )
        target_include_directories(vise_runtime_stress_tests PRIVATE
            "${PROJECT_SOURCE_DIR}/adapters/linux_preload"
        )
        target_link_libraries(vise_runtime_stress_tests PRIVATE
            vise::offline_core
            vise::sdk_cpp
        )
    endif()
    vise_offline_warnings(vise_runtime_stress_tests)
    add_test(NAME vise.offline.core.runtime_stress COMMAND vise_runtime_stress_tests)
    set_tests_properties(vise.offline.core.runtime_stress PROPERTIES TIMEOUT 20)

    add_executable(vise_sdk_game_helpers_tests sdk_game_helpers_tests.cpp)
    target_link_libraries(vise_sdk_game_helpers_tests PRIVATE vise::sdk_cpp)
    if(MSVC)
        target_compile_options(vise_sdk_game_helpers_tests PRIVATE /W4 /WX /permissive- /utf-8)
    else()
        target_compile_options(vise_sdk_game_helpers_tests PRIVATE -Wall -Wextra -Wpedantic -Werror)
    endif()
    add_test(NAME vise.offline.sdk_game_helpers COMMAND vise_sdk_game_helpers_tests)
    set_tests_properties(vise.offline.sdk_game_helpers PROPERTIES TIMEOUT 15)
endif()

if(TARGET hello_asi)
    add_library(vise_rejected_fixture SHARED rejected_fixture.cpp)
    target_link_libraries(vise_rejected_fixture PRIVATE vise::sdk)
    set_target_properties(vise_rejected_fixture PROPERTIES
        PREFIX ""
        OUTPUT_NAME "rejected"
        SUFFIX ".asi"
    )
    vise_offline_warnings(vise_rejected_fixture)

    add_library(vise_c_abi_fixture SHARED c_abi_fixture.c)
    target_link_libraries(vise_c_abi_fixture PRIVATE vise::sdk)
    set_target_properties(vise_c_abi_fixture PROPERTIES PREFIX "" OUTPUT_NAME "c-abi" SUFFIX ".asi")
    vise_offline_warnings(vise_c_abi_fixture)

    add_library(vise_missing_export_fixture SHARED missing_export_fixture.c)
    target_link_libraries(vise_missing_export_fixture PRIVATE vise::sdk)
    set_target_properties(vise_missing_export_fixture PROPERTIES
        PREFIX ""
        OUTPUT_NAME "missing-export"
        SUFFIX ".asi"
    )
    vise_offline_warnings(vise_missing_export_fixture)

    add_library(vise_incompatible_abi_fixture SHARED incompatible_abi_fixture.cpp)
    target_link_libraries(vise_incompatible_abi_fixture PRIVATE vise::sdk)
    set_target_properties(vise_incompatible_abi_fixture PROPERTIES
        PREFIX ""
        OUTPUT_NAME "incompatible-abi"
        SUFFIX ".asi"
    )
    vise_offline_warnings(vise_incompatible_abi_fixture)

    add_library(vise_incompatible_minor_fixture SHARED incompatible_minor_fixture.c)
    target_link_libraries(vise_incompatible_minor_fixture PRIVATE vise::sdk)
    set_target_properties(vise_incompatible_minor_fixture PROPERTIES
        PREFIX ""
        OUTPUT_NAME "incompatible-minor"
        SUFFIX ".asi"
    )
    vise_offline_warnings(vise_incompatible_minor_fixture)

    add_library(vise_ui_fixture SHARED ui_fixture.cpp)
    target_link_libraries(vise_ui_fixture PRIVATE vise::sdk_cpp)
    set_target_properties(vise_ui_fixture PROPERTIES
        PREFIX ""
        OUTPUT_NAME "ui-fixture"
        SUFFIX ".asi"
    )
    vise_offline_warnings(vise_ui_fixture)

    add_library(vise_fault_init_fixture SHARED fault_init_fixture.cpp)
    target_link_libraries(vise_fault_init_fixture PRIVATE vise::sdk_cpp)
    set_target_properties(vise_fault_init_fixture PROPERTIES
        PREFIX ""
        OUTPUT_NAME "fault-init"
        SUFFIX ".asi"
    )
    vise_offline_warnings(vise_fault_init_fixture)

    add_library(vise_fault_tick_fixture SHARED fault_tick_fixture.cpp)
    target_link_libraries(vise_fault_tick_fixture PRIVATE vise::sdk_cpp)
    set_target_properties(vise_fault_tick_fixture PROPERTIES
        PREFIX ""
        OUTPUT_NAME "fault-tick"
        SUFFIX ".asi"
    )
    vise_offline_warnings(vise_fault_tick_fixture)

    add_library(vise_hook_fixture SHARED hook_fixture.cpp)
    target_link_libraries(vise_hook_fixture PRIVATE vise::sdk_cpp)
    set_target_properties(vise_hook_fixture PROPERTIES
        PREFIX ""
        OUTPUT_NAME "hook-fixture"
        SUFFIX ".asi"
    )
    vise_offline_warnings(vise_hook_fixture)

    file(GENERATE OUTPUT "${CMAKE_CURRENT_BINARY_DIR}/$<CONFIG>/fixtures.hpp" CONTENT [=[
#pragma once
constexpr auto hello_fixture = u8R"vise($<TARGET_FILE:hello_asi>)vise";
constexpr auto rejected_fixture = u8R"vise($<TARGET_FILE:vise_rejected_fixture>)vise";
constexpr auto c_fixture = u8R"vise($<TARGET_FILE:vise_c_abi_fixture>)vise";
constexpr auto missing_export_fixture = u8R"vise($<TARGET_FILE:vise_missing_export_fixture>)vise";
constexpr auto incompatible_abi_fixture = u8R"vise($<TARGET_FILE:vise_incompatible_abi_fixture>)vise";
constexpr auto incompatible_minor_fixture = u8R"vise($<TARGET_FILE:vise_incompatible_minor_fixture>)vise";
constexpr auto ui_fixture = u8R"vise($<TARGET_FILE:vise_ui_fixture>)vise";
constexpr auto hook_fixture = u8R"vise($<TARGET_FILE:vise_hook_fixture>)vise";
]=])

    add_executable(vise_offline_smoke main.cpp)
    target_include_directories(vise_offline_smoke PRIVATE "${CMAKE_CURRENT_BINARY_DIR}/$<CONFIG>")
    target_link_libraries(vise_offline_smoke PRIVATE vise::offline_core ${CMAKE_DL_LIBS})
    add_dependencies(vise_offline_smoke
        hello_asi
        vise_rejected_fixture
        vise_c_abi_fixture
        vise_missing_export_fixture
        vise_incompatible_abi_fixture
        vise_incompatible_minor_fixture
        vise_ui_fixture
    )
    vise_offline_warnings(vise_offline_smoke)

    if(BUILD_TESTING)
        add_test(NAME vise.offline.hello_asi COMMAND vise_offline_smoke)
        add_test(NAME vise.offline.c_abi COMMAND vise_offline_smoke c_abi)
        add_test(NAME vise.offline.diagnostics COMMAND vise_offline_smoke diagnostics)
        add_test(NAME vise.offline.ui_fixture COMMAND vise_offline_smoke ui_fixture)
        set_tests_properties(
            vise.offline.hello_asi
            vise.offline.c_abi
            vise.offline.diagnostics
            vise.offline.ui_fixture
            PROPERTIES TIMEOUT 15
        )

        add_executable(vise_plugin_manager_tests plugin_manager_tests.cpp)
        target_include_directories(vise_plugin_manager_tests PRIVATE "${CMAKE_CURRENT_BINARY_DIR}/$<CONFIG>")
        target_link_libraries(vise_plugin_manager_tests PRIVATE vise::offline_core ${CMAKE_DL_LIBS})
        add_dependencies(vise_plugin_manager_tests
            hello_asi
            vise_c_abi_fixture
            vise_missing_export_fixture
            vise_incompatible_abi_fixture
            vise_hook_fixture
        )
        vise_offline_warnings(vise_plugin_manager_tests)
        add_test(NAME vise.offline.plugin_manager COMMAND vise_plugin_manager_tests)
        set_tests_properties(vise.offline.plugin_manager PROPERTIES TIMEOUT 15)

        foreach(generation IN ITEMS old new fault)
            set(fixture vise_reload_${generation}_fixture)
            add_library(${fixture} SHARED reload_fixture.cpp)
            target_link_libraries(${fixture} PRIVATE vise::sdk_cpp)
            target_compile_definitions(${fixture} PRIVATE VISE_RELOAD_VERSION="${generation}")
            if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
                target_link_options(${fixture} PRIVATE -Wl,--hash-style=both)
            endif()
            vise_offline_warnings(${fixture})
        endforeach()
        target_compile_definitions(vise_reload_fault_fixture PRIVATE VISE_RELOAD_FAULT)
        file(GENERATE OUTPUT "${CMAKE_CURRENT_BINARY_DIR}/$<CONFIG>/reload_fixtures.hpp" CONTENT [=[
#pragma once
constexpr auto reload_old = u8R"vise($<TARGET_FILE:vise_reload_old_fixture>)vise";
constexpr auto reload_new = u8R"vise($<TARGET_FILE:vise_reload_new_fixture>)vise";
constexpr auto reload_fault = u8R"vise($<TARGET_FILE:vise_reload_fault_fixture>)vise";
]=])
        target_sources(vise_plugin_manager_tests PRIVATE plugin_reload_tests.cpp)
        add_dependencies(vise_plugin_manager_tests
            vise_reload_old_fixture vise_reload_new_fixture vise_reload_fault_fixture vise_rejected_fixture
        )
        foreach(scenario IN ITEMS swap settle recovery hardening)
            add_test(NAME vise.offline.plugin_reload.${scenario}
                     COMMAND vise_plugin_manager_tests ${scenario})
            set_tests_properties(vise.offline.plugin_reload.${scenario} PROPERTIES TIMEOUT 15)
        endforeach()

        file(GENERATE OUTPUT "${CMAKE_CURRENT_BINARY_DIR}/$<CONFIG>/fault_isolation_config.hpp" CONTENT [=[
#pragma once
constexpr auto hello_fixture = u8R"vise($<TARGET_FILE:hello_asi>)vise";
constexpr auto fault_init_fixture = u8R"vise($<TARGET_FILE:vise_fault_init_fixture>)vise";
constexpr auto fault_tick_fixture = u8R"vise($<TARGET_FILE:vise_fault_tick_fixture>)vise";
]=])

        add_executable(vise_fault_isolation_tests fault_isolation_tests.cpp)
        target_include_directories(vise_fault_isolation_tests PRIVATE "${CMAKE_CURRENT_BINARY_DIR}/$<CONFIG>")
        target_link_libraries(vise_fault_isolation_tests PRIVATE vise::offline_core ${CMAKE_DL_LIBS})
        add_dependencies(vise_fault_isolation_tests
            hello_asi
            vise_fault_init_fixture
            vise_fault_tick_fixture
        )
        vise_offline_warnings(vise_fault_isolation_tests)
        add_test(NAME vise.offline.fault_isolation COMMAND vise_fault_isolation_tests)
        set_tests_properties(vise.offline.fault_isolation PROPERTIES TIMEOUT 15)
    endif()
endif()

if(WIN32 AND BUILD_TESTING AND TARGET vise_ui_fixture)
    file(GENERATE OUTPUT "${CMAKE_CURRENT_BINARY_DIR}/$<CONFIG>/dx12_overlay_test_config.hpp" CONTENT [=[
#pragma once
constexpr auto ui_fixture_path = u8R"vise($<TARGET_FILE:vise_ui_fixture>)vise";
]=])

    add_executable(vise_dx12_overlay_tests dx12_overlay_tests.cpp)
    target_include_directories(vise_dx12_overlay_tests PRIVATE "${CMAKE_CURRENT_BINARY_DIR}/$<CONFIG>")
    target_link_libraries(vise_dx12_overlay_tests PRIVATE vise::dx12_overlay user32)
    add_dependencies(vise_dx12_overlay_tests vise_ui_fixture)
    vise_offline_warnings(vise_dx12_overlay_tests)
    add_test(NAME vise.offline.dx12_overlay COMMAND vise_dx12_overlay_tests)
    set_tests_properties(vise.offline.dx12_overlay PROPERTIES TIMEOUT 30)

    add_executable(vise_vtable_hook_tests vtable_hook_tests.cpp)
    target_include_directories(vise_vtable_hook_tests PRIVATE "${CMAKE_CURRENT_BINARY_DIR}/$<CONFIG>")
    target_link_libraries(vise_vtable_hook_tests PRIVATE vise::dx12_overlay user32)
    add_dependencies(vise_vtable_hook_tests vise_ui_fixture)
    vise_offline_warnings(vise_vtable_hook_tests)
    add_test(NAME vise.offline.dx12_vtable_hook COMMAND vise_vtable_hook_tests)
    set_tests_properties(vise.offline.dx12_vtable_hook PROPERTIES TIMEOUT 30)

    add_executable(vise_dx12_discovery_tests dx12_discovery_tests.cpp)
    target_link_libraries(vise_dx12_discovery_tests PRIVATE vise::dx12_overlay user32)
    vise_offline_warnings(vise_dx12_discovery_tests)
    add_test(NAME vise.offline.dx12_discovery COMMAND vise_dx12_discovery_tests)
    set_tests_properties(vise.offline.dx12_discovery PROPERTIES TIMEOUT 30)

    if(VISE_ENABLE_IMGUI_OVERLAY)
        add_executable(vise_dx12_imgui_overlay_tests dx12_imgui_overlay_tests.cpp)
        target_compile_definitions(vise_dx12_imgui_overlay_tests PRIVATE
            "VISE_IMAGE_TEST_ROOT=\"${PROJECT_SOURCE_DIR}/docs/assets\"")
        target_include_directories(vise_dx12_imgui_overlay_tests PRIVATE "${CMAKE_CURRENT_BINARY_DIR}/$<CONFIG>")
        target_link_libraries(vise_dx12_imgui_overlay_tests PRIVATE vise::dx12_overlay user32)
        add_dependencies(vise_dx12_imgui_overlay_tests vise_ui_fixture)
        vise_offline_warnings(vise_dx12_imgui_overlay_tests)
        add_test(NAME vise.offline.dx12_imgui_overlay COMMAND vise_dx12_imgui_overlay_tests)
        set_tests_properties(vise.offline.dx12_imgui_overlay PROPERTIES TIMEOUT 30)
    endif()
endif()

if(WIN32 AND BUILD_TESTING AND TARGET vise_adapter_xinput1_4 AND TARGET vise_core_dll AND TARGET hello_asi)
    add_library(vise_slow_boot_core_fixture SHARED slow_boot_core_fixture.cpp)
    target_include_directories(vise_slow_boot_core_fixture PRIVATE "${PROJECT_SOURCE_DIR}/core/include")
    target_compile_definitions(vise_slow_boot_core_fixture PRIVATE VISE_BUILDING_CORE_DLL)
    target_link_libraries(vise_slow_boot_core_fixture PRIVATE vise::sdk)
    vise_offline_warnings(vise_slow_boot_core_fixture)

    set(vise_adapter_boot_config_content [=[
#pragma once
constexpr auto adapter_xinput_path = u8R"vise($<TARGET_FILE:vise_adapter_xinput1_4>)vise";
constexpr auto core_dll_path = u8R"vise($<TARGET_FILE:vise_core_dll>)vise";
constexpr auto hello_fixture = u8R"vise($<TARGET_FILE:hello_asi>)vise";
constexpr auto c_fixture = u8R"vise($<TARGET_FILE:vise_c_abi_fixture>)vise";
constexpr auto missing_export_fixture = u8R"vise($<TARGET_FILE:vise_missing_export_fixture>)vise";
constexpr auto slow_boot_core_fixture = u8R"vise($<TARGET_FILE:vise_slow_boot_core_fixture>)vise";
]=])
    if(TARGET vise_luau_plugin)
        string(APPEND vise_adapter_boot_config_content [=[
#define VISE_HAS_LUAU_FIXTURE 1
constexpr auto luau_fixture = u8R"vise($<TARGET_FILE:vise_luau_plugin>)vise";
]=])
    endif()
    file(GENERATE OUTPUT "${CMAKE_CURRENT_BINARY_DIR}/$<CONFIG>/adapter_boot_config.hpp"
        CONTENT "${vise_adapter_boot_config_content}")

    add_executable(vise_adapter_boot_tests adapter_boot_tests.cpp)
    target_include_directories(vise_adapter_boot_tests PRIVATE "${CMAKE_CURRENT_BINARY_DIR}/$<CONFIG>")
    target_link_libraries(vise_adapter_boot_tests PRIVATE vise::offline_core)
    add_dependencies(vise_adapter_boot_tests
        vise_adapter_xinput1_4
        vise_core_dll
        hello_asi
        vise_c_abi_fixture
        vise_missing_export_fixture
        vise_slow_boot_core_fixture
    )
    if(TARGET vise_luau_plugin)
        add_dependencies(vise_adapter_boot_tests vise_luau_plugin)
    endif()
    vise_offline_warnings(vise_adapter_boot_tests)
    add_test(NAME vise.offline.adapter_boot COMMAND vise_adapter_boot_tests)
    set_tests_properties(vise.offline.adapter_boot PROPERTIES TIMEOUT 20)
endif()

if(VISE_BUILD_LUAU_TESTS)
    if(NOT BUILD_TESTING)
        message(FATAL_ERROR "VISE_BUILD_LUAU_TESTS requires BUILD_TESTING")
    endif()
    add_subdirectory(luau)
endif()
