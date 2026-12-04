cmake_minimum_required(VERSION 3.11)
set(CMAKE_C_STANDARD 11)
set(CMAKE_CXX_STANDARD 11)

set(FFPIC_ROOT "${CMAKE_CURRENT_SOURCE_DIR}")
set(FFPIC_CONFIG_DIR "${CMAKE_CURRENT_BINARY_DIR}")

if("${FFPIC_ROOT}" STREQUAL "${FFPIC_CONFIG_DIR}")
  message(
    FATAL_ERROR "Building from within the source tree is not supported.\n"
    "Hint: Run these commands\n"
    "$ rm -rf CMakeCache.txt CMakeFiles\n"
    "$ mkdir -p ffpic_build\n" "$ cd ffpic_build\n"
    "And re-run CMake from the ffpic_build directory.")
endif()

project(FFPIC C CXX)

# GENERATED source property global visibility.
if(POLICY CMP0118)
  cmake_policy(SET CMP0118 NEW)
endif()

# Enable generators like Xcode and Visual Studio to place projects in folders.
set_property(GLOBAL PROPERTY USE_FOLDERS TRUE)

if (NOT MSVC)
  if (CMAKE_BUILD_TYPE STREQUAL "Debug")
    set(CMAKE_C_FLAGS "${CMAKE_C_FLAGS} -fno-omit-frame-pointer -g -O0")
  else()
    set(CMAKE_C_FLAGS "${CMAKE_C_FLAGS}")
  endif()

  set(CMAKE_C_FLAGS "${CMAKE_C_FLAGS} -Werror")
  set(CMAKE_C_FLAGS "${CMAKE_C_FLAGS} -march=native")
  set(CMAKE_C_FLAGS "${CMAKE_C_FLAGS} -pedantic -Wall -Wextra")
  # the lock free queue stores its tagged head/tail through uintptr_t casts
  set(CMAKE_C_FLAGS "${CMAKE_C_FLAGS} -fno-strict-aliasing")

  set(CMAKE_EXE_LINKER_FLAGS_RELEASE "${CMAKE_EXE_LINKER_FLAGS_RELEASE} -rdynamic")

endif()

if (CMAKE_COMPILER_IS_GNUCXX)
    set(CMAKE_CXX_FLAGS "${CMAKE_CXX_FLAGS} -march=native")
    set(CMAKE_CXX_FLAGS "${CMAKE_CXX_FLAGS} -pedantic -Wall -Wextra")
endif(CMAKE_COMPILER_IS_GNUCXX)

option(FFPIC_ENABLE_SANITIZERS "Instrument the build with address and undefined behaviour sanitizers" OFF)
if (FFPIC_ENABLE_SANITIZERS AND NOT MSVC)
  set(CMAKE_C_FLAGS "${CMAKE_C_FLAGS} -fsanitize=address,undefined -fno-sanitize-recover=all")
  # the Metal backend is Objective-C, which does not read CMAKE_C_FLAGS
  set(CMAKE_OBJC_FLAGS "${CMAKE_OBJC_FLAGS} -fsanitize=address,undefined -fno-sanitize-recover=all")
  set(CMAKE_EXE_LINKER_FLAGS "${CMAKE_EXE_LINKER_FLAGS} -fsanitize=address,undefined")
endif()

list(APPEND FFPIC_DIRS
  "${FFPIC_ROOT}/display"
  "${FFPIC_ROOT}/format"
  "${FFPIC_ROOT}/coding"
  "${FFPIC_ROOT}/utils"
  "${FFPIC_ROOT}/arch"
  "${FFPIC_ROOT}/arch/x86"
  "${FFPIC_ROOT}/arch/opencl")

list(APPEND FFPIC_DISPLAY
  "${FFPIC_ROOT}/display/display.c")
list(APPEND FFPIC_SDL
  "${FFPIC_ROOT}/display/sdl_screen.c")

