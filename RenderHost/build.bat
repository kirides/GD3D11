@echo off
rem build.bat <game System folder>: builds the 64-bit render host (-GRENDERHOST) and puts it into System\GD3D11\RenderHost.
rem Needs the headers of the x86 vcpkg tree (built with ddraw.dll) and RUNTIME_X64: a folder with the x64 Microsoft DLLs in agility\ and dstorage\.
setlocal
if "%~1"=="" (echo usage: build.bat ^<System folder^> & exit /b 1)
set VC=C:\Program Files\Microsoft Visual Studio\18\Community\VC\Auxiliary\Build
set E=%~dp0..\D3D11Engine
set V=%~dp0..\vcpkg_installed\x86-windows-static-md\x86-windows-static-md
if not exist "%V%\include" set V=%~dp0..\vcpkg_installed\x86-windows-static-md
set OBJ=%~dp0obj
set OUT=%~1\GD3D11\RenderHost
if not exist "%OBJ%" mkdir "%OBJ%"
if not exist "%OUT%\GD3D11\D3D12" mkdir "%OUT%\GD3D11\D3D12"
set DEF=/DPUBLIC_RELEASE /DBUILD_GOTHIC_2_6_fix /D_USE_MATH_DEFINES /D_CRT_SECURE_NO_WARNINGS /DNDEBUG /DNOMINMAX /DWINVER=0x0A00 /D_WIN32_WINNT=0x0A00 /D_DISABLE_CONSTEXPR_MUTEX_CONSTRUCTOR
set INC=/I"%E%" /I"%E%\vendor\D3D12MemoryAllocator\include" /I"%E%\include" /I"%V%\include" /I"%V%\include\directx" /I"%V%\include\directxtk"
call "%VC%\vcvarsall.bat" x64 >nul
pushd "%OBJ%"
cl /nologo /MP /std:c++latest /O2 /EHsc /MD /Zi /W3 /wd4005 /wd4244 /wd4267 /wd4530 /wd4577 /Zc:__cplusplus %DEF% %INC% ^
  "%~dp0Host.cpp" "%~dp0Support.cpp" "%~dp0Fsr.cpp" "%E%\D3D12Engine\D3D12Rhi.cpp" "%E%\D3D12Engine\D3D12Device.cpp" "%E%\D3D12Engine\D3D12Barrier.cpp" "%E%\D3D12Engine\DirectStorageQueue.cpp" ^
  "%E%\RHI\ShaderNames.cpp" "%E%\vendor\D3D12MemoryAllocator\src\D3D12MemAlloc.cpp" ^
  /Fe:GD3D11RenderHost64.exe /link /DEBUG /OPT:REF /SUBSYSTEM:CONSOLE dxgi.lib dxguid.lib dcomp.lib user32.lib psapi.lib
if errorlevel 1 (popd & exit /b 1)
popd
copy /y "%OBJ%\GD3D11RenderHost64.exe" "%OUT%\" >nul || exit /b 1
copy /y "%OBJ%\GD3D11RenderHost64.pdb" "%OUT%\" >nul
copy /y "%~dp0runtime\*.dll" "%OUT%\" >nul
copy /y "%RUNTIME_X64%\agility\*.dll" "%OUT%\GD3D11\D3D12\" >nul || echo no x64 Agility core in %RUNTIME_X64%; the host uses the D3D12 runtime of Windows
if not exist "%OUT%\GD3D11\DirectStorage" mkdir "%OUT%\GD3D11\DirectStorage"
copy /y "%RUNTIME_X64%\dstorage\*.dll" "%OUT%\GD3D11\DirectStorage\" >nul || echo no x64 DirectStorage in %RUNTIME_X64%; .ZTX textures decode on the CPU
echo built %OUT%\GD3D11RenderHost64.exe
