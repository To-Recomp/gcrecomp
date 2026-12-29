cmake_minimum_required(VERSION 3.20)
project(gcrecomp VERSION 0.1.0 LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_C_STANDARD 17)
set(CMAKE_C_STANDARD_REQUIRED ON)

# =============================================================================
# gcrecomp — GameCube Static Recompilation Toolkit
#
# This CMake file builds the reusable toolkit libraries and tools.
# Game-specific projects link against these as static libraries.
#
# Targets:
#   gcrecomp_runtime    — CPU context, memory, function table, OS HLE
#   gcrecomp_gx         — GX graphics (TEV, textures, D3D11 backend)
#   gcrecomp_audio      — DSP ADPCM decoder, voice mixer
#   gcrecomp_input      — Controller input (keyboard, XInput)
#   (overlay)           — the settings overlay is the separate To-Recomp/overlay project, found next to this checkout
#   gcrecomp_recompiler — PPC → C static recompiler tool (when available)
# =============================================================================

if(WIN32)
    add_definitions(-DNOMINMAX -DWIN32_LEAN_AND_MEAN -D_CRT_SECURE_NO_WARNINGS)
endif()

# Build options
option(GCRECOMP_BUILD_TOOLS "Build recompiler tools" ON)
option(GCRECOMP_BUILD_RUNTIME "Build the game runtime libraries" ON)
option(GCRECOMP_BUILD_EXAMPLE "Build the example launcher" ON)
option(GCRECOMP_FETCH_SDL3 "Download and build SDL3 with FetchContent instead of using an installed one" OFF)
option(GCRECOMP_OVERLAY "Build with the settings overlay (the To-Recomp/overlay checkout at GCRECOMP_OVERLAY_DIR)" ON)
# Unit tests (CTest): on when gcrecomp is the top-level project, off when it is added as a subdirectory.
if(CMAKE_SOURCE_DIR STREQUAL CMAKE_CURRENT_SOURCE_DIR)
    option(GCRECOMP_BUILD_TESTS "Build the unit tests" ON)
else()
    option(GCRECOMP_BUILD_TESTS "Build the unit tests" OFF)
endif()

