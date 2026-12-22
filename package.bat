@echo off
setlocal enabledelayedexpansion
rem Assembles the drag-and-drop release package from the current build.
rem
rem   package.bat              into %USERPROFILE%\Desktop\TRLVRmod
rem   package.bat <folder>     somewhere else
rem
rem It refuses to write into a folder that already exists and is not one of
rem ours. A mistyped path once pointed a copy like this at an unrelated mod,
rem and a packaging script is exactly the thing that should never overwrite
rem somebody else's d3d9.dll. Ours carry trlvr-package.txt at the top.
rem
rem Nothing is deleted wholesale: files are copied over, and files that used
rem to ship and no longer do are removed by name.

set "ROOT=%~dp0"
set "DEST=%USERPROFILE%\Desktop\TRLVRmod"
if not "%~1"=="" set "DEST=%~1"
set "MAIN=!DEST!\Main - Copy these into the base game folder"
set "MARK=!DEST!\trlvr-package.txt"

if exist "!DEST!\" (
    if not exist "!MARK!" (
        dir /b "!DEST!" 2>nul | findstr "." >nul
        if not errorlevel 1 (
            echo ERROR: !DEST!
            echo   exists and is not a TRL VR package ^(no trlvr-package.txt^).
            echo   Nothing was written. Pass a different folder.
            exit /b 1
        )
    )
)

for %%F in ("build\d3d9.dll" "dist\d3d9_dxvk.dll" "dist\trlvr_launcher.exe" "release\READ ME FIRST.txt") do (
    if not exist "!ROOT!%%~F" (
        echo ERROR: !ROOT!%%~F is missing. Run build.bat first.
        exit /b 1
    )
)
if not exist "!MAIN!" mkdir "!MAIN!"

copy /y "!ROOT!build\d3d9.dll"                          "!MAIN!\d3d9.dll" >nul
copy /y "!ROOT!dist\d3d9_dxvk.dll"                      "!MAIN!\d3d9_dxvk.dll" >nul
copy /y "!ROOT!dist\trlvr_launcher.exe"                 "!MAIN!\trlvr_launcher.exe" >nul
rem Flat play: the game without the mod, or flat with the mod loaded (1.2.0).
copy /y "!ROOT!play_flat.bat"                           "!MAIN!\play_flat.bat" >nul
copy /y "!ROOT!play_flat_mod.bat"                       "!MAIN!\play_flat_mod.bat" >nul
rem Both VR runtimes (1.1.0): OpenXR by default, OpenVR as the fallback.
copy /y "!ROOT!third_party\openxr\bin\win32\openxr_loader.dll" "!MAIN!\openxr_loader.dll" >nul
copy /y "!ROOT!third_party\openvr\bin\win32\openvr_api.dll" "!MAIN!\openvr_api.dll" >nul
copy /y "!ROOT!input\actions.json"                      "!MAIN!\trlvr_actions.json" >nul
for %%F in ("!ROOT!input\bindings_*.json") do copy /y "%%~F" "!MAIN!\%%~nxF" >nul
rem Pouch item models (grenade, medipack, flare) drawn in first person.
if not exist "!MAIN!\trlvr_models" mkdir "!MAIN!\trlvr_models"
for %%F in ("!ROOT!extras\models\*.travrmesh") do copy /y "%%~F" "!MAIN!\trlvr_models\%%~nxF" >nul
rem Colour-grading LUTs (System > Picture > Colour grading).
if not exist "!MAIN!\trlvr_luts" mkdir "!MAIN!\trlvr_luts"
for %%F in ("!ROOT!extras\luts\*.*") do copy /y "%%~F" "!MAIN!\trlvr_luts\%%~nxF" >nul
copy /y "!ROOT!release\READ ME FIRST.txt"               "!DEST!\READ ME FIRST.txt" >nul
copy /y "!ROOT!release\VR CONTROLLER BINDINGS.txt"      "!DEST!\VR CONTROLLER BINDINGS.txt" >nul

rem Optional HD texture pack fix (extras\drm_mipgen): a folder of its own,
rem it does not go into the game folder. Built here if missing.
set "MIP=!ROOT!extras\drm_mipgen"
if not exist "!MIP!\drm_mipgen.exe" (
    call "!MIP!\build.bat"
    if errorlevel 1 (
        echo ERROR: building extras\drm_mipgen failed.
        exit /b 1
    )
)
set "OPT=!DEST!\Optional - HD texture pack fix"
if not exist "!OPT!" mkdir "!OPT!"
copy /y "!MIP!\drm_mipgen.exe"            "!OPT!\drm_mipgen.exe" >nul
copy /y "!MIP!\origtex.txt"               "!OPT!\origtex.txt" >nul
copy /y "!MIP!\Fix HD texture pack.bat"   "!OPT!\Fix HD texture pack.bat" >nul
copy /y "!MIP!\README.txt"                "!OPT!\README.txt" >nul

rem Licences: the mod's (Apache 2.0) and those of the binaries shipped with it
rem (OpenVR's BSD licence asks for its notice beside the DLL).
if not exist "!DEST!\Licences" mkdir "!DEST!\Licences"
copy /y "!ROOT!third_party\openvr\LICENSE"     "!DEST!\Licences\OpenVR-LICENSE.txt" >nul
copy /y "!ROOT!LICENSE"                        "!DEST!\Licences\LICENSE.txt" >nul
copy /y "!ROOT!NOTICE"                         "!DEST!\Licences\NOTICE.txt" >nul
copy /y "!ROOT!THIRD_PARTY_NOTICES.md"         "!DEST!\Licences\THIRD_PARTY_NOTICES.txt" >nul
copy /y "!ROOT!dxvk-trlvr\LICENSE"             "!DEST!\Licences\DXVK-LICENSE.txt" >nul
copy /y "!ROOT!third_party\openxr\LICENSE"     "!DEST!\Licences\OpenXR-SDK-LICENSE.txt" >nul
copy /y "!ROOT!third_party\imgui\LICENSE.txt"  "!DEST!\Licences\DearImGui-LICENSE.txt" >nul

rem Retired from the package. The XInput proxy stopped shipping when the
rem controllers moved to keyboard and mouse -- see src/vr/vr_input.cpp.
if exist "!MAIN!\xinput9_1_0.dll" del /q "!MAIN!\xinput9_1_0.dll"

echo Tomb Raider: Legend VR release package, written by package.bat> "!MARK!"

echo Packaged into:
echo   !DEST!
dir /b "!MAIN!"
exit /b 0
