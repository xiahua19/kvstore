cmake_minimum_required(VERSION 3.20)
project(kvstore VERSION 0.1.0 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)
set(CMAKE_RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/bin)

option(KVSTORE_BUILD_TESTS "Build the unit tests" ON)
option(KVSTORE_BUILD_BENCH "Build the benchmark" ON)
option(KVSTORE_BUILD_SERVER "Build the HTTP server and dashboard" ON)

set(KVSTORE_WARNINGS
    -Wall
    -Wextra
    -Wpedantic
    -Wshadow
    -Wnon-virtual-dtor
    -Wold-style-cast)

add_library(kvstore STATIC
    src/allocator.cpp
    src/crc32c.cpp
    src/evictor.cpp
    src/http_server.cpp
    src/json.cpp
    src/metrics.cpp
    src/object_table.cpp
    src/placement.cpp
    src/segment.cpp
    src/storage_backend.cpp
    src/store.cpp
    src/transfer_engine.cpp)
target_include_directories(kvstore PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/include)
target_compile_options(kvstore PRIVATE ${KVSTORE_WARNINGS})
# crc32c.cpp dispatches to an SSE4.2 routine declared with a target
# attribute, which the base build flags must not second-guess.
target_compile_definitions(kvstore PRIVATE _GNU_SOURCE)

# The dashboard files are embedded into the server binary.
set(KV_WEB_DIR ${CMAKE_CURRENT_SOURCE_DIR}/web)
set(KV_WEB_ASSETS "")
foreach(asset IN ITEMS "index.html;IndexHtml" "app.js;AppJs" "style.css;StyleCss")
    list(GET asset 0 file_name)
    list(GET asset 1 symbol)
    file(READ ${KV_WEB_DIR}/${file_name} content)
    string(APPEND KV_WEB_ASSETS
        "inline constexpr std::string_view k${symbol} = R\"KVWEB(${content})KVWEB\";\n")
endforeach()
configure_file(src/web_assets.h.in
                 ${CMAKE_BINARY_DIR}/generated/kvstore/web_assets.h @ONLY)

if(KVSTORE_BUILD_SERVER)
    add_executable(kvstore_server apps/kvstore_server.cpp)
    target_include_directories(kvstore_server PRIVATE ${CMAKE_BINARY_DIR}/generated)
    target_link_libraries(kvstore_server PRIVATE kvstore pthread)
    target_compile_options(kvstore_server PRIVATE ${KVSTORE_WARNINGS})
endif()

if(KVSTORE_BUILD_BENCH)
    add_executable(kvstore_bench apps/kvstore_bench.cpp)
    target_link_libraries(kvstore_bench PRIVATE kvstore pthread)
    target_compile_options(kvstore_bench PRIVATE ${KVSTORE_WARNINGS})
endif()

if(KVSTORE_BUILD_TESTS)
    enable_testing()
    add_executable(kvstore_tests
        tests/test_main.cpp
        tests/allocator_test.cpp
        tests/expected_test.cpp
        tests/http_test.cpp
        tests/placement_test.cpp
        tests/store_test.cpp
        tests/storage_backend_test.cpp
        tests/tiering_test.cpp)
    target_link_libraries(kvstore_tests PRIVATE kvstore pthread)
    target_compile_options(kvstore_tests PRIVATE ${KVSTORE_WARNINGS})
    add_test(NAME kvstore_tests COMMAND kvstore_tests)
endif()

message(STATUS "kvstore: C++${CMAKE_CXX_STANDARD}, tests=${KVSTORE_BUILD_TESTS}, bench=${KVSTORE_BUILD_BENCH}, server=${KVSTORE_BUILD_SERVER}")
