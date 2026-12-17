cmake_minimum_required(VERSION 3.16)
project(bfm_pc C CXX)

set(CMAKE_C_STANDARD 11)
set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

find_package(PkgConfig REQUIRED)
pkg_check_modules(SDL2 REQUIRED sdl2)
pkg_check_modules(GL REQUIRED gl)

file(GLOB GENERATED_C_FILES "${CMAKE_CURRENT_SOURCE_DIR}/generated/*.c")

add_executable(bfm_pc
    src/main.cpp
    src/cpu.cpp
    src/gte.cpp
    src/gpu_gl.cpp
    src/spu.cpp
    src/psyq_hle.cpp
    src/interp.cpp
    ${GENERATED_C_FILES}
)

target_include_directories(bfm_pc PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/src
    ${CMAKE_CURRENT_SOURCE_DIR}/generated
    ${SDL2_INCLUDE_DIRS}
    ${GL_INCLUDE_DIRS}
)

target_compile_options(bfm_pc PRIVATE
    -O2
    -Wno-unused-label
    -Wno-unused-variable
    -Wno-unused-but-set-variable
    -Wno-unused-function
    -Wno-parentheses
)

target_link_libraries(bfm_pc PRIVATE
    ${SDL2_LIBRARIES}
    ${GL_LIBRARIES}
    dl
    m
    pthread
)
