@echo off
setlocal enableextensions
set "HERE=%~dp0"
set "GUI=%HERE%tests\analyze_source_gui.py"

if not exist "%GUI%" (
    echo [launch_source_analyzer] missing analyzer script: "%GUI%"
    pause
    exit /b 1
)

set "PY_CONSOLE="
set "PY_GUI="

rem Prefer the py launcher (3.11 first) then plain python; each entry is
rem "console-command" "gui-command" so the same interpreter runs the preflight
rem check and the window.
call :probe "py -3.11" "pyw.exe -3.11"
if not defined PY_GUI call :probe "py -3" "pyw.exe -3"
if not defined PY_GUI call :probe "python.exe" "pythonw.exe"

if not defined PY_GUI (
    echo [launch_source_analyzer] Python 3 with Tkinter was not found.
    echo Install Python 3 with Tcl/Tk and add it to PATH, then retry.
    pause
    exit /b 1
)

set "ERRLOG=%TEMP%\tvbox_source_analyzer_launch.txt"
%PY_CONSOLE% -X utf8 -c "import sys; sys.path.insert(0, r'%HERE%tests'); import analyze_source_gui" 1>"%ERRLOG%" 2>&1
if errorlevel 1 (
    echo [launch_source_analyzer] the analyzer failed to import. Details:
    echo.
    type "%ERRLOG%"
    echo.
    echo If a module is missing, restore the tests folder files and retry.
    pause
    exit /b 1
)
del "%ERRLOG%" >nul 2>&1

start "" %PY_GUI% "%GUI%" %*
exit /b 0

:probe
rem %~1 = console command, %~2 = matching gui command
%~1 -c "import tkinter" >nul 2>&1
if errorlevel 1 exit /b 1
set "PY_CONSOLE=%~1"
set "PY_GUI=%~2"
exit /b 0
