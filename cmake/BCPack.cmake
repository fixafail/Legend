# VIctory's standalone BCn decoder uses only the Rust standard library. The
# runtime DLL exports a single batch operation and is shared by all queue workers.
include(FetchContent)
set(bcpack_source_dir "${CMAKE_CURRENT_SOURCE_DIR}/third_party/victory_bcpack")

find_program(XSX_BCPACK_RUSTC rustc HINTS "$ENV{USERPROFILE}/.cargo/bin"
    "${CMAKE_BINARY_DIR}/_deps/rust90-portable/bin")
set(rust_target x86_64-pc-windows-msvc)
if(XSX_BCPACK_RUSTC)
    execute_process(COMMAND "${XSX_BCPACK_RUSTC}" --version
        OUTPUT_VARIABLE bcpack_rust_version RESULT_VARIABLE bcpack_rust_result
        ERROR_QUIET OUTPUT_STRIP_TRAILING_WHITESPACE)
    string(REGEX MATCH "^rustc ([0-9]+\\.[0-9]+\\.[0-9]+)" bcpack_rust_match "${bcpack_rust_version}")
    set(bcpack_rust_version "${CMAKE_MATCH_1}")
endif()
if(NOT bcpack_rust_match OR NOT bcpack_rust_result EQUAL 0 OR bcpack_rust_version VERSION_LESS 1.90)
    # Keep a portable host compiler and target stdlib inside the build tree.
    FetchContent_Declare(bcpack_rustc
        URL "https://static.rust-lang.org/dist/rustc-1.90.0-${rust_target}.tar.xz"
        URL_HASH SHA256=a18b3912905f154c34a7572954dda9e9849ac6411a1e02fa390bf742f918fbcb)
    FetchContent_Declare(bcpack_ruststd
        URL "https://static.rust-lang.org/dist/rust-std-1.90.0-${rust_target}.tar.xz"
        URL_HASH SHA256=3b8c22f81c93c7e914369433430792bd6c06403806ae25b0b95f3cfc540a8b48)
    FetchContent_MakeAvailable(bcpack_rustc bcpack_ruststd)
    set(XSX_BCPACK_RUSTC "${bcpack_rustc_SOURCE_DIR}/rustc/bin/rustc.exe")
    set(rust_sysroot --sysroot "${bcpack_ruststd_SOURCE_DIR}/rust-std-${rust_target}")
endif()

configure_file("${CMAKE_CURRENT_SOURCE_DIR}/src/shims/xcrdapi/bcpack_bridge.rs.in"
               "${XSX_GENERATED_DIR}/bcpack_bridge.rs" @ONLY)
set(bcpack_dll "${CMAKE_RUNTIME_OUTPUT_DIRECTORY}/xsx_bcpack.dll")
add_custom_command(
    OUTPUT "${bcpack_dll}" "${bcpack_dll}.lib"
    COMMAND "${CMAKE_COMMAND}" -E make_directory "${CMAKE_RUNTIME_OUTPUT_DIRECTORY}"
    COMMAND "${XSX_BCPACK_RUSTC}" --edition=2024 --crate-name xsx_bcpack --crate-type cdylib
            --target "${rust_target}" ${rust_sysroot} -C opt-level=3
            "${XSX_GENERATED_DIR}/bcpack_bridge.rs" -o "${bcpack_dll}"
    DEPENDS "${XSX_GENERATED_DIR}/bcpack_bridge.rs" "${bcpack_source_dir}/bcpack.rs"
            "${bcpack_source_dir}/bcpack-tables.bin"
    VERBATIM)
add_custom_target(xsx_bcpack_build DEPENDS "${bcpack_dll}" "${bcpack_dll}.lib")
add_library(xsx_bcpack SHARED IMPORTED)
set_target_properties(xsx_bcpack PROPERTIES IMPORTED_LOCATION "${bcpack_dll}" IMPORTED_IMPLIB "${bcpack_dll}.lib")
add_dependencies(xsx_bcpack xsx_bcpack_build)
