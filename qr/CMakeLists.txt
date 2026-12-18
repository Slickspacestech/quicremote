# QuicRemote's own code: protocol core, QUIC transport, viewer.
# SPDX-License-Identifier: AGPL-3.0-or-later
#
# Standalone for now:
#   cmake -S qr -B <build> -A x64|ARM64 [-DQR_ASAN=ON]
#   cmake --build <build> --config Release
#   ctest --test-dir <build> -C Release --output-on-failure
# The host build (windows/CMakeLists.txt) will add_subdirectory() this when the
# host starts speaking QUIC.
cmake_minimum_required(VERSION 3.24)
project(QuicRemoteCore LANGUAGES C CXX)

# The test kit's build number is the minor version: bump it with each kit (status reports it,
# so the platform knows what a PC's host can do).
set(QR_VERSION "0.33.0")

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
  add_compile_options(/utf-8 /permissive- $<$<COMPILE_LANGUAGE:CXX>:/GR-> $<$<COMPILE_LANGUAGE:CXX>:/EHs-c->)
  set(QR_WARNINGS /W4)
  add_compile_definitions(QR_VERSION="${QR_VERSION}")
  add_compile_definitions(NOMINMAX WIN32_LEAN_AND_MEAN UNICODE _UNICODE _WIN32_WINNT=0x0A00
                          $<$<COMPILE_LANGUAGE:CXX>:_HAS_EXCEPTIONS=0>)
  if(QR_ASAN)
    add_compile_options(/fsanitize=address /Zi)
    add_link_options(/INCREMENTAL:NO /DEBUG)
  endif()
else()
  set(QR_WARNINGS -Wall -Wextra)
  if(QR_ASAN)
    add_compile_options(-fsanitize=address,undefined -fno-omit-frame-pointer)
    add_link_options(-fsanitize=address,undefined)
  endif()
endif()

# Our own targets get strict warnings; upstream's sources (qr_upstream_media) keep their defaults.
function(qr_strict target)
  target_compile_options(${target} PRIVATE ${QR_WARNINGS})
endfunction()

# ---- protocol core (portable C, no allocation) ----
add_library(qr_protocol STATIC protocol/qr_wire.c protocol/qr_relay.c protocol/qr_h264.c protocol/qr_token.c)
target_include_directories(qr_protocol PUBLIC protocol)
qr_strict(qr_protocol)

# ---- timestamp barcode for latency measurement (portable C) ----
add_library(qr_bench STATIC bench/qr_stamp.c bench/qr_ycmp.c)
target_include_directories(qr_bench PUBLIC bench)
qr_strict(qr_bench)

