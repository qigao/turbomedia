function(turbo_media_find_codec_libraries component)
  set(dependencies TurboMediaCodecDeps::${component})
  if(TARGET ${dependencies})
    return()
  endif()
  if(component STREQUAL "AudioCodec")
    find_library(OPUS_LIBRARY NAMES opus REQUIRED)
    set(libraries "${OPUS_LIBRARY}")
  elseif(component STREQUAL "VideoCodec")
    find_library(VPX_LIBRARY NAMES vpx libvpx REQUIRED)
    find_library(OPENH264_LIBRARY NAMES openh264 wels REQUIRED)
    find_library(X265_LIBRARY NAMES x265 libx265 REQUIRED)
    find_library(LIBDE265_LIBRARY NAMES de265 libde265 REQUIRED)
    # These providers expose C APIs but their static archives contain C++
    # code. Carry the implementation language through the imported dependency
    # graph so a C-only executable in this C/CXX project links with the C++
    # driver without changing its source language.
    foreach(codec IN ITEMS OPENH264 X265 LIBDE265)
      add_library(TurboMediaCodecDeps::${codec} STATIC IMPORTED)
      set_target_properties(TurboMediaCodecDeps::${codec} PROPERTIES
        IMPORTED_LOCATION "${${codec}_LIBRARY}"
        IMPORTED_LINK_INTERFACE_LANGUAGES CXX)
    endforeach()
    set(libraries "${VPX_LIBRARY}" TurboMediaCodecDeps::OPENH264
                  TurboMediaCodecDeps::X265 TurboMediaCodecDeps::LIBDE265)
  else()
    message(FATAL_ERROR "Unknown codec component: ${component}")
  endif()
  add_library(${dependencies} INTERFACE IMPORTED)
  target_link_libraries(${dependencies} INTERFACE ${libraries})
  if(component STREQUAL "VideoCodec" AND CMAKE_SYSTEM_NAME STREQUAL "Linux")
    # Static x265 AArch64 NEON uses direct relocations to archive globals
    # (e.g. x265_entropyStateBits). Bind the private archive locally in the
    # shared product, as for the FFmpeg dependency. Keep NEON enabled.
    get_filename_component(x265_archive "${X265_LIBRARY}" NAME)
    target_link_options(${dependencies} INTERFACE
      "LINKER:--exclude-libs,${x265_archive}")
  endif()
  if(UNIX OR MINGW)
    find_package(Threads REQUIRED)
    target_link_libraries(${dependencies} INTERFACE
      Threads::Threads ${CMAKE_DL_LIBS} $<$<PLATFORM_ID:Linux>:m>)
  endif()
endfunction()
