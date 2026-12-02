cmake_minimum_required(VERSION 3.20)
project(bf3recomp C CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
if(NOT CMAKE_BUILD_TYPE)
    set(CMAKE_BUILD_TYPE Release)
endif()

option(BF3_USE_SDL "SDL3 gamepad/audio/window" OFF)
option(BF3_DIAGNOSTICS "Traces and reports" ON)

set(R ${CMAKE_SOURCE_DIR}/recomp)
set(XR ${CMAKE_SOURCE_DIR}/refs/XenonRecomp)

# ---- recompiled guest code (three modules: Default.xex, BF.Main.xex, Engine.BuildInfo.xex) ----
file(GLOB LN_SRC CONFIGURE_DEPENDS ${R}/ppc_launcher/ppc_recomp.*.cpp)
add_library(ppc_launcher STATIC ${LN_SRC} ${R}/ppc_launcher/ppc_func_mapping.cpp)
target_include_directories(ppc_launcher PUBLIC ${R}/ppc_launcher ${XR}/thirdparty/simde)

file(GLOB MAIN_SRC CONFIGURE_DEPENDS ${R}/ppc/ppc_recomp.*.cpp)
add_library(ppc_main STATIC ${MAIN_SRC} ${R}/ppc/ppc_func_mapping.cpp)
target_include_directories(ppc_main PUBLIC ${R}/ppc ${XR}/thirdparty/simde)

file(GLOB BI_SRC CONFIGURE_DEPENDS ${R}/ppc_buildinfo/ppc_recomp.*.cpp)
add_library(ppc_bi STATIC ${BI_SRC} ${R}/ppc_buildinfo/ppc_func_mapping.cpp)
target_include_directories(ppc_bi PUBLIC ${R}/ppc_buildinfo ${XR}/thirdparty/simde)

foreach(t ppc_launcher ppc_main ppc_bi)
    if(IOS)
        target_compile_options(${t} PRIVATE -w -O3 -mcpu=apple-a18 -fno-math-errno -fno-trapping-math -fomit-frame-pointer -include ${CMAKE_SOURCE_DIR}/runtime/mmio_hook.h)
    else()
        target_compile_options(${t} PRIVATE -w -O3 -mavx2 -mfma -msse4.2 -mf16c -mbmi2 -include ${CMAKE_SOURCE_DIR}/runtime/mmio_hook.h)
        target_compile_definitions(${t} PUBLIC MW2_TRACE_INDIRECT=1)
    endif()
endforeach()

# ---- runtime ------------------------------------------------------------------
file(GLOB RT CONFIGURE_DEPENDS runtime/*.cpp runtime/kernel/*.cpp runtime/gpu/*.cpp
     runtime/apu/*.cpp runtime/gpu/vulkan/*.cpp runtime/online/service.cpp runtime/online/local.cpp runtime/online/p2p.cpp runtime/mp/*.cpp)
list(APPEND RT ${CMAKE_SOURCE_DIR}/runtime/stubs_generated.cpp)
if(IOS)
    add_library(bf3 STATIC ${RT}
        ${XR}/XenonUtils/xex_patcher.cpp
        ${XR}/XenonUtils/memory_mapped_file.cpp
        ${XR}/thirdparty/libmspack/libmspack/mspack/lzxd.c
        ${XR}/thirdparty/tiny-AES-c/aes.c)
    target_compile_options(bf3 PRIVATE -O3 -mcpu=apple-a18 -fno-math-errno -fno-trapping-math -fomit-frame-pointer)
else()
    add_executable(bf3 ${RT})
    set_target_properties(bf3 PROPERTIES ENABLE_EXPORTS ON)
    target_link_options(bf3 PRIVATE -rdynamic)
    target_link_libraries(bf3 PRIVATE
        ${XR}/build/XenonUtils/libXenonUtils.a ${XR}/build/thirdparty/disasm/libdisasm.a
        ${XR}/build/thirdparty/fmt/libfmt.a ${XR}/build/thirdparty/xxHash/cmake_unofficial/libxxhash.a)
endif()
target_include_directories(bf3 PRIVATE ${CMAKE_SOURCE_DIR}/refs/moltenvk/MoltenVK/MoltenVK/include runtime ${R}/ppc ${XR}/thirdparty/simde
    ${XR}/thirdparty/tiny-AES-c ${XR}/thirdparty/TinySHA1 ${XR}/thirdparty/libmspack/libmspack/mspack ${XR}/XenonUtils)
if(IOS)
    target_compile_definitions(bf3 PRIVATE MW2_DIAGNOSTICS=$<BOOL:${BF3_DIAGNOSTICS}>)
else()
    target_compile_definitions(bf3 PRIVATE MW2_DIAGNOSTICS=$<BOOL:${BF3_DIAGNOSTICS}> MW2_TRACE_INDIRECT=1 BF3_IMPORT_TRACE=1)
endif()
target_link_libraries(bf3 PRIVATE ppc_launcher ppc_bi ppc_main pthread)

# ---- embedded Lua 5.4 (fun-bots host, MP mode only) -------------------------------
add_subdirectory(third_party/lua54)
target_link_libraries(bf3 PRIVATE lua54)

# ---- XMA decoder -----------------------------------------------------------------
add_subdirectory(third_party/ffmpeg-xenia)
target_link_libraries(bf3 PRIVATE ffmpeg_xma)

# ---- Vulkan / SDL ----------------------------------------------------------------
if(BF3_USE_SDL)
    include(FetchContent)
    FetchContent_Declare(SDL3 GIT_REPOSITORY https://github.com/libsdl-org/SDL.git GIT_TAG release-3.2.8 GIT_SHALLOW TRUE)
    set(SDL_SHARED OFF CACHE BOOL "" FORCE)
    set(SDL_STATIC ON CACHE BOOL "" FORCE)
    set(SDL_TEST OFF CACHE BOOL "" FORCE)
    set(SDL_TESTS OFF CACHE BOOL "" FORCE)
    set(SDL_TEST_LIBRARY OFF CACHE BOOL "" FORCE)
    if(APPLE)
        set(SDL_OPENGL OFF CACHE BOOL "" FORCE)
        set(SDL_OPENGLES OFF CACHE BOOL "" FORCE)
    endif()
    FetchContent_MakeAvailable(SDL3)
    target_link_libraries(bf3 PRIVATE SDL3::SDL3-static)
    target_compile_definitions(bf3 PRIVATE MW2_USE_SDL=1)
    if(APPLE)
        set(MVK ${CMAKE_SOURCE_DIR}/refs/moltenvk/MoltenVK/MoltenVK CACHE PATH "")
        target_include_directories(bf3 PRIVATE ${MVK}/include)
        target_link_libraries(bf3 PRIVATE ${MVK}/static/MoltenVK.xcframework/ios-arm64/libMoltenVK.a
            "-framework Metal" "-framework IOSurface" "-framework QuartzCore" "-framework UIKit")
        target_compile_definitions(bf3 PRIVATE MW2_HAVE_VULKAN=1)
    else()
        find_package(Vulkan)
        if(Vulkan_FOUND)
            target_link_libraries(bf3 PRIVATE Vulkan::Vulkan)
            target_compile_definitions(bf3 PRIVATE MW2_HAVE_VULKAN=1)
        else()
            find_library(BF3_VULKAN_LIB NAMES vulkan libvulkan.so.1 PATHS /usr/lib64 /usr/lib/x86_64-linux-gnu)
            if(BF3_VULKAN_LIB)
                message(STATUS "Using Vulkan loader ${BF3_VULKAN_LIB} with bundled headers")
                target_link_libraries(bf3 PRIVATE "${BF3_VULKAN_LIB}")
                target_compile_definitions(bf3 PRIVATE MW2_HAVE_VULKAN=1)
            endif()
        endif()
    endif()
endif()
