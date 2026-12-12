cmake_minimum_required(VERSION 3.23)

# Default to clang when no compiler was chosen explicitly (via preset, -D, or CC/CXX).
# Must come before project(). Prefer `cmake --preset debug` which sets this too.
if(NOT DEFINED CMAKE_CXX_COMPILER AND NOT DEFINED ENV{CXX})
    set(CMAKE_CXX_COMPILER clang++)
endif()

project(papas LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

# compile_commands.json is what clangd (VS Code, vim/neovim LSP) reads.
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
    set(CMAKE_BUILD_TYPE Debug CACHE STRING "Build type" FORCE)
endif()

add_executable(papas)

target_sources(papas
    PRIVATE
        papas.cpp
)

target_compile_features(papas PRIVATE cxx_std_20)
target_compile_options(papas PRIVATE -Wall -Wextra -Wpedantic)

find_package(Threads REQUIRED)
target_link_libraries(papas PRIVATE Threads::Threads)

# Link compile_commands.json into the source root so clangd finds it without config.
if(CMAKE_EXPORT_COMPILE_COMMANDS)
    file(CREATE_LINK
        ${CMAKE_BINARY_DIR}/compile_commands.json
        ${CMAKE_SOURCE_DIR}/compile_commands.json
        SYMBOLIC)
endif()

# ctags for vim navigation: regenerated on every build (`cmake --build`), or
# on demand with `cmake --build --preset debug --target tags`.
find_program(CTAGS_EXECUTABLE NAMES ctags universal-ctags)
if(CTAGS_EXECUTABLE)
    add_custom_target(tags ALL
        COMMAND ${CTAGS_EXECUTABLE}
            -R
            --languages=C++,C,CMake
            --kinds-C++=+p
            --fields=+iaSl
            --extras=+q
            --exclude=build
            --exclude=.git
            --exclude=.cache
            --exclude=.claude
            -f ${CMAKE_SOURCE_DIR}/tags
            ${CMAKE_SOURCE_DIR}
        WORKING_DIRECTORY ${CMAKE_SOURCE_DIR}
        COMMENT "Generating ctags"
        VERBATIM)
else()
    message(STATUS "ctags not found; 'tags' target disabled")
endif()
