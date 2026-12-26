# vir-simd installs no CMake version file. Probe its version through the target's usage requirements instead of
# interpreting INTERFACE_INCLUDE_DIRECTORIES, which may contain generator expressions from CMakeDeps. Native builds run
# a small program to obtain the version; cross builds without an emulator read the packed version macro from the header.
# REASON_VARIABLE lets a package config report not-found rather than abort its consumer's configure.
function(gr_require_vir_simd_version MINIMUM_VERSION)
  cmake_parse_arguments(
    PARSE_ARGV
    1
    ARG
    ""
    "REASON_VARIABLE"
    "")

  set(_problem "")
  set(_probe_source "${CMAKE_CURRENT_BINARY_DIR}/CMakeFiles/gr_vir_simd_version_probe.cpp")
  file(MAKE_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/CMakeFiles")
  set(_probe_include_options)
  foreach(_include_dir IN LISTS vir-simd_INCLUDE_DIRS)
    if(MSVC)
      list(APPEND _probe_include_options "/I${_include_dir}")
    else()
      list(APPEND _probe_include_options "-I${_include_dir}")
    endif()
  endforeach()

  if(CMAKE_CROSSCOMPILING AND NOT CMAKE_CROSSCOMPILING_EMULATOR)
    set(_simd_include_dirs ${vir-simd_INCLUDE_DIRS})
    if(NOT _simd_include_dirs)
      get_target_property(_simd_include_dirs vir-simd::vir-simd INTERFACE_INCLUDE_DIRECTORIES)
    endif()

    set(_version_define "")
    foreach(_include_dir IN LISTS _simd_include_dirs)
      string(REGEX REPLACE "^\\$<\\$<CONFIG:[^>]+>:(.*)>$" "\\1" _include_dir_path "${_include_dir}")
      if(EXISTS "${_include_dir_path}/vir/simd_version.h")
        file(STRINGS "${_include_dir_path}/vir/simd_version.h" _version_define REGEX "^#define VIR_SIMD_VERSION 0x")
        if(_version_define)
          break()
        endif()
      endif()
    endforeach()

    string(REGEX MATCH "^#define VIR_SIMD_VERSION 0x([0-9A-Fa-f]+)'([0-9A-Fa-f]+)'([0-9A-Fa-f]+)$"
           _version_match "${_version_define}")
    if(NOT _version_match)
      set(_problem "vir-simd version could not be read from vir/simd_version.h")
    else()
      set(_major_hex "${CMAKE_MATCH_1}")
      set(_minor_hex "${CMAKE_MATCH_2}")
      set(_patch_hex "${CMAKE_MATCH_3}")
      math(EXPR _major "0x${_major_hex}")
      math(EXPR _minor "0x${_minor_hex}")
      math(EXPR _patch "0x${_patch_hex}")
      set(_version "${_major}.${_minor}.${_patch}")
      set(vir-simd_VERSION
          "${_version}"
          PARENT_SCOPE)
      if(_version VERSION_LESS MINIMUM_VERSION)
        set(_problem "vir-simd ${_version} was found, ${MINIMUM_VERSION} or newer is required")
      endif()
    endif()
  else()
    file(WRITE "${_probe_source}"
      "#include <iostream>\n#include <vir/simd_version.h>\nint main() { std::cout << VIR_SIMD_VERSION_MAJOR << '.' << VIR_SIMD_VERSION_MINOR << '.' << VIR_SIMD_VERSION_PATCHLEVEL; }\n"
    )
    try_run(
      _version_run_result
      _version_compile_result
      SOURCES "${_probe_source}"
      COMPILE_DEFINITIONS ${_probe_include_options}
      LINK_LIBRARIES vir-simd::vir-simd
      NO_CACHE
      RUN_OUTPUT_VARIABLE _version
      COMPILE_OUTPUT_VARIABLE _version_compile_output
    )
    if(NOT _version_compile_result)
      set(_problem "vir-simd version probe failed to compile: ${_version_compile_output}")
    elseif(NOT _version_run_result STREQUAL "0" OR _version STREQUAL "")
      set(_problem "vir-simd version probe did not run successfully")
    else()
      string(STRIP "${_version}" _version)
      set(vir-simd_VERSION
          "${_version}"
          PARENT_SCOPE)
      if(_version VERSION_LESS MINIMUM_VERSION)
        set(_problem "vir-simd ${_version} was found, ${MINIMUM_VERSION} or newer is required")
      endif()
    endif()
  endif()

  if(ARG_REASON_VARIABLE)
    set(${ARG_REASON_VARIABLE}
        "${_problem}"
        PARENT_SCOPE)
  elseif(_problem)
    message(FATAL_ERROR "${_problem}")
  endif()
endfunction()
