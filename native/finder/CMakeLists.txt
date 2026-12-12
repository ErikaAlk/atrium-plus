file(GLOB finder_sources CONFIGURE_DEPENDS src/finder/*.cpp)
list(REMOVE_ITEM finder_sources "${CMAKE_CURRENT_SOURCE_DIR}/src/finder/padrao.cpp")
set_property(SOURCE finder.rc PROPERTY OBJECT_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/finder.ico")
add_executable(atrium_finder WIN32 ${finder_sources} src/menu/context_menu.cpp src/menu/shell_selection.cpp material.cpp associations.cpp finder.rc)
find_program(FINDER_CARGO cargo HINTS "$ENV{USERPROFILE}/.cargo/bin")
if(NOT FINDER_CARGO)
    find_program(FINDER_RUSTUP rustup HINTS "$ENV{USERPROFILE}/.cargo/bin" REQUIRED)
    set(FINDER_CARGO "${FINDER_RUSTUP}" run stable cargo)
endif()
set(finder_metadata "${CMAKE_CURRENT_BINARY_DIR}/cargo/x86_64-pc-windows-msvc/release/finder_metadata.lib")
add_custom_command(OUTPUT "${finder_metadata}"
    COMMAND ${CMAKE_COMMAND} -E env "CARGO_TARGET_X86_64_PC_WINDOWS_MSVC_RUSTFLAGS=-C target-feature=+crt-static"
        ${FINDER_CARGO} build --locked --release --target x86_64-pc-windows-msvc
        --target-dir "${CMAKE_CURRENT_BINARY_DIR}/cargo" --manifest-path "${CMAKE_CURRENT_SOURCE_DIR}/rust/Cargo.toml"
    DEPENDS rust/metadata.rs rust/analysis.rs rust/Cargo.toml rust/Cargo.lock VERBATIM)
add_custom_target(finder_metadata_lib DEPENDS "${finder_metadata}")
add_dependencies(atrium_finder finder_metadata_lib)
target_link_libraries(atrium_finder PRIVATE atrium_core_lib ktmw32 "${finder_metadata}" userenv ws2_32 bcrypt ntdll)
add_custom_command(TARGET atrium_finder POST_BUILD COMMAND ${CMAKE_COMMAND} -E copy_directory
    "${CMAKE_CURRENT_SOURCE_DIR}/icons" "$<TARGET_FILE_DIR:atrium_finder>/icons")
target_compile_options(atrium_finder PRIVATE "$<$<COMPILE_LANGUAGE:CXX>:/W3;/WX-;/permissive>")
set_target_properties(atrium_finder PROPERTIES OUTPUT_NAME AtriumFinder RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR})

if(ATRIUM_BUILD_TESTS)
    add_executable(finder_file_tests tests/file_operations.cpp src/menu/shell_selection.cpp src/finder/search.cpp)
    target_compile_options(finder_file_tests PRIVATE /W3 /WX- /permissive)
    target_link_libraries(finder_file_tests PRIVATE shlwapi d2d1 windowscodecs)
    add_test(NAME finder_files COMMAND finder_file_tests)
    add_executable(finder_association_tests tests/associations.cpp associations.cpp)
    target_compile_options(finder_association_tests PRIVATE ${atrium_strict_options})
    target_link_libraries(finder_association_tests PRIVATE ktmw32 shell32 advapi32 windowsapp)
    add_test(NAME finder_associations COMMAND finder_association_tests)
endif()