# ===========================================================================
# Runtime Library: Links with recompiled game code
# ===========================================================================
if(GCRECOMP_BUILD_RUNTIME)
    # Core runtime (CPU context, memory, OS HLE)
    add_library(gcrecomp_runtime STATIC
        src/runtime/ppc_context.cpp
        src/runtime/memory.cpp
        src/runtime/spr.cpp
        src/runtime/func_table.cpp
        src/runtime/rel_modules.cpp
        src/runtime/diagnostics.cpp
        src/runtime/interrupts.cpp
        src/runtime/patches.cpp
        src/os/os_funcs.cpp
        src/os/yaz0.cpp
        src/os/rarc.cpp
        src/os/ai_funcs.cpp
        src/os/ar_funcs.cpp
        src/os/dsp_interface.cpp
        src/os/card_image.cpp
        src/os/card_funcs.cpp
        src/os/card_tools.cpp
        src/os/dvd_funcs.cpp
        src/os/hollywood.cpp
        src/os/ios.cpp
        src/os/ios_devices.cpp
        src/os/gx_funcs.cpp
        src/os/pad_funcs.cpp
        src/os/wpad_funcs.cpp
        src/os/thread_funcs.cpp
        src/os/threads.cpp
        src/os/vi.cpp
        src/os/rel.cpp
    )
    target_include_directories(gcrecomp_runtime PUBLIC include)
    find_package(Threads REQUIRED)
    target_link_libraries(gcrecomp_runtime PUBLIC Threads::Threads)
    if(WIN32)
        target_link_libraries(gcrecomp_runtime PUBLIC winmm)  # timeBeginPeriod
    endif()
    target_link_libraries(gcrecomp_runtime PUBLIC gcrecomp_audio)

    # GX Graphics (D3D11 backend)
    add_library(gcrecomp_gx STATIC
        src/gx/gx_core.cpp
        src/gx/gx_tev.cpp
        src/gx/gx_texture.cpp
        src/gx/gx_texobj.cpp
        src/gx/gx_vertex.cpp
        src/gx/gx_matrix.cpp
        src/gx/gx_display_list.cpp
        src/gx/d3d11/d3d11_backend.cpp
        src/gx/d3d11/d3d11_shaders.cpp
    )
    target_include_directories(gcrecomp_gx PUBLIC include)
    # The D3D11, XAudio2 and XInput import libraries come with MSVC and MinGW but not with Zig's package (a cross build
    # with packaging/zig-toolchain.cmake): link what the toolchain has. The GP renderer and the SDL3 sinks do not use them,
    # and a static library's unused members pull in nothing.
    function(gcrecomp_link_if_found target)
        foreach(lib ${ARGN})
            find_library(GCRECOMP_WINLIB_${lib} ${lib})
            if(GCRECOMP_WINLIB_${lib})
                target_link_libraries(${target} PRIVATE ${lib})
            endif()
        endforeach()
    endfunction()
    if(WIN32)
        gcrecomp_link_if_found(gcrecomp_gx d3d11 d3dcompiler dxgi)
    endif()

    # Audio (DSP ADPCM + mixer)
    add_library(gcrecomp_audio STATIC
        src/audio/dsp_decoder.cpp
        src/audio/audio_mixer.cpp
        src/audio/audio_system.cpp
        src/audio/audio_sink.cpp
        src/audio/wav_sink.cpp
        src/audio/ax_hle.cpp
        src/audio/audio_interface.cpp
        src/audio/sdl_sink.cpp
    )
    target_include_directories(gcrecomp_audio PUBLIC include)
    if(WIN32)
        gcrecomp_link_if_found(gcrecomp_audio xaudio2)
    endif()

    # Input (keyboard + XInput)
    add_library(gcrecomp_input STATIC
        src/input/input_system.cpp
        src/input/pad_mapping.cpp
    )
    target_include_directories(gcrecomp_input PUBLIC include)
    if(WIN32)
        gcrecomp_link_if_found(gcrecomp_input xinput)
    endif()

    # SDL3 (audio output and the GP window/GL context). Resolved, in order, from:
    #   1. FetchContent, when -DGCRECOMP_FETCH_SDL3=ON (CI, or no system SDL3);
    #   2. find_package(SDL3 CONFIG) (vcpkg, SDL3 release archives, distro cmake packages);
    #   3. pkg-config (sdl3.pc).
    # Whatever is found is exposed as the INTERFACE target gcrecomp_sdl3.
    if(GCRECOMP_FETCH_SDL3)
        include(FetchContent)
        set(SDL_SHARED OFF CACHE BOOL "" FORCE)
        set(SDL_STATIC ON CACHE BOOL "" FORCE)
        set(SDL_TEST_LIBRARY OFF CACHE BOOL "" FORCE)
        set(SDL_TESTS OFF CACHE BOOL "" FORCE)
        set(SDL_EXAMPLES OFF CACHE BOOL "" FORCE)
        FetchContent_Declare(SDL3
            GIT_REPOSITORY https://github.com/libsdl-org/SDL.git
            GIT_TAG release-3.2.28
            GIT_SHALLOW TRUE)
        FetchContent_MakeAvailable(SDL3)
        set(GCRECOMP_SDL3_TARGET SDL3::SDL3-static)
    else()
        find_package(SDL3 CONFIG QUIET)
        if(TARGET SDL3::SDL3)
            set(GCRECOMP_SDL3_TARGET SDL3::SDL3)
        elseif(TARGET SDL3::SDL3-shared)
            set(GCRECOMP_SDL3_TARGET SDL3::SDL3-shared)
        else()
            find_package(PkgConfig QUIET)
            if(PkgConfig_FOUND)
                pkg_check_modules(SDL3_PC QUIET IMPORTED_TARGET sdl3)
                if(SDL3_PC_FOUND)
                    set(GCRECOMP_SDL3_TARGET PkgConfig::SDL3_PC)
                endif()
            endif()
        endif()
    endif()
    if(GCRECOMP_SDL3_TARGET)
        add_library(gcrecomp_sdl3 INTERFACE)
        target_link_libraries(gcrecomp_sdl3 INTERFACE ${GCRECOMP_SDL3_TARGET})
        # Audio output through SDL3 (the null sink is always available).
        target_compile_definitions(gcrecomp_audio PRIVATE GCRECOMP_HAVE_SDL3)
        target_link_libraries(gcrecomp_audio PUBLIC gcrecomp_sdl3)
        # GP: consumes the GX command stream written by the recompiled SDK and draws it with OpenGL 3.3.
        # The GL entry points are loaded at run time through SDL_GL_GetProcAddress (src/gp/gl_loader.*),
        # so no libGL / opengl32 is linked.
        add_library(gcrecomp_gp STATIC
            src/gp/gp.cpp
            src/gp/bench.cpp
            src/gp/bench_rip.cpp
            src/gp/async_stdio.cpp
            src/gp/gp_parser.cpp src/gp/gp_guard.cpp src/gp/gp_pipeline.cpp src/gp/gp_queue.cpp
            src/gp/lighting.cpp
            src/gp/gl_renderer.cpp
            src/gp/window_thread.cpp
            src/gp/gl_loader.cpp
            src/gp/input.cpp
            src/gp/input_script.cpp
            src/gp/efb_copy.cpp
            src/gp/efb_gpu_copy.cpp
            src/gp/gp_decode.cpp
            src/gp/diag.cpp
            src/gp/gp_record.cpp
            src/gp/png.cpp
            src/gp/gecko.cpp
            src/gp/movie_filter.cpp
            src/gp/ffmpeg_cmd.cpp
            src/gp/runtime_features.cpp
            src/gp/sysstats.cpp
            src/settings/settings.cpp
            src/settings/toml_edit.cpp
        )
        target_include_directories(gcrecomp_gp PUBLIC include)
        target_include_directories(gcrecomp_gp PRIVATE src/os)  # card_image.h: the exit of a close request nobody answers waits for the card writes
        # Replays a GP stream recording (GP_RECORD) without the game: tools/gp_replay.cpp.
        add_executable(gp_replay tools/gp_replay.cpp)
        target_include_directories(gp_replay PRIVATE include)
        target_link_libraries(gp_replay PRIVATE gcrecomp_gp gcrecomp_runtime)
        # The texture decoders live in gcrecomp_gx.
        target_link_libraries(gcrecomp_gp PUBLIC gcrecomp_gx gcrecomp_sdl3)

        # The settings overlay is the To-Recomp/overlay project: console-agnostic, it reads the game's recomplauncher.json
        # to know what to show and edit. It is found next to this checkout (or at GCRECOMP_OVERLAY_DIR) and built with the
        # SDL3 found above; without it the runtime builds with no overlay (GCRECOMP_NO_OVERLAY).
        set(GCRECOMP_OVERLAY_DIR "${CMAKE_CURRENT_SOURCE_DIR}/../overlay" CACHE PATH "Path to the To-Recomp/overlay checkout")
        if(GCRECOMP_OVERLAY AND EXISTS ${GCRECOMP_OVERLAY_DIR}/CMakeLists.txt)
            if(NOT TARGET torecomp_sdl3)
                add_library(torecomp_sdl3 ALIAS gcrecomp_sdl3)
            endif()
            set(TOREC_OVERLAY_TESTS OFF CACHE BOOL "" FORCE)
            set(TOREC_OVERLAY_UI ON CACHE BOOL "" FORCE)
            add_subdirectory(${GCRECOMP_OVERLAY_DIR} overlay EXCLUDE_FROM_ALL)
            target_sources(gcrecomp_gp PRIVATE src/gp/overlay_host.cpp)
            target_link_libraries(gcrecomp_gp PUBLIC torecomp_overlay gcrecomp_audio)
        else()
            if(GCRECOMP_OVERLAY)
                message(STATUS "No overlay at ${GCRECOMP_OVERLAY_DIR}: building without the settings overlay")
            endif()
            target_compile_definitions(gcrecomp_gp PUBLIC GCRECOMP_NO_OVERLAY)
        endif()
        if(GCRECOMP_BUILD_TESTS)
            enable_testing()
            add_executable(gcrecomp_input_tests tests/input_tests.cpp)
            target_include_directories(gcrecomp_input_tests PRIVATE include src/gp)
            target_link_libraries(gcrecomp_input_tests PRIVATE gcrecomp_gp gcrecomp_runtime)
            add_test(NAME input COMMAND gcrecomp_input_tests)
            add_executable(input_script_test tests/input_script_test.cpp)
            target_include_directories(input_script_test PRIVATE include src/gp)
            target_link_libraries(input_script_test PRIVATE gcrecomp_gp gcrecomp_runtime)
            add_test(NAME input_script COMMAND input_script_test ${CMAKE_CURRENT_SOURCE_DIR}/tools/input-scripts)
            add_executable(gp_decode_test tests/gp_decode_test.cpp)
            target_include_directories(gp_decode_test PRIVATE src/gp)
            target_link_libraries(gp_decode_test PRIVATE gcrecomp_gp)
            add_test(NAME gp_decode_test COMMAND gp_decode_test)
            add_executable(window_thread_test tests/window_thread_test.cpp src/gp/window_thread.cpp)
            target_include_directories(window_thread_test PRIVATE src/gp)
            target_link_libraries(window_thread_test PRIVATE gcrecomp_sdl3)
            add_test(NAME window_thread COMMAND window_thread_test)
            # Needs a GL context: SDL_VIDEO_DRIVER=offscreen ./gp_render_check (not run by ctest).
            add_executable(gp_render_check tests/gp_render_check.cpp)
            target_include_directories(gp_render_check PRIVATE src/gp)
            target_link_libraries(gp_render_check PRIVATE gcrecomp_gp gcrecomp_runtime)
            # The capture keys on a real window: SDL_VIDEO_DRIVER=offscreen ./features_check (not run by ctest; needs ffmpeg for the video part).
            add_executable(features_check tests/features_check.cpp)
            target_include_directories(features_check PRIVATE src/gp src/os)
            target_link_libraries(features_check PRIVATE gcrecomp_gp gcrecomp_runtime)
            # The vertex shader's transform against the parser's (GCRECOMP_GPU_XFORM): SDL_VIDEO_DRIVER=offscreen ./gp_xform_check (not run by ctest).
            add_executable(gp_xform_check tests/gp_xform_check.cpp)
            target_include_directories(gp_xform_check PRIVATE src/gp)
            target_link_libraries(gp_xform_check PRIVATE gcrecomp_gp gcrecomp_runtime)
        endif()
    else()
        message(STATUS "SDL3 not found: gcrecomp_gp (GP renderer) is not built")
    endif()
