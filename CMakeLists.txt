cmake_minimum_required(VERSION 3.24)
project(xsx_emulator LANGUAGES CXX RC)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

set(CMAKE_RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")
set(CMAKE_LIBRARY_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")
set(CMAKE_ARCHIVE_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/lib")

if(MSVC)
    add_compile_options("$<$<COMPILE_LANGUAGE:CXX>:/W4;/permissive-;/EHsc;/utf-8>")
    add_compile_definitions(UNICODE _UNICODE NOMINMAX WIN32_LEAN_AND_MEAN _CRT_SECURE_NO_WARNINGS _WIN32_WINNT=0x0A00 _DISABLE_CONSTEXPR_MUTEX_CONSTRUCTOR)
endif()

add_library(xsx_core SHARED
    src/common/logger.cpp
    src/common/telemetry.cpp
    src/common/pe_inspect.cpp
    src/common/audio_engine.cpp
    src/common/vfs_sandbox.cpp
)
target_include_directories(xsx_core PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/src")
target_compile_definitions(xsx_core PRIVATE XSX_CORE_EXPORTS)

set(XSX_WINSDK_INCLUDE_DXC "C:/Program Files (x86)/Windows Kits/10/Include/10.0.26100.0/um")
if(NOT EXISTS "${XSX_WINSDK_INCLUDE_DXC}/dxcapi.h")
    file(GLOB XSX_WINSDK_INCLUDES "C:/Program Files (x86)/Windows Kits/10/Include/10.0.*/um")
    list(SORT XSX_WINSDK_INCLUDES ORDER DESCENDING)
    list(GET XSX_WINSDK_INCLUDES 0 XSX_WINSDK_INCLUDE_DXC)
endif()

option(XSX_ENABLE_TRACE_OP "Enable hot-path CommandList TraceOp diagnostics" OFF)

find_package(Python3 COMPONENTS Interpreter REQUIRED)

set(XSX_GENERATED_DIR "${CMAKE_BINARY_DIR}/generated")
set(XSX_COMPILER_FINGERPRINT_HDR "${XSX_GENERATED_DIR}/xsx_compiler_fingerprint.h")
set(XSX_COMPILER_FINGERPRINT_INPUTS
    "${CMAKE_CURRENT_SOURCE_DIR}/src/shader/dxbc_container.h"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/shader/dxbc_container.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/shader/scarlett_root_abi.h"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/shader/scarlett_root_abi.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/shader/gfx10_isa_tables.inl"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/shader/rdna2_decoder.h"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/shader/rdna2_decoder.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/shader/ssa_ir.h"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/shader/ssa_ir.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/shader/wave64_classifier.h"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/shader/wave64_classifier.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/shader/hlsl_emitter.h"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/shader/hlsl_emitter.cpp"
)
add_custom_command(
    OUTPUT "${XSX_COMPILER_FINGERPRINT_HDR}"
    COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/src/tools/gen_compiler_hash.py"
            "${XSX_COMPILER_FINGERPRINT_HDR}" ${XSX_COMPILER_FINGERPRINT_INPUTS}
    DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/src/tools/gen_compiler_hash.py" ${XSX_COMPILER_FINGERPRINT_INPUTS}
    COMMENT "Generating deterministic xsx_compiler_fingerprint.h"
    VERBATIM
)
add_custom_target(xsx_compiler_fingerprint_gen DEPENDS "${XSX_COMPILER_FINGERPRINT_HDR}")

add_library(xsx_shader STATIC
    src/shader/dxbc_container.cpp
    src/shader/rdna2_decoder.cpp
    src/shader/llvm_isa_diff.cpp
    src/shader/ssa_ir.cpp
    src/shader/wave64_classifier.cpp
    src/shader/hlsl_emitter.cpp
    src/shader/rdna2_interpreter.cpp
    src/shader/dxc_compiler.cpp
    src/shader/scarlett_root_abi.cpp
    src/shader/shader_cache.cpp
    src/shader/shader_corpus.cpp
    src/shader/shader_recompiler.cpp
    src/shims/xcrdapi/decompression.cpp
    "${XSX_COMPILER_FINGERPRINT_HDR}"
)
add_dependencies(xsx_shader xsx_compiler_fingerprint_gen)
target_include_directories(xsx_shader PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/src" "${XSX_WINSDK_INCLUDE_DXC}" "${XSX_GENERATED_DIR}")
target_link_libraries(xsx_shader PUBLIC xsx_core)

# DirectX 12 Agility SDK 1.614.1 (D3D12SDKVersion = 614) fuer natives SM 6.6 Bindless & Wave64 ohne Admin-Rechte (DEC-045)
set(XSX_AGILITY_NUPKG "${CMAKE_BINARY_DIR}/_deps/agility_sdk/Microsoft.Direct3D.D3D12.1.614.1.nupkg")
set(XSX_AGILITY_EXTRACT_DIR "${CMAKE_BINARY_DIR}/_deps/agility_sdk/extracted")
set(XSX_AGILITY_OUT_DIR "${CMAKE_RUNTIME_OUTPUT_DIRECTORY}/D3D12")
if(NOT EXISTS "${XSX_AGILITY_OUT_DIR}/D3D12Core.dll")
    file(MAKE_DIRECTORY "${CMAKE_BINARY_DIR}/_deps/agility_sdk" "${XSX_AGILITY_OUT_DIR}")
    if(NOT EXISTS "${XSX_AGILITY_NUPKG}")
        message(STATUS "Downloading Microsoft.Direct3D.D3D12 1.614.1 NuGet package...")
        file(DOWNLOAD
            "https://www.nuget.org/api/v2/package/Microsoft.Direct3D.D3D12/1.614.1"
            "${XSX_AGILITY_NUPKG}"
            EXPECTED_HASH SHA256=9880aa91602dd51dd6cf7911a2bca7a2323513b15338573cde014b3356eeaff2
            TLS_VERIFY ON
        )
    endif()
    file(ARCHIVE_EXTRACT INPUT "${XSX_AGILITY_NUPKG}" DESTINATION "${XSX_AGILITY_EXTRACT_DIR}")
    file(COPY_FILE "${XSX_AGILITY_EXTRACT_DIR}/build/native/bin/x64/D3D12Core.dll" "${XSX_AGILITY_OUT_DIR}/D3D12Core.dll")
    file(COPY_FILE "${XSX_AGILITY_EXTRACT_DIR}/build/native/bin/x64/d3d12SDKLayers.dll" "${XSX_AGILITY_OUT_DIR}/d3d12SDKLayers.dll")
endif()

add_executable(xsx_shader_corpus_tool
    src/tools/shader_corpus_tool.cpp
)
target_link_libraries(xsx_shader_corpus_tool PRIVATE xsx_shader xsx_core)

add_executable(xsx_launcher
    src/loader/main.cpp
    src/loader/live_runner.cpp
    src/loader/veh_handler.cpp
)
target_link_libraries(xsx_launcher PRIVATE xsx_core dbghelp)

function(add_xsx_shim target_name output_name def_file)
    add_library(${target_name} SHARED ${ARGN} "${def_file}")
    set_target_properties(${target_name} PROPERTIES
        PREFIX ""
        OUTPUT_NAME "${output_name}"
        SUFFIX ".dll"
    )
    target_link_libraries(${target_name} PRIVATE xsx_core)
endfunction()

add_xsx_shim(shim_xmem xmem src/shims/xmem/xmem.def
    src/shims/xmem/xmem_shim.cpp
    src/shims/xmem/xmem_manager.cpp
    src/shims/xmem/zen_isa_patcher.cpp
)
target_link_libraries(shim_xmem PRIVATE onecore)

add_xsx_shim(shim_d3d12_xs d3d12_xs src/shims/d3d12_xs/d3d12_xs.def
    src/shims/d3d12_xs/d3d12_xs_shim.cpp
    src/shims/d3d12_xs/d3d12_xs_telemetry.cpp
    src/shims/d3d12_xs/d3d12_root_abi_bridge.cpp
    src/shims/d3d12_xs/d3d12_placed_heap_watch.cpp
    src/shims/d3d12_xs/d3d12_pso_allowlist.cpp
    src/shims/d3d12_xs/d3d12_pso_library.cpp
    src/shims/d3d12_xs/d3d12_input_upload.cpp
    src/shims/d3d12_xs/d3d12_guest_views.cpp
    src/shims/d3d12_xs/d3d12_rectlist_expander.cpp
    src/shims/d3d12_xs/d3d12_backbuffer_capture.cpp
    src/shims/d3d12_xs/gfx10_surface_layout.cpp
    src/shims/d3d12_xs/uma_texture_cache.cpp
    src/shims/d3d12_xs/d3d12_xs_wrappers.cpp
    src/shims/d3d12_xs/d3d12_untile_compute.cpp
)
if(XSX_ENABLE_TRACE_OP)
    target_compile_definitions(shim_d3d12_xs PRIVATE XSX_ENABLE_TRACE_OP=1)
endif()
target_link_libraries(shim_d3d12_xs PRIVATE xsx_shader)
add_xsx_shim(shim_xg_xs xg_xs src/shims/xg_xs/xg_xs.def
    src/shims/xg_xs/xg_xs_shim.cpp
    src/shims/xg_xs/xg_texture_computer.cpp
)
add_xsx_shim(shim_xcrdapi XCRDAPI src/shims/xcrdapi/xcrdapi.def
    src/shims/xcrdapi/xcrdapi_shim.cpp
    src/shims/xcrdapi/dstorage_runtime.cpp
    src/shims/xcrdapi/decompression.cpp
)
add_xsx_shim(shim_gameinput GameInput src/shims/gameinput/gameinput.def
    src/shims/gameinput/gameinput_shim.cpp
)
target_include_directories(shim_gameinput PRIVATE "${XSX_WINSDK_INCLUDE_DXC}")
add_custom_command(TARGET shim_gameinput POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E copy_if_different
        "$<TARGET_FILE:shim_gameinput>" "$<TARGET_FILE_DIR:shim_gameinput>/xsx_gi.dll")
add_xsx_shim(shim_chad chad src/shims/audio/chad.def
    src/shims/audio/chad_shim.cpp
)
add_xsx_shim(shim_xapu xapu src/shims/audio/xapu.def
    src/shims/audio/xapu_shim.cpp
)
add_xsx_shim(shim_acphal AcpHal src/shims/audio/acphal.def
    src/shims/audio/acphal_shim.cpp
)
add_xsx_shim(shim_xgameruntime xgameruntime src/shims/xgameruntime/xgameruntime.def
    src/shims/xgameruntime/xgameruntime_shim.cpp
    src/shims/xgameruntime/task_queue.cpp
    src/shims/xgameruntime/gamesave_provider.cpp
    src/shims/xgameruntime/providers.cpp
    src/shims/xgameruntime/profile_picker.cpp
    src/shims/xgameruntime/profile_picker.rc
)
target_link_libraries(shim_xgameruntime PRIVATE Xinput9_1_0)

add_xsx_shim(shim_httpclient libHttpClient.GDK src/shims/network/libHttpClient.GDK.def
    src/shims/network/httpclient_shim.cpp
)
add_custom_command(TARGET shim_httpclient POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E copy_if_different
        "$<TARGET_FILE:shim_httpclient>"
        "${CMAKE_RUNTIME_OUTPUT_DIRECTORY}/xsx_http.dll"
)

add_xsx_shim(shim_winhttp xsx_whp src/shims/network/winhttp.def
    src/shims/network/winhttp_shim.cpp
)

add_xsx_shim(shim_ws2 xsx_ws src/shims/network/ws2_32.def
    src/shims/network/ws2_shim.cpp
)

add_xsx_shim(shim_xbox_bvh_builder XboxBvhBuilder src/shims/middleware/XboxBvhBuilder.def
    src/shims/middleware/xbox_bvh_builder_shim.cpp
)
add_xsx_shim(shim_ffx_loader amd_fidelityfx_loader_xbox src/shims/middleware/amd_fidelityfx_loader_xbox.def
    src/shims/middleware/ffx_loader_shim.cpp
)

# Short-named alias copies in bin/ for in-RAM import overrides of colliding middleware DLLs (DEC-015).
add_custom_command(TARGET shim_xbox_bvh_builder POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E copy_if_different
        "$<TARGET_FILE:shim_xbox_bvh_builder>"
        "${CMAKE_RUNTIME_OUTPUT_DIRECTORY}/xsx_bvh.dll"
)
add_custom_command(TARGET shim_ffx_loader POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E copy_if_different
        "$<TARGET_FILE:shim_ffx_loader>"
        "${CMAKE_RUNTIME_OUTPUT_DIRECTORY}/xsx_ffx.dll"
)

enable_testing()

add_executable(xsx_xmem_test_target
    tests/xmem_unit_target.cpp
)
target_link_libraries(xsx_xmem_test_target PRIVATE xsx_core shim_xmem shim_xbox_bvh_builder)
add_test(NAME xsx_xmem_unit_test COMMAND xsx_xmem_test_target)

add_executable(xsx_xgr_test_target
    tests/xgameruntime_unit_target.cpp
)
target_link_libraries(xsx_xgr_test_target PRIVATE xsx_core shim_xmem shim_httpclient winhttp ws2_32)
add_test(NAME xsx_xgr_unit_test COMMAND xsx_xgr_test_target)

add_executable(xsx_xcrdapi_test_target
    tests/xcrdapi_unit_target.cpp
)
target_link_libraries(xsx_xcrdapi_test_target PRIVATE xsx_core shim_xmem shim_xcrdapi)
add_test(NAME xsx_xcrdapi_unit_test COMMAND xsx_xcrdapi_test_target)

add_executable(xsx_d3d12_xs_test_target
    tests/d3d12_xs_unit_target.cpp
)
target_link_libraries(xsx_d3d12_xs_test_target PRIVATE xsx_core shim_xmem shim_d3d12_xs shim_xg_xs)
add_test(NAME xsx_d3d12_xs_unit_test COMMAND xsx_d3d12_xs_test_target)

add_executable(xsx_shader_test_target
    tests/shader_unit_target.cpp
    tests/shader_diff_oracle_tests.cpp
    tests/shader_graphics_golden_tests.cpp
    tests/d3d12_xs_binding_oracle_tests.cpp
    tests/d3d12_xs_pkt20_tests.cpp
    tests/d3d12_xs_pkt21_tests.cpp
    tests/d3d12_xs_pkt22_tests.cpp
    src/shims/d3d12_xs/gfx10_surface_layout.cpp
    src/shims/xmem/zen_isa_patcher.cpp
)
target_link_libraries(xsx_shader_test_target PRIVATE xsx_core xsx_shader shim_xmem shim_d3d12_xs onecore)
add_test(NAME xsx_shader_unit_test COMMAND xsx_shader_test_target)

add_executable(xsx_middleware_test_target
    tests/middleware_unit_target.cpp
)
target_link_libraries(xsx_middleware_test_target PRIVATE xsx_core shim_xmem shim_d3d12_xs shim_xbox_bvh_builder shim_ffx_loader)
add_test(NAME xsx_middleware_unit_test COMMAND xsx_middleware_test_target)

add_executable(xsx_audio_input_test_target
    tests/audio_input_unit_target.cpp
)
target_include_directories(xsx_audio_input_test_target PRIVATE "${XSX_WINSDK_INCLUDE_DXC}")
target_link_libraries(xsx_audio_input_test_target PRIVATE xsx_core shim_acphal shim_xapu shim_chad shim_gameinput)
add_test(NAME xsx_audio_input_unit_test COMMAND xsx_audio_input_test_target)

add_executable(xsx_vfs_test_target
    tests/vfs_unit_target.cpp
)
target_link_libraries(xsx_vfs_test_target PRIVATE xsx_core shim_xcrdapi)
add_test(NAME xsx_vfs_unit_test COMMAND xsx_vfs_test_target)

add_executable(xsx_smoke_tests
    tests/smoke_tests.cpp
)
target_link_libraries(xsx_smoke_tests PRIVATE xsx_core)
add_test(NAME xsx_smoke_tests COMMAND xsx_smoke_tests)
