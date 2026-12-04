cmake_minimum_required(VERSION 3.6)

set(HUFFMAN_TEST ${CMAKE_CURRENT_SOURCE_DIR}/test_huffman.c)
add_executable(test_huffman ${HUFFMAN_TEST})
target_include_directories(test_huffman PRIVATE ${FFPIC_DIRS})
target_link_libraries(test_huffman ffpic m)
add_test(NAME test_huffman COMMAND test_huffman)


set(BITSTREAM_TEST ${CMAKE_CURRENT_SOURCE_DIR}/test_bitstream.c)
add_executable(test_bitstream ${BITSTREAM_TEST})
target_include_directories(test_bitstream PRIVATE ${FFPIC_DIRS})
target_link_libraries(test_bitstream ffpic m)
add_test(NAME test_bitstream COMMAND test_bitstream)


set(BITSTREAM_TEST ${CMAKE_CURRENT_SOURCE_DIR}/test_queue.c)
add_executable(test_queue ${BITSTREAM_TEST})
target_include_directories(test_queue PRIVATE ${FFPIC_DIRS})
target_link_libraries(test_queue ffpic m pthread)
add_test(NAME test_queue COMMAND test_queue)


set(DCT_TEST ${CMAKE_CURRENT_SOURCE_DIR}/test_dct.c)
add_executable(test_dct ${DCT_TEST})
target_include_directories(test_dct PRIVATE ${FFPIC_DIRS})
target_link_libraries(test_dct ffpic m)
if(Vulkan_FOUND)
  # the GPU tests compile only with the backend in the library
  target_compile_definitions(test_dct PRIVATE ENABLE_VULKAN)
endif()
if(Metal_FOUND)
  # the batch entry point is Metal's own, outside the accl ops table
  target_compile_definitions(test_dct PRIVATE ENABLE_METAL)
  target_include_directories(test_dct PRIVATE "${FFPIC_ROOT}/arch/metal")
endif()
add_test(NAME test_dct COMMAND test_dct)


set(CABAC_TEST ${CMAKE_CURRENT_SOURCE_DIR}/test_cabac.c)
add_executable(test_cabac ${CABAC_TEST})
target_include_directories(test_cabac PRIVATE ${FFPIC_DIRS})
target_link_libraries(test_cabac ffpic m)
add_test(NAME test_cabac COMMAND test_cabac)


set(BOOLDEC_TEST ${CMAKE_CURRENT_SOURCE_DIR}/test_booldec.c)
add_executable(test_booldec ${BOOLDEC_TEST})
target_include_directories(test_booldec PRIVATE ${FFPIC_DIRS})
target_link_libraries(test_booldec ffpic m)
add_test(NAME test_booldec COMMAND test_booldec)


set(RANS_TEST ${CMAKE_CURRENT_SOURCE_DIR}/test_rans.c)
add_executable(test_rans ${RANS_TEST})
target_include_directories(test_rans PRIVATE ${FFPIC_DIRS})
target_link_libraries(test_rans ffpic m)
add_test(NAME test_rans COMMAND test_rans)


set(NIC_TEST ${CMAKE_CURRENT_SOURCE_DIR}/test_nic.c)
add_executable(test_nic ${NIC_TEST})
target_include_directories(test_nic PRIVATE ${FFPIC_DIRS})
target_compile_definitions(test_nic PRIVATE
    TEST_DATA_DIR="${CMAKE_CURRENT_SOURCE_DIR}/data")
target_link_libraries(test_nic ffpic m)
add_test(NAME test_nic COMMAND test_nic)


set(NIC_FORMAT_TEST ${CMAKE_CURRENT_SOURCE_DIR}/test_nic_format.c)
add_executable(test_nic_format ${NIC_FORMAT_TEST})
target_include_directories(test_nic_format PRIVATE ${FFPIC_DIRS})
target_compile_definitions(test_nic_format PRIVATE
    TEST_DATA_DIR="${CMAKE_CURRENT_SOURCE_DIR}/data")
target_link_libraries(test_nic_format ffpic m)
add_test(NAME test_nic_format COMMAND test_nic_format)


set(NIC_ROBUST_TEST ${CMAKE_CURRENT_SOURCE_DIR}/test_nic_robust.c)
add_executable(test_nic_robust ${NIC_ROBUST_TEST})
target_include_directories(test_nic_robust PRIVATE ${FFPIC_DIRS})
target_compile_definitions(test_nic_robust PRIVATE
    TEST_DATA_DIR="${CMAKE_CURRENT_SOURCE_DIR}/data")
