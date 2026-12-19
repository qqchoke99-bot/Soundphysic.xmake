# Host test suite. Portable engine sources are compiled straight into the tests so
# the same code the mod ships is what gets exercised on the build machine.
# Android-only pieces (preloader ABI, FMOD) are replaced by tests/host_shim and by
# the fake FMOD runtime, which defines the real mangled FMOD symbols.

set(SPZR_TEST_DEFS SPZR_HOST_TEST AL_LIBTYPE_STATIC AL_ALEXT_PROTOTYPES)
set(SPZR_TEST_INCLUDES
    ${CMAKE_CURRENT_SOURCE_DIR}/../src
    ${CMAKE_CURRENT_SOURCE_DIR}/../include
    ${CMAKE_CURRENT_SOURCE_DIR}/../vendor/openal-soft-full/include
    ${CMAKE_CURRENT_SOURCE_DIR}/../vendor/openal-soft-full/fmt-11.2.0/include
    ${CMAKE_CURRENT_SOURCE_DIR}/host_shim)
if(SPZR_NEWER_SUPPORT)
    list(APPEND SPZR_TEST_DEFS SPZR_NEWER_SUPPORT=1)
    list(APPEND SPZR_TEST_INCLUDES ${CMAKE_CURRENT_SOURCE_DIR}/../newer-support)
endif()

add_library(spzr_test_support STATIC
    ../src/bedrock/InlineHook.cpp
    ../src/bedrock/SignatureResolver.cpp
    ../src/bedrock/FeatureState.cpp
    ../src/spr/AcousticEvaluator.cpp
    ../src/diag/DiagLog.cpp)
target_include_directories(spzr_test_support PUBLIC ${SPZR_TEST_INCLUDES})
target_compile_definitions(spzr_test_support PUBLIC ${SPZR_TEST_DEFS} FMT_HEADER_ONLY=1)
target_link_libraries(spzr_test_support PUBLIC dl pthread)

function(spzr_add_test name)
    add_executable(${name} ${name}.cpp)
    target_link_libraries(${name} PRIVATE spzr_test_support)
    add_test(NAME ${name} COMMAND ${name})
endfunction()