list(APPEND FFPIC_CODING
  "${FFPIC_ROOT}/coding/lzw.c"
  "${FFPIC_ROOT}/coding/lz77.c"
  "${FFPIC_ROOT}/coding/huffman.c"
  "${FFPIC_ROOT}/coding/deflate.c"
  "${FFPIC_ROOT}/coding/booldec.c"
  "${FFPIC_ROOT}/coding/golomb.c"
  "${FFPIC_ROOT}/coding/cabac.c"
  "${FFPIC_ROOT}/coding/av1_tables.c"
  "${FFPIC_ROOT}/coding/av1.c"
  "${FFPIC_ROOT}/coding/av1_decode.c"
  "${FFPIC_ROOT}/coding/av1_filter.c"
  "${FFPIC_ROOT}/coding/av1_grain.c"
  "${FFPIC_ROOT}/coding/av1_recon.c"
  "${FFPIC_ROOT}/coding/mq.c"
  "${FFPIC_ROOT}/coding/rans.c"
  "${FFPIC_ROOT}/coding/nic.c"
  "${FFPIC_ROOT}/coding/nic_common.c"
  "${FFPIC_ROOT}/coding/nic_grouped.c"
  "${FFPIC_ROOT}/coding/nic_int.c"
  "${FFPIC_ROOT}/coding/predict.c"
  "${FFPIC_ROOT}/coding/vp8l.c"
  "${FFPIC_ROOT}/utils/crc.c"
  "${FFPIC_ROOT}/utils/sha256.c"
  "${FFPIC_ROOT}/utils/alder.c"
  "${FFPIC_ROOT}/utils/hexdump.c"
  "${FFPIC_ROOT}/utils/bitstream.c"
  "${FFPIC_ROOT}/utils/utils.c"
  "${FFPIC_ROOT}/utils/vlog.c"
  "${FFPIC_ROOT}/utils/byteorder.c"
  "${FFPIC_ROOT}/utils/idct.c"
  "${FFPIC_ROOT}/utils/queue.c"
  "${FFPIC_ROOT}/utils/colorspace.c"
  "${FFPIC_ROOT}/utils/mfile.c"
  "${FFPIC_ROOT}/coding/hevc.c"
  "${FFPIC_ROOT}/coding/hevc_ps.c"
  "${FFPIC_ROOT}/coding/hevc_recon.c"
  "${FFPIC_ROOT}/coding/hevc_filter.c")

list(APPEND FFPIC_FORMART
  "${FFPIC_ROOT}/format/png.c"
  "${FFPIC_ROOT}/format/gif.c"
  "${FFPIC_ROOT}/format/bmp.c"
  "${FFPIC_ROOT}/format/tiff.c"
  "${FFPIC_ROOT}/format/pnm.c"
  "${FFPIC_ROOT}/format/jpg.c"
  "${FFPIC_ROOT}/format/tga.c"
  "${FFPIC_ROOT}/format/ico.c"
  "${FFPIC_ROOT}/format/basemedia.c"
  "${FFPIC_ROOT}/format/mediaitem.c"
  "${FFPIC_ROOT}/format/exr.c"
  "${FFPIC_ROOT}/format/psd.c"
  "${FFPIC_ROOT}/format/svg.c"
  "${FFPIC_ROOT}/format/file.c"
  "${FFPIC_ROOT}/format/webp.c"
  "${FFPIC_ROOT}/format/jp2.c"
  "${FFPIC_ROOT}/format/jp2_dec.c"
  "${FFPIC_ROOT}/format/heif.c"
  "${FFPIC_ROOT}/format/heif_write.c"
  "${FFPIC_ROOT}/format/avif.c"
  "${FFPIC_ROOT}/format/bpg.c"
  "${FFPIC_ROOT}/format/nic.c")