endif()

# Unit tests (no display, no disc): ctest or build/tests/efb_copy_test
include(CTest)
if(BUILD_TESTING)
    add_executable(frame_pacing_test tests/frame_pacing_test.cpp)
    target_include_directories(frame_pacing_test PRIVATE src/gp)
    add_test(NAME frame_pacing COMMAND frame_pacing_test)
    add_executable(efb_copy_test tests/efb_copy_test.cpp src/gp/efb_copy.cpp src/gx/gx_texture.cpp)
    target_include_directories(efb_copy_test PRIVATE include src/gp)
    add_test(NAME efb_copy COMMAND efb_copy_test)
    add_executable(efb_gpu_copy_test tests/efb_gpu_copy_test.cpp src/gp/efb_gpu_copy.cpp)
    target_include_directories(efb_gpu_copy_test PRIVATE include src/gp)
    add_test(NAME efb_gpu_copy COMMAND efb_gpu_copy_test)
    add_executable(texture_variants_test tests/texture_variants_test.cpp)
    target_include_directories(texture_variants_test PRIVATE src/gp)
    add_test(NAME texture_variants COMMAND texture_variants_test)
    add_executable(efb_copy_golden_test tests/efb_copy_golden_test.cpp src/gp/efb_copy.cpp src/gx/gx_texture.cpp)
    target_include_directories(efb_copy_golden_test PRIVATE include src/gp)
    add_test(NAME efb_copy_golden COMMAND efb_copy_golden_test)
    add_executable(diag_test tests/diag_test.cpp src/gp/diag.cpp src/gp/efb_copy.cpp src/gp/gp_decode.cpp src/gx/gx_texture.cpp)
    target_include_directories(diag_test PRIVATE include src/gp)
    add_test(NAME diag COMMAND diag_test)
    add_executable(settings_test tests/settings_test.cpp src/settings/settings.cpp src/settings/toml_edit.cpp)
    target_include_directories(settings_test PRIVATE include src/settings)
    add_test(NAME settings COMMAND settings_test)
