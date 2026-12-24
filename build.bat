@echo off
setlocal
cd /d "%~dp0"
if not defined VSCMD_VER (
  for /f "usebackq delims=" %%i in (`"%ProgramFiles(x86)%\Microsoft Visual Studio\Installer\vswhere.exe" -products * -latest -property installationPath`) do set "VS=%%i"
)
if not defined VSCMD_VER call "%VS%\VC\Auxiliary\Build\vcvars64.bat" >nul 2>nul || exit /b 1
if not exist build mkdir build

set INC=/Ivendor\sqlite /Ivendor\yyjson
set OPT=/nologo /c /O2 /MT /utf-8 /std:c11 /Fobuild\
if not exist build\sqlite3.obj (
  cl %OPT% /w /DSQLITE_ENABLE_FTS5 /DSQLITE_OMIT_LOAD_EXTENSION /DSQLITE_THREADSAFE=2 /DSQLITE_DQS=0 vendor\sqlite\sqlite3.c || exit /b 1
)
if not exist build\yyjson.obj (
  cl %OPT% /w vendor\yyjson\yyjson.c || exit /b 1
)
cl %OPT% /W4 /WX %INC% src\*.c || exit /b 1
rem A running "cmem serve" locks its exe, but Windows allows renaming it. Old ones still in use stay until a later build.
if exist build\cmem.exe (
  del /q build\cmem.old*.exe 2>nul
  ren build\cmem.exe cmem.old%RANDOM%.exe || exit /b 1
)
link /nologo /OUT:build\cmem.exe build\main.obj build\util.obj build\tokenizer.obj build\db.obj build\ingest.obj build\query.obj build\watch.obj build\mcp.obj build\wiki.obj build\dream.obj build\plat_win.obj build\plat_posix.obj build\sqlite3.obj build\yyjson.obj || exit /b 1
echo Built build\cmem.exe
