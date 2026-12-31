cmake_minimum_required(VERSION 3.20)
project(pm-llm-session-store-test LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

set(PM_DATABASE_BACKEND_POSTGRES OFF CACHE BOOL "Session-store tests use local SQLite only" FORCE)
add_subdirectory("${CMAKE_CURRENT_SOURCE_DIR}/../../../database.cpp"
                 "${CMAKE_CURRENT_BINARY_DIR}/pm-database" EXCLUDE_FROM_ALL)

add_executable(pm-llm-session-store-test
  session_document_store_test.cpp
  ../../src/llm/sqlite_session_store.cpp
)
target_include_directories(pm-llm-session-store-test PRIVATE
  "${CMAKE_CURRENT_SOURCE_DIR}/../../src"
  "${CMAKE_CURRENT_SOURCE_DIR}/../../../database.cpp/include"
)
target_link_libraries(pm-llm-session-store-test PRIVATE
  pm-database-lib
  nlohmann_json::nlohmann_json
)
if(MSVC)
  target_compile_definitions(pm-llm-session-store-test PRIVATE _CRT_SECURE_NO_WARNINGS NOMINMAX)
  target_compile_options(pm-llm-session-store-test PRIVATE /W4 /utf-8 /EHsc)
endif()
