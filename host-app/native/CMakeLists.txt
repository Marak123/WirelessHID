cmake_minimum_required(VERSION 3.21)
project(wirehid_capture LANGUAGES C)

set(WIREHID_NATIVE_OUTPUT_NAME "wirehid_capture_native" CACHE STRING "Output DLL file name")

add_library(wirehid_capture SHARED wirehid_capture.c)

target_compile_definitions(wirehid_capture PRIVATE WIN32_LEAN_AND_MEAN NOMINMAX)

if(MINGW)
  target_link_options(wirehid_capture PRIVATE -static-libgcc)
endif()

set_target_properties(
  wirehid_capture
  PROPERTIES
    PREFIX ""
    OUTPUT_NAME "${WIREHID_NATIVE_OUTPUT_NAME}"
)
