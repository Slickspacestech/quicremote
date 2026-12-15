# QuicRemote's own code: protocol core, QUIC transport, viewer.
# SPDX-License-Identifier: AGPL-3.0-or-later
#
# Standalone for now:
#   cmake -S qr -B <build> -A x64 [-DQR_ASAN=ON]
#   cmake --build <build> --config Release
#   ctest --test-dir <build> -C Release --output-on-failure
# The host build (windows/CMakeLists.txt) will add_subdirectory() this when the
# host starts speaking QUIC.
cmake_minimum_required(VERSION 3.24)
project(QuicRemoteCore LANGUAGES C CXX)

option(QR_BUILD_TESTS "Build QuicRemote core tests" ON)
option(QR_ASAN "Build with AddressSanitizer" OFF)
option(QR_TRANSPORT "Build the msquic transport (fetches msquic)" ON)

set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)
set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")

if(MSVC)
  # No exceptions or RTTI, like the host (windows/CMakeLists.txt): drop CMake's default /EHsc.
  foreach(_flag_var CMAKE_CXX_FLAGS CMAKE_CXX_FLAGS_DEBUG CMAKE_CXX_FLAGS_RELEASE CMAKE_CXX_FLAGS_RELWITHDEBINFO)
    string(REGEX REPLACE "(^| )[/-]EH[ascr-]+" "" ${_flag_var} "${${_flag_var}}")
  endforeach()
  add_compile_options(/W4 /utf-8 /permissive- $<$<COMPILE_LANGUAGE:CXX>:/GR-> $<$<COMPILE_LANGUAGE:CXX>:/EHs-c->)
  add_compile_definitions(NOMINMAX WIN32_LEAN_AND_MEAN UNICODE _UNICODE _WIN32_WINNT=0x0A00
                          $<$<COMPILE_LANGUAGE:CXX>:_HAS_EXCEPTIONS=0>)
  if(QR_ASAN)
    add_compile_options(/fsanitize=address /Zi)
    add_link_options(/INCREMENTAL:NO /DEBUG)
  endif()
else()
  add_compile_options(-Wall -Wextra)
  if(QR_ASAN)
    add_compile_options(-fsanitize=address,undefined -fno-omit-frame-pointer)
    add_link_options(-fsanitize=address,undefined)
  endif()
endif()

# ---- protocol core (portable C, no allocation) ----
add_library(qr_protocol STATIC protocol/qr_wire.c protocol/qr_relay.c)
target_include_directories(qr_protocol PUBLIC protocol)

# ---- QUIC transport (Windows, msquic) ----
if(QR_TRANSPORT AND WIN32)
  set(QR_MSQUIC_VERSION "2.6.5")
  set(QR_MSQUIC_DIR "${CMAKE_CURRENT_SOURCE_DIR}/.deps/msquic-openssl-${QR_MSQUIC_VERSION}")
  if(NOT EXISTS "${QR_MSQUIC_DIR}/.stamp")
    execute_process(
      COMMAND powershell -NoProfile -ExecutionPolicy Bypass -File "${CMAKE_CURRENT_SOURCE_DIR}/scripts/fetch_msquic.ps1" -Version ${QR_MSQUIC_VERSION}
      RESULT_VARIABLE _qr_fetch)
    if(NOT _qr_fetch EQUAL 0)
      message(FATAL_ERROR "fetch_msquic.ps1 failed")
    endif()
  endif()
  add_library(msquic SHARED IMPORTED)
  set_target_properties(msquic PROPERTIES
    IMPORTED_LOCATION "${QR_MSQUIC_DIR}/bin/x64/msquic.dll"
    IMPORTED_IMPLIB "${QR_MSQUIC_DIR}/lib/x64/msquic.lib"
    INTERFACE_INCLUDE_DIRECTORIES "${QR_MSQUIC_DIR}/include")

  add_library(qr_transport STATIC transport/qr_quic.cpp transport/qr_cert.cpp transport/qr_relay_bind.cpp)
  target_include_directories(qr_transport PUBLIC transport)
  # BBR congestion control is a preview feature of the msquic API.
  target_compile_definitions(qr_transport PUBLIC QUIC_API_ENABLE_PREVIEW_FEATURES)
  target_link_libraries(qr_transport PUBLIC qr_protocol msquic ws2_32 crypt32 bcrypt ncrypt)

  add_executable(qr_spike tools/qr_spike.cpp)
  target_link_libraries(qr_spike PRIVATE qr_transport)
  add_custom_command(TARGET qr_spike POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E copy_if_different "${QR_MSQUIC_DIR}/bin/x64/msquic.dll" "$<TARGET_FILE_DIR:qr_spike>")
endif()

if(QR_BUILD_TESTS)
  enable_testing()
  add_executable(test_protocol tests/test_protocol.c)
  target_link_libraries(test_protocol PRIVATE qr_protocol)
  add_test(NAME test_protocol COMMAND test_protocol)

  add_executable(fuzz_protocol_smoke tests/fuzz_protocol.c)
  target_compile_definitions(fuzz_protocol_smoke PRIVATE QR_FUZZ_STANDALONE)
  target_link_libraries(fuzz_protocol_smoke PRIVATE qr_protocol)
  add_test(NAME fuzz_protocol_smoke COMMAND fuzz_protocol_smoke 200000)

  if(TARGET qr_transport)
    add_executable(test_transport tests/test_transport.cpp)
    target_link_libraries(test_transport PRIVATE qr_transport)
    add_custom_command(TARGET test_transport POST_BUILD
      COMMAND ${CMAKE_COMMAND} -E copy_if_different "${QR_MSQUIC_DIR}/bin/x64/msquic.dll" "$<TARGET_FILE_DIR:test_transport>")
    add_test(NAME test_transport COMMAND test_transport)
  endif()
endif()
