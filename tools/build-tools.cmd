@echo off
rem build-tools.cmd info|setup|check - builds the user-mode tools for ARM64 (run from the repository root)
rem rc runs inside tools\ so that t550.ico, version.h and the generated files.rc are found there
rem check: builds tools\guidcheck.c for the build machine and runs it (power GUIDs vs. the Windows SDK)
setlocal
if /i "%1"=="check" (
  call "%VSDIR%\VC\Auxiliary\Build\vcvarsall.bat" x64 >nul || exit /b 1
  if not exist out mkdir out
  cl /nologo /W4 /WX tools\guidcheck.c /Fo:out\ /Fe:out\guidcheck.exe || exit /b 1
  out\guidcheck.exe || exit /b 1
  exit /b 0
)
call "%VSDIR%\VC\Auxiliary\Build\vcvarsall.bat" x64_arm64 >nul || exit /b 1
if not exist out mkdir out
set CF=/nologo /O2 /W3 /MT /GS /DUNICODE /D_UNICODE /D_CRT_SECURE_NO_WARNINGS
set ADMIN=/MANIFEST:EMBED "/MANIFESTUAC:level='requireAdministrator' uiAccess='false'"
set CC6="/MANIFESTDEPENDENCY:type='win32' name='Microsoft.Windows.Common-Controls' version='6.0.0.0' processorArchitecture='*' publicKeyToken='6595b64144ccf1df' language='*'"

if /i "%1"=="info" (
  pushd tools
  rc /nologo /fo ..\out\t550info.res t550info.rc
  if errorlevel 1 ( popd & exit /b 1 )
  popd
  cl %CF% tools\t550info.c out\t550info.res /Fo:out\ /Fe:out\t550info.exe /link /SUBSYSTEM:WINDOWS %ADMIN% %CC6% || exit /b 1
  exit /b 0
)
rem the Direct3D part of the GPU driver; needs the WDK headers (KITINC, KITVER from drivers.yml)
if /i "%1"=="um" (
  if not exist out\t550um mkdir out\t550um
  cl /nologo /O2 /W3 /MT /GS /guard:cf /LD /DUNICODE /D_UNICODE /D_WIN32_WINNT=0x0A00 /DWINVER=0x0A00 t550um\um.c t550um\um3d.c t550um\sm2.c t550um\sm1.c /Fo:out\t550um\ /Fe:out\t550um\t550um.dll /link /DEF:t550um\um.def /SUBSYSTEM:WINDOWS,10.0 /DYNAMICBASE /NXCOMPAT /guard:cf || exit /b 1
  exit /b 0
)
rem the same for normal PC programs (x86), which Windows runs in its emulation
if /i "%1"=="um32" (
  if not exist out\t550um32 mkdir out\t550um32
  call "%VSDIR%\VC\Auxiliary\Build\vcvarsall.bat" x64_x86 >nul || exit /b 1
  cl /nologo /O2 /W3 /MT /GS /guard:cf /LD /DUNICODE /D_UNICODE /D_WIN32_WINNT=0x0A00 /DWINVER=0x0A00 t550um\um.c t550um\um3d.c t550um\sm2.c t550um\sm1.c /Fo:out\t550um32\ /Fe:out\t550um32\t550um32.dll /link /DEF:t550um\um32.def /SUBSYSTEM:WINDOWS,10.0 /DYNAMICBASE /NXCOMPAT /guard:cf || exit /b 1
  exit /b 0
)
rem the small 3D test program, for ARM64 and for x86
if /i "%1"=="cube" (
  cl %CF% tools\t550cube.c /Fo:out\ /Fe:out\t550cube.exe /link /SUBSYSTEM:WINDOWS || exit /b 1
  exit /b 0
)
if /i "%1"=="cube32" (
  call "%VSDIR%\VC\Auxiliary\Build\vcvarsall.bat" x64_x86 >nul || exit /b 1
  if not exist out\x86 mkdir out\x86
  cl %CF% tools\t550cube.c /Fo:out\x86\ /Fe:out\t550cube32.exe /link /SUBSYSTEM:WINDOWS || exit /b 1
  exit /b 0
)
if /i "%1"=="setup" (
  pushd tools
  rc /nologo /fo ..\out\setup.res setup.rc
  if errorlevel 1 ( popd & exit /b 1 )
  popd
  cl %CF% /Itools tools\setup.c out\setup.res /Fo:out\ /Fe:out\T550-Drivers-Setup.exe /link /SUBSYSTEM:WINDOWS %ADMIN% %CC6% || exit /b 1
  exit /b 0
)
echo usage: build-tools.cmd info^|setup^|um^|um32^|cube^|cube32^|check
exit /b 1