endif()

# ===========================================================================
# Unit tests
# ===========================================================================
if(GCRECOMP_BUILD_TESTS AND GCRECOMP_BUILD_RUNTIME)
    enable_testing()
    add_executable(test_threads tests/test_threads.cpp)
    target_link_libraries(test_threads PRIVATE gcrecomp_runtime)
    add_test(NAME threads COMMAND test_threads)
    set_tests_properties(threads PROPERTIES TIMEOUT 60)
    add_executable(memory_stamp_test tests/memory_stamp_test.cpp)
    target_link_libraries(memory_stamp_test PRIVATE gcrecomp_runtime)
    add_test(NAME memory_stamp COMMAND memory_stamp_test)
    add_executable(spr_test tests/spr_test.cpp)
    target_link_libraries(spr_test PRIVATE gcrecomp_runtime)
    add_test(NAME spr COMMAND spr_test)
    add_executable(memory_mem2_test tests/memory_mem2_test.cpp)
    target_link_libraries(memory_mem2_test PRIVATE gcrecomp_runtime)
    add_test(NAME memory_mem2 COMMAND memory_mem2_test)
    add_executable(wpad_test tests/wpad_test.cpp)
    target_link_libraries(wpad_test PRIVATE gcrecomp_runtime)
    add_test(NAME wpad COMMAND wpad_test)
    add_test(NAME wpad_no_extension COMMAND wpad_test none)
    add_executable(ios_test tests/ios_test.cpp)
    target_link_libraries(ios_test PRIVATE gcrecomp_runtime)
    add_test(NAME ios COMMAND ios_test)