# ---- QUIC transport (Windows, msquic) ----
if(QR_TRANSPORT AND WIN32)
  # msquic, OpenSSL build (not Schannel: Schannel QUIC needs Windows 11 / Server 2022, and hosts
  # include Windows 10 and Server 2016/2019). MIT; OpenSSL (Apache-2.0) is linked into msquic.dll.
  # Fetched from NuGet and pinned by SHA-256, with its LICENSE and THIRD-PARTY-NOTICES.
  set(QR_MSQUIC_VERSION "2.6.5")
  set(QR_MSQUIC_SHA256 "60b524e059bd6be05838171866f3da9f8b16746fbb4d07688836ee113415c20a")
  set(QR_MSQUIC_DIR "${CMAKE_CURRENT_SOURCE_DIR}/.deps/msquic-openssl-${QR_MSQUIC_VERSION}")
  # The package carries x64, x86 and arm64 builds; the compiler's target picks one. Both x64 and
  # arm64 are extracted (the stamp says so), so one checkout builds either.
  if(CMAKE_CXX_COMPILER_ARCHITECTURE_ID STREQUAL "ARM64")
    set(QR_MSQUIC_ARCH arm64)
  else()
    set(QR_MSQUIC_ARCH x64)
  endif()
  set(_qr_msquic_stamp "${QR_MSQUIC_SHA256} x64 arm64")
  set(_qr_stamp "")
  if(EXISTS "${QR_MSQUIC_DIR}/.stamp")
    file(READ "${QR_MSQUIC_DIR}/.stamp" _qr_stamp)
  endif()
  if(NOT _qr_stamp STREQUAL _qr_msquic_stamp)
    set(_qr_pkg "${QR_MSQUIC_DIR}.nupkg")
    set(_qr_tmp "${QR_MSQUIC_DIR}.extract")
    set(_qr_url "https://api.nuget.org/v3-flatcontainer/microsoft.native.quic.msquic.openssl/${QR_MSQUIC_VERSION}/microsoft.native.quic.msquic.openssl.${QR_MSQUIC_VERSION}.nupkg")
    message(STATUS "Fetching msquic ${QR_MSQUIC_VERSION} (OpenSSL build)")
    file(DOWNLOAD "${_qr_url}" "${_qr_pkg}" TLS_VERIFY ON STATUS _qr_status)
    list(GET _qr_status 0 _qr_code)
    if(_qr_code EQUAL 60 OR _qr_code EQUAL 77)
      # This CMake has no usable CA store (e.g. a MinGW build). The SHA-256 pin below is what
      # vouches for the bytes either way.
      message(STATUS "CMake cannot verify TLS here; relying on the SHA-256 pin")
      file(DOWNLOAD "${_qr_url}" "${_qr_pkg}" TLS_VERIFY OFF STATUS _qr_status)
      list(GET _qr_status 0 _qr_code)
    endif()
    if(NOT _qr_code EQUAL 0)
      list(GET _qr_status 1 _qr_msg)
      message(FATAL_ERROR "msquic download failed: ${_qr_msg}")
    endif()
    file(SHA256 "${_qr_pkg}" _qr_got)
    if(NOT _qr_got STREQUAL QR_MSQUIC_SHA256)
      file(REMOVE "${_qr_pkg}")
      message(FATAL_ERROR "msquic ${QR_MSQUIC_VERSION}: SHA-256 ${_qr_got}, expected ${QR_MSQUIC_SHA256}")
    endif()
    file(REMOVE_RECURSE "${_qr_tmp}" "${QR_MSQUIC_DIR}")
    file(ARCHIVE_EXTRACT INPUT "${_qr_pkg}" DESTINATION "${_qr_tmp}")
    file(MAKE_DIRECTORY "${QR_MSQUIC_DIR}/lib" "${QR_MSQUIC_DIR}/bin")
    file(COPY "${_qr_tmp}/build/native/include" DESTINATION "${QR_MSQUIC_DIR}")
    foreach(_qr_arch x64 arm64)
      file(COPY "${_qr_tmp}/build/native/lib/${_qr_arch}" DESTINATION "${QR_MSQUIC_DIR}/lib")
      file(COPY "${_qr_tmp}/build/native/bin/${_qr_arch}" DESTINATION "${QR_MSQUIC_DIR}/bin")
    endforeach()
    file(COPY "${_qr_tmp}/LICENSE" "${_qr_tmp}/THIRD-PARTY-NOTICES" DESTINATION "${QR_MSQUIC_DIR}")
    file(REMOVE_RECURSE "${_qr_tmp}")
    file(REMOVE "${_qr_pkg}")
    file(WRITE "${QR_MSQUIC_DIR}/.stamp" "${_qr_msquic_stamp}")
  endif()
  add_library(msquic SHARED IMPORTED)
  set_target_properties(msquic PROPERTIES
    IMPORTED_LOCATION "${QR_MSQUIC_DIR}/bin/${QR_MSQUIC_ARCH}/msquic.dll"
    IMPORTED_IMPLIB "${QR_MSQUIC_DIR}/lib/${QR_MSQUIC_ARCH}/msquic.lib"
    INTERFACE_INCLUDE_DIRECTORIES "${QR_MSQUIC_DIR}/include")

  add_library(qr_transport STATIC transport/qr_quic.cpp transport/qr_cert.cpp transport/qr_relay_bind.cpp transport/qr_relay_proxy.cpp transport/qr_direct.cpp)
  target_include_directories(qr_transport PUBLIC transport)
  # BBR congestion control is a preview feature of the msquic API.
  target_compile_definitions(qr_transport PUBLIC QUIC_API_ENABLE_PREVIEW_FEATURES)
  target_link_libraries(qr_transport PUBLIC qr_protocol msquic ws2_32 iphlpapi crypt32 bcrypt ncrypt)
  qr_strict(qr_transport)

  # Every program that loads msquic gets the DLL next to it.
  function(qr_with_msquic target)
    add_custom_command(TARGET ${target} POST_BUILD
      COMMAND ${CMAKE_COMMAND} -E copy_if_different "${QR_MSQUIC_DIR}/bin/${QR_MSQUIC_ARCH}/msquic.dll" "$<TARGET_FILE_DIR:${target}>")
  endfunction()

  add_executable(qr_spike tools/qr_spike.cpp)
  target_link_libraries(qr_spike PRIVATE qr_transport)
  qr_strict(qr_spike)
  qr_with_msquic(qr_spike)

  # ---- libopus (BSD-3-Clause), for the viewer's audio decoder. The host encodes with upstream's
  # own CELT encoder (shared/TailOpus.c); the browser decodes it upstream, so nothing there decodes.
  set(QR_OPUS_VERSION "1.5.2")
  set(QR_OPUS_SHA256 "65c1d2f78b9f2fb20082c38cbe47c951ad5839345876e46941612ee87f9a7ce1")
  set(QR_OPUS_DIR "${CMAKE_CURRENT_SOURCE_DIR}/.deps/opus-${QR_OPUS_VERSION}")
  set(_qr_ostamp "")
  if(EXISTS "${QR_OPUS_DIR}/.stamp")
    file(READ "${QR_OPUS_DIR}/.stamp" _qr_ostamp)
  endif()
  if(NOT _qr_ostamp STREQUAL QR_OPUS_SHA256)
    set(_qr_otar "${CMAKE_CURRENT_SOURCE_DIR}/.deps/opus-${QR_OPUS_VERSION}.tar.gz")
    message(STATUS "Fetching libopus ${QR_OPUS_VERSION}")
    # xiph's own server, then the same file from GitHub's release. As for msquic: when this
    # CMake can't verify TLS, the SHA-256 pin below vouches for the bytes.
    set(_qr_ocode 1)
    foreach(_qr_ourl "https://downloads.xiph.org/releases/opus/opus-${QR_OPUS_VERSION}.tar.gz"
                     "https://github.com/xiph/opus/releases/download/v${QR_OPUS_VERSION}/opus-${QR_OPUS_VERSION}.tar.gz")
      foreach(_qr_overify ON OFF)
        if(NOT _qr_ocode EQUAL 0)
          file(DOWNLOAD "${_qr_ourl}" "${_qr_otar}" TLS_VERIFY ${_qr_overify} STATUS _qr_ostatus)
          list(GET _qr_ostatus 0 _qr_ocode)
        endif()
      endforeach()
    endforeach()
    if(NOT _qr_ocode EQUAL 0)
      list(GET _qr_ostatus 1 _qr_omsg)
      message(FATAL_ERROR "libopus download failed: ${_qr_omsg}")
    endif()
    file(SHA256 "${_qr_otar}" _qr_ogot)
    if(NOT _qr_ogot STREQUAL QR_OPUS_SHA256)
      file(REMOVE "${_qr_otar}")
      message(FATAL_ERROR "libopus ${QR_OPUS_VERSION}: SHA-256 ${_qr_ogot}, expected ${QR_OPUS_SHA256}")
    endif()
    file(REMOVE_RECURSE "${QR_OPUS_DIR}")
    file(ARCHIVE_EXTRACT INPUT "${_qr_otar}" DESTINATION "${CMAKE_CURRENT_SOURCE_DIR}/.deps")
    file(REMOVE "${_qr_otar}")
    file(WRITE "${QR_OPUS_DIR}/.stamp" "${QR_OPUS_SHA256}")
  endif()
  set(OPUS_STATIC_RUNTIME ON CACHE BOOL "" FORCE)
  set(OPUS_INSTALL_PKG_CONFIG_MODULE OFF CACHE BOOL "" FORCE)
  set(OPUS_INSTALL_CMAKE_CONFIG_MODULE OFF CACHE BOOL "" FORCE)
  add_subdirectory("${QR_OPUS_DIR}" "${CMAKE_CURRENT_BINARY_DIR}/opus" EXCLUDE_FROM_ALL)

  # ---- FFmpeg (LGPL-2.1, shared DLLs), for the viewer's HEVC decoder (and FFmpeg's H.264 one, as
  # an option): the minimal build qr/deps/ffmpeg/build.sh makes in this repo's CI, published as the
  # release named in qr/deps/ffmpeg/versions.env. Fetched and checked by SHA-256 like msquic, or
  # taken from QR_FFMPEG_DIR (an unpacked zip). The DLLs are delay-loaded (qr_ffdecoder.cpp): a
  # viewer without them still runs, on Media Foundation's H.264 decoder.
  option(QR_FFMPEG "Use FFmpeg's decoders in the viewer (fetches the pinned FFmpeg build)" ON)
  set(QR_FFMPEG_DIR "" CACHE PATH "An unpacked ffmpeg-<tag>-qr<rev>-<arch> zip, instead of fetching")
  set(QR_FFMPEG_DLLS "")
  if(QR_FFMPEG)
    set(QR_FFMPEG_RELEASE "ffmpeg-n9.1-qr2")
    set(QR_FFMPEG_SHA256_x64 "f64cac91ff4f9cc4bb2cad80786728d305ee54e04a7fdcf97b72b934bc36346d")
    set(QR_FFMPEG_SHA256_arm64 "6159a6995be0df5828b23be9c2220f3f3e1a3d8ae6647864ed5fa1888460af99")
    set(_qr_ffarch ${QR_MSQUIC_ARCH})
    if(NOT QR_FFMPEG_DIR)
      set(_qr_ffdir "${CMAKE_CURRENT_SOURCE_DIR}/.deps/${QR_FFMPEG_RELEASE}-${_qr_ffarch}")
      set(_qr_ffsha "${QR_FFMPEG_SHA256_${_qr_ffarch}}")
      set(_qr_ffstamp "")
      if(EXISTS "${_qr_ffdir}/.stamp")
        file(READ "${_qr_ffdir}/.stamp" _qr_ffstamp)
      endif()
      if(NOT _qr_ffstamp STREQUAL _qr_ffsha)
        set(_qr_ffzip "${_qr_ffdir}.zip")
        set(_qr_ffurl "https://github.com/Slickspacestech/quicremote/releases/download/${QR_FFMPEG_RELEASE}/${QR_FFMPEG_RELEASE}-${_qr_ffarch}.zip")
        message(STATUS "Fetching ${QR_FFMPEG_RELEASE}-${_qr_ffarch}")
        set(_qr_ffcode 1)
        foreach(_qr_ffverify ON OFF) # the SHA-256 pin vouches for the bytes either way
          if(NOT _qr_ffcode EQUAL 0)
            file(DOWNLOAD "${_qr_ffurl}" "${_qr_ffzip}" TLS_VERIFY ${_qr_ffverify} STATUS _qr_ffstatus)
            list(GET _qr_ffstatus 0 _qr_ffcode)
          endif()
        endforeach()
        if(NOT _qr_ffcode EQUAL 0)
          list(GET _qr_ffstatus 1 _qr_ffmsg)
          message(FATAL_ERROR "FFmpeg download failed: ${_qr_ffmsg} (or configure with -DQR_FFMPEG=OFF)")
        endif()
        file(SHA256 "${_qr_ffzip}" _qr_ffgot)
        if(NOT _qr_ffgot STREQUAL _qr_ffsha)
          file(REMOVE "${_qr_ffzip}")
          message(FATAL_ERROR "${QR_FFMPEG_RELEASE}-${_qr_ffarch}: SHA-256 ${_qr_ffgot}, expected ${_qr_ffsha}")
        endif()
        file(REMOVE_RECURSE "${_qr_ffdir}")
        file(ARCHIVE_EXTRACT INPUT "${_qr_ffzip}" DESTINATION "${_qr_ffdir}")
        file(REMOVE "${_qr_ffzip}")
        file(WRITE "${_qr_ffdir}/.stamp" "${_qr_ffsha}")
      endif()
      set(QR_FFMPEG_DIR "${_qr_ffdir}")
    endif()
    file(GLOB _qr_avcodec_dll "${QR_FFMPEG_DIR}/bin/avcodec-*.dll")
    file(GLOB _qr_avutil_dll "${QR_FFMPEG_DIR}/bin/avutil-*.dll")
    find_file(_qr_avcodec_lib avcodec.lib PATHS "${QR_FFMPEG_DIR}/bin" "${QR_FFMPEG_DIR}/lib" NO_DEFAULT_PATH NO_CACHE)
    find_file(_qr_avutil_lib avutil.lib PATHS "${QR_FFMPEG_DIR}/bin" "${QR_FFMPEG_DIR}/lib" NO_DEFAULT_PATH NO_CACHE)
    list(LENGTH _qr_avcodec_dll _qr_n1)
    list(LENGTH _qr_avutil_dll _qr_n2)
    if(NOT _qr_n1 EQUAL 1 OR NOT _qr_n2 EQUAL 1 OR NOT _qr_avcodec_lib OR NOT _qr_avutil_lib)
      message(FATAL_ERROR "${QR_FFMPEG_DIR} is not an FFmpeg build from qr/deps/ffmpeg (one avcodec-N.dll, one avutil-N.dll, their .lib files)")
    endif()
    get_filename_component(_qr_avcodec_name "${_qr_avcodec_dll}" NAME)
    get_filename_component(_qr_avutil_name "${_qr_avutil_dll}" NAME)
    add_library(qr_ffmpeg INTERFACE)
    target_include_directories(qr_ffmpeg INTERFACE "${QR_FFMPEG_DIR}/include")
    target_compile_definitions(qr_ffmpeg INTERFACE QR_FFMPEG=1 QR_AVCODEC_DLL=L"${_qr_avcodec_name}" QR_AVUTIL_DLL=L"${_qr_avutil_name}")
    target_link_libraries(qr_ffmpeg INTERFACE "${_qr_avcodec_lib}" "${_qr_avutil_lib}" delayimp)
    # /IGNORE:4199: a program that links qr_common but never calls FFmpeg (most tests) is fine.
    target_link_options(qr_ffmpeg INTERFACE "/DELAYLOAD:${_qr_avcodec_name}" "/DELAYLOAD:${_qr_avutil_name}" "/IGNORE:4199")
    set(QR_FFMPEG_DLLS "${_qr_avcodec_dll}" "${_qr_avutil_dll}")
    message(STATUS "FFmpeg: ${QR_FFMPEG_DIR} (${_qr_avcodec_name}, ${_qr_avutil_name})")
  endif()
  # Every program that may decode with FFmpeg gets its DLLs beside it.
  function(qr_with_ffmpeg target)
    if(QR_FFMPEG_DLLS)
      add_custom_command(TARGET ${target} POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E copy_if_different ${QR_FFMPEG_DLLS} "$<TARGET_FILE_DIR:${target}>")
    endif()
  endfunction()
  # The programs that ship get the licences of what ships beside them, in licenses\ (the
  # installers fold them into one notices file): msquic's, and FFmpeg's with what it carries.
  function(qr_with_licenses target)
    set(_dir "$<TARGET_FILE_DIR:${target}>/licenses")
    add_custom_command(TARGET ${target} POST_BUILD
      COMMAND ${CMAKE_COMMAND} -E make_directory "${_dir}/msquic"
      COMMAND ${CMAKE_COMMAND} -E copy_if_different "${QR_MSQUIC_DIR}/LICENSE" "${QR_MSQUIC_DIR}/THIRD-PARTY-NOTICES" "${_dir}/msquic")
    if(QR_FFMPEG_DLLS)
      add_custom_command(TARGET ${target} POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E copy_directory "${QR_FFMPEG_DIR}/licenses" "${_dir}/ffmpeg")
    endif()
  endfunction()

  # ---- upstream's capture and encoder, compiled unchanged (windows/host/media) ----
  set(QR_UPSTREAM_HOST "${CMAKE_CURRENT_SOURCE_DIR}/../windows/host")
  add_library(qr_upstream_media STATIC
    ${QR_UPSTREAM_HOST}/media/WgcTrayBridge.cpp
    ${QR_UPSTREAM_HOST}/media/Desktop.cpp
    ${QR_UPSTREAM_HOST}/media/DesktopCapture.cpp
    ${QR_UPSTREAM_HOST}/media/DesktopColor.cpp
    ${QR_UPSTREAM_HOST}/media/DesktopGdi.cpp
    ${QR_UPSTREAM_HOST}/media/Encoder.cpp
    ${QR_UPSTREAM_HOST}/media/EncoderSelection.cpp
    ${QR_UPSTREAM_HOST}/rtc/Loopback.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/../shared/TailOpus.c)
  # Not NoEhStubs.cpp: it only trims the C++ EH runtime out of upstream's release binaries, and
  # its __CxxFrameHandler4 clashes with libvcruntime once anything else pulls that runtime in.
  target_include_directories(qr_upstream_media PUBLIC ${QR_UPSTREAM_HOST} ${CMAKE_CURRENT_SOURCE_DIR}/../shared)
  target_compile_definitions(qr_upstream_media PUBLIC _HAS_STATIC_RTTI=0)
  target_link_libraries(qr_upstream_media PUBLIC advapi32 d3d11 d3dcompiler dxgi shcore windowsapp mfplat mfuuid ole32 oleaut32 user32 gdi32)

  # ---- shared by host and viewer: clipboard sharing, file transfer ----
  add_library(qr_common STATIC common/qr_clipboard.cpp common/qr_files.cpp common/qr_ffmpeg.cpp)
  target_include_directories(qr_common PUBLIC common)
  target_link_libraries(qr_common PUBLIC qr_transport windowscodecs shlwapi shell32 ole32 user32)
  if(QR_FFMPEG)
    target_link_libraries(qr_common PUBLIC qr_ffmpeg) # delay-loaded: nothing loads until FfmpegLoaded()
  endif()
  qr_strict(qr_common)

  # ---- host: frame sources, the capture -> encode -> QUIC sender, qr_host ----
  add_library(qr_host_core STATIC host/qr_source.cpp host/qr_sender.cpp host/qr_input.cpp host/qr_service.cpp host/qr_audio_sender.cpp host/qr_privacy.cpp host/qr_grant.cpp host/qr_ask.cpp host/qr_ctl.cpp host/qr_notice.cpp host/qr_brand.cpp host/qr_platform.cpp host/qr_carry.cpp host/qr_firewall.cpp host/qr_encoder_probe.cpp host/qr_video_encoder.cpp host/qr_ffencoder.cpp)
  target_include_directories(qr_host_core PUBLIC host)
  target_link_libraries(qr_host_core PUBLIC qr_transport qr_common qr_upstream_media qr_bench d2d1 dwrite wtsapi32 advapi32 msimg32 windowscodecs ole32 oleaut32 bcrypt)
  qr_strict(qr_host_core)

  add_executable(qr_host host/qr_host_main.cpp)
  target_link_libraries(qr_host PRIVATE qr_host_core winmm)
  qr_strict(qr_host)
  qr_with_msquic(qr_host)
  qr_with_ffmpeg(qr_host)
  qr_with_licenses(qr_host)

  # ---- viewer: decoder, renderer, session, QuicRemoteViewer ----
  add_library(qr_viewer_core STATIC viewer/qr_decoder.cpp viewer/qr_ffdecoder.cpp viewer/qr_render.cpp viewer/qr_receiver.cpp
                                    viewer/qr_view.cpp viewer/qr_audio_player.cpp viewer/qr_direct_path.cpp)
  target_include_directories(qr_viewer_core PUBLIC viewer)
  target_link_libraries(qr_viewer_core PUBLIC qr_transport qr_common qr_bench opus d3d11 dxgi dxguid mfplat mfuuid wmcodecdspuuid ole32)
  if(QR_FFMPEG)
    target_link_libraries(qr_viewer_core PUBLIC qr_ffmpeg)
  endif()
  qr_strict(qr_viewer_core)

  add_executable(QuicRemoteViewer viewer/qr_viewer_main.cpp viewer/qr_link.cpp host/qr_grant.cpp)
  target_include_directories(QuicRemoteViewer PRIVATE host)
  target_link_libraries(QuicRemoteViewer PRIVATE qr_viewer_core user32 shcore winmm shell32 ole32 uuid bcrypt advapi32)
  qr_strict(QuicRemoteViewer)
  qr_with_msquic(QuicRemoteViewer)
  qr_with_ffmpeg(QuicRemoteViewer)
  qr_with_licenses(QuicRemoteViewer)

  # The same viewer without a console, for links: a browser that opens QuicRemoteViewer.exe
  # leaves a console window beside the viewer. Installers register this one; the console build
  # stays for scripts and tests that read its output and exit code.
  add_executable(QuicRemoteViewerW WIN32 viewer/qr_viewer_main.cpp viewer/qr_link.cpp host/qr_grant.cpp)
  target_include_directories(QuicRemoteViewerW PRIVATE host)
  target_link_libraries(QuicRemoteViewerW PRIVATE qr_viewer_core user32 shcore winmm shell32 ole32 uuid bcrypt advapi32)
  target_link_options(QuicRemoteViewerW PRIVATE /ENTRY:mainCRTStartup)
  qr_strict(QuicRemoteViewerW)
  qr_with_msquic(QuicRemoteViewerW)
  qr_with_ffmpeg(QuicRemoteViewerW)
  qr_with_licenses(QuicRemoteViewerW)

  # ---- measurement tools: network impairment proxy, glass-to-glass stamp + reader ----
  add_executable(qr_impair tools/qr_impair.cpp)
  target_link_libraries(qr_impair PRIVATE ws2_32 winmm)
  qr_strict(qr_impair)

  add_executable(qr_playtest tools/qr_playtest.cpp)
  target_link_libraries(qr_playtest PRIVATE ole32)
  qr_strict(qr_playtest)

  add_executable(qr_stampwin tools/qr_stampwin.cpp)
  target_link_libraries(qr_stampwin PRIVATE qr_bench ws2_32 d3d11 dxgi user32 shcore)
  qr_strict(qr_stampwin)
  add_executable(qr_ctl tools/qr_ctl.cpp host/qr_ctl.cpp)
  target_include_directories(qr_ctl PRIVATE host)
  target_link_libraries(qr_ctl PRIVATE advapi32)
  qr_strict(qr_ctl)
  add_executable(qr_askclick tools/qr_askclick.cpp)
  target_link_libraries(qr_askclick PRIVATE user32)
  qr_strict(qr_askclick)

  add_executable(qr_glass tools/qr_glass.cpp)
  target_link_libraries(qr_glass PRIVATE qr_bench ws2_32 d3d11 dxgi user32 shcore)
  qr_strict(qr_glass)