# The display backend is SDL3, which carries the 16 bit pixel formats the
# high bit depth decoders produce.  Prefer a system installation and fall
# back to a pinned release so a fresh build tree works without one.
find_package(SDL3 CONFIG QUIET)
if (NOT SDL3_FOUND)
  if (CMAKE_VERSION VERSION_LESS 3.14)
    message(FATAL_ERROR "SDL3 is not installed; building it needs CMake 3.14+")
  endif()
  include(FetchContent)
  FetchContent_Declare(SDL3
    GIT_REPOSITORY https://github.com/libsdl-org/SDL.git
    GIT_TAG release-3.4.18
    GIT_SHALLOW TRUE)
  set(SDL_SHARED OFF CACHE BOOL "" FORCE)
  set(SDL_STATIC ON CACHE BOOL "" FORCE)
  # xtest is only for injected input and pulls an extra dev package
  set(SDL_X11_XTEST OFF CACHE BOOL "" FORCE)
  set(SDL_TEST OFF CACHE BOOL "" FORCE)
  set(SDL_TESTS OFF CACHE BOOL "" FORCE)
  set(SDL_EXAMPLES OFF CACHE BOOL "" FORCE)
  # the project wide -Werror/-Wall flags are for its own sources only
  set(_ffpic_c_flags "${CMAKE_C_FLAGS}")
  set(CMAKE_C_FLAGS "")
  FetchContent_MakeAvailable(SDL3)
  set(CMAKE_C_FLAGS "${_ffpic_c_flags}")
  set(SDL3_FOUND TRUE)
endif()
find_package(OpenCL)
find_library(MATH_LIBRARY m)
find_package(Vulkan)
if(APPLE)
  find_library(METAL_FRAMEWORK Metal)
  find_library(FOUNDATION_FRAMEWORK Foundation)
  if(METAL_FRAMEWORK AND FOUNDATION_FRAMEWORK)
    enable_language(OBJC)
    set(Metal_FOUND TRUE)
  endif()
endif()

list(APPEND FFPIC_ACCL
  "${FFPIC_ROOT}/arch/accl.c"
  "${FFPIC_ROOT}/arch/x86/sse2.c"
  "${FFPIC_ROOT}/arch/x86/avx.c"
  "${FFPIC_ROOT}/arch/x86/colorspace.c"
  "${FFPIC_ROOT}/arch/x86/idct.c"
  "${FFPIC_ROOT}/arch/x86/predict.c"
  "${FFPIC_ROOT}/arch/x86/quant.c")
if(OpenCL_FOUND)
  SET(CLSOURCE_COMPILER xxd)
  set(OPENCL_GEN_DIR ${CMAKE_CURRENT_BINARY_DIR})
  FILE(GLOB_RECURSE OPENCL_SOURCES "${FFPIC_ROOT}/arch/opencl/*.cl")
  FOREACH(INPUT_FILE ${OPENCL_SOURCES})
      get_filename_component(INPUT_NAME ${INPUT_FILE} NAME)
      SET(OUTPUT_FILE ${OPENCL_GEN_DIR}/${INPUT_NAME}_xx.h)
      ADD_CUSTOM_COMMAND(
          OUTPUT ${OUTPUT_FILE}
          COMMAND ${CLSOURCE_COMPILER} -i ${INPUT_FILE} | sed 's/[a-z_A-Z0-9]*opcl_cl/srcstr/g' > ${OUTPUT_FILE}
          DEPENDS ${INPUT_FILE}
          COMMENT "Compiling ${INPUT_FILE} to binary")
      LIST(APPEND FFPIC_ACCL ${OUTPUT_FILE})
  ENDFOREACH()

  list(APPEND FFPIC_ACCL
    "${FFPIC_ROOT}/arch/opencl/opcl.c")
endif()