endif()

# ===========================================================================
# Tests (no display, no disc): ctest --test-dir build
# ===========================================================================
option(GCRECOMP_BUILD_TESTS "Build the unit tests" ON)
if(GCRECOMP_BUILD_TESTS AND GCRECOMP_BUILD_RUNTIME)
    enable_testing()
    add_executable(gcrecomp_audio_tests tests/audio_tests.cpp)
    target_link_libraries(gcrecomp_audio_tests PRIVATE gcrecomp_audio)
    add_test(NAME audio COMMAND gcrecomp_audio_tests)
    add_executable(gcrecomp_ai_hle_tests tests/ai_hle_tests.cpp)
    target_link_libraries(gcrecomp_ai_hle_tests PRIVATE gcrecomp_runtime gcrecomp_audio)
    add_test(NAME ai_hle COMMAND gcrecomp_ai_hle_tests)
    add_executable(gcrecomp_dsp_tests tests/dsp_tests.cpp)
    target_link_libraries(gcrecomp_dsp_tests PRIVATE gcrecomp_runtime)
    add_test(NAME dsp COMMAND gcrecomp_dsp_tests)
    add_executable(gcrecomp_ax_tests tests/ax_tests.cpp)
    target_link_libraries(gcrecomp_ax_tests PRIVATE gcrecomp_audio)
    add_test(NAME ax COMMAND gcrecomp_ax_tests)
    # Manual probe of the host audio sink (not run by ctest): see tools/audio_probe/main.cpp.
    add_executable(gcrecomp_audio_probe tools/audio_probe/main.cpp)
    target_link_libraries(gcrecomp_audio_probe PRIVATE gcrecomp_audio)
endif()

