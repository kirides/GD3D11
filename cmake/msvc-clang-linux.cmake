# Cross-compiles x86 Windows binaries with clang-cl + lld-link against an xwin copy of the MSVC CRT and Windows SDK.
# Chainloaded by vcpkg.cmake, both for this project and (through cmake/linux/triplets) for its dependencies.
include_guard(GLOBAL)

set(CMAKE_SYSTEM_NAME Windows)
set(CMAKE_SYSTEM_VERSION 10.0)
set(CMAKE_SYSTEM_PROCESSOR x86)

# Environment only: vcpkg's builds of the dependencies don't see this project's cache variables.
set(XWIN_DIR "$ENV{XWIN_DIR}")
if(XWIN_DIR STREQUAL "")
  set(XWIN_DIR "$ENV{HOME}/.xwin")
endif()
if(NOT IS_DIRECTORY "${XWIN_DIR}/VC/Tools/MSVC" OR NOT IS_DIRECTORY "${XWIN_DIR}/Windows Kits/10")
  message(FATAL_ERROR "No MSVC CRT / Windows SDK in XWIN_DIR='${XWIN_DIR}'. See 'Building on Linux' in README.md.")
endif()

# xwin does not ship the debug CRT, which CMake's compiler checks would link by default.
set(CMAKE_TRY_COMPILE_CONFIGURATION Release)

foreach(_tool IN ITEMS clang-cl lld-link llvm-lib llvm-rc llvm-mt)
  string(MAKE_C_IDENTIFIER "GD3D11_${_tool}" _tool_var)
  find_program(${_tool_var} NAMES ${_tool} ${_tool}-23 ${_tool}-22 ${_tool}-21 ${_tool}-20 ${_tool}-19 REQUIRED)
  mark_as_advanced(${_tool_var})
endforeach()

set(CMAKE_C_COMPILER "${GD3D11_clang_cl}")
set(CMAKE_CXX_COMPILER "${GD3D11_clang_cl}")
set(CMAKE_LINKER "${GD3D11_lld_link}")
set(CMAKE_AR "${GD3D11_llvm_lib}")
set(CMAKE_RC_COMPILER "${GD3D11_llvm_rc}")
set(CMAKE_MT "${GD3D11_llvm_mt}")

set(CMAKE_C_COMPILER_TARGET i686-pc-windows-msvc)
set(CMAKE_CXX_COMPILER_TARGET i686-pc-windows-msvc)

# cmcldeps, CMake's resource-compiler wrapper, only exists on Windows.
set(CMAKE_NINJA_CMCLDEPS_RC 0)

# VCPKG_* are only set while vcpkg builds a dependency.
set(CMAKE_C_FLAGS_INIT "/winsysroot \"${XWIN_DIR}\" ${VCPKG_C_FLAGS}")
set(CMAKE_CXX_FLAGS_INIT "/winsysroot \"${XWIN_DIR}\" /EHsc ${VCPKG_CXX_FLAGS}")
foreach(_kind IN ITEMS EXE SHARED MODULE)
  set(CMAKE_${_kind}_LINKER_FLAGS_INIT "/machine:X86 /winsysroot:\"${XWIN_DIR}\" ${VCPKG_LINKER_FLAGS}")
endforeach()

# llvm-rc has no /winsysroot, so it gets the include folders of the newest CRT and SDK.
file(GLOB _sdk_includes LIST_DIRECTORIES TRUE "${XWIN_DIR}/Windows Kits/10/Include/*")
list(SORT _sdk_includes COMPARE NATURAL)
list(POP_BACK _sdk_includes _sdk_include)
file(GLOB _crt_includes LIST_DIRECTORIES TRUE "${XWIN_DIR}/VC/Tools/MSVC/*")
list(SORT _crt_includes COMPARE NATURAL)
list(POP_BACK _crt_includes _crt_include)
set(CMAKE_RC_FLAGS_INIT
  "/I \"${_crt_include}/include\" /I \"${_sdk_include}/um\" /I \"${_sdk_include}/shared\" /I \"${_sdk_include}/ucrt\"")