if (Vulkan_FOUND)
  set(SPIRV_DIR ${CMAKE_CURRENT_BINARY_DIR})

  # The glslc to use.  A Vulkan SDK's own glslc is preferred because the
  # distro shaderc is often too old for the newer extensions (the int8 dot
  # product needs GL_EXT_integer_dot_product, which shaderc 2023.8 lacks);
  # GLSLC_EXECUTABLE, then $VULKAN_SDK, then PATH.
  if (DEFINED GLSLC_EXECUTABLE AND EXISTS "${GLSLC_EXECUTABLE}")
    set(FFPIC_GLSLC "${GLSLC_EXECUTABLE}")
  elseif (DEFINED ENV{VULKAN_SDK} AND EXISTS "$ENV{VULKAN_SDK}/bin/glslc")
    set(FFPIC_GLSLC "$ENV{VULKAN_SDK}/bin/glslc")
  else()
    find_program(FFPIC_GLSLC NAMES glslc)
  endif()
  if (NOT FFPIC_GLSLC)
    message(FATAL_ERROR "glslc not found; set GLSLC_EXECUTABLE or VULKAN_SDK")
  endif()
  message(STATUS "NIC shaders compiled with ${FFPIC_GLSLC}")

  FILE(GLOB_RECURSE SHADER_FILES "${FFPIC_ROOT}/arch/vulkan/*.comp")
  FOREACH(SHADER ${SHADER_FILES})
    get_filename_component(SHADER_NAME ${SHADER} NAME_WE)
    if (SHADER_NAME MATCHES "_dp4a$" AND NOT FFPIC_GLSLC_HAS_DOT)
      continue()   # this glslc cannot compile it; vk_nic.c sees no header
    endif()
    set(SPIRV_FILE ${SPIRV_DIR}/${SHADER_NAME}.spv)
    set(HEADER_FILE ${SPIRV_DIR}/${SHADER_NAME}.h)

    add_custom_command(
        OUTPUT ${SPIRV_FILE}
        COMMAND ${FFPIC_GLSLC} -c ${SHADER} -fshader-stage=compute -o ${SPIRV_FILE}
        DEPENDS ${SHADER}
        COMMENT "Compiling ${SHADER_NAME} to SPIR-V"
    )

    add_custom_command(
        OUTPUT ${HEADER_FILE}
        COMMAND xxd -i ${SPIRV_FILE} | sed "s/[_a-zA-Z0-9]*${SHADER_NAME}/${SHADER_NAME}/g" > ${HEADER_FILE}
        DEPENDS ${SPIRV_FILE}
        COMMENT "Converting ${SPIRV} to header file"
    )

    list(APPEND SPIRV_HEADERS ${HEADER_FILE})
  ENDFOREACH()
  message("${SPIRV_HEADERS}")
  list(APPEND FFPIC_ACCL
    "${FFPIC_ROOT}/arch/vulkan/vk_idct.c"
    "${FFPIC_ROOT}/arch/vulkan/vk_nic.c")
  # the NIC decoder picks up the GPU convolution when Vulkan is present; the
  # macro keeps coding/nic_int.c free of a hard Vulkan dependency
  add_definitions(-DFFPIC_HAVE_VULKAN_NIC=1)
  include_directories("${FFPIC_ROOT}/arch/vulkan")
endif()

if(Metal_FOUND)
  # the shader is compiled from source at run time, so it goes in as a byte
  # array; xxd runs next to the file to keep the array name free of the path
  set(METAL_SHADER "${FFPIC_ROOT}/arch/metal/mtl_idct.metal")
  set(METAL_HEADER "${CMAKE_CURRENT_BINARY_DIR}/mtl_idct.metal.h")
  add_custom_command(
      OUTPUT ${METAL_HEADER}
      COMMAND xxd -i mtl_idct.metal > ${METAL_HEADER}
      WORKING_DIRECTORY "${FFPIC_ROOT}/arch/metal"
      DEPENDS ${METAL_SHADER}
      COMMENT "Embedding ${METAL_SHADER}")
  set(METAL_SOURCE "${FFPIC_ROOT}/arch/metal/mtl_idct.m")
  set_source_files_properties(${METAL_SOURCE} PROPERTIES
      COMPILE_OPTIONS "-fobjc-arc;-Wall;-Wextra;-Werror"
      OBJECT_DEPENDS ${METAL_HEADER})
  list(APPEND FFPIC_ACCL ${METAL_SOURCE} ${METAL_HEADER})