# ===========================================================================
# Recompiler Tools: DOL parser, PPC disassembler, symbol map, DOL info
# ===========================================================================
if(GCRECOMP_BUILD_TOOLS)
    # Static library for shared tool code (DOL parser, disassembler, CFG, codegen, symbols)
    # Includes REL + Yaz0 from src/os so the recompiler can take a REL input.
    add_library(gcrecomp_tools STATIC
        tools/recompiler/dol_parser.cpp
        tools/recompiler/ppc_disasm.cpp
        tools/recompiler/cfg_builder.cpp
        tools/recompiler/ppc_to_c.cpp
        tools/recompiler/symbol_map.cpp
        tools/recompiler/pointer_discovery.cpp
        tools/recompiler/rel_recomp.cpp
        src/os/rel.cpp
        src/os/yaz0.cpp
    )
    target_include_directories(gcrecomp_tools PUBLIC include)

    # DOL Info utility
    add_executable(gcrecomp_dol_info
        tools/dol_info/main.cpp
    )
    target_link_libraries(gcrecomp_dol_info PRIVATE gcrecomp_tools)
    target_include_directories(gcrecomp_dol_info PRIVATE include)

    # Static Recompiler (PPC -> C)
    add_executable(gcrecomp_recompiler
        tools/recompiler/main.cpp
    )
    target_link_libraries(gcrecomp_recompiler PRIVATE gcrecomp_tools)
    target_include_directories(gcrecomp_recompiler PRIVATE include)
    if(GCRECOMP_BUILD_TESTS)
        enable_testing()
        add_executable(recompiler_rc_test tests/recompiler_rc_test.cpp)
        target_link_libraries(recompiler_rc_test PRIVATE gcrecomp_tools)
        add_test(NAME recompiler_rc COMMAND recompiler_rc_test)
        add_executable(pointer_discovery_test tests/pointer_discovery_test.cpp)
        target_link_libraries(pointer_discovery_test PRIVATE gcrecomp_tools)
        add_test(NAME pointer_discovery COMMAND pointer_discovery_test)
        add_executable(rel_recomp_test tests/rel_recomp_test.cpp)
        target_link_libraries(rel_recomp_test PRIVATE gcrecomp_tools)
        target_include_directories(rel_recomp_test PRIVATE tests)
        add_test(NAME rel_recomp COMMAND rel_recomp_test)
        if(GCRECOMP_BUILD_RUNTIME)
            # REL modules (docs/REL_MODULES.md): a synthetic module is written by rel_synth_gen, recompiled by
            # gcrecomp_recompiler, and the generated code is linked into a test that plays OSLink at two addresses.
            set(REL_SYNTH_DIR ${CMAKE_CURRENT_BINARY_DIR}/rel_synth)
            add_executable(rel_synth_gen tests/rel_synth_gen.cpp)
            target_include_directories(rel_synth_gen PRIVATE tests)
            add_custom_command(
                OUTPUT ${REL_SYNTH_DIR}/synth.rel
                COMMAND ${CMAKE_COMMAND} -E make_directory ${REL_SYNTH_DIR}
                COMMAND rel_synth_gen ${REL_SYNTH_DIR}/synth.rel
                DEPENDS rel_synth_gen tests/rel_synth.h)
            set(REL_SYNTH_SOURCES
                ${REL_SYNTH_DIR}/rel_synth_0000.cpp
                ${REL_SYNTH_DIR}/rel_synth_register.cpp)
            add_custom_command(
                OUTPUT ${REL_SYNTH_SOURCES} ${REL_SYNTH_DIR}/rel_synth.h ${REL_SYNTH_DIR}/recomp_common.h
                COMMAND gcrecomp_recompiler --rel ${REL_SYNTH_DIR}/synth.rel --rel-name synth
                        --output ${REL_SYNTH_DIR} --project test --funcs-per-file 1000
                DEPENDS gcrecomp_recompiler ${REL_SYNTH_DIR}/synth.rel)
            add_executable(rel_module_test tests/rel_module_test.cpp ${REL_SYNTH_SOURCES})
            target_include_directories(rel_module_test PRIVATE include tests ${REL_SYNTH_DIR})
            target_link_libraries(rel_module_test PRIVATE gcrecomp_runtime)
            add_test(NAME rel_module COMMAND rel_module_test)
            # Floating-point / paired-single semantics of the emitted code: the generator runs the emitter at
            # build time, the test compiles and runs the result.
            add_executable(ps_semantics_gen tests/ps_semantics_gen.cpp)
            target_link_libraries(ps_semantics_gen PRIVATE gcrecomp_tools)
            add_custom_command(
                OUTPUT ${CMAKE_CURRENT_BINARY_DIR}/ps_semantics.inc
                COMMAND ps_semantics_gen ${CMAKE_CURRENT_BINARY_DIR}/ps_semantics.inc
                DEPENDS ps_semantics_gen tests/ps_semantics_cases.h)
            add_executable(ps_semantics_test tests/ps_semantics_test.cpp ${CMAKE_CURRENT_BINARY_DIR}/ps_semantics.inc)
            target_include_directories(ps_semantics_test PRIVATE include tests ${CMAKE_CURRENT_BINARY_DIR})
            target_link_libraries(ps_semantics_test PRIVATE gcrecomp_runtime)
            add_test(NAME ps_semantics COMMAND ps_semantics_test)
            add_executable(ppc_fma_test tests/ppc_fma_test.cpp)
            target_include_directories(ppc_fma_test PRIVATE include)
            target_link_libraries(ppc_fma_test PRIVATE gcrecomp_runtime)
            add_test(NAME ppc_fma COMMAND ppc_fma_test)
            # ppc-diff: the code the recompiler emits against a reference CPU (Unicorn), see tools/ppc-diff/README.md.
            # Needs a vectors file (tools/ppc-diff/gen_vectors.py), so it only builds when one is given.
            set(GCRECOMP_PPC_DIFF_VECTORS "" CACHE FILEPATH "Vectors file for the ppc_diff differential test")
            if(GCRECOMP_PPC_DIFF_VECTORS)
                add_executable(ppc_diff_gen tools/ppc-diff/ppc_diff_gen.cpp)
                target_link_libraries(ppc_diff_gen PRIVATE gcrecomp_tools)
                add_custom_command(
                    OUTPUT ${CMAKE_CURRENT_BINARY_DIR}/ppc_diff_cases.inc
                    COMMAND ppc_diff_gen ${GCRECOMP_PPC_DIFF_VECTORS} ${CMAKE_CURRENT_BINARY_DIR}/ppc_diff_cases.inc
                    DEPENDS ppc_diff_gen ${GCRECOMP_PPC_DIFF_VECTORS})
                add_executable(ppc_diff_run tools/ppc-diff/ppc_diff_run.cpp ${CMAKE_CURRENT_BINARY_DIR}/ppc_diff_cases.inc)
                target_include_directories(ppc_diff_run PRIVATE include ${CMAKE_CURRENT_BINARY_DIR})
                target_link_libraries(ppc_diff_run PRIVATE gcrecomp_runtime)
                add_test(NAME ppc_diff COMMAND ppc_diff_run)
            endif()
        endif()
    endif()
