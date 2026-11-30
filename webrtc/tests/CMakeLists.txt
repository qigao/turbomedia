function(turbo_media_add_webrtc_base_test name)
  cmake_parse_arguments(PARSE_ARGV 1 ARG "NO_REGISTER" "" "")
  add_executable(${name} ${ARG_UNPARSED_ARGUMENTS})
  target_include_directories(
    ${name}
    PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/../include
            ${CMAKE_CURRENT_SOURCE_DIR}/../src
            ${STB_INCLUDE_DIR})
  target_link_libraries(
    ${name}
    PRIVATE Salts::TinyTest
            Salts::Core
            CMeta::CSTL)
  if(NOT ANDROID AND NOT ARG_NO_REGISTER)
    add_test(NAME ${name} COMMAND ${name})
  endif()
  set_target_properties(
    ${name}
    PROPERTIES FOLDER "turbomedia/tests/webrtc"
               RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/bin)
endfunction()

function(turbo_media_add_webrtc_test name)
  turbo_media_add_webrtc_base_test(${name} ${ARGN})
  target_link_libraries(${name} PRIVATE TurboMedia::DataChannel TurboMedia::SDP)
endfunction()

turbo_media_add_webrtc_base_test(
  turbo_media_test_salts_ice_owner
  test_salts_ice_owner.c
  ../src/salts_ice_owner.c)
target_include_directories(
  turbo_media_test_salts_ice_owner
  PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/../src)
target_link_libraries(
  turbo_media_test_salts_ice_owner PRIVATE SaltsNet::ICE)

turbo_media_add_webrtc_test(turbo_media_test_datachannel test_datachannel.c)

# Compile the exact production DCEP source in a private test translation unit.
# Inject native sendv EAGAIN and observe the private reset call locally because
# that symbol is not exported from the Windows DLL. Production ABI is unchanged.
turbo_media_add_webrtc_test(
  turbo_media_test_dcep_ack_fault
  test_dcep_ack_fault.c
  ../src/turbo_datachannel_errors.c)
target_link_libraries(
  turbo_media_test_dcep_ack_fault
  PRIVATE Salts::CNet Salts::Crypto unofficial::usrsctp::usrsctp roaring::roaring)

turbo_media_add_webrtc_test(turbo_media_test_dc_msg test_dc_msg.c)
target_link_libraries(turbo_media_test_dc_msg PRIVATE Salts::LtvParser)

if(TURBO_MEDIA_HAS_DESKTOP_SERVICES)
  turbo_media_add_webrtc_test(turbo_media_test_ice_integration
                              test_ice_integration.c)
  target_link_libraries(turbo_media_test_ice_integration
                        PRIVATE TurboMedia::WebRTC SaltsNet::ICE)

  turbo_media_add_webrtc_test(turbo_media_test_webrtc_e2e
                              test_e2e_connection.c)
  target_link_libraries(turbo_media_test_webrtc_e2e
                        PRIVATE TurboMedia::WebRTC TurboMedia::RTC SaltsNet::ICE)
endif()

turbo_media_add_webrtc_test(turbo_media_test_signaling_json
                            test_signaling_json.c)
target_link_libraries(turbo_media_test_signaling_json PRIVATE Salts::JsonParser)

turbo_media_add_webrtc_base_test(turbo_media_test_auth_token test_auth_token.c)
target_link_libraries(turbo_media_test_auth_token
                      PRIVATE turbo_media_auth Salts::Crypto)

turbo_media_add_webrtc_base_test(turbo_media_test_revocation_state
                                 test_revocation_state.c)
target_link_libraries(turbo_media_test_revocation_state
                      PRIVATE turbo_media_auth Salts::Crypto)

turbo_media_add_webrtc_base_test(turbo_media_test_revocation_projection
                                 test_revocation_projection.c)
target_link_libraries(turbo_media_test_revocation_projection
                      PRIVATE turbo_media_auth Salts::Crypto)

turbo_media_add_webrtc_base_test(turbo_media_test_revocation_fanout
                                 test_revocation_fanout.c)
target_link_libraries(turbo_media_test_revocation_fanout
                      PRIVATE turbo_media_auth)

