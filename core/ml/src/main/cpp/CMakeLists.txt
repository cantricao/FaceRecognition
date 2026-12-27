cmake_minimum_required(VERSION 3.22.1)
project(vulkan_vision_jni LANGUAGES C CXX)

set(CMAKE_POSITION_INDEPENDENT_CODE ON)

if(NOT DEFINED NATIVE_SDK_DIR)
    message(FATAL_ERROR "NATIVE_SDK_DIR must be passed from Gradle")
endif()

# ---------------------------------------------------------------------------
# 1. Compile Vulkan 1.3 compute shaders (.comp -> .spv -> C++ constexpr header)
# ---------------------------------------------------------------------------
# NDK r30 removed bundled shaderc/glslc, so search system PATH first.
find_program(GLSLC_EXECUTABLE glslc
    HINTS "/usr/bin"
          "/usr/local/bin"
          "${ANDROID_NDK}/shader-tools/linux-x86_64"
          "${ANDROID_NDK}/shader-tools/darwin-x86_64"
          "${ANDROID_NDK}/shader-tools/windows-x86_64"
          "${ANDROID_NDK}/../28.2.13676358/shader-tools/linux-x86_64"
    REQUIRED)
find_package(Python3 REQUIRED COMPONENTS Interpreter)

set(SHADER_OUT_DIR "${CMAKE_CURRENT_BINARY_DIR}/generated_shaders")
file(MAKE_DIRECTORY "${SHADER_OUT_DIR}")

function(compile_shader SHADER_FILE SYMBOL_NAME)
    set(SRC "${CMAKE_CURRENT_SOURCE_DIR}/shaders/${SHADER_FILE}")
    string(REPLACE "." "_" SHADER_SAFE "${SHADER_FILE}")
    set(SPV "${SHADER_OUT_DIR}/${SHADER_SAFE}.spv")
    set(HDR "${SHADER_OUT_DIR}/${SHADER_SAFE}_spv.h")
    add_custom_command(
        OUTPUT "${HDR}"
        COMMAND "${GLSLC_EXECUTABLE}" --target-env=vulkan1.3 -O "${SRC}" -o "${SPV}"
        COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/shaders/spv_to_header.py"
                "${SPV}" "${HDR}" "${SYMBOL_NAME}"
        DEPENDS "${SRC}" "${CMAKE_CURRENT_SOURCE_DIR}/shaders/spv_to_header.py"
        COMMENT "Compiling Vulkan 1.3 shader ${SHADER_FILE}"
        VERBATIM)
    set(GENERATED_SHADER_HEADERS ${GENERATED_SHADER_HEADERS} "${HDR}" PARENT_SCOPE)
endfunction()

function(compile_comp_shader SHADER_NAME SYMBOL_NAME)
    set(SRC "${CMAKE_CURRENT_SOURCE_DIR}/shaders/${SHADER_NAME}.comp")
    set(SPV "${SHADER_OUT_DIR}/${SHADER_NAME}.spv")
    set(HDR "${SHADER_OUT_DIR}/${SHADER_NAME}_spv.h")
    add_custom_command(
        OUTPUT "${HDR}"
        COMMAND "${GLSLC_EXECUTABLE}" --target-env=vulkan1.3 -O "${SRC}" -o "${SPV}"
        COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/shaders/spv_to_header.py"
                "${SPV}" "${HDR}" "${SYMBOL_NAME}"
        DEPENDS "${SRC}" "${CMAKE_CURRENT_SOURCE_DIR}/shaders/spv_to_header.py"
        COMMENT "Compiling Vulkan 1.3 compute shader ${SHADER_NAME}.comp"
        VERBATIM)
    set(GENERATED_SHADER_HEADERS ${GENERATED_SHADER_HEADERS} "${HDR}" PARENT_SCOPE)
endfunction()

set(GENERATED_SHADER_HEADERS "")
compile_comp_shader(camera_yuv_to_rgba kCameraYuvToRgbaSpv)
compile_comp_shader(preprocess_litert_blob kPreprocessLitertBlobSpv)
compile_comp_shader(preprocess_litert_blob_quant kPreprocessLitertBlobQuantSpv)
compile_comp_shader(preprocess_external_yuv_to_tensor kPreprocessExternalYuvToTensorSpv)
compile_comp_shader(camera_effect_tonemap_overlay kCameraEffectTonemapOverlaySpv)
compile_comp_shader(tracking_luma_downsample kTrackingLumaDownsampleSpv)
compile_comp_shader(tracking_lk_ncc kTrackingLkNccSpv)
compile_shader(face_paint_pbr.vert kFacePaintPbrVertSpv)
compile_shader(face_paint_pbr.frag kFacePaintPbrFragSpv)

add_custom_target(vulkan_shaders DEPENDS ${GENERATED_SHADER_HEADERS})