target_link_libraries(test_nic_robust ffpic m)
add_test(NAME test_nic_robust COMMAND test_nic_robust)


# The GPU GEMM only exists when Vulkan was found; the test skips itself on a
# machine with no compute device.
if (Vulkan_FOUND)
  set(NIC_GEMM_TEST ${CMAKE_CURRENT_SOURCE_DIR}/test_nic_gemm.c)
  add_executable(test_nic_gemm ${NIC_GEMM_TEST})
  target_include_directories(test_nic_gemm PRIVATE ${FFPIC_DIRS})
  target_link_libraries(test_nic_gemm ffpic m)
  add_test(NAME test_nic_gemm COMMAND test_nic_gemm)

  set(NIC_FCONV_TEST ${CMAKE_CURRENT_SOURCE_DIR}/test_nic_fconv.c)
  add_executable(test_nic_fconv ${NIC_FCONV_TEST})
  target_include_directories(test_nic_fconv PRIVATE ${FFPIC_DIRS})
  target_link_libraries(test_nic_fconv ffpic m)
  add_test(NAME test_nic_fconv COMMAND test_nic_fconv)

  # the Swin prep kernel is bit-exact against layer_norm()+gather; the
  # attention kernel is not (the GPU's exp differs from glibc's by a few ulp)
  # and is checked to a tolerance
  set(NIC_SWIN_TEST ${CMAKE_CURRENT_SOURCE_DIR}/test_nic_swin.c)
  add_executable(test_nic_swin ${NIC_SWIN_TEST})
  target_include_directories(test_nic_swin PRIVATE ${FFPIC_DIRS})
  target_link_libraries(test_nic_swin ffpic m)
  add_test(NAME test_nic_swin COMMAND test_nic_swin)
endif()


set(JPG_TEST ${CMAKE_CURRENT_SOURCE_DIR}/test_jpg.c)
add_executable(test_jpg ${JPG_TEST})
target_include_directories(test_jpg PRIVATE ${FFPIC_DIRS})
target_compile_definitions(test_jpg PRIVATE
    TEST_DATA_DIR="${CMAKE_CURRENT_SOURCE_DIR}/data")
target_link_libraries(test_jpg ffpic m)
add_test(NAME test_jpg COMMAND test_jpg)


set(DECODE_TEST ${CMAKE_CURRENT_SOURCE_DIR}/test_decode.c)
add_executable(test_decode ${DECODE_TEST})
target_include_directories(test_decode PRIVATE ${FFPIC_DIRS})
target_compile_definitions(test_decode PRIVATE
    TEST_DATA_DIR="${CMAKE_CURRENT_SOURCE_DIR}/data")
target_link_libraries(test_decode ffpic m)
add_test(NAME test_decode COMMAND test_decode)


set(DECODE_MORE_TEST ${CMAKE_CURRENT_SOURCE_DIR}/test_decode_more.c)
add_executable(test_decode_more ${DECODE_MORE_TEST})
target_include_directories(test_decode_more PRIVATE ${FFPIC_DIRS})
target_compile_definitions(test_decode_more PRIVATE
    TEST_DATA_DIR="${CMAKE_CURRENT_SOURCE_DIR}/data")
target_link_libraries(test_decode_more ffpic m)
add_test(NAME test_decode_more COMMAND test_decode_more)


set(HEVC_TEST ${CMAKE_CURRENT_SOURCE_DIR}/test_hevc.c)
add_executable(test_hevc ${HEVC_TEST})
target_include_directories(test_hevc PRIVATE ${FFPIC_DIRS})
target_compile_definitions(test_hevc PRIVATE
    TEST_DATA_DIR="${CMAKE_CURRENT_SOURCE_DIR}/data")
target_link_libraries(test_hevc ffpic m)
add_test(NAME test_hevc COMMAND test_hevc)

# NOTE: the hevc_tiles.heic sample used by test_hevc has tiles_enabled_flag=0
# (it is a single-tile HEIF still; the name is misleading).  Real tile coverage
# lives in test_hevc_tiles_real below.
set(HEVC_TILES_REAL_TEST ${CMAKE_CURRENT_SOURCE_DIR}/test_hevc_tiles_real.c)
add_executable(test_hevc_tiles_real ${HEVC_TILES_REAL_TEST})
target_include_directories(test_hevc_tiles_real PRIVATE ${FFPIC_DIRS})
target_compile_definitions(test_hevc_tiles_real PRIVATE
    TEST_DATA_DIR="${CMAKE_CURRENT_SOURCE_DIR}/data")
