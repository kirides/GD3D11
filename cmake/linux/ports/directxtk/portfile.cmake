# vcpkg's directxtk port without the sources that need fxc.exe; GD3D11 only uses the texture loaders and ScreenGrab.
# Keep REF and SHA512 in step with the port at the builtin-baseline of the root vcpkg.json.
vcpkg_from_github(
    OUT_SOURCE_PATH SOURCE_PATH
    REPO Microsoft/DirectXTK
    REF may2026
    SHA512 9306774b06f52b4c37938fe4b3a10df8c7a85652188a25dc25e60ae9ff6fbf9d2cf920b114de3fc3945c564054cbb166cc45fca073021129e75ce282a51636e7
    HEAD_REF main
)

# Collect the lines to drop from DirectXTK's source list, then drop them.
set(_dropped_lines "list(APPEND LIBRARY_SOURCES \${COMPILED_SHADERS}/SpriteEffect_SpriteVertexShader.inc)\n")
foreach(_source IN ITEMS
    AlphaTestEffect BasicEffect BasicPostProcess DebugEffect DGSLEffect DGSLEffectFactory DualPostProcess
    DualTextureEffect EffectCommon EffectFactory EnvironmentMapEffect GeometricPrimitive Model ModelLoadCMO
    ModelLoadSDKMESH ModelLoadVBO NormalMapEffect PBREffect PBREffectFactory SkinnedEffect SpriteBatch SpriteFont
    ToneMapPostProcess)
  list(APPEND _dropped_lines "    Src/${_source}.cpp\n")
endforeach()

file(READ "${SOURCE_PATH}/CMakeLists.txt" _cmakelists)
foreach(_line IN LISTS _dropped_lines)
  string(FIND "${_cmakelists}" "${_line}" _pos)
  if(_pos EQUAL -1)
    message(FATAL_ERROR "DirectXTK's CMakeLists.txt no longer has '${_line}'; update this overlay port.")
  endif()
  string(REPLACE "${_line}" "" _cmakelists "${_cmakelists}")
endforeach()
file(WRITE "${SOURCE_PATH}/CMakeLists.txt" "${_cmakelists}")

vcpkg_cmake_configure(
    SOURCE_PATH "${SOURCE_PATH}"
    OPTIONS
        -DUSE_PREBUILT_SHADERS=ON
        "-DCOMPILED_SHADERS=${SOURCE_PATH}/Src/Shaders"
        -DBUILD_TOOLS=OFF
        -DBUILD_XAUDIO_WIN10=OFF
        -DBUILD_XAUDIO_WIN8=OFF
)

vcpkg_cmake_install()
vcpkg_fixup_pkgconfig()
vcpkg_cmake_config_fixup(CONFIG_PATH share/directxtk)

vcpkg_install_copyright(FILE_LIST "${SOURCE_PATH}/LICENSE")