spzr_add_test(signature_resolver_gap_test)
spzr_add_test(anchor_fallback_test)
spzr_add_test(diag_log_test)
spzr_add_test(detour_test)
if(CMAKE_SYSTEM_PROCESSOR MATCHES "^(x86_64|AMD64)$" AND CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    target_compile_options(detour_test PRIVATE -fcf-protection=none -fno-stack-protector)
endif()
spzr_add_test(arm64_reloc_test)
spzr_add_test(arm64_real_prologue_test)
spzr_add_test(acoustic_port_test)
spzr_add_test(config_port_test)
spzr_add_test(environment_probe_test)
spzr_add_test(send_smoothing_test)
spzr_add_test(environment_raycast_test)
spzr_add_test(spp_stage1_test)
spzr_add_test(spp_reflection_measurement_test)
spzr_add_test(spp_diffuse_scatter_test)
spzr_add_test(air_absorption_test)
spzr_add_test(room_modes_test)
spzr_add_test(corner_aperture_test)
spzr_add_test(wedge_diffraction_test)
spzr_add_test(sound_visualization_test)
target_sources(sound_visualization_test PRIVATE ../src/bedrock/BedrockBlockWorld.cpp)
spzr_add_test(spp_separate_reverb_test)
spzr_add_test(permeation_probe_test)
target_sources(permeation_probe_test PRIVATE ../src/bedrock/BedrockBlockWorld.cpp)
spzr_add_test(java_world_snapshot_wire_test)
spzr_add_test(java_snapshot_mailbox_test)
spzr_add_test(java_sound_event_wire_test)
spzr_add_test(voxel_shape_ray_test)
spzr_add_test(partial_door_world_adapter_test)
target_sources(partial_door_world_adapter_test PRIVATE ../src/bedrock/BedrockBlockWorld.cpp)
spzr_add_test(shape_dda_differential_test)
target_sources(shape_dda_differential_test PRIVATE ../src/bedrock/BedrockBlockWorld.cpp)
spzr_add_test(block_shape_boxes_test)
spzr_add_test(world_geometry_watchdog_test)
target_sources(world_geometry_watchdog_test PRIVATE ../src/bedrock/BedrockBlockWorld.cpp)
spzr_add_test(directional_room_controller_test)
spzr_add_test(empty_world_hold_test)
spzr_add_test(acoustic_permission_test)
target_sources(spp_stage1_test PRIVATE ../src/bedrock/BedrockBlockWorld.cpp)
spzr_add_test(block_materials_test)
spzr_add_test(openal_echo_eligibility_test)
spzr_add_test(feature_state_test)
spzr_add_test(adaptive_ray_budget_test)
spzr_add_test(wet_occlusion_test)
spzr_add_test(room_ray_budget_test)
spzr_add_test(corner_sound_path_test)
spzr_add_test(source_reflection_paths_test)
spzr_add_test(source_reflection_mix_test)
spzr_add_test(source_ray_budget_test)
spzr_add_test(source_scheduling_test)
spzr_add_test(reflection_motion_guard_test)
spzr_add_test(reflection_material_test)
spzr_add_test(rt_reflection_direction_test)
spzr_add_test(ray_master_persistence_test)
spzr_add_test(bedrock_world_adapter_test)
spzr_add_test(launcher_symbol_test)
spzr_add_test(segment_clip_test)
spzr_add_test(hrtf_spatializer_test)

# The launcher symbol test needs the mangled-name accessors from the launcher TU.
target_sources(launcher_symbol_test PRIVATE ../src/launcher/LauncherMenu.cpp)
target_compile_definitions(launcher_symbol_test PRIVATE SPZR_HOST_TEST)

# Isolated Newer Support (1.26.60+) signature, vtable-pair, StateVectorComponent
# auto-decoder, and package-identity suite: always compiled with SPZR_NEWER_SUPPORT=1
# so both OG and Newer Support host runs verify 1.26.60+ correctness.
add_executable(newer_support_2660_test
    newer_support_2660_test.cpp
    ../src/bedrock/InlineHook.cpp
    ../src/bedrock/SignatureResolver.cpp
    ../src/bedrock/FeatureState.cpp
    ../src/launcher/LauncherMenu.cpp
    ../src/diag/DiagLog.cpp)
target_include_directories(newer_support_2660_test PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/../newer-support
    ${CMAKE_CURRENT_SOURCE_DIR}/../src
    ${CMAKE_CURRENT_SOURCE_DIR}/../include
    ${CMAKE_CURRENT_SOURCE_DIR}/../vendor/openal-soft-full/include
    ${CMAKE_CURRENT_SOURCE_DIR}/../vendor/openal-soft-full/fmt-11.2.0/include
    ${CMAKE_CURRENT_SOURCE_DIR}/host_shim)
target_compile_definitions(newer_support_2660_test PRIVATE
    SPZR_NEWER_SUPPORT=1 SPZR_HOST_TEST AL_LIBTYPE_STATIC AL_ALEXT_PROTOTYPES FMT_HEADER_ONLY=1)
target_link_libraries(newer_support_2660_test PRIVATE dl pthread)
add_test(NAME newer_support_2660_test COMMAND newer_support_2660_test)

# Namespace-safe libfmod.so lookup cascade (RTLD_NOLOAD -> full-path dlopen ->
# in-memory ELF PT_DYNAMIC hash walk). Always compiled for Newer Support.
add_executable(fmod_lookup_test fmod_lookup_test.cpp)
target_include_directories(fmod_lookup_test PRIVATE ${SPZR_TEST_INCLUDES})
target_compile_definitions(fmod_lookup_test PRIVATE SPZR_NEWER_SUPPORT=1)
target_link_libraries(fmod_lookup_test PRIVATE dl pthread)
add_test(NAME fmod_lookup_test COMMAND fmod_lookup_test)

# The Bedrock world adapter is portable but pulls in the game-side snapshot code.
target_sources(bedrock_world_adapter_test PRIVATE ../src/bedrock/BedrockBlockWorld.cpp)

# OpenAL Soft backed tests: loopback rendering needs the vendored runtime plus the
# real bridge/EFX TUs, driven through the fake FMOD runtime.
# The fake FMOD runtime mimics libfmod.so: it exports the mangled FMOD symbols so
# the code under test can dlsym them exactly as it does on device.
add_library(fake_fmod SHARED fake_fmod_runtime.cpp)
target_include_directories(fake_fmod PRIVATE ${SPZR_TEST_INCLUDES})
target_compile_definitions(fake_fmod PRIVATE ${SPZR_TEST_DEFS})
set_target_properties(fake_fmod PROPERTIES OUTPUT_NAME fmod)

foreach(al_test fmod_openal_efx_bridge_test fmod_source_occlusion_test
                openal_soft_efx_effects_test openal_soft_efx_loopback_test
                efx_reverb_audible_test efx_gate_lifecycle_integration_test
                per_source_render_test per_source_early_efx_test aux_send_count_test
                channel_tap_wiring_test
                android14_safety_test
                acoustic_balance_and_forest_test
                occlusion_and_doppler_test
                reverb_30s_and_echo_tail_test
                reverb_pitch_tracking_test
                rt_audio_reflection_test
                rt_reflection_slot_render_test
                aperture_occlusion_test
                chord_room_geometry_test
                decay_hf_limit_test
                streaming_disc_toggle_test
                core_stability_test)
    add_executable(${al_test} ${al_test}.cpp
        ../src/audio/FmodMasterEfxBridge.cpp
        ../src/audio/FmodSourceOcclusion.cpp
        ../src/audio/OpenAlSoftEfx.cpp
        ../src/audio/PushSourceRenderer.cpp
        ../src/audio/FmodChannelTap.cpp
        ../src/audio/FmodSourceTap.cpp)
    target_include_directories(${al_test} PRIVATE ${SPZR_TEST_INCLUDES})
    target_compile_definitions(${al_test} PRIVATE ${SPZR_TEST_DEFS})
    # fmt is header-only here: the real mod compiles the same SPZR_LOG* macros against
    # the vendored fmt that OpenAL Soft ships, so the host tests do too instead of
    # silently falling back to printf. Untyped arguments must fail to compile on the
    # build machine, exactly as they do on device.
    target_include_directories(${al_test} PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/../vendor/openal-soft-full/fmt-11.2.0/include)
    target_compile_definitions(${al_test} PRIVATE FMT_HEADER_ONLY=1)
    target_link_libraries(${al_test} PRIVATE spzr_test_support OpenAL dl pthread m)
    # The FMOD tests dlopen("libfmod.so") and resolve the real mangled FMOD symbols
    # out of it, so the fake runtime is shipped as a shared library next to them.
    set_target_properties(${al_test} PROPERTIES BUILD_RPATH "$<TARGET_FILE_DIR:fake_fmod>")
    if(al_test STREQUAL "per_source_render_test")
        foreach(mode silent wet cap hrtf hrtf_level hrtf_wet hrtf_nowet)
            add_test(NAME ${al_test}_${mode} COMMAND ${al_test} ${mode})
            set_tests_properties(${al_test}_${mode} PROPERTIES ENVIRONMENT
                "LD_LIBRARY_PATH=$<TARGET_FILE_DIR:fake_fmod>:${CMAKE_BINARY_DIR}/vendor/openal-soft-full")
        endforeach()
    elseif(al_test STREQUAL "efx_reverb_audible_test")
        foreach(mode wired dry open nofeed menugate menugate-off)
            add_test(NAME ${al_test}_${mode} COMMAND ${al_test} ${mode})
            set_tests_properties(${al_test}_${mode} PROPERTIES ENVIRONMENT
                "LD_LIBRARY_PATH=$<TARGET_FILE_DIR:fake_fmod>:${CMAKE_BINARY_DIR}/vendor/openal-soft-full")
        endforeach()
    elseif(al_test STREQUAL "efx_gate_lifecycle_integration_test")
        foreach(mode core tail)
            add_test(NAME ${al_test}_${mode} COMMAND ${al_test} ${mode})
            set_tests_properties(${al_test}_${mode} PROPERTIES ENVIRONMENT
                "LD_LIBRARY_PATH=$<TARGET_FILE_DIR:fake_fmod>:${CMAKE_BINARY_DIR}/vendor/openal-soft-full")
        endforeach()
    else()
        add_test(NAME ${al_test} COMMAND ${al_test})
        set_tests_properties(${al_test} PROPERTIES ENVIRONMENT
            "LD_LIBRARY_PATH=$<TARGET_FILE_DIR:fake_fmod>:${CMAKE_BINARY_DIR}/vendor/openal-soft-full")
    endif()
endforeach()

target_sources(android14_safety_test PRIVATE ../src/bedrock/BedrockBlockWorld.cpp)
target_sources(core_stability_test PRIVATE
    ../src/bedrock/BedrockBlockWorld.cpp
    ../src/launcher/LauncherMenu.cpp)
