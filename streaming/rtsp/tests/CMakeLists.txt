if(TM_RTSP_KERNEL_QUALIFICATION)
  include("${CMAKE_CURRENT_SOURCE_DIR}/NativeIOKernel.cmake")
  return()
endif()

turbo_media_add_module_test(turbo_media_test_rtsp test_rtsp.c
  TurboMedia::RTSP CHttp::App)
# Pinned public CHttp P-256 loopback material; never installed or used by a
# production target. Absolute CMake paths avoid dependence on test CWD.
set(_rtsp_tls_fixture "${CMAKE_CURRENT_SOURCE_DIR}/fixtures/tls")
target_compile_definitions(turbo_media_test_rtsp PRIVATE
  RTSP_TEST_TLS_CA_PATH="${_rtsp_tls_fixture}/p256-test-root-cert.pem"
  RTSP_TEST_TLS_CERT_PATH="${_rtsp_tls_fixture}/p256-test-server-cert.pem"
  RTSP_TEST_TLS_KEY_PATH="${_rtsp_tls_fixture}/p256-test-server-key.pem")
turbo_media_add_module_test(turbo_media_test_rtsp_lib test_rtsp_lib.c
  TurboMedia::RTSP)
if(TURBO_MEDIA_HAS_DESKTOP_SERVICES)
  turbo_media_add_module_test(turbo_media_test_server_rtsp_adapter test_server_rtsp_adapter.c
    TurboMedia::RTSP TurboMedia::MediaRuntime TurboMedia::ServerRTSP)
endif()

# M15d: desktop-only real CNet RTSP/RFC2250 MPEG-2 RTP -> bounded
# FFmpeg delayed Codec conformance. Compile the EXACT existing optional
# adapter source into the test executable; no second production Provider,
# decoder, scheduler or mobile SDK dependency is introduced. The deployed
# FFmpeg addon remains independently installed and qualified on #187.
if(NOT ANDROID)
  target_sources(turbo_media_test_rtsp PRIVATE
    ${PROJECT_SOURCE_DIR}/streamgraph/adapters/ffmpeg/src/turbo_streamgraph_ffmpeg_delayed.c)
  target_include_directories(turbo_media_test_rtsp PRIVATE
    ${PROJECT_SOURCE_DIR}/streamgraph/adapters/ffmpeg/include
    ${PROJECT_SOURCE_DIR}/streamgraph/include)
  target_compile_definitions(turbo_media_test_rtsp PRIVATE
    TM_TEST_RTSP_MPEG2_CODEC_GATE=1)
  target_link_libraries(turbo_media_test_rtsp PRIVATE
    TurboMediaFFmpeg::avcodec TurboMediaFFmpeg::avutil)
endif()

# Actual, installed-Salts CMeta/ComponentPlugin DSO lifecycle gate,
# Linux-only until the joint cross-platform RTSP+FFmpeg+DLOpen profile
# has its own independent installed SDK conformance. The production
# RTSP and optional tm_ffd Sources are UNMODIFIED; the canonical
# Salts Plugin loader and ComponentPlugin Scope own both generations.
if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
  foreach(_tm_generation IN ITEMS 101 102)
    add_library(tm_rtsp_component_provider_${_tm_generation} SHARED
      ${PROJECT_SOURCE_DIR}/streamgraph/tests/installed_salts/real_component_provider.c
      ${PROJECT_SOURCE_DIR}/streamgraph/adapters/ffmpeg/src/turbo_streamgraph_ffmpeg.c
      ${PROJECT_SOURCE_DIR}/streamgraph/adapters/ffmpeg/src/turbo_streamgraph_ffmpeg_async.c
      ${PROJECT_SOURCE_DIR}/streamgraph/adapters/ffmpeg/src/turbo_streamgraph_ffmpeg_delayed.c)
    target_include_directories(tm_rtsp_component_provider_${_tm_generation} PRIVATE
      ${PROJECT_SOURCE_DIR}/streamgraph/tests/installed_salts
      ${PROJECT_SOURCE_DIR}/streamgraph/adapters/ffmpeg/include
      ${PROJECT_SOURCE_DIR}/streamgraph/include
      ${PROJECT_SOURCE_DIR}/media/codec/include)
    target_compile_definitions(tm_rtsp_component_provider_${_tm_generation}
      PRIVATE TM_TEST_DSO_GENERATION=${_tm_generation}
              TM_TEST_FFMPEG_DSO=1 SHARED_CXX)
    target_link_libraries(tm_rtsp_component_provider_${_tm_generation} PRIVATE
      CMeta::Provider CMeta::PluginABI Salts::CNet
      turbo_media_streamgraph
      TurboMediaFFmpeg::avcodec TurboMediaFFmpeg::avutil)
    target_compile_options(tm_rtsp_component_provider_${_tm_generation} PRIVATE
      -Wall -Wextra -Werror -Wno-unused-function)
    set_target_properties(tm_rtsp_component_provider_${_tm_generation}
      PROPERTIES LIBRARY_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/bin)
    add_dependencies(turbo_media_test_rtsp
      tm_rtsp_component_provider_${_tm_generation})
  endforeach()
  target_include_directories(turbo_media_test_rtsp PRIVATE
    ${PROJECT_SOURCE_DIR}/streamgraph/tests/installed_salts)
  target_compile_definitions(turbo_media_test_rtsp PRIVATE
    TM_TEST_RTSP_MPEG2_PROVIDER_DSO=1 TM_TEST_FFMPEG_DSO=1)
  target_link_libraries(turbo_media_test_rtsp PRIVATE
    CMeta::ACE CMeta::Plugin Salts::CNet
    turbo_media_streamgraph Threads::Threads)
endif()

if(NOT ANDROID AND CMAKE_SYSTEM_NAME STREQUAL "Linux")
  # The original and fault-injection tests use the SAME two real
  # installed-Salts ComponentPlugin DSOs and fixed localhost RTSP port.
  # Prevent simultaneous CTest invocations from competing for them.
  set(_rtsp_dso_fixture_env
    "TM_RTSP_TEST_DSO_101=$<TARGET_FILE:tm_rtsp_component_provider_101>;TM_RTSP_TEST_DSO_102=$<TARGET_FILE:tm_rtsp_component_provider_102>")
  set_tests_properties(turbo_media_test_rtsp PROPERTIES
    ENVIRONMENT "${_rtsp_dso_fixture_env}"
    RESOURCE_LOCK tm_rtsp_cnet_ports)

  # Deliberately fail a NONFATAL predicate with the original NativeIO
  # callback and real Provider DSO worker both on stack. The assertion
  # is checked after callbacks join and the original Ticket is settled.
  add_test(NAME turbo_media_test_rtsp_deferred_check_cleanup
    COMMAND turbo_media_test_rtsp)
  set_tests_properties(turbo_media_test_rtsp_deferred_check_cleanup PROPERTIES
    WORKING_DIRECTORY ${CMAKE_BINARY_DIR}/bin
    ENVIRONMENT "${_rtsp_dso_fixture_env};TM_RTSP_INJECT_DEFERRED_CHECK=1"
    RESOURCE_LOCK tm_rtsp_cnet_ports
    TIMEOUT 120)
endif()