target_link_libraries(test_hevc_tiles_real ffpic m)
add_test(NAME test_hevc_tiles_real COMMAND test_hevc_tiles_real)

set(AVIF_TEST ${CMAKE_CURRENT_SOURCE_DIR}/test_avif.c)
add_executable(test_avif ${AVIF_TEST})
target_include_directories(test_avif PRIVATE ${FFPIC_DIRS})
target_compile_definitions(test_avif PRIVATE
    TEST_DATA_DIR="${CMAKE_CURRENT_SOURCE_DIR}/data")
target_link_libraries(test_avif ffpic m)
add_test(NAME test_avif COMMAND test_avif)

set(COLORSPACE_TEST ${CMAKE_CURRENT_SOURCE_DIR}/test_colorspace.c)
add_executable(test_colorspace ${COLORSPACE_TEST})
target_include_directories(test_colorspace PRIVATE ${FFPIC_DIRS})
target_compile_definitions(test_colorspace PRIVATE
    TEST_DATA_DIR="${CMAKE_CURRENT_SOURCE_DIR}/data")
target_link_libraries(test_colorspace ffpic m)
add_test(NAME test_colorspace COMMAND test_colorspace)


set(TILE_MAP_TEST ${CMAKE_CURRENT_SOURCE_DIR}/test_tile_map.c)
add_executable(test_tile_map ${TILE_MAP_TEST})
# HEVC tile mapping math (CtbAddrRsToTs / CtbAddrTsToRs / TileId) through
# the decoder's own hevc_calc_pps_params()
target_include_directories(test_tile_map PRIVATE ${FFPIC_DIRS})
target_link_libraries(test_tile_map ffpic m)
add_test(NAME test_tile_map COMMAND test_tile_map)

set(ROBUSTNESS_TEST ${CMAKE_CURRENT_SOURCE_DIR}/test_robustness.c)
add_executable(test_robustness ${ROBUSTNESS_TEST})
target_include_directories(test_robustness PRIVATE ${FFPIC_DIRS})
target_compile_definitions(test_robustness PRIVATE
    TEST_DATA_DIR="${CMAKE_CURRENT_SOURCE_DIR}/data")
target_link_libraries(test_robustness ffpic m)
add_test(NAME test_robustness COMMAND test_robustness)

set(GIF_TEST ${CMAKE_CURRENT_SOURCE_DIR}/test_gif.c)
add_executable(test_gif ${GIF_TEST})
target_include_directories(test_gif PRIVATE ${FFPIC_DIRS})
target_compile_definitions(test_gif PRIVATE
    TEST_DATA_DIR="${CMAKE_CURRENT_SOURCE_DIR}/data")
target_link_libraries(test_gif ffpic m)
add_test(NAME test_gif COMMAND test_gif)

set(BPG_REAL_TEST ${CMAKE_CURRENT_SOURCE_DIR}/test_bpg_real.c)
add_executable(test_bpg_real ${BPG_REAL_TEST})
target_include_directories(test_bpg_real PRIVATE ${FFPIC_DIRS})
target_compile_definitions(test_bpg_real PRIVATE
    TEST_DATA_DIR="${CMAKE_CURRENT_SOURCE_DIR}/data")
target_link_libraries(test_bpg_real ffpic m)
add_test(NAME test_bpg_real COMMAND test_bpg_real)

# damaged inputs that once crashed or hung a decoder; see tests/data/fuzz
set(FUZZ_REGRESS_TEST ${CMAKE_CURRENT_SOURCE_DIR}/test_fuzz_regress.c)
add_executable(test_fuzz_regress ${FUZZ_REGRESS_TEST})
target_include_directories(test_fuzz_regress PRIVATE ${FFPIC_DIRS})
target_compile_definitions(test_fuzz_regress PRIVATE
    TEST_DATA_DIR="${CMAKE_CURRENT_SOURCE_DIR}/data")
target_link_libraries(test_fuzz_regress ffpic m)
add_test(NAME test_fuzz_regress COMMAND test_fuzz_regress)

# every encoder (BMP, PNG, JPEG, PNM/PAM, TGA, TIFF, ICO, PSD, GIF) and TIFF/GIF LZW, round tripped through our own decoders
set(ENCODE_TEST ${CMAKE_CURRENT_SOURCE_DIR}/test_encode.c)
add_executable(test_encode ${ENCODE_TEST})
target_include_directories(test_encode PRIVATE ${FFPIC_DIRS})
target_link_libraries(test_encode ffpic m)
add_test(NAME test_encode COMMAND test_encode)