endif()

if(QR_BUILD_TESTS)
  enable_testing()
  add_executable(test_protocol tests/test_protocol.c)
  target_link_libraries(test_protocol PRIVATE qr_protocol)
  qr_strict(test_protocol)
  add_test(NAME test_protocol COMMAND test_protocol)

  add_executable(test_h264 tests/test_h264.c)
  target_link_libraries(test_h264 PRIVATE qr_protocol)
  qr_strict(test_h264)
  add_test(NAME test_h264 COMMAND test_h264)

  add_executable(test_stamp tests/test_stamp.c)
  target_link_libraries(test_stamp PRIVATE qr_bench)
  qr_strict(test_stamp)
  add_test(NAME test_stamp COMMAND test_stamp)

  add_executable(test_ycmp tests/test_ycmp.c)
  target_link_libraries(test_ycmp PRIVATE qr_bench)
  qr_strict(test_ycmp)
  add_test(NAME test_ycmp COMMAND test_ycmp)

  add_executable(test_frame_queue tests/test_frame_queue.cpp)
  target_include_directories(test_frame_queue PRIVATE viewer)
  qr_strict(test_frame_queue)
  add_test(NAME test_frame_queue COMMAND test_frame_queue)
  add_executable(test_ladder tests/test_ladder.cpp)
  target_include_directories(test_ladder PRIVATE host)
  qr_strict(test_ladder)
  add_test(NAME test_ladder COMMAND test_ladder)
  add_executable(test_escape tests/test_escape.cpp)
  target_include_directories(test_escape PRIVATE host)
  qr_strict(test_escape)
  add_test(NAME test_escape COMMAND test_escape)

  add_executable(fuzz_protocol_smoke tests/fuzz_protocol.c)
  target_compile_definitions(fuzz_protocol_smoke PRIVATE QR_FUZZ_STANDALONE)
  target_link_libraries(fuzz_protocol_smoke PRIVATE qr_protocol)
  qr_strict(fuzz_protocol_smoke)
  add_test(NAME fuzz_protocol_smoke COMMAND fuzz_protocol_smoke 200000)

  if(TARGET qr_transport)
    add_executable(test_transport tests/test_transport.cpp)
    target_link_libraries(test_transport PRIVATE qr_transport)
    qr_strict(test_transport)
    qr_with_msquic(test_transport)
    add_test(NAME test_transport COMMAND test_transport)

    add_executable(test_direct tests/test_direct.cpp)
    target_link_libraries(test_direct PRIVATE qr_transport ws2_32)
    qr_strict(test_direct)
    qr_with_msquic(test_direct)
    add_test(NAME test_direct COMMAND test_direct)

    add_executable(test_relay_proxy tests/test_relay_proxy.cpp)
    target_link_libraries(test_relay_proxy PRIVATE qr_transport ws2_32)
    qr_strict(test_relay_proxy)
    qr_with_msquic(test_relay_proxy)
    add_test(NAME test_relay_proxy COMMAND test_relay_proxy)

    add_executable(test_audio tests/test_audio.cpp ${CMAKE_CURRENT_SOURCE_DIR}/../shared/TailOpus.c)
    target_include_directories(test_audio PRIVATE common ${CMAKE_CURRENT_SOURCE_DIR}/../shared)
    target_link_libraries(test_audio PRIVATE opus)
    qr_strict(test_audio)
    add_test(NAME test_audio COMMAND test_audio)

    add_executable(test_tokens tests/test_tokens.cpp host/qr_grant.cpp)
    target_include_directories(test_tokens PRIVATE host tests)
    target_link_libraries(test_tokens PRIVATE qr_protocol bcrypt)
    qr_strict(test_tokens)
    add_test(NAME test_tokens COMMAND test_tokens)

    add_executable(test_link tests/test_link.cpp viewer/qr_link.cpp host/qr_grant.cpp)
    target_include_directories(test_link PRIVATE host viewer tests)
    target_link_libraries(test_link PRIVATE qr_protocol bcrypt advapi32)
    qr_strict(test_link)
    add_test(NAME test_link COMMAND test_link)

    add_executable(test_notice tests/test_notice.cpp host/qr_notice.cpp host/qr_brand.cpp)
    target_include_directories(test_notice PRIVATE host)
    target_link_libraries(test_notice PRIVATE user32 gdi32 msimg32 ole32 windowscodecs)
    qr_strict(test_notice)
    add_test(NAME test_notice COMMAND test_notice)

    add_executable(test_platform tests/test_platform.cpp host/qr_platform.cpp host/qr_brand.cpp host/qr_ctl.cpp)
    target_include_directories(test_platform PRIVATE host)
    target_link_libraries(test_platform PRIVATE user32 gdi32 msimg32 ole32 windowscodecs advapi32 bcrypt)
    qr_strict(test_platform)
    add_test(NAME test_platform COMMAND test_platform)

    add_executable(test_ctl tests/test_ctl.cpp host/qr_ctl.cpp)
    target_include_directories(test_ctl PRIVATE host)
    target_link_libraries(test_ctl PRIVATE advapi32)
    qr_strict(test_ctl)
    add_test(NAME test_ctl COMMAND test_ctl)

    add_executable(test_carry tests/test_carry.cpp host/qr_carry.cpp host/qr_firewall.cpp host/qr_ctl.cpp)
    target_include_directories(test_carry PRIVATE host)
    target_link_libraries(test_carry PRIVATE qr_transport advapi32 ole32 oleaut32)
    qr_strict(test_carry)
    qr_with_msquic(test_carry)
    add_test(NAME test_carry COMMAND test_carry)

    add_executable(test_encoder_probe tests/test_encoder_probe.cpp)
    target_link_libraries(test_encoder_probe PRIVATE qr_host_core)
    qr_strict(test_encoder_probe)
    qr_with_msquic(test_encoder_probe)
    qr_with_ffmpeg(test_encoder_probe)
    add_test(NAME test_encoder_probe COMMAND test_encoder_probe)

    add_executable(test_files tests/test_files.cpp)
    target_link_libraries(test_files PRIVATE qr_common)
    qr_strict(test_files)
    qr_with_msquic(test_files)
    add_test(NAME test_files COMMAND test_files)
  endif()
endif()
