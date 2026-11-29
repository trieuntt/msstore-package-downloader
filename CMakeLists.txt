cmake_minimum_required(VERSION 3.20)
project(MSStoreDownloader VERSION 2.0.0 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

# Core library (shared between GUI app and unit tests)
add_library(msstore_core STATIC
    src/utils.cpp
    src/json.cpp
    src/config.cpp
    src/crypto.cpp
    src/zip_extractor.cpp
    src/soap_templates.cpp
    src/http_client.cpp
    src/ms_store_api.cpp
)

target_include_directories(msstore_core PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}/src
    ${CMAKE_CURRENT_SOURCE_DIR}/resources
)

target_compile_definitions(msstore_core PUBLIC
    UNICODE
    _UNICODE
    WIN32_LEAN_AND_MEAN
    NOMINMAX
    _WIN32_WINNT=0x0A00
    NTDDI_VERSION=0x0A000000
)

target_link_libraries(msstore_core PUBLIC
    winhttp
    bcrypt
    rpcrt4
)

# Native Win32 GUI executable
add_executable(MSStoreDownloader WIN32
    src/main.cpp
    src/main_window.cpp
    resources/app.rc
)

target_link_libraries(MSStoreDownloader PRIVATE
    msstore_core
    comctl32
    uxtheme
    shell32
    ole32
    shlwapi
    gdi32
    user32
    advapi32
)

# Automated unit test runner
add_executable(msstore_tests
    tests/test_suite.cpp
)

target_link_libraries(msstore_tests PRIVATE
    msstore_core
)

# Compiler & Linker size/performance optimizations
if(MSVC)
    foreach(tgt msstore_core MSStoreDownloader msstore_tests)
        target_compile_options(${tgt} PRIVATE
            /W4 /utf-8 /EHsc /permissive-
            $<$<CONFIG:Release>:/Os /Oi /Gy /Gw /GL /DNDEBUG>
        )
        # Static CRT (/MT) for 100% standalone zero-DLL portable EXE
        set_property(TARGET ${tgt} PROPERTY MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
    endforeach()

    # Disable MSVC's auto-generated manifest so our embedded resources/app.manifest is used cleanly
    target_link_options(MSStoreDownloader PRIVATE
        /MANIFEST:NO
        $<$<CONFIG:Release>:/LTCG /OPT:REF /OPT:ICF /INCREMENTAL:NO /DEBUG:NONE>
    )
    target_link_options(msstore_tests PRIVATE
        $<$<CONFIG:Release>:/LTCG /OPT:REF /OPT:ICF /INCREMENTAL:NO>
    )
else()
    # MinGW-w64 GCC / Clang support
    foreach(tgt msstore_core MSStoreDownloader msstore_tests)
        target_compile_options(${tgt} PRIVATE
            -Wall -Wextra
            $<$<CONFIG:Release>:-Os -ffunction-sections -fdata-sections -fno-ident -DNDEBUG>
        )
    endforeach()

    target_link_options(MSStoreDownloader PRIVATE
        -municode -static-libgcc -static-libstdc++ -Wl,-Bstatic -lwinpthread -Wl,-Bdynamic
        $<$<CONFIG:Release>:-s -Wl,--gc-sections>
    )
    target_link_options(msstore_tests PRIVATE
        -static-libgcc -static-libstdc++ -Wl,-Bstatic -lwinpthread -Wl,-Bdynamic
        $<$<CONFIG:Release>:-s -Wl,--gc-sections>
    )
endif()

# Place output EXE in dist/ for Release builds
set_target_properties(MSStoreDownloader PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY_RELEASE "${CMAKE_CURRENT_SOURCE_DIR}/dist"
    RUNTIME_OUTPUT_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}/dist"
)
