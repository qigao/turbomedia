# Private test-only source linkage against the exact current NativeIO
# implementation, separate from the released CNet production RTSP path.
set(TM_NATIVE_IO_KERNEL_SOURCE_ROOT "" CACHE PATH "Pinned SaltsBase kernel-test source checkout")
set(_native_root "${TM_NATIVE_IO_KERNEL_SOURCE_ROOT}/native-io")
set(_native_sources
  "${_native_root}/src/native_io.c"
  "${_native_root}/src/native_io_accept_escrow.c")
if(WIN32)
  set(_test_name turbo_media_rtsp_nativeio_iocp_dispatch)
  set(_test_source rtsp_nativeio_iocp_dispatch.c)
  list(APPEND _native_sources "${_native_root}/src/native_io_iocp.c")
  set(_native_definitions WIN32_LEAN_AND_MEAN _WIN32_WINNT=0x0600)
elseif(APPLE)
  set(_test_name turbo_media_rtsp_nativeio_kernel_dispatch)
  set(_test_source rtsp_nativeio_kernel_dispatch.c)
  list(APPEND _native_sources
    "${_native_root}/src/native_io_bsd.c"
    "${_native_root}/src/native_io_kqueue.c"
    "${_native_root}/src/native_io_readiness.c"
    "${_native_root}/src/native_io_darwin_aio.c")
  set(_native_definitions _DARWIN_C_SOURCE=1 SALTS_NATIVE_DARWIN_AIO=1)
else()
  set(_test_name turbo_media_rtsp_nativeio_kernel_dispatch)
  set(_test_source rtsp_nativeio_kernel_dispatch.c)
  list(APPEND _native_sources
    "${_native_root}/src/native_io_linux.c"
    "${_native_root}/src/native_io_epoll.c"
    "${_native_root}/src/native_io_io_uring.c"
    "${_native_root}/src/native_io_readiness.c")
  set(_native_definitions _DEFAULT_SOURCE=1 _POSIX_C_SOURCE=200809L _XOPEN_SOURCE=700)
endif()
add_executable(${_test_name} "${_test_source}" ${_native_sources})
target_include_directories(${_test_name} PRIVATE "${_native_root}/include" "${_native_root}/src")
target_compile_definitions(${_test_name} PRIVATE SALTS_NATIVE_IO_KERNEL_TEST_HOOK=1 ${_native_definitions})
target_link_libraries(${_test_name} PRIVATE TurboMedia::RTSP Salts::Core Salts::Coroutine Threads::Threads)
if(WIN32)
  target_link_libraries(${_test_name} PRIVATE ws2_32)
endif()
set_target_properties(${_test_name} PROPERTIES
  C_STANDARD 11 C_STANDARD_REQUIRED ON C_EXTENSIONS OFF C_VISIBILITY_PRESET hidden)
target_compile_options(${_test_name} PRIVATE -Wall -Wextra -Werror -Wno-unused-parameter)
add_test(NAME ${_test_name} COMMAND ${_test_name})
set_tests_properties(${_test_name} PROPERTIES TIMEOUT 120 RESOURCE_LOCK tm_rtsp_kernel_port)
