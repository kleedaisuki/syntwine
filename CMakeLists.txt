cmake_minimum_required(VERSION 3.28)
project(syntwine LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_CXX_SCAN_FOR_MODULES OFF)
set(CMAKE_POSITION_INDEPENDENT_CODE ON)
set(CMAKE_C_VISIBILITY_PRESET hidden)
set(CMAKE_CXX_VISIBILITY_PRESET hidden)

find_package(Python 3.15 REQUIRED COMPONENTS Interpreter Development.Module)
set(PYBIND11_FINDPYTHON ON)
find_package(pybind11 3.1.0 CONFIG QUIET)
if(NOT pybind11_FOUND)
    # A pip installation puts its CMake package under the interpreter's site-packages.
    set(pybind11_cmake_dir "")
    if(NOT CMAKE_CROSSCOMPILING)
        execute_process(
            COMMAND "${Python_EXECUTABLE}" -m pybind11 --cmakedir
            OUTPUT_VARIABLE pybind11_cmake_dir
            OUTPUT_STRIP_TRAILING_WHITESPACE
            ERROR_QUIET)
    endif()
    find_package(pybind11 3.1.0 CONFIG REQUIRED HINTS "${pybind11_cmake_dir}")
endif()
include(cmake/Dependencies.cmake)

set(vocabulary_compiler "${CMAKE_CURRENT_SOURCE_DIR}/cmake/compile_vocabulary.py")
set(vocabulary_dir "${CMAKE_CURRENT_BINARY_DIR}/tokenizer")
set(vocabulary_indexes "")
foreach(encoding IN ITEMS o200k_base cl100k_base p50k_base r50k_base)
    set(rank_file "${CMAKE_CURRENT_SOURCE_DIR}/python/syntwine/tokenizer/${encoding}.tiktoken")
    set(index_file "${vocabulary_dir}/${encoding}.bin")
    add_custom_command(
        OUTPUT "${index_file}"
        COMMAND "${Python_EXECUTABLE}" -B "${vocabulary_compiler}" "${rank_file}" "${index_file}"
        DEPENDS "${vocabulary_compiler}" cmake/token_triples.py "${rank_file}"
        VERBATIM)
    list(APPEND vocabulary_indexes "${index_file}")
endforeach()
add_custom_target(syntwine_vocabularies DEPENDS ${vocabulary_indexes})

set(token_categories "${PROJECT_BINARY_DIR}/generated/token_categories.hpp")
add_custom_command(
    OUTPUT "${token_categories}"
    COMMAND "${Python_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/cmake/token_categories.py"
        "${pcre2_SOURCE_DIR}/src" "${token_categories}"
    DEPENDS cmake/token_categories.py "${pcre2_SOURCE_DIR}/src/pcre2_ucd.c"
        "${pcre2_SOURCE_DIR}/src/pcre2_ucp.h"
    VERBATIM)

add_library(syntwine_platform STATIC
    "${token_categories}"
    src/platform/reader.cpp
    src/platform/tokenizer.cpp
    src/platform/utf8.cpp
    src/platform/writer.cpp)
target_include_directories(syntwine_platform PRIVATE include "${PROJECT_BINARY_DIR}/generated")
target_link_libraries(syntwine_platform PRIVATE simdutf::simdutf Threads::Threads)
add_dependencies(syntwine_platform syntwine_vocabularies)

# Compile large binding translation units with bounded peak memory even in wheel builders.
set(SYNTWINE_COMPILE_JOBS 4 CACHE STRING "Maximum concurrent binding compilations with Ninja")
set_property(GLOBAL PROPERTY JOB_POOLS syntwine_cxx=${SYNTWINE_COMPILE_JOBS})
pybind11_add_module(_syntwine_native MODULE NO_EXTRAS
    src/bindings/module.cpp
    src/bindings/core_bindings.cpp
    src/bindings/budget.cpp
    src/core/buffer.cpp
    src/core/core.cpp
    src/core/document.cpp
    src/core/encoding.cpp
    src/core/program.cpp
    src/formats/text.cpp
    src/formats/text_algorithms.cpp
    src/formats/markdown.cpp
    src/formats/json.cpp
    src/formats/json_reader.cpp
    src/formats/toml.cpp
    src/formats/xml.cpp
    src/telemetry/telemetry.cpp
    src/telemetry/telemetry_sinks.cpp)
target_include_directories(_syntwine_native PRIVATE include)
set_property(TARGET _syntwine_native PROPERTY JOB_POOL_COMPILE syntwine_cxx)
target_link_libraries(_syntwine_native PRIVATE syntwine_platform syntwine_sqlite
    LibXml2::LibXml2 cmark jsoncons yyjson tomlplusplus::tomlplusplus)

# Only HTTP exporters use curl and its TLS backend.
Python_add_library(_http MODULE WITH_SOABI src/telemetry/http.cpp)
target_include_directories(_http PRIVATE include)
target_link_libraries(_http PRIVATE CURL::libcurl)
add_dependencies(_syntwine_native _http)
if(MSVC)
    target_compile_options(syntwine_platform PRIVATE /utf-8)
    target_compile_options(_http PRIVATE /utf-8)
    target_compile_definitions(_http PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
    target_compile_options(_syntwine_native PRIVATE /utf-8 /bigobj /Zc:__cplusplus)
    target_compile_definitions(_syntwine_native PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
elseif(CMAKE_SYSTEM_NAME STREQUAL "Linux")
    target_link_options(_syntwine_native PRIVATE "LINKER:--exclude-libs,ALL")
    target_link_options(_http PRIVATE "LINKER:--exclude-libs,ALL")
endif()
install(TARGETS _syntwine_native _http LIBRARY DESTINATION syntwine)
install(FILES ${vocabulary_indexes} DESTINATION syntwine/tokenizer)

option(SYNTWINE_NATIVE_TESTS "Build and run native regression tests" OFF)
if(SYNTWINE_NATIVE_TESTS)
    enable_testing()
    add_executable(syntwine_native_tests tests/native/test_platform.cpp)
    target_include_directories(syntwine_native_tests PRIVATE include)
    target_link_libraries(syntwine_native_tests PRIVATE syntwine_platform)
    if(MSVC)
        target_compile_options(syntwine_native_tests PRIVATE /utf-8)
    endif()
    add_test(NAME syntwine_native COMMAND syntwine_native_tests
        "${vocabulary_dir}" "${PROJECT_BINARY_DIR}")
    add_executable(syntwine_parallel_tests tests/native/test_parallel.cpp)
    target_include_directories(syntwine_parallel_tests PRIVATE include)
    target_link_libraries(syntwine_parallel_tests PRIVATE Threads::Threads)
    add_test(NAME syntwine_parallel COMMAND syntwine_parallel_tests)
    set_tests_properties(syntwine_parallel PROPERTIES TIMEOUT 20)
    add_custom_target(syntwine_check ALL
        COMMAND "${CMAKE_CTEST_COMMAND}" --build-config "$<CONFIG>" --output-on-failure
        DEPENDS syntwine_native_tests syntwine_parallel_tests
        USES_TERMINAL)
endif()
