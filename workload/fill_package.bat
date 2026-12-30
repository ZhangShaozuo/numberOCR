@echo off
rem Fill this test package with the program and models from the command-line project (run once, by the developer).
rem Usage:  fill_package.bat <command-line project folder> [with_phone]
rem   e.g.  fill_package.bat "..\ppocr_ohos"
rem   with_phone = also copy phone_test.tar (contains REAL phone/ID numbers: internal use only)
rem After this the package is complete: zip the whole folder and hand it over.
setlocal
cd /d %~dp0
set P=%~1
if "%P%"=="" (
  echo Usage: fill_package.bat ^<command-line project folder^> [with_phone]
  exit /b 1
)
for %%F in (build\ppocr_phone models\det.ms models\rec.ms models\line_cls.ms models\ppocr_keys.txt) do (
  if not exist "%P%\%%F" (
    echo Missing: %P%\%%F
    exit /b 1
  )
)
copy /y "%P%\build\ppocr_phone" bin\ >nul
copy /y "%P%\models\det.ms" models\ >nul
copy /y "%P%\models\rec.ms" models\ >nul
copy /y "%P%\models\line_cls.ms" models\ >nul
copy /y "%P%\models\ppocr_keys.txt" models\keys.txt >nul
if /i "%~2"=="with_phone" (
  if exist "%P%\phone_test.tar" (copy /y "%P%\phone_test.tar" data\ >nul) else (echo phone_test.tar not found, skipped)
)
rem Preserve the shared CLI/HAP sources and the batch hooks.
if exist src\batch_hooks.h goto build_script
rem source code, only needed for rebuilding
if exist "%P%\src" robocopy "%P%\src" src /E /XF *.bak *.orig /NFL /NDL /NJH /NJS /NP >nul
if exist "%P%\CMakeLists.txt" copy /y "%P%\CMakeLists.txt" . >nul
:build_script
if exist "%P%\scripts\build.bat" (
  if not exist scripts mkdir scripts
  copy /y "%P%\scripts\build.bat" scripts\ >nul
)
del /q bin\PUT_ppocr_phone_HERE.txt models\PUT_MODELS_HERE.txt 2>nul

rem size check: the recognition model must be the 4.1 MB rec.ms (the HAP project has a different 16.5 MB rec.ms)
for %%F in (models\rec.ms) do if not "%%~zF"=="4121960" echo WARNING: models\rec.ms is %%~zF bytes, expected 4121960. Wrong recognition model?
for %%F in (models\det.ms) do if not "%%~zF"=="4239984" echo WARNING: models\det.ms is %%~zF bytes, expected 4239984.
for %%F in (models\line_cls.ms) do if not "%%~zF"=="157880" echo WARNING: models\line_cls.ms is %%~zF bytes, expected 157880.
for %%F in (models\keys.txt) do if not "%%~zF"=="502" echo WARNING: models\keys.txt is %%~zF bytes, expected 502.
echo.
dir /s /b bin models data
echo.
echo Done. Zip this whole folder and hand it over.
