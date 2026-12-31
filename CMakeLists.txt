cmake_minimum_required(VERSION 3.20)
project(file_db VERSION 0.11.1 LANGUAGES C CXX ASM)

set(CMAKE_C_STANDARD 17)
set(CMAKE_C_STANDARD_REQUIRED ON)
set(CMAKE_C_EXTENSIONS OFF)
set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
option(FDB_STATIC_PCRE2 "Prefer static linking for libpcre2-8" ON)

if(MSVC)
    add_compile_options("$<$<COMPILE_LANGUAGE:C>:/W4;/O2>")
    add_compile_definitions(_CRT_SECURE_NO_WARNINGS)
else()
    add_compile_options("$<$<COMPILE_LANGUAGE:C>:-Wall;-Wextra>")
    # The library, CLI and their tests are C17. The window is C++23 without
    # exceptions or RTTI; its theme code is C17.
    set(FDB_C17_FLAGS "$<$<COMPILE_LANGUAGE:C>:-std=c17;-Wpedantic;-Wno-long-long>")
    set(FDB_GUI_FLAGS "$<$<COMPILE_LANGUAGE:C>:-std=c17>"
        "$<$<COMPILE_LANGUAGE:CXX>:-std=c++23;-Wall;-Wextra;$<$<CONFIG:Release>:-O2>;-fno-exceptions;-fno-rtti>")
endif()

if(CMAKE_CXX_COMPILER_ID MATCHES "Clang")
    # The other linker complains about type names in GCC's library, which Clang pads differently
    include(CheckLinkerFlag)
    check_linker_flag(CXX "-fuse-ld=lld" FDB_HAS_LLD)
    if(FDB_HAS_LLD)
        add_link_options(-fuse-ld=lld)
    endif()
endif()

# Every program and test is built with what Windows and the compiler offer against memory faults being misused.
if(MSVC)
    add_compile_options("$<$<COMPILE_LANGUAGE:C,CXX>:/sdl;/guard:cf>")
    add_link_options(/guard:cf /CETCOMPAT)
elseif(WIN32 AND FDB_HAS_LLD)
    # No control flow guard: the runtime of this toolchain does not carry it.
    add_compile_options("$<$<COMPILE_LANGUAGE:C,CXX>:-fstack-protector-strong>")
    add_compile_options("$<$<AND:$<COMPILE_LANGUAGE:C,CXX>,$<CONFIG:Release>>:-U_FORTIFY_SOURCE;-D_FORTIFY_SOURCE=2>")
    # Its own DLLs, all of them parts of Windows, come from the system folder only.
    add_link_options(-Wl,--dynamicbase,--high-entropy-va,--nxcompat -Wl,-Xlink=-dependentloadflag:0x800)
endif()

# Locate PCRE2 (8-bit code units, with native x86-64 JIT support)
find_path(PCRE2_INCLUDE_DIR NAMES pcre2.h)

set(PCRE2_LIB "")
set(PCRE2_IS_STATIC FALSE)

if(FDB_STATIC_PCRE2)
    find_library(PCRE2_STATIC_LIB NAMES libpcre2-8.a pcre2-8-static)
    if(PCRE2_STATIC_LIB)
        set(PCRE2_LIB "${PCRE2_STATIC_LIB}")
        set(PCRE2_IS_STATIC TRUE)
    endif()
endif()

if(NOT PCRE2_LIB)
    find_library(PCRE2_SHARED_LIB NAMES pcre2-8)
    if(PCRE2_SHARED_LIB)
        set(PCRE2_LIB "${PCRE2_SHARED_LIB}")
    endif()
endif()

if(NOT PCRE2_INCLUDE_DIR OR NOT PCRE2_LIB)
    message(FATAL_ERROR "libpcre2-8 not found. Install mingw-w64-ucrt-x86_64-pcre2.")
endif()

add_library(fdb_core STATIC
    src/asm_x64.S
    src/trigram.c
    src/crawler.c
    src/index.c
    src/search.c
    src/query.c
)
target_compile_options(fdb_core PRIVATE ${FDB_C17_FLAGS})
if(CMAKE_C_COMPILER_ID MATCHES "Clang")
    # __try, which catches a disk that cannot deliver a page of the mapped index
    set_source_files_properties(src/index.c src/search.c src/query.c PROPERTIES
        COMPILE_OPTIONS "-fms-extensions;-Wno-language-extension-token;-Wno-microsoft")
endif()

target_include_directories(fdb_core
    PUBLIC
        ${CMAKE_CURRENT_SOURCE_DIR}/include
    PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/src
        ${PCRE2_INCLUDE_DIR}
)

target_compile_definitions(fdb_core PRIVATE PCRE2_CODE_UNIT_WIDTH=8 _CRT_SECURE_NO_WARNINGS)
if(PCRE2_IS_STATIC)
    target_compile_definitions(fdb_core PRIVATE PCRE2_STATIC)
endif()

target_link_libraries(fdb_core PUBLIC "${PCRE2_LIB}")

