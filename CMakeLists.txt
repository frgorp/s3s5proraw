cmake_minimum_required(VERSION 3.16)
project(s3s5proraw LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

# Locate prebuilt FLTK 1.4 directory (defaults to third_party/fltk-build-win64 or fltk-build-linux)
if(NOT DEFINED FLTK_BUILD_DIR)
    if(WIN32)
        set(FLTK_BUILD_DIR "${CMAKE_CURRENT_SOURCE_DIR}/third_party/fltk-build-win64")
    else()
        set(FLTK_BUILD_DIR "${CMAKE_CURRENT_SOURCE_DIR}/third_party/fltk-build-linux")
    endif()
endif()
set(FLTK_SRC_DIR "${CMAKE_CURRENT_SOURCE_DIR}/third_party/fltk-1.4.2")

find_package(FLTK REQUIRED CONFIG PATHS "${FLTK_BUILD_DIR}" NO_DEFAULT_PATH)
find_package(Threads REQUIRED)

# Core portable RAW/EXIF library (uses FLTK's bundled libjpeg for zero external DLLs)
add_library(s3s5proraw_core STATIC
    src/core/ExifParser.cpp
    src/core/RawEngine.cpp
)
target_include_directories(s3s5proraw_core PUBLIC
    "${CMAKE_CURRENT_SOURCE_DIR}/src/core"
    "${FLTK_SRC_DIR}/jpeg"
    "${FLTK_BUILD_DIR}/jpeg"
)
target_link_libraries(s3s5proraw_core PUBLIC fltk::jpeg Threads::Threads)

# Cross-platform FLTK GUI executable
set(S3S5PRORAW_GUI_SOURCES
    src/fltk/s3s5proraw_fltk.cpp
)
if(WIN32)
    list(APPEND S3S5PRORAW_GUI_SOURCES src/fltk/s3s5proraw_win.rc)
endif()

add_executable(s3s5proraw WIN32 ${S3S5PRORAW_GUI_SOURCES})
target_link_libraries(s3s5proraw PRIVATE s3s5proraw_core fltk::fltk fltk::images)

# Headless CLI executable (links only s3s5proraw_core — no FLTK GUI dependency)
add_executable(s3s5proraw-cli src/cli/s3s5proraw_cli.cpp)
target_link_libraries(s3s5proraw-cli PRIVATE s3s5proraw_core)

if(MINGW)
    # Fully self-contained Windows x64 .exe (no libgcc/libstdc++/winpthread DLLs required)
    target_link_options(s3s5proraw PRIVATE -static -static-libgcc -static-libstdc++ -mwindows)
    target_link_options(s3s5proraw-cli PRIVATE -static -static-libgcc -static-libstdc++)
endif()

# Headless verification test (Linux / native host)
if(NOT CMAKE_CROSSCOMPILING)
    add_executable(s3s5proraw_test tests/test_engine.cpp)
    target_link_libraries(s3s5proraw_test PRIVATE s3s5proraw_core)
endif()
