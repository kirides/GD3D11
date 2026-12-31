# vcpkg's x86-windows-static-md, cross-compiled from Linux. Release only: xwin does not ship the debug CRT.
set(VCPKG_TARGET_ARCHITECTURE x86)
set(VCPKG_CRT_LINKAGE dynamic)
set(VCPKG_LIBRARY_LINKAGE static)
set(VCPKG_BUILD_TYPE release)
set(VCPKG_CHAINLOAD_TOOLCHAIN_FILE "${CMAKE_CURRENT_LIST_DIR}/../../msvc-clang-linux.cmake")

# Rebuild the dependencies when the MSVC runtime or the Windows SDK changes.
set(_xwin_dir "$ENV{XWIN_DIR}")
if(_xwin_dir STREQUAL "")
  set(_xwin_dir "$ENV{HOME}/.xwin")
endif()
file(GLOB VCPKG_HASH_ADDITIONAL_FILES
  "${_xwin_dir}/VC/Tools/MSVC/*/include/crtversion.h"
  "${_xwin_dir}/Windows Kits/10/Include/*/shared/sdkddkver.h")