turbo_media_add_webrtc_base_test(turbo_media_test_tenant_quota
                                 test_tenant_quota.c)
target_link_libraries(turbo_media_test_tenant_quota
                      PRIVATE turbo_media_tenant_quota)

turbo_media_add_webrtc_base_test(turbo_media_test_tenant_quota_allocator
                                 test_tenant_quota_allocator.c)
target_link_libraries(turbo_media_test_tenant_quota_allocator
                      PRIVATE turbo_media_tenant_quota)

turbo_media_add_webrtc_base_test(turbo_media_test_tenant_quota_wire
                                 test_tenant_quota_wire.c)
target_link_libraries(turbo_media_test_tenant_quota_wire
                      PRIVATE turbo_media_tenant_quota_wire
                              turbo_media_tenant_quota)

turbo_media_add_webrtc_base_test(turbo_media_test_revocation_https
                                 test_revocation_https.c)
target_link_libraries(turbo_media_test_revocation_https
                      PRIVATE turbo_media_revocation_https)

turbo_media_add_webrtc_base_test(
  turbo_media_test_signaling_source_identity
  test_signaling_source_identity.c
  ../src/signaling/signaling_source_identity.c)
target_link_libraries(turbo_media_test_signaling_source_identity
                      PRIVATE Salts::CNet)

turbo_media_add_webrtc_test(
  turbo_media_test_signaling_internals
  test_signaling_internals.c
  ../src/signaling/signaling_source_identity.c)
target_include_directories(
  turbo_media_test_signaling_internals
  PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/../src/security)
target_link_libraries(
  turbo_media_test_signaling_internals
  PRIVATE Salts::CNet CHttp::Client CHttp::App
          turbo_media_auth
          turbo_media_tenant_quota
          turbo_media_tenant_quota_wire
          Salts::JsonParser Salts::Crypto)

turbo_media_add_webrtc_test(turbo_media_test_signaling_lifecycle
                            test_signaling_lifecycle.c)
target_link_libraries(
  turbo_media_test_signaling_lifecycle
  PRIVATE TurboMedia::WebRTCSignaling TurboMedia::Transport
          CHttp::Client CHttp::Server turbo_media_auth turbo_media_tenant_quota)
file(TO_CMAKE_PATH
     "${CMAKE_CURRENT_SOURCE_DIR}/fixtures/tls/localhost-cert.pem"
     TURBO_MEDIA_TEST_TLS_CERT_PATH)
file(TO_CMAKE_PATH
     "${CMAKE_CURRENT_SOURCE_DIR}/fixtures/tls/localhost-key.pem"
     TURBO_MEDIA_TEST_TLS_KEY_PATH)
target_compile_definitions(
  turbo_media_test_signaling_lifecycle
  PRIVATE TURBO_MEDIA_TEST_TLS_CERT_PATH="${TURBO_MEDIA_TEST_TLS_CERT_PATH}"
          TURBO_MEDIA_TEST_TLS_KEY_PATH="${TURBO_MEDIA_TEST_TLS_KEY_PATH}")

if(TURBO_MEDIA_HAS_DESKTOP_SERVICES)
  turbo_media_add_webrtc_test(
    turbo_media_test_signaling_config
    test_signaling_config.c
    ../apps/signaling_server/src/config.c
    ../src/signaling/signaling_source_identity.c)
  target_include_directories(
    turbo_media_test_signaling_config
    PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/../apps/signaling_server/include
            ${CMAKE_CURRENT_SOURCE_DIR}/../src/signaling)
  target_link_libraries(
    turbo_media_test_signaling_config
    PRIVATE turbo_media_auth turbo_media_tenant_quota
            Salts::TomlParser Salts::CNet)
  file(
    TO_CMAKE_PATH
    "${CMAKE_CURRENT_SOURCE_DIR}/../apps/signaling_server/config/signaling.toml.example"
    SIGNALING_CONFIG_EXAMPLE_PATH)
  target_compile_definitions(
    turbo_media_test_signaling_config
    PRIVATE SIGNALING_CONFIG_EXAMPLE_PATH="${SIGNALING_CONFIG_EXAMPLE_PATH}")
endif()

