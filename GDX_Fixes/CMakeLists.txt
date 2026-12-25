gd3d11_add_companion_dll(GDX_Fixes GDX_FIXES_EXPORTS)

target_include_directories(GDX_Fixes PRIVATE
  ${CMAKE_SOURCE_DIR}
  ${CMAKE_SOURCE_DIR}/D3D11Engine/include
)

# As in the vcxproj: pch.h is force-included everywhere except in Detours.
target_precompile_headers(GDX_Fixes PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/pch.h")
get_target_property(_detours_sources GDX_Fixes SOURCES)
list(FILTER _detours_sources INCLUDE REGEX "/Detours/")
set_source_files_properties(${_detours_sources} PROPERTIES SKIP_PRECOMPILE_HEADERS ON)
