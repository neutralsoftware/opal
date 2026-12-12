cmake_minimum_required(VERSION 3.21)
project(Opal VERSION 1.0.0 LANGUAGES C CXX)

include(FetchContent)

set(OPAL_BACKEND AUTO CACHE STRING "AUTO, METAL, VULKAN, or OPENGL")
set_property(CACHE OPAL_BACKEND PROPERTY STRINGS AUTO METAL VULKAN OPENGL)

string(TOUPPER "${OPAL_BACKEND}" OPAL_BACKEND)

set(OPAL_RESOLVED_BACKEND "${OPAL_BACKEND}")

if(OPAL_BACKEND STREQUAL "AUTO")
    if(APPLE)
        set(OPAL_RESOLVED_BACKEND METAL)
    else()
        set(OPAL_RESOLVED_BACKEND VULKAN)
    endif()
endif()

message(STATUS "Opal backend: ${OPAL_RESOLVED_BACKEND}")

if(NOT TARGET glm::glm AND NOT TARGET glm::glm-header-only AND NOT TARGET glm-header-only)
    FetchContent_Declare(glm GIT_REPOSITORY https://github.com/g-truc/glm.git GIT_TAG 1.0.1 GIT_SHALLOW TRUE)
    FetchContent_MakeAvailable(glm)
endif()

if(TARGET glm::glm-header-only)
    set(OPAL_GLM_TARGET glm::glm-header-only)
elseif(TARGET glm::glm)
    set(OPAL_GLM_TARGET glm::glm)
elseif(TARGET glm-header-only)
    set(OPAL_GLM_TARGET glm-header-only)
else()
    message(FATAL_ERROR "Opal could not resolve a GLM target")
endif()

if(NOT TARGET SDL3::SDL3-static AND NOT TARGET SDL3::SDL3 AND NOT TARGET SDL3-static)
    set(SDL_SHARED OFF CACHE BOOL "" FORCE)
    set(SDL_STATIC ON CACHE BOOL "" FORCE)
    set(SDL_TEST_LIBRARY OFF CACHE BOOL "" FORCE)
    set(SDL_TESTS OFF CACHE BOOL "" FORCE)
    FetchContent_Declare(SDL3 GIT_REPOSITORY https://github.com/libsdl-org/SDL.git GIT_TAG release-3.2.10 GIT_SHALLOW TRUE)
    FetchContent_MakeAvailable(SDL3)
endif()

if(TARGET SDL3::SDL3-static)
    set(OPAL_SDL_TARGET SDL3::SDL3-static)
elseif(TARGET SDL3::SDL3)
    set(OPAL_SDL_TARGET SDL3::SDL3)
elseif(TARGET SDL3-static)
    set(OPAL_SDL_TARGET SDL3-static)
else()
    message(FATAL_ERROR "Opal could not resolve an SDL3 target")
endif()

set(OPAL_COMMON_SOURCES
    src/buffer.cpp
    src/command_buffer.cpp
    src/device.cpp
    src/diagnostics.cpp
    src/framebuffer.cpp
    src/pipeline.cpp
    src/ray_tracing.cpp
    src/shaders.cpp
    src/texture.cpp
)

add_library(opal STATIC ${OPAL_COMMON_SOURCES})
add_library(Opal::Opal ALIAS opal)

set_target_properties(opal PROPERTIES CXX_EXTENSIONS OFF POSITION_INDEPENDENT_CODE ON EXPORT_NAME Opal)
target_compile_features(opal PUBLIC cxx_std_20)
target_compile_definitions(opal PRIVATE OPAL_VERSION="${PROJECT_VERSION}")

target_include_directories(opal
    PUBLIC
        $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
        $<INSTALL_INTERFACE:include>
    PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/src
        ${CMAKE_CURRENT_SOURCE_DIR}/src/metal
        ${CMAKE_CURRENT_SOURCE_DIR}/src/vulkan
        ${CMAKE_CURRENT_SOURCE_DIR}/third-party
)

target_link_libraries(opal PUBLIC
    $<BUILD_INTERFACE:${OPAL_GLM_TARGET}>
    $<BUILD_INTERFACE:${OPAL_SDL_TARGET}>
    $<INSTALL_INTERFACE:glm::glm>
    $<INSTALL_INTERFACE:SDL3::SDL3>
)

if(OPAL_RESOLVED_BACKEND STREQUAL "METAL")
    if(NOT APPLE)
        message(FATAL_ERROR "The Metal backend is available only on Apple platforms")
    endif()

    target_sources(opal PRIVATE
        src/metal/metal_state.cpp
    )

    target_compile_definitions(opal PUBLIC
        METAL
        GLM_FORCE_DEPTH_ZERO_TO_ONE
    )

    if(CMAKE_CXX_COMPILER_ID MATCHES "Clang")
        target_compile_options(opal PRIVATE -Wno-elaborated-enum-base)
    endif()

    find_library(OPAL_METAL_FRAMEWORK Metal REQUIRED)
    find_library(OPAL_METALFX_FRAMEWORK MetalFX REQUIRED)
    find_library(OPAL_COCOA_FRAMEWORK Cocoa REQUIRED)
    find_library(OPAL_QUARTZCORE_FRAMEWORK QuartzCore REQUIRED)

    target_link_libraries(opal PRIVATE
        ${OPAL_METAL_FRAMEWORK}
        ${OPAL_METALFX_FRAMEWORK}
        ${OPAL_COCOA_FRAMEWORK}
        ${OPAL_QUARTZCORE_FRAMEWORK}
    )

elseif(OPAL_RESOLVED_BACKEND STREQUAL "VULKAN")

    find_package(Vulkan REQUIRED)
    find_package(spirv_cross_core REQUIRED)
    find_package(spirv_cross_glsl REQUIRED)
    find_package(spirv_cross_reflect REQUIRED)

    set(SLANG_ENABLE_TESTS OFF CACHE BOOL "" FORCE)
    set(SLANG_ENABLE_EXAMPLES OFF CACHE BOOL "" FORCE)
    set(SLANG_ENABLE_SLANGD OFF CACHE BOOL "" FORCE)
    set(SLANG_ENABLE_SLANGC OFF CACHE BOOL "" FORCE)
    set(SLANG_ENABLE_SLANGI OFF CACHE BOOL "" FORCE)
    set(SLANG_ENABLE_REPLAYER OFF CACHE BOOL "" FORCE)

    set(SLANG_ENABLE_GFX OFF CACHE BOOL "" FORCE)

    set(SLANG_ENABLE_DXIL OFF CACHE BOOL "" FORCE)

    set(SLANG_ENABLE_CUDA OFF CACHE BOOL "" FORCE)
    set(SLANG_ENABLE_OPTIX OFF CACHE BOOL "" FORCE)
    set(SLANG_ENABLE_NVAPI OFF CACHE BOOL "" FORCE)
    set(SLANG_ENABLE_AFTERMATH OFF CACHE BOOL "" FORCE)

    set(OPAL_SLANG_LINKED_LIST
        "${CMAKE_CURRENT_SOURCE_DIR}/third-party/slang/source/core/slang-internally-linked-list.h"
    )
    file(READ "${OPAL_SLANG_LINKED_LIST}" OPAL_SLANG_LINKED_LIST_CONTENT)
    string(REPLACE
        "using InternallyLinkedListNode = InternallyLinkedList<T>::Node;"
        "using InternallyLinkedListNode = typename InternallyLinkedList<T>::Node;"
        OPAL_SLANG_LINKED_LIST_CONTENT
        "${OPAL_SLANG_LINKED_LIST_CONTENT}"
    )
    file(WRITE "${OPAL_SLANG_LINKED_LIST}" "${OPAL_SLANG_LINKED_LIST_CONTENT}")

    add_subdirectory(third-party/slang)

    target_link_libraries(opal PRIVATE
        slang
    )

    file(GLOB_RECURSE OPAL_VULKAN_SRCS ${CMAKE_CURRENT_SOURCE_DIR}/src/vulkan/*.cpp   )
    target_sources(opal PRIVATE
        ${OPAL_VULKAN_SRCS}
    )

    target_compile_definitions(opal PUBLIC
        VULKAN
        GLM_FORCE_DEPTH_ZERO_TO_ONE
    )

    target_link_libraries(opal PRIVATE
        Vulkan::Vulkan
        spirv-cross-core
        spirv-cross-glsl
        spirv-cross-reflect
    )

elseif(OPAL_RESOLVED_BACKEND STREQUAL "OPENGL")

    find_package(OpenGL REQUIRED)

    target_sources(opal PRIVATE
        third-party/glad/glad.c
    )

    target_compile_definitions(opal PUBLIC OPENGL)

    target_include_directories(opal INTERFACE
        ${CMAKE_CURRENT_SOURCE_DIR}/third-party
    )

    target_link_libraries(opal PRIVATE OpenGL::GL)

else()
    message(FATAL_ERROR "Invalid OPAL_BACKEND=${OPAL_BACKEND}")
endif()

option(OPAL_BUILD_C_ABI "Build the C ABI for Opal" OFF)

if(OPAL_BUILD_C_ABI)
    add_subdirectory(abi)
endif()
target_sources(opal PRIVATE src/super_resolution.cpp src/temporal_denoiser.cpp)
if(OPAL_RESOLVED_BACKEND STREQUAL "VULKAN")
    set(OPAL_DLSS_ROOT "" CACHE PATH "NVIDIA DLSS SDK root")
    set(OPAL_NGX_PROJECT_ID "" CACHE STRING "NGX project GUID")
    set(OPAL_FSR2_ROOT "" CACHE PATH "FidelityFX FSR2 SDK root")
    set(OPAL_OPTIX_ROOT "" CACHE PATH "OptiX SDK root")
    set(OPAL_CUDA_ROOT "" CACHE PATH "CUDA runtime SDK root")
    if(WIN32 AND OPAL_OPTIX_ROOT)
        find_library(OPAL_CUDA_DRIVER NAMES cuda PATHS "${OPAL_CUDA_ROOT}/lib/x64" REQUIRED)
        set_source_files_properties(src/temporal_denoiser.cpp src/vulkan/vulkan_device.cpp
            PROPERTIES COMPILE_DEFINITIONS OPAL_OPTIX)
        set_source_files_properties(src/temporal_denoiser.cpp PROPERTIES INCLUDE_DIRECTORIES
            "${OPAL_OPTIX_ROOT}/include;${OPAL_CUDA_ROOT}/include")
        target_link_libraries(opal PRIVATE "${OPAL_CUDA_DRIVER}" delayimp)
        target_link_options(opal INTERFACE "LINKER:/DELAYLOAD:nvcuda.dll")
    endif()
    if(OPAL_DLSS_ROOT)
        if(NOT OPAL_NGX_PROJECT_ID)
            message(FATAL_ERROR "Set OPAL_NGX_PROJECT_ID to your NGX project GUID")
        endif()
        find_library(OPAL_NGX_LIBRARY NAMES nvsdk_ngx_d nvsdk_ngx_s nvsdk_ngx PATHS "${OPAL_DLSS_ROOT}/lib/Windows_x86_64/x64" "${OPAL_DLSS_ROOT}/lib/Windows_x86_64" "${OPAL_DLSS_ROOT}/lib/Linux_x86_64" REQUIRED)
        target_compile_definitions(opal PRIVATE OPAL_DLSS OPAL_NGX_PROJECT_ID="${OPAL_NGX_PROJECT_ID}")
        target_include_directories(opal PRIVATE "${OPAL_DLSS_ROOT}/include")
        if(WIN32)
            find_library(OPAL_NGX_DEBUG NAMES nvsdk_ngx_d_dbg nvsdk_ngx_s_dbg
                PATHS "${OPAL_DLSS_ROOT}/lib/Windows_x86_64/x64")
            if(OPAL_NGX_DEBUG)
                target_link_libraries(opal PRIVATE debug "${OPAL_NGX_DEBUG}" optimized "${OPAL_NGX_LIBRARY}")
            else()
                target_link_libraries(opal PRIVATE "${OPAL_NGX_LIBRARY}")
            endif()
        else()
            target_link_libraries(opal PRIVATE "${OPAL_NGX_LIBRARY}")
        endif()
    endif()
    if(OPAL_FSR2_ROOT)
        find_library(OPAL_FSR2_LIBRARY NAMES ffx_fsr2_api_x64 ffx_fsr2_api PATHS "${OPAL_FSR2_ROOT}/bin/ffx_fsr2_api" "${OPAL_FSR2_ROOT}/bin" REQUIRED)
        find_library(OPAL_FSR2_VK_LIBRARY NAMES ffx_fsr2_api_vk_x64 ffx_fsr2_api_vk PATHS "${OPAL_FSR2_ROOT}/bin/ffx_fsr2_api" "${OPAL_FSR2_ROOT}/bin" REQUIRED)
        target_compile_definitions(opal PRIVATE OPAL_FSR2)
        target_include_directories(opal PRIVATE "${OPAL_FSR2_ROOT}/src/ffx-fsr2-api")
        find_library(OPAL_FSR2_DEBUG NAMES ffx_fsr2_api_x64d PATHS "${OPAL_FSR2_ROOT}/bin/ffx_fsr2_api")
        find_library(OPAL_FSR2_VK_DEBUG NAMES ffx_fsr2_api_vk_x64d PATHS "${OPAL_FSR2_ROOT}/bin/ffx_fsr2_api")
        if(OPAL_FSR2_DEBUG AND OPAL_FSR2_VK_DEBUG)
            target_link_libraries(opal PRIVATE debug "${OPAL_FSR2_VK_DEBUG}" debug "${OPAL_FSR2_DEBUG}"
                optimized "${OPAL_FSR2_VK_LIBRARY}" optimized "${OPAL_FSR2_LIBRARY}")
        else()
            target_link_libraries(opal PRIVATE "${OPAL_FSR2_VK_LIBRARY}" "${OPAL_FSR2_LIBRARY}")
        endif()
    endif()
endif()