endif()

# ===========================================================================
# Example Launcher (shows how to use gcrecomp in a game project). It uses the D3D11 gx backend, so it is
# Windows-only; on other platforms it does not link (the backend is empty).
# ===========================================================================
if(GCRECOMP_BUILD_EXAMPLE AND GCRECOMP_BUILD_RUNTIME AND WIN32)
    add_executable(gcrecomp_example
        src/example/main.cpp
    )
    target_link_libraries(gcrecomp_example PRIVATE
        gcrecomp_runtime gcrecomp_gx gcrecomp_audio gcrecomp_input
    )
    target_include_directories(gcrecomp_example PRIVATE include)
    if(WIN32)
        target_link_libraries(gcrecomp_example PRIVATE d3d11 d3dcompiler dxgi)
    endif()
endif()

# ===========================================================================
# Unit tests (no display, no disc): cmake -DGCRECOMP_BUILD_TESTS=ON, then ctest
# ===========================================================================
if(GCRECOMP_BUILD_TESTS)
    enable_testing()
    add_executable(test_gp_lighting tests/test_gp_lighting.cpp src/gp/lighting.cpp)
    target_include_directories(test_gp_lighting PRIVATE src/gp)
    add_test(NAME gp_lighting COMMAND test_gp_lighting)
    add_executable(gp_gpu_mode_test tests/gp_gpu_mode_test.cpp)
    target_include_directories(gp_gpu_mode_test PRIVATE src/gp)
    add_test(NAME gp_gpu_mode COMMAND gp_gpu_mode_test)
    add_executable(gp_lighting_golden_test tests/gp_lighting_golden_test.cpp src/gp/lighting.cpp)
    target_include_directories(gp_lighting_golden_test PRIVATE src/gp)
    if(NOT MSVC)
        target_compile_options(gp_lighting_golden_test PRIVATE -ffp-contract=off)
    endif()
    add_test(NAME gp_lighting_golden COMMAND gp_lighting_golden_test)
    add_executable(card_image_test tests/card_image_test.cpp src/os/card_image.cpp)
    target_include_directories(card_image_test PRIVATE src/os)
    add_test(NAME card_image COMMAND card_image_test)
    add_executable(card_tools_test tests/card_tools_test.cpp src/os/card_tools.cpp src/os/card_image.cpp)
    target_include_directories(card_tools_test PRIVATE src/os)
    add_test(NAME card_tools COMMAND card_tools_test)
    # The pure parts of the player features (docs/FEATURES.md): no window, no game.
    add_executable(sysstats_test tests/sysstats_test.cpp src/gp/sysstats.cpp)
    target_include_directories(sysstats_test PRIVATE src/gp)
    add_test(NAME sysstats COMMAND sysstats_test)
    add_executable(png_test tests/png_test.cpp src/gp/png.cpp)
    target_include_directories(png_test PRIVATE src/gp)
    add_test(NAME png COMMAND png_test)
    add_executable(gecko_test tests/gecko_test.cpp src/gp/gecko.cpp)
    target_include_directories(gecko_test PRIVATE src/gp)
    add_test(NAME gecko COMMAND gecko_test)
    add_executable(movie_filter_test tests/movie_filter_test.cpp src/gp/movie_filter.cpp)
    target_include_directories(movie_filter_test PRIVATE src/gp)
    add_test(NAME movie_filter COMMAND movie_filter_test)
    add_executable(ffmpeg_cmd_test tests/ffmpeg_cmd_test.cpp src/gp/ffmpeg_cmd.cpp)
    target_include_directories(ffmpeg_cmd_test PRIVATE src/gp)
    add_test(NAME ffmpeg_cmd COMMAND ffmpeg_cmd_test)
    add_executable(card_gci tools/card_gci.cpp src/os/card_image.cpp)
    target_include_directories(card_gci PRIVATE src/os)
    find_package(Python3 COMPONENTS Interpreter)
    if(Python3_FOUND)
        add_test(NAME card_gci COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/card_gci_test.py $<TARGET_FILE:card_gci> ${CMAKE_SOURCE_DIR}/tools/card-check.py)
        add_test(NAME save_to_gci COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/save_to_gci_test.py ${CMAKE_SOURCE_DIR}/tools/save-to-gci.py)
        add_test(NAME brsar_match COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/brsar_match_test.py ${CMAKE_SOURCE_DIR}/tools/brsar-match.py)
        set_tests_properties(brsar_match PROPERTIES SKIP_RETURN_CODE 77)
        add_test(NAME script_from_log COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/script_from_log_test.py ${CMAKE_SOURCE_DIR}/tools/script-from-log.py)
    endif()
    if(GCRECOMP_BUILD_RUNTIME)
        # Parser and vertex decoder against a recording renderer: no SDL, GL or disc.
        add_executable(gp_parser_test tests/gp_parser_test.cpp src/gp/gp_record.cpp src/gp/gp_parser.cpp src/gp/gp_guard.cpp src/gp/gp_pipeline.cpp src/gp/gp_queue.cpp src/gp/lighting.cpp src/gp/diag.cpp src/gp/efb_copy.cpp src/gp/gp_decode.cpp src/gx/gx_texture.cpp)
        target_include_directories(gp_parser_test PRIVATE include src/gp)
        target_link_libraries(gp_parser_test PRIVATE gcrecomp_runtime)
        add_test(NAME gp_parser COMMAND gp_parser_test)
        # The parser's vertex output, bit for bit (random formats, XF state and draws; checksum recorded before the decode loop was specialised).
        add_executable(gp_vertex_golden_test tests/gp_vertex_golden_test.cpp src/gp/gp_record.cpp src/gp/gp_parser.cpp src/gp/gp_guard.cpp src/gp/gp_pipeline.cpp src/gp/gp_queue.cpp src/gp/lighting.cpp src/gp/diag.cpp src/gp/efb_copy.cpp src/gp/gp_decode.cpp src/gx/gx_texture.cpp)
        target_include_directories(gp_vertex_golden_test PRIVATE include src/gp)
        target_link_libraries(gp_vertex_golden_test PRIVATE gcrecomp_runtime)
        if(NOT MSVC)
            target_compile_options(gp_vertex_golden_test PRIVATE -ffp-contract=off)
        endif()
        add_test(NAME gp_vertex_golden COMMAND gp_vertex_golden_test)
        add_executable(gp_pipeline_test tests/gp_pipeline_test.cpp src/gp/gp_pipeline.cpp src/gp/gp_queue.cpp)
        target_include_directories(gp_pipeline_test PRIVATE include src/gp)
        find_package(Threads REQUIRED)
        target_link_libraries(gp_pipeline_test PRIVATE Threads::Threads)
        add_test(NAME gp_pipeline COMMAND gp_pipeline_test)
        add_executable(gp_threaded_order_test tests/gp_threaded_order_test.cpp src/gp/gp_record.cpp src/gp/gp_parser.cpp src/gp/gp_guard.cpp src/gp/gp_pipeline.cpp src/gp/gp_queue.cpp src/gp/lighting.cpp src/gp/diag.cpp src/gp/efb_copy.cpp src/gp/gp_decode.cpp src/gx/gx_texture.cpp)
        target_include_directories(gp_threaded_order_test PRIVATE include src/gp)
        target_link_libraries(gp_threaded_order_test PRIVATE gcrecomp_runtime Threads::Threads)
        add_test(NAME gp_threaded_order COMMAND gp_threaded_order_test)
        add_executable(card_hle_test tests/card_hle_test.cpp)
        target_link_libraries(card_hle_test PRIVATE gcrecomp_runtime)
        add_test(NAME card_hle COMMAND card_hle_test)
        add_executable(dvd_hle_test tests/dvd_hle_test.cpp)
        target_link_libraries(dvd_hle_test PRIVATE gcrecomp_runtime)
        add_test(NAME dvd_hle COMMAND dvd_hle_test)
        add_executable(os_sound_mode_test tests/os_sound_mode_test.cpp)
        target_link_libraries(os_sound_mode_test PRIVATE gcrecomp_runtime)
        add_test(NAME os_sound_mode COMMAND os_sound_mode_test)
        add_executable(os_tv_format_test tests/os_tv_format_test.cpp)
        target_link_libraries(os_tv_format_test PRIVATE gcrecomp_runtime)
        add_test(NAME os_tv_format COMMAND os_tv_format_test)
        add_executable(os_arena_test tests/os_arena_test.cpp)
        target_link_libraries(os_arena_test PRIVATE gcrecomp_runtime)
        add_test(NAME os_arena COMMAND os_arena_test)
        add_executable(patches_test tests/patches_test.cpp)
        target_link_libraries(patches_test PRIVATE gcrecomp_runtime)
        add_test(NAME patches COMMAND patches_test)
    endif()
endif()
