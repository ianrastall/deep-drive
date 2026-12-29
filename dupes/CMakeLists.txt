# The scanner and engine of Dupes 0.1.0, https://github.com/ianrastall/dupes
# (commit e5db13c), without its Qt app. Changed here: a scan can compare files that
# the caller lists (dupe_scan_files), and a report says where in the Recycle Bin a file is.
add_library(dupe_warnings INTERFACE)
target_compile_options(dupe_warnings INTERFACE -Wall -Wextra -Wpedantic -Wshadow -Wconversion)

# The scanner: C17, only reads
add_library(dupe STATIC src/scan.c src/platform_win32.c)
target_include_directories(dupe PUBLIC include PRIVATE src)

# Rules for selecting, and recycling: C++23, with exceptions
add_library(dupe_engine STATIC
    engine/src/recycle_bin_win32.cpp
    engine/src/recycle_session.cpp
    engine/src/results.cpp
    engine/src/scan_session.cpp)
target_include_directories(dupe_engine PUBLIC engine/include)
target_link_libraries(dupe_engine PUBLIC dupe PRIVATE ole32 shell32 uuid)

add_executable(test_blake3 tests/test_blake3.c)
add_executable(test_scan tests/test_scan.c)
add_executable(test_engine tests/test_engine.cpp)
add_executable(test_recycle tests/test_recycle.cpp) # moves small files to the real Recycle Bin and out again
target_link_libraries(test_blake3 PRIVATE blake3)
target_link_libraries(test_scan PRIVATE dupe)
target_link_libraries(test_engine PRIVATE dupe_engine)
target_link_libraries(test_recycle PRIVATE dupe_engine ole32 shell32 uuid)

target_link_libraries(dupe PRIVATE blake3)
foreach(target dupe dupe_engine test_blake3 test_scan test_engine test_recycle)
    target_compile_definitions(${target} PRIVATE _WIN32_WINNT=0x0A00)
    target_compile_options(${target} PRIVATE "$<$<COMPILE_LANGUAGE:C>:-std=c17>" "$<$<COMPILE_LANGUAGE:CXX>:-std=c++23>")
    target_link_libraries(${target} PRIVATE $<BUILD_INTERFACE:dupe_warnings>)
endforeach()
foreach(test blake3 scan engine recycle)
    target_link_options(test_${test} PRIVATE -static)
    add_test(NAME dupes_${test} COMMAND test_${test})
endforeach()
