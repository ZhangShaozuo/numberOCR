cmake_minimum_required(VERSION 3.16)
project(ppocr_phone CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
if(NOT CMAKE_BUILD_TYPE)
  set(CMAKE_BUILD_TYPE Release)
endif()
set(CMAKE_CXX_FLAGS_RELEASE "-O2")

# 打开后优先用 NPU（NNRt），需要 SDK API 10 及以上
option(USE_NNRT "Use NNRt (NPU) device in MindSpore Lite" OFF)
# 打开后 JPEG 用 libjpeg-turbo 解码（third_party/turbo_install，scripts\build.bat 会自动编译）
option(USE_TURBOJPEG "Decode JPEG with libjpeg-turbo" OFF)

add_executable(ppocr_phone src/main.cpp)
target_include_directories(ppocr_phone PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/third_party)

# libmindspore_lite_ndk.so 和头文件都在 SDK 的 native/sysroot 里，
# 用 ohos.toolchain.cmake 编译时会自动找到，不需要另外下载
target_link_libraries(ppocr_phone PRIVATE mindspore_lite_ndk)

if(USE_NNRT)
  target_compile_definitions(ppocr_phone PRIVATE USE_NNRT)
endif()

if(USE_TURBOJPEG)
  set(TURBO_DIR ${CMAKE_CURRENT_SOURCE_DIR}/third_party/turbo_install)
  if(NOT EXISTS ${TURBO_DIR}/lib/libturbojpeg.a)
    message(FATAL_ERROR "libturbojpeg.a not found in ${TURBO_DIR}/lib")
  endif()
  target_include_directories(ppocr_phone PRIVATE ${TURBO_DIR}/include)
  target_link_libraries(ppocr_phone PRIVATE ${TURBO_DIR}/lib/libturbojpeg.a)
  target_compile_definitions(ppocr_phone PRIVATE USE_TURBOJPEG)
  message(STATUS "JPEG decoder: libjpeg-turbo (${TURBO_DIR})")
else()
  message(STATUS "JPEG decoder: stb_image")
endif()