# CLI executable
add_executable(fdb src/main.c)
target_compile_definitions(fdb PRIVATE _CRT_SECURE_NO_WARNINGS)
target_compile_options(fdb PRIVATE ${FDB_C17_FLAGS})
target_link_libraries(fdb PRIVATE fdb_core)

enable_testing()
if(WIN32)
    add_subdirectory(third_party/blake3)
    add_subdirectory(dupes)
endif()

# The window -> file-db.exe beside this file (set FDB_APP_DIR to build it elsewhere)
set(FDB_APP_DIR "${CMAKE_SOURCE_DIR}" CACHE PATH "Where file-db.exe goes")
if(WIN32)
    enable_language(RC)
    configure_file(src/version.rc.in version.rc @ONLY)
    set_source_files_properties(src/app.rc PROPERTIES
        OBJECT_DEPENDS "${CMAKE_SOURCE_DIR}/src/app.ico;${CMAKE_SOURCE_DIR}/src/app.manifest")

    # Everything that needs no window, so it can be tested without one
    add_library(app_core STATIC
        src/app/catalog.cpp
        src/app/columns.cpp
        src/app/details.cpp
        src/app/drops.cpp
        src/app/duplicates.cpp
        src/app/explorer.cpp
        src/app/winkey.cpp
        src/app/fileops.cpp
        src/app/folder.cpp
        src/app/helper.cpp
        src/app/index.cpp
        src/app/jobs.cpp
        src/app/journal.cpp
        src/app/json.cpp
        src/app/model.cpp
        src/app/opening.cpp
        src/app/overlay.cpp
        src/app/paths.cpp
        src/app/setup.cpp
        src/app/space.cpp
        src/app/suggest.cpp
        src/app/text.cpp
        src/app/watch.cpp
    )
    target_compile_options(app_core PRIVATE ${FDB_GUI_FLAGS})
    # Talks to the engine of Dupes, which is C++23 and throws
    set_source_files_properties(src/app/duplicates.cpp PROPERTIES COMPILE_OPTIONS "-std=c++23;-fexceptions;-frtti")
    target_include_directories(app_core PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/src)
    target_link_libraries(app_core PUBLIC fdb_core dupe_engine shlwapi mpr shell32 ole32 propsys uuid user32 ws2_32)

    add_executable(file-db WIN32
        src/app/window.cpp
        src/app/panes.cpp
        src/app/commands.cpp
        src/app/dragdrop.cpp
        src/app/drivebar.cpp
        src/app/dupeview.cpp
        src/app/bars.cpp
        src/app/shellmenu.cpp
        src/app/showfile.cpp
        src/app/suggestview.cpp
        src/app/tabs.cpp
        src/app/thumbs.cpp
        src/app/tree.cpp
        src/app/filters.cpp
        src/app/icons.cpp
        src/app/indexer.cpp
        src/gui_theme.c
        src/app.rc
        ${CMAKE_CURRENT_BINARY_DIR}/version.rc
    )
    target_compile_options(file-db PRIVATE ${FDB_GUI_FLAGS})
    target_link_libraries(file-db PRIVATE app_core comctl32 gdi32 msimg32 uxtheme dwmapi)
    target_compile_definitions(file-db PRIVATE FDB_APP_VERSION=L"${PROJECT_VERSION}")
    option(FDB_TEST_HOOKS "Let a test act out drags. Never for a copy that is used." OFF)
    if(FDB_TEST_HOOKS)
        target_compile_definitions(file-db PRIVATE FDB_TEST_HOOKS)
        target_compile_definitions(app_core PRIVATE FDB_TEST_HOOKS)
    endif()
    # So that a copy made here never touches what belongs to the installed one
    configure_file(installer/portable.txt "${FDB_APP_DIR}/portable.txt" COPYONLY)
    set_target_properties(file-db PROPERTIES RUNTIME_OUTPUT_DIRECTORY "${FDB_APP_DIR}")

    add_executable(test_app tests/test_app.cpp)
    target_compile_options(test_app PRIVATE ${FDB_GUI_FLAGS})
    target_link_libraries(test_app PRIVATE app_core)

    if(NOT MSVC)
        # One file that runs without any compiler DLLs beside it
        target_link_options(file-db PRIVATE -static "$<$<CONFIG:Release>:-s>")
        target_link_options(test_app PRIVATE -static -municode)
    endif()
endif()

# Verification test executable
add_executable(test_fdb tests/test_fdb.c)
target_include_directories(test_fdb PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_compile_definitions(test_fdb PRIVATE _CRT_SECURE_NO_WARNINGS)
target_compile_options(test_fdb PRIVATE ${FDB_C17_FLAGS})
target_link_libraries(test_fdb PRIVATE fdb_core)

# Uses thousands of damaged indexes
add_executable(test_damage tests/test_damage.c)
target_include_directories(test_damage PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_compile_definitions(test_damage PRIVATE _CRT_SECURE_NO_WARNINGS)
target_compile_options(test_damage PRIVATE ${FDB_C17_FLAGS})
target_link_libraries(test_damage PRIVATE fdb_core)

add_test(NAME test_fdb COMMAND test_fdb)
