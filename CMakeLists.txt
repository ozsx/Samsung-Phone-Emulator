cmake_minimum_required(VERSION 3.20)

project(Dm2qEmulator CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

if(NOT CMAKE_BUILD_TYPE)
    set(CMAKE_BUILD_TYPE Release)
endif()

set(CMAKE_CXX_FLAGS_RELEASE "-O3 -g")
set(CMAKE_CXX_FLAGS_DEBUG "-O0 -g")

add_compile_options(
    -fno-exceptions
    -fno-rtti
    -Wall
    -Wextra
    -Wno-unused-parameter
)

find_package(Threads REQUIRED)

file(GLOB EMULATOR_SOURCES ${CMAKE_CURRENT_SOURCE_DIR}/src/*.cpp)
list(REMOVE_ITEM EMULATOR_SOURCES ${CMAKE_CURRENT_SOURCE_DIR}/src/Main.cpp)

if(NOT CMAKE_SYSTEM_PROCESSOR MATCHES "^(arm64|aarch64)$")
    message(FATAL_ERROR "The emulator requires an ARM64 host")
endif()
if(APPLE)
    enable_language(OBJCXX ASM)
    set(CMAKE_OBJCXX_STANDARD 20)
    add_compile_options(-mcpu=native $<$<CONFIG:Release>:-flto=thin>)
    add_link_options($<$<CONFIG:Release>:-flto=thin>)
    list(APPEND EMULATOR_SOURCES
        src/Platform/HvfMac.cpp
        src/Platform/Arm32Hvf.cpp
        src/Platform/Arm32Jit.cpp
        src/Platform/Arm32JitArm.cpp
        src/Platform/Arm32JitOps.cpp
        src/Platform/Arm32JitThumb.cpp
        src/Platform/JitMemory.cpp
        src/Platform/HostVideoMac.cpp
        src/Platform/MetalGpu.mm
        src/Platform/GpuMetal.mm
        src/Platform/Ir3MslHost.mm
        src/Platform/MacInput.mm
        src/Platform/MacDisplay.mm)
elseif(CMAKE_SYSTEM_NAME STREQUAL "Linux")
    find_library(LZ4_LIBRARY NAMES lz4 REQUIRED)
    find_path(LZ4_INCLUDE_DIR NAMES lz4.h REQUIRED)
    find_package(SDL2 QUIET)
    list(APPEND EMULATOR_SOURCES
        src/Platform/SoftwareHost.cpp
        src/Platform/LinuxDisplay.cpp
        src/Platform/KvmLinux.cpp
        src/Platform/Arm32Hvf.cpp
        src/Platform/Arm32Jit.cpp
        src/Platform/Arm32JitArm.cpp
        src/Platform/Arm32JitOps.cpp
        src/Platform/Arm32JitThumb.cpp
        src/Platform/JitMemory.cpp)
else()
    message(FATAL_ERROR "Supported hosts are macOS and ARM64 Linux")
endif()

add_library(dm2q-core STATIC ${EMULATOR_SOURCES})
if(APPLE)
    target_link_libraries(dm2q-core PUBLIC "-framework Hypervisor" "-framework AppKit" "-framework Metal" "-framework VideoToolbox" "-framework CoreMedia"
    "-framework CoreVideo" "-framework CoreFoundation" "-framework QuartzCore" "-framework IOSurface" "-framework Accelerate" compression)
else()
    target_link_libraries(dm2q-core PUBLIC ${LZ4_LIBRARY})
    target_include_directories(dm2q-core PRIVATE ${LZ4_INCLUDE_DIR})
    if(SDL2_FOUND)
        target_compile_definitions(dm2q-core PRIVATE DM2Q_HAS_SDL=1)
        target_link_libraries(dm2q-core PUBLIC SDL2::SDL2)
    endif()
endif()
target_include_directories(dm2q-core PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/src/Include)
target_link_libraries(dm2q-core PUBLIC Threads::Threads)

if(EXISTS ${CMAKE_CURRENT_SOURCE_DIR}/src/Main.cpp)
    add_executable(dm2q-emu ${CMAKE_CURRENT_SOURCE_DIR}/src/Main.cpp)
    target_link_libraries(dm2q-emu PRIVATE dm2q-core)
    if(APPLE)
        add_custom_command(TARGET dm2q-emu POST_BUILD COMMAND codesign --force --sign -
            --entitlements ${CMAKE_CURRENT_SOURCE_DIR}/tools/macos/entitlements.plist $<TARGET_FILE:dm2q-emu>)
    endif()
endif()