function(turbo_media_add_rtc_test name source)
  turbo_media_add_webrtc_test(${name} ${source})
  target_include_directories(
    ${name} PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/../src/rtc/media)
  target_link_libraries(${name} PRIVATE TurboMedia::RTC)
  set_target_properties(${name} PROPERTIES FOLDER "turbomedia/tests/rtc")
endfunction()

turbo_media_add_rtc_test(turbo_media_test_rtp test_rtp.c)
turbo_media_add_rtc_test(turbo_media_test_srtp test_srtp.c)
turbo_media_add_rtc_test(turbo_media_test_jitter_buffer test_jitter_buffer.c)
turbo_media_add_rtc_test(turbo_media_test_twcc test_twcc.c)
turbo_media_add_rtc_test(turbo_media_test_nack test_nack.c)
turbo_media_add_rtc_test(turbo_media_test_media_engine test_media_engine.c)
turbo_media_add_rtc_test(turbo_media_test_speech_integration
                         test_speech_integration.c)
turbo_media_add_rtc_test(turbo_media_test_recognition_integration
                         test_recognition_integration.c)
turbo_media_add_rtc_test(turbo_media_test_simulcast test_simulcast.c)
target_link_libraries(turbo_media_test_simulcast PRIVATE TurboMedia::Codec)


# Compile the production Peer/DTLS/SCTP implementation directly into a
# private lifecycle test executable. This lets the Linux opt-in TSan gate
# instrument the first-party Peer destroy barrier instead of testing only a
# synthetic lease fixture or an uninstrumented shared library.
set(_dc_peer_drain_sources)
foreach(_dc_source IN LISTS TURBO_MEDIA_DATACHANNEL_SOURCES)
  list(APPEND _dc_peer_drain_sources
       "${CMAKE_CURRENT_SOURCE_DIR}/../${_dc_source}")
endforeach()
turbo_media_add_webrtc_base_test(
  turbo_media_test_datachannel_peer_destroy_drain
  NO_REGISTER
  test_datachannel_peer_destroy_drain.c
  ${_dc_peer_drain_sources})
if(NOT ANDROID)
  add_test(NAME turbo_media_test_datachannel_peer_destroy_drain
           COMMAND turbo_media_test_datachannel_peer_destroy_drain lifecycle)
  add_test(NAME turbo_media_test_datachannel_peer_destroy_drain_dtls_udp
           COMMAND turbo_media_test_datachannel_peer_destroy_drain dtls-udp)
  add_test(NAME turbo_media_test_datachannel_peer_destroy_drain_dtls_tcp
           COMMAND turbo_media_test_datachannel_peer_destroy_drain dtls-tcp)
  set_tests_properties(
    turbo_media_test_datachannel_peer_destroy_drain
    turbo_media_test_datachannel_peer_destroy_drain_dtls_udp
    turbo_media_test_datachannel_peer_destroy_drain_dtls_tcp
    PROPERTIES TIMEOUT 30 LABELS "webrtc;datachannel;native")
endif()
target_compile_definitions(
  turbo_media_test_datachannel_peer_destroy_drain
  PRIVATE TURBO_MEDIA_TEST_DCEP_SENDV=1
          TURBO_MEDIA_TEST_CHANNEL_SENDV=1)
target_link_libraries(
  turbo_media_test_datachannel_peer_destroy_drain
  PRIVATE TurboMedia::SDP
          Salts::LtvParser
          turbo_media_cnet_adapter
          Salts::CNet
          SaltsNet::ICE
          unofficial::usrsctp::usrsctp
          Salts::Crypto
          roaring::roaring)
set_target_properties(
  turbo_media_test_datachannel_peer_destroy_drain
  PROPERTIES C_STANDARD 11 C_STANDARD_REQUIRED ON C_EXTENSIONS ON
             CXX_STANDARD 17 CXX_STANDARD_REQUIRED ON CXX_EXTENSIONS OFF
             FOLDER "turbomedia/tests/webrtc")

option(TURBO_MEDIA_ENABLE_SALTS_C11_SCTP_TSAN
       "Run the private C11 SCTP handoff test with ThreadSanitizer (Linux only)" OFF)

