@echo off
rem Power test on phone (battery voltage x current, sampled every second). Two steps:
rem   1) run_power.bat start [test set] [ID 1/0] [bank 1/0] [run seconds]
rem        e.g.  run_power.bat start idbank_test 1 1 300
rem        pushes program + models + test set, starts the test in background on the phone.
rem        UNPLUG the USB cable within 60 seconds and do not touch the phone.
rem   2) after (run seconds + 4 minutes), plug the USB cable back and run:
rem        run_power.bat fetch
rem        fetches pwr.log / mark.log into results\, deletes test files on the phone, prints the summary.
setlocal
cd /d %~dp0
set DIR=/data/local/tmp/ppocr
if not exist results mkdir results
if /i "%~1"=="fetch" goto fetch
if /i not "%~1"=="start" (
  echo Usage: run_power.bat start [test set] [ID 1/0] [bank 1/0] [seconds]   then   run_power.bat fetch
  exit /b 1
)
set SET=%~2
if "%SET%"=="" set SET=idbank_test
set ID=%~3
if "%ID%"=="" set ID=1
set BANK=%~4
if "%BANK%"=="" set BANK=1
set SEC=%~5
if "%SEC%"=="" set SEC=300
if not exist data\%SET%.tar (
  echo Not found: data\%SET%.tar
  exit /b 1
)
where hdc >nul 2>nul || (echo hdc not found. Add the HarmonyOS SDK toolchains folder to PATH. & exit /b 1)
hdc list targets
hdc list targets | findstr /i /c:"Empty" >nul && (echo No phone connected: check the USB cable and USB debugging. & pause & exit /b 1)

hdc shell mkdir -p %DIR%
hdc file send bin\ppocr_phone %DIR%/ppocr_phone
hdc file send models\det.ms %DIR%/det.ms
hdc file send models\rec.ms %DIR%/rec.ms
hdc file send models\line_cls.ms %DIR%/line_cls.ms
hdc file send models\keys.txt %DIR%/keys.txt
hdc file send data\%SET%.tar %DIR%/%SET%.tar
hdc file send pwr_test.sh %DIR%/pwr_test.sh
hdc shell "cd %DIR% && chmod +x ppocr_phone && rm -rf %SET% pwr.log mark.log pwr_run.log && tar xf %SET%.tar && ls %SET%/imgs | wc -l"
echo %SET%> results\power_set.txt
hdc shell "cd %DIR% && nohup sh pwr_test.sh %SET% %ID% %BANK% %SEC% > pwr_run.log 2>&1 &"
hdc shell "sleep 3; cat %DIR%/pwr_run.log"
echo (if it says "already running": an old test is still running or was interrupted; see STEPS.md, common errors)
set /a WAIT=%SEC%+240
echo.
echo ==== Started (%SET%, ID=%ID%, bank=%BANK%, %SEC% s of recognition).
echo ==== UNPLUG the USB cable NOW (within 60 seconds). Do not touch the phone.
echo ==== Plug it back after about %WAIT% seconds, then run:  run_power.bat fetch
exit /b 0

:fetch
set SET=idbank_test
if exist results\power_set.txt set /p SET=<results\power_set.txt
if exist results\mark.log del results\mark.log
hdc file recv %DIR%/mark.log results\mark.log
if not exist results\mark.log (
  echo mark.log not found on the phone: the test was not started.
  exit /b 1
)
findstr /c:"idle2_end" results\mark.log >nul || (
  echo Test not finished yet. Unplug again and wait, or check: hdc shell "cat %DIR%/pwr_run.log"
  exit /b 1
)
hdc file recv %DIR%/pwr.log results\pwr.log
hdc shell "rm -rf %DIR%/%SET% %DIR%/%SET%.tar %DIR%/pwr.log %DIR%/mark.log %DIR%/pwr_run.log"
where python >nul 2>nul || (echo Python not found: results are in results\pwr.log and results\mark.log & exit /b 0)
python pwr_analyze.py results\pwr.log results\mark.log
