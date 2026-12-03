include(CPM)

# HDF5 only enables its MSVC-CRT code paths when MSVC is set, which is false for
# clang targeting the MSVC ABI; inherited by HDF5's subdirectory scope.
# Its header checks also fail there (they pass MSVC-only "/D" flags), so seed
# the one header the library needs.
if (WIN32 AND NOT MINGW)
  set(H5_HAVE_VISUAL_STUDIO 1)
  set(H5_HAVE_SYS_STAT_H 1 CACHE INTERNAL "")
endif()

CPMAddPackage(
  NAME hdf5
  VERSION 2.3.0
  URL https://github.com/HDFGroup/hdf5/archive/refs/tags/2.3.0.tar.gz
  URL_HASH SHA256=573b08cf98e95254bf6782e5278f9a8fed32fb7d9d0d5cb94c984e2afd9ed8d9
  EXCLUDE_FROM_ALL YES
  OPTIONS
    "BUILD_SHARED_LIBS OFF"
    "BUILD_STATIC_LIBS ON"
    "BUILD_TESTING OFF"
    "HDF5_BUILD_TOOLS OFF"
    "HDF5_BUILD_EXAMPLES OFF"
    "HDF5_BUILD_HL_LIB OFF"
    "HDF5_BUILD_CPP_LIB OFF"
    "HDF5_BUILD_UTILS OFF"
    "HDF5_ENABLE_ZLIB_SUPPORT ON"
    "HDF5_USE_ZLIB_STATIC ON"
    "ZLIB_USE_EXTERNAL ON"
    "HDF5_ALLOW_EXTERNAL_SUPPORT TGZ"
)

if (hdf5_ADDED)
  # strict -std=c11 hides POSIX names (timezone, _S_IREAD) in the Windows CRT
  set_target_properties(hdf5-static PROPERTIES C_EXTENSIONS ON)
  set_target_properties(hdf5-static PROPERTIES INTERFACE_SYSTEM_INCLUDE_DIRECTORIES $<TARGET_PROPERTY:hdf5-static,INTERFACE_INCLUDE_DIRECTORIES>)
endif()