# Cross-repository C11 SCTP prototype integration is opt-in and test-only.
# The checked-out Salts source is compiled directly into this executable: no
# private prototype target is installed, exported, or linked into production.
if(DEFINED SALTS_SCTP_SOURCE_DIR)
  # Normalize before any EXISTS check or source-list use. Windows paths such as
  # D:\\a\\... must not be interpreted as CMake string escapes.
  file(TO_CMAKE_PATH "${SALTS_SCTP_SOURCE_DIR}" _salts_sctp_root)
  set(_salts_sctp_src "${_salts_sctp_root}/src")
  set(_salts_sctp_inc "${_salts_sctp_root}/include")
  if(EXISTS "${_salts_sctp_root}/tests/assoc_data_test.c")
  turbo_media_add_webrtc_base_test(
    turbo_media_test_salts_c11_sctp_private_handoff
    "${_salts_sctp_root}/tests/assoc_data_test.c"
    "${_salts_sctp_src}/sctp_wire.c"
    "${_salts_sctp_src}/sctp_init_params.c"
    "${_salts_sctp_src}/sctp_collision.c"
    "${_salts_sctp_src}/sctp_data.c"
    "${_salts_sctp_src}/sctp_assoc.c"
    "${_salts_sctp_src}/sctp_dcep.c"
    "${_salts_sctp_src}/sctp_webrtc.c")
  target_include_directories(
    turbo_media_test_salts_c11_sctp_private_handoff
    PRIVATE "${_salts_sctp_inc}" "${_salts_sctp_src}")
  set_target_properties(
    turbo_media_test_salts_c11_sctp_private_handoff
    PROPERTIES C_STANDARD 11 C_STANDARD_REQUIRED ON C_EXTENSIONS OFF
               FOLDER "turbomedia/tests/webrtc")
  if(MSVC)
    target_compile_options(
      turbo_media_test_salts_c11_sctp_private_handoff PRIVATE /W4 /WX)
  else()
    target_compile_options(
      turbo_media_test_salts_c11_sctp_private_handoff
      PRIVATE -Wall -Wextra -Wpedantic -Werror)
  endif()
  # Separate handoff-contract executable: unlike the conformance suite above,
  # this exercises stale-generation rejection, explicit authenticated-plaintext
  # gating, bounded packet pull, Owner rejection, and sequential post-close rejection.
  # This is not a concurrent close/drain interleaving test.
  turbo_media_add_webrtc_base_test(
    turbo_media_test_salts_c11_sctp_dtls_handoff
    test_salts_c11_sctp_dtls_handoff.c
    "${_salts_sctp_src}/sctp_wire.c"
    "${_salts_sctp_src}/sctp_init_params.c"
    "${_salts_sctp_src}/sctp_collision.c"
    "${_salts_sctp_src}/sctp_data.c"
    "${_salts_sctp_src}/sctp_assoc.c"
    "${_salts_sctp_src}/sctp_dcep.c"
    "${_salts_sctp_src}/sctp_webrtc.c")
  target_include_directories(
    turbo_media_test_salts_c11_sctp_dtls_handoff
    PRIVATE "${_salts_sctp_inc}" "${_salts_sctp_src}")
  set_target_properties(
    turbo_media_test_salts_c11_sctp_dtls_handoff
    PROPERTIES C_STANDARD 11 C_STANDARD_REQUIRED ON C_EXTENSIONS OFF
               FOLDER "turbomedia/tests/webrtc")
  if(MSVC)
    target_compile_options(
      turbo_media_test_salts_c11_sctp_dtls_handoff PRIVATE /W4 /WX)
  else()
    target_compile_options(
      turbo_media_test_salts_c11_sctp_dtls_handoff
      PRIVATE -Wall -Wextra -Wpedantic -Werror)
  endif()
  # Real DTLS record integration for the private C11 Association. This
  # exercises an actual DTLS handshake and carries SCTP control/DATA packets
  # through encrypted application records; the production usrsctp backend is
  # not replaced or enabled differently by this test.
  turbo_media_add_webrtc_base_test(
    turbo_media_test_c11_sctp_dtls_records
    test_c11_sctp_dtls_records.c
    "${_salts_sctp_src}/sctp_wire.c"
    "${_salts_sctp_src}/sctp_init_params.c"
    "${_salts_sctp_src}/sctp_collision.c"
    "${_salts_sctp_src}/sctp_data.c"
    "${_salts_sctp_src}/sctp_assoc.c"
    "${_salts_sctp_src}/sctp_dcep.c"
    "${_salts_sctp_src}/sctp_webrtc.c")
  target_include_directories(
    turbo_media_test_c11_sctp_dtls_records
    PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/../src"
            "${_salts_sctp_inc}" "${_salts_sctp_src}")
  target_link_libraries(
    turbo_media_test_c11_sctp_dtls_records
    PRIVATE TurboMedia::SDP
            Salts::Crypto)
  set_target_properties(
    turbo_media_test_c11_sctp_dtls_records
    PROPERTIES C_STANDARD 11 C_STANDARD_REQUIRED ON C_EXTENSIONS OFF
               CXX_STANDARD 17 CXX_STANDARD_REQUIRED ON CXX_EXTENSIONS OFF
               FOLDER "turbomedia/tests/webrtc")
  if(MSVC)
    target_compile_options(
      turbo_media_test_c11_sctp_dtls_records PRIVATE /W4 /WX)
  else()
    target_compile_options(
      turbo_media_test_c11_sctp_dtls_records
      PRIVATE -Wall -Wextra -Wpedantic -Werror)
  endif()

  # Test-only end-to-end bridge: compile the real Peer/DTLS sources with
  # a private application-record handler and feed its authenticated plaintext
  # into the private C11 Association. The production library is not compiled
  # with TURBO_MEDIA_TEST_C11_SCTP_BRIDGE and retains its usrsctp path.
  turbo_media_add_webrtc_base_test(
    turbo_media_test_c11_sctp_peer_bridge
    test_c11_sctp_peer_bridge.c
    ${_dc_peer_drain_sources}
    "${_salts_sctp_src}/sctp_wire.c"
    "${_salts_sctp_src}/sctp_init_params.c"
    "${_salts_sctp_src}/sctp_collision.c"
    "${_salts_sctp_src}/sctp_data.c"
    "${_salts_sctp_src}/sctp_assoc.c"
    "${_salts_sctp_src}/sctp_dcep.c"
    "${_salts_sctp_src}/sctp_webrtc.c")
  target_include_directories(
    turbo_media_test_c11_sctp_peer_bridge
    PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/../src"
            "${_salts_sctp_inc}" "${_salts_sctp_src}")
  target_compile_definitions(
    turbo_media_test_c11_sctp_peer_bridge
    PRIVATE TURBO_MEDIA_TEST_C11_SCTP_BRIDGE=1)
  target_link_libraries(
    turbo_media_test_c11_sctp_peer_bridge
    PRIVATE TurboMedia::SDP
            Salts::LtvParser
            turbo_media_cnet_adapter
            Salts::CNet
            SaltsNet::ICE
            unofficial::usrsctp::usrsctp
            Salts::Crypto
            roaring::roaring)
  set_target_properties(
    turbo_media_test_c11_sctp_peer_bridge
    PROPERTIES C_STANDARD 11 C_STANDARD_REQUIRED ON C_EXTENSIONS ON
               CXX_STANDARD 17 CXX_STANDARD_REQUIRED ON CXX_EXTENSIONS OFF
               FOLDER "turbomedia/tests/webrtc")
  if(MSVC)
    target_compile_options(turbo_media_test_c11_sctp_peer_bridge PRIVATE /W4 /WX)
  else()
    target_compile_options(turbo_media_test_c11_sctp_peer_bridge
      PRIVATE -Wall -Wextra -Wpedantic -Werror)
  endif()

  # Real public-service qualification of the private C11 SCTP/DCEP path.
  # This executable compiles the existing Peer/DTLS/ICE implementation with
  # a test-only DTLS application-data handler. It disables production usrsctp
  # on this executable only; the shipped DataChannel target remains unchanged.
  if(CMAKE_SYSTEM_NAME STREQUAL "Linux" AND TURBO_MEDIA_HAS_DESKTOP_SERVICES)
    set(_dc_c11_public_sources)
    foreach(_dc_source IN LISTS TURBO_MEDIA_DATACHANNEL_SOURCES)
      list(APPEND _dc_c11_public_sources
           "${CMAKE_CURRENT_SOURCE_DIR}/../${_dc_source}")
    endforeach()
    # Standalone public-interop executable: run only through the Janus
    # harness, never as a zero-argument local CTest.
    add_executable(
      rtc_signaled_peer_c11
      ../examples/signaled_peer.c
      ../src/ice_integration.c
      ../src/salts_ice_owner.c
      ${_dc_c11_public_sources}
      "${_salts_sctp_src}/sctp_wire.c"
      "${_salts_sctp_src}/sctp_init_params.c"
      "${_salts_sctp_src}/sctp_collision.c"
      "${_salts_sctp_src}/sctp_data.c"
      "${_salts_sctp_src}/sctp_assoc.c"
      "${_salts_sctp_src}/sctp_dcep.c"
      "${_salts_sctp_src}/sctp_webrtc.c")
    target_include_directories(
      rtc_signaled_peer_c11
      PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/../include"
              "${CMAKE_CURRENT_SOURCE_DIR}/../src"
              "${STB_INCLUDE_DIR}" "${CMAKE_CURRENT_SOURCE_DIR}"
              "${_salts_sctp_inc}" "${_salts_sctp_src}")
    target_compile_definitions(
      rtc_signaled_peer_c11
      PRIVATE TURBO_MEDIA_TEST_C11_SCTP_BRIDGE=1
              TURBO_MEDIA_TEST_PUBLIC_C11_SCTP=1)
    target_link_libraries(
      rtc_signaled_peer_c11
      PRIVATE TurboMedia::SDP
              Salts::LtvParser
              turbo_media_cnet_adapter
              Salts::CNet
              SaltsNet::ICE
              CHttp::Client
              Salts::JsonParser
              Salts::Core
              CMeta::CSTL
              unofficial::usrsctp::usrsctp
              Salts::Crypto
              roaring::roaring)
    set_target_properties(
      rtc_signaled_peer_c11
      PROPERTIES C_STANDARD 11 C_STANDARD_REQUIRED ON C_EXTENSIONS ON
                 CXX_STANDARD 17 CXX_STANDARD_REQUIRED ON CXX_EXTENSIONS OFF
                 RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/bin
                 FOLDER "turbomedia/tests/webrtc")
    if(MSVC)
      target_compile_options(rtc_signaled_peer_c11 PRIVATE /W4 /WX)
    else()
      target_compile_options(rtc_signaled_peer_c11
        PRIVATE -Wall -Wextra -Wpedantic -Werror)
    endif()
  endif()

  if(TURBO_MEDIA_ENABLE_SALTS_C11_SCTP_TSAN)
    if(NOT CMAKE_SYSTEM_NAME STREQUAL "Linux")
      message(FATAL_ERROR
        "TURBO_MEDIA_ENABLE_SALTS_C11_SCTP_TSAN is supported only on Linux")
    endif()
    if(NOT CMAKE_C_COMPILER_ID MATCHES "GNU|Clang")
      message(FATAL_ERROR
        "TURBO_MEDIA_ENABLE_SALTS_C11_SCTP_TSAN requires GCC or Clang")
    endif()

    # The exact-source ACK rejection fixture includes production DCEP in its
    # translation unit, so these flags instrument the exercised failure path.
    target_compile_options(
      turbo_media_test_dcep_ack_fault
      PRIVATE -fsanitize=address,undefined -fno-omit-frame-pointer -g)
    target_link_options(
      turbo_media_test_dcep_ack_fault PRIVATE -fsanitize=address,undefined)
    set_tests_properties(
      turbo_media_test_dcep_ack_fault
      PROPERTIES TIMEOUT 30
                 ENVIRONMENT "ASAN_OPTIONS=halt_on_error=1:detect_leaks=1;UBSAN_OPTIONS=halt_on_error=1:print_stacktrace=1")

    # One additional executable in the same Linux job checks actual channel
    # storage reclamation with ASan/UBSan; TSan stays on the original target.
    turbo_media_add_webrtc_base_test(
      turbo_media_test_datachannel_channel_leases_asan
      test_datachannel_peer_destroy_drain.c
      ${_dc_peer_drain_sources})
    target_compile_definitions(
      turbo_media_test_datachannel_channel_leases_asan
      PRIVATE TURBO_MEDIA_TEST_DCEP_SENDV=1
            TURBO_MEDIA_TEST_CHANNEL_SENDV=1)
    target_link_libraries(
      turbo_media_test_datachannel_channel_leases_asan
      PRIVATE TurboMedia::SDP Salts::LtvParser turbo_media_cnet_adapter
              Salts::CNet SaltsNet::ICE unofficial::usrsctp::usrsctp
              Salts::Crypto roaring::roaring)
    set_target_properties(
      turbo_media_test_datachannel_channel_leases_asan
      PROPERTIES C_STANDARD 11 C_STANDARD_REQUIRED ON C_EXTENSIONS ON
                 CXX_STANDARD 17 CXX_STANDARD_REQUIRED ON CXX_EXTENSIONS OFF)
    target_compile_options(
      turbo_media_test_datachannel_channel_leases_asan
      PRIVATE -fsanitize=address,undefined -fno-omit-frame-pointer -g)
    target_link_options(turbo_media_test_datachannel_channel_leases_asan
                        PRIVATE -fsanitize=address,undefined)
    set_tests_properties(
      turbo_media_test_datachannel_channel_leases_asan
      PROPERTIES TIMEOUT 30
                 ENVIRONMENT "ASAN_OPTIONS=halt_on_error=1:detect_leaks=1;UBSAN_OPTIONS=halt_on_error=1:print_stacktrace=1")

    foreach(_tsan_target IN ITEMS
        turbo_media_test_salts_c11_sctp_dtls_handoff
        turbo_media_test_c11_sctp_dtls_records
        turbo_media_test_c11_sctp_peer_bridge
        turbo_media_test_datachannel_peer_destroy_drain)
      target_compile_options(
        ${_tsan_target} PRIVATE -fsanitize=thread -fno-omit-frame-pointer -g)
      target_link_options(${_tsan_target} PRIVATE -fsanitize=thread)
      set_tests_properties(
        ${_tsan_target}
        PROPERTIES ENVIRONMENT "TSAN_OPTIONS=halt_on_error=1:exitcode=66"
                   TIMEOUT 30)
    endforeach()
    set_tests_properties(
      turbo_media_test_datachannel_peer_destroy_drain_dtls_udp
      turbo_media_test_datachannel_peer_destroy_drain_dtls_tcp
      PROPERTIES ENVIRONMENT "TSAN_OPTIONS=halt_on_error=1:exitcode=66"
                 TIMEOUT 30)
  endif()
  else()
    message(FATAL_ERROR
      "SALTS_SCTP_SOURCE_DIR must point at the Salts cnet/sctp source tree")
  endif()
