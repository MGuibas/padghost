@echo off
setlocal
cd /d "%~dp0"
call "C:\Program Files\Microsoft Visual Studio\2022\Community\VC\Auxiliary\Build\vcvars64.bat" >nul
if not exist obj mkdir obj
cl /nologo /std:c++20 /O2 /MT /EHsc /W3 /permissive- /utf-8 /DBARISTA_STATIC /DWIN32_LEAN_AND_MEAN /DNOMINMAX /D_CRT_SECURE_NO_WARNINGS /I libbarista\include /I libbarista\src /I vigem\include /MP main.cpp vigem\src\ViGEmClient.cpp libbarista\src\client.cpp libbarista\src\info.cpp libbarista\src\pixels.cpp libbarista\src\windows.cpp /Fo:obj\ /Fe:..\motor\PadghostEngine.exe /link ws2_32.lib bcrypt.lib d3d11.lib dxgi.lib d3dcompiler.lib ole32.lib user32.lib shell32.lib setupapi.lib xinput.lib gdi32.lib winmm.lib mfplat.lib mfuuid.lib advapi32.lib shlwapi.lib oleaut32.lib
rem The webcam: Windows loads PadghostCamara.dll and PadghostEngine.exe hands it the frames.
cl /nologo /std:c++20 /O2 /MT /EHsc /W3 /permissive- /utf-8 /DWIN32_LEAN_AND_MEAN /DNOMINMAX /LD webcam.cpp /Fo:obj\ /Fe:..\motor\PadghostCamara.dll /link /Brepro /DEF:webcam.def /IMPLIB:obj\webcam.lib mfplat.lib mfuuid.lib mf.lib mfsensorgroup.lib ole32.lib advapi32.lib user32.lib
cl /nologo /std:c++20 /O2 /MT /EHsc /W3 /permissive- /utf-8 /DWIN32_LEAN_AND_MEAN /DNOMINMAX /D_CRT_SECURE_NO_WARNINGS usb.cpp /Fo:obj\ /Fe:..\motor\UsbPuente.exe /link ws2_32.lib winmm.lib user32.lib
