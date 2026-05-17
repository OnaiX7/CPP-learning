cmake_minimum_required(VERSION 3.14)
project(school_management CXX C)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

# ----------------------------------------------------------------------------
# SQLite dependency
#
# We use the official SQLite "amalgamation" (a single sqlite3.c + sqlite3.h)
# fetched from sqlite.org at configure time. This avoids requiring the user
# to install SQLite system-wide (vcpkg, MSYS, apt, etc.) and makes the
# project build out-of-the-box on Windows / Linux / macOS.
# ----------------------------------------------------------------------------
include(FetchContent)

FetchContent_Declare(
        sqlite_amalgamation
        URL https://www.sqlite.org/2024/sqlite-amalgamation-3450200.zip
)
FetchContent_MakeAvailable(sqlite_amalgamation)

# Build SQLite as a static library from the amalgamation source.
add_library(sqlite3 STATIC
        ${sqlite_amalgamation_SOURCE_DIR}/sqlite3.c
)
target_include_directories(sqlite3 PUBLIC ${sqlite_amalgamation_SOURCE_DIR})

# On *nix systems SQLite needs dl + pthread; harmless if absent.
if(UNIX)
    find_package(Threads REQUIRED)
    target_link_libraries(sqlite3 PUBLIC ${CMAKE_DL_LIBS} Threads::Threads)
endif()

# ----------------------------------------------------------------------------
# Main executable
# ----------------------------------------------------------------------------
add_executable(school_management main.cpp)
target_link_libraries(school_management PRIVATE sqlite3)