endif()
if(TURBO_MEDIA_ENABLE_SALTS_C11_SCTP_TSAN AND
   NOT TARGET turbo_media_test_salts_c11_sctp_dtls_handoff)
  message(FATAL_ERROR
    "TURBO_MEDIA_ENABLE_SALTS_C11_SCTP_TSAN requires SALTS_SCTP_SOURCE_DIR")
endif()

turbo_media_add_module_test(turbo_media_test_rtc_client test_rtc_client.c
  TurboMedia::RTCClient)
turbo_media_add_module_test(turbo_media_test_rtc_subscriber test_rtc_subscriber.c
  TurboMedia::RTCClient)
turbo_media_add_module_test(turbo_media_test_rtc_capture_source test_rtc_capture_source.c
  TurboMedia::RTCClient)
turbo_media_add_module_test(turbo_media_test_rtc_playback_sink test_rtc_playback_sink.c
  TurboMedia::RTCClient)
if(TURBO_MEDIA_HAS_DESKTOP_SERVICES)
  turbo_media_add_module_test(turbo_media_test_webrtc test_webrtc.c
    TurboMedia::WebRTC TurboMedia::MediaRuntime TurboMedia::Pipeline
    TurboMedia::ServerRTSP TurboMedia::Transport Salts::Core TurboMedia::RTC)
  target_sources(turbo_media_test_webrtc PRIVATE whep_udp_proxy.c)
  if(WIN32)
    target_link_libraries(turbo_media_test_webrtc PRIVATE ws2_32)
  endif()
endif()
