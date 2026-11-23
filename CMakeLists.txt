cmake_minimum_required(VERSION 3.24)
project(xsx_emulator LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

set(CMAKE_RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")
set(CMAKE_LIBRARY_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")
set(CMAKE_ARCHIVE_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/lib")

if(MSVC)
    add_compile_options(/W4 /permissive- /EHsc /utf-8)
    add_compile_definitions(UNICODE _UNICODE NOMINMAX WIN32_LEAN_AND_MEAN _CRT_SECURE_NO_WARNINGS)
endif()

add_library(xsx_core SHARED
    src/common/logger.cpp
    src/common/pe_inspect.cpp
)
target_include_directories(xsx_core PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/src")
target_compile_definitions(xsx_core PRIVATE XSX_CORE_EXPORTS)

add_executable(xsx_launcher
    src/loader/main.cpp
    src/loader/veh_handler.cpp
)
target_link_libraries(xsx_launcher PRIVATE xsx_core)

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
)
add_xsx_shim(shim_d3d12_xs d3d12_xs src/shims/d3d12_xs/d3d12_xs.def
    src/shims/d3d12_xs/d3d12_xs_shim.cpp
)
add_xsx_shim(shim_xg_xs xg_xs src/shims/xg_xs/xg_xs.def
    src/shims/xg_xs/xg_xs_shim.cpp
)
add_xsx_shim(shim_xcrdapi XCRDAPI src/shims/xcrdapi/xcrdapi.def
    src/shims/xcrdapi/xcrdapi_shim.cpp
)
add_xsx_shim(shim_gameinput GameInput src/shims/gameinput/gameinput.def
    src/shims/gameinput/gameinput_shim.cpp
)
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
)
add_xsx_shim(shim_xbox_bvh_builder XboxBvhBuilder src/shims/middleware/XboxBvhBuilder.def
    src/shims/middleware/xbox_bvh_builder_shim.cpp
)
add_xsx_shim(shim_ffx_loader amd_fidelityfx_loader_xbox src/shims/middleware/amd_fidelityfx_loader_xbox.def
    src/shims/middleware/ffx_loader_shim.cpp
)

enable_testing()
add_executable(xsx_smoke_tests
    tests/smoke_tests.cpp
)
target_link_libraries(xsx_smoke_tests PRIVATE xsx_core)
add_test(NAME xsx_smoke_tests COMMAND xsx_smoke_tests)