# ---------------------------------------------------------------------------
# 2. Prebuilt LiteRT 2.5.0 C API (linked against libLiteRt.so extracted from AAR)
# ---------------------------------------------------------------------------
set(LITERT_VERSION "2.5.0")
set(LITERT_CC_SDK_DIR "${NATIVE_SDK_DIR}/litert_cc_sdk_${LITERT_VERSION}")
set(LITERT_LIB_PATH "${NATIVE_SDK_DIR}/litert-jni-${LITERT_VERSION}/${ANDROID_ABI}/libLiteRt.so")
if(NOT EXISTS "${LITERT_LIB_PATH}")
    message(FATAL_ERROR "Missing LiteRT runtime library: ${LITERT_LIB_PATH}")
endif()

add_library(litert_c_api SHARED IMPORTED)
set_target_properties(litert_c_api PROPERTIES
    IMPORTED_LOCATION "${LITERT_LIB_PATH}"
    INTERFACE_INCLUDE_DIRECTORIES "${LITERT_CC_SDK_DIR}")

# ---------------------------------------------------------------------------
# 3. OpenCV 5.1.0 via Prefab
# ---------------------------------------------------------------------------
find_package(OpenCV REQUIRED CONFIG)

# ---------------------------------------------------------------------------
# 4. NCNN Android Vulkan built from source with NDK r30 at ANDROID_PLATFORM=android-26
#    (enables VkAndroidHardwareBufferImageAllocator + ImportAndroidHardwareBufferPipeline)
# ---------------------------------------------------------------------------
set(NCNN_SHARED_LIB OFF CACHE BOOL "" FORCE)
set(NCNN_VULKAN ON CACHE BOOL "" FORCE)
set(NCNN_SIMPLEVK ON CACHE BOOL "" FORCE)
set(NCNN_SYSTEM_GLSLANG OFF CACHE BOOL "" FORCE)
set(NCNN_OPENMP ON CACHE BOOL "" FORCE)
set(NCNN_THREADS ON CACHE BOOL "" FORCE)
set(NCNN_PLATFORM_API ON CACHE BOOL "" FORCE)
set(NCNN_PIXEL ON CACHE BOOL "" FORCE)
set(NCNN_PIXEL_ROTATE ON CACHE BOOL "" FORCE)
set(NCNN_PIXEL_AFFINE ON CACHE BOOL "" FORCE)
set(NCNN_PIXEL_DRAWING OFF CACHE BOOL "" FORCE)
set(NCNN_BUILD_BENCHMARK OFF CACHE BOOL "" FORCE)
set(NCNN_BUILD_EXAMPLES OFF CACHE BOOL "" FORCE)
set(NCNN_BUILD_TOOLS OFF CACHE BOOL "" FORCE)
set(NCNN_BUILD_TESTS OFF CACHE BOOL "" FORCE)
set(NCNN_INSTALL_SDK OFF CACHE BOOL "" FORCE)

add_subdirectory(
    "${NATIVE_SDK_DIR}/ncnn-20261020-full-source"
    "${CMAKE_CURRENT_BINARY_DIR}/ncnn_build"
    EXCLUDE_FROM_ALL)

# ---------------------------------------------------------------------------
# 5. Unified native shared library (C++20, Vulkan 1.3, 16 KB ELF page aligned)
# ---------------------------------------------------------------------------
add_library(vulkan_vision_jni SHARED
    VulkanContext.cpp
    VulkanOverlayState.cpp
    VulkanComputeTracker.cpp
    VulkanFaceMeshState.cpp
    VulkanFaceMeshRenderer.cpp
    AhwbPipelineBuffers.cpp
    LiteRtAhwbEngine.cpp
    OpenCvAhwbDetector.cpp
    NcnnVulkanAhwbDetector.cpp
    PostProcessor.cpp
    VulkanCameraRenderer.cpp
    VulkanVisionJni.cpp
    tracking/CpuSimdObjectTracker.cpp
    ${GENERATED_SHADER_HEADERS})

add_dependencies(vulkan_vision_jni vulkan_shaders)
set_target_properties(vulkan_vision_jni PROPERTIES
    CXX_STANDARD 20
    CXX_STANDARD_REQUIRED ON)

target_include_directories(vulkan_vision_jni PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}"
    "${CMAKE_CURRENT_SOURCE_DIR}/tracking"
    "${SHADER_OUT_DIR}"
    "${LITERT_CC_SDK_DIR}")

set_source_files_properties(OpenCvAhwbDetector.cpp PROPERTIES
    COMPILE_OPTIONS "-fexceptions;-frtti")

target_compile_options(vulkan_vision_jni PRIVATE
    -std=c++20
    -O3
    -Wall
    -Wextra
    -Wno-unused-parameter
    -Wno-missing-field-initializers)

target_link_options(vulkan_vision_jni PRIVATE
    "-Wl,-z,max-page-size=16384")

target_link_libraries(vulkan_vision_jni PRIVATE
    litert_c_api
    ncnn
    OpenCV::opencv_java5
    vulkan
    android
    nativewindow
    jnigraphics
    log)