endif()

add_library(ffpic ${FFPIC_DISPLAY} ${FFPIC_FORMART} ${FFPIC_ACCL} ${FFPIC_CODING})
target_include_directories(ffpic PRIVATE ${FFPIC_DIRS})
# the spirv blobs and opencl source arrays are generated into the build tree
target_include_directories(ffpic PRIVATE ${CMAKE_CURRENT_BINARY_DIR})


if (Vulkan_FOUND)
  add_custom_target(compile_shaders DEPENDS ${SPIRV_HEADERS})
  add_dependencies(ffpic compile_shaders)
  target_include_directories(ffpic PRIVATE ${SPIRV_DIR})
endif ()

if(OpenCL_FOUND)
  target_compile_options(ffpic PRIVATE -DENABLE_OPENCL)
endif()

if(Metal_FOUND)
  target_include_directories(ffpic PRIVATE "${FFPIC_ROOT}/arch/metal")
  target_compile_definitions(ffpic PRIVATE ENABLE_METAL)
  # the plain signature, like the OpenCL one below; the frameworks still
  # carry over to every executable that links the static library
  target_link_libraries(ffpic ${METAL_FRAMEWORK} ${FOUNDATION_FRAMEWORK})
endif()

add_executable(picinfo "${FFPIC_ROOT}/app/picinfo.c")
add_executable(transcode "${FFPIC_ROOT}/app/transcode.c")

if(Vulkan_FOUND)
  target_include_directories(ffpic PRIVATE ${Vulkan_INCLUDE_DIRS})
  include_directories(ffpic "${FFPIC_ROOT}/arch/vulkan/")
  target_compile_options(ffpic PRIVATE -DENABLE_VULKAN)
endif()

if(SDL3_FOUND)
  add_executable(sdlshow "${FFPIC_ROOT}/app/sdlshow.c" ${FFPIC_SDL})
  target_link_libraries(sdlshow ffpic m)
  target_include_directories(sdlshow PRIVATE ${FFPIC_DIRS})
endif(SDL3_FOUND)

target_link_libraries(picinfo ffpic m ${CMAKE_DL_LIBS})
target_link_libraries(transcode ffpic m ${CMAKE_DL_LIBS})
target_include_directories(picinfo PRIVATE ${FFPIC_DIRS})
target_include_directories(transcode PRIVATE ${FFPIC_DIRS})

if(SDL3_FOUND)
  target_link_libraries(sdlshow SDL3::SDL3)
endif(SDL3_FOUND)

if(OpenCL_FOUND)
  target_include_directories(ffpic PRIVATE ${OpenCL_INCLUDE_DIRS})
  target_compile_definitions(ffpic PRIVATE CL_SILENCE_DEPRECATION)
  target_link_libraries(ffpic OpenCL::OpenCL)
  target_link_libraries(picinfo OpenCL::OpenCL)
  target_link_libraries(transcode OpenCL::OpenCL)
  if(SDL3_FOUND)
    target_link_libraries(sdlshow OpenCL::OpenCL)
  endif(SDL3_FOUND)
endif()

if (Vulkan_FOUND)
  target_link_libraries(ffpic ${CMAKE_DL_LIBS})
  target_link_libraries(picinfo ${CMAKE_DL_LIBS})
  target_link_libraries(transcode ${CMAKE_DL_LIBS})
  if(SDL3_FOUND)
    target_link_libraries(sdlshow ${CMAKE_DL_LIBS})
  endif(SDL3_FOUND)
endif()

include(CTest)
option(BUILD_TESTING "Build the test cases" OFF)
if (BUILD_TESTING)
  enable_testing()
  add_subdirectory(tests)
endif()
