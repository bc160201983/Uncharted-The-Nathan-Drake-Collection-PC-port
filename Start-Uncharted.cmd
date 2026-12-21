@echo off
rem Uncharted: The Nathan Drake Collection - opens the launcher, no console window.
rem Uses the package's own Python when there is one; otherwise the first python on PATH, which must
rem be Python 3.10 or newer. A machine whose PATH starts with Python 2.7 opened nothing at all
rem before (24 Nov 2026): this checks the version with python.exe, which waits, and says what is
rem wrong instead of starting pythonw for a version that cannot run the launcher.
cd /d "%~dp0"

set "PY=%~dp0python\python.exe"
set "PYW=%~dp0python\pythonw.exe"
if not exist "%PY%" set "PY=python"
if not exist "%PYW%" set "PYW=pythonw"

"%PY%" -c "import sys, tkinter, PIL; raise SystemExit(0 if sys.version_info >= (3, 10) else 1)" 2>nul
if errorlevel 1 goto oldpython

start "" "%PYW%" "launcher\uncharted_launcher.pyw"
exit /b 0

:oldpython
echo This port needs Python 3.10 or newer, with Tkinter and Pillow.
echo.
echo The package's own Python is missing and "python" on PATH is older than that, or lacks
echo Tkinter or Pillow. Install Python 3.12, or start the packaged "Uncharted Launcher.exe".
pause
exit /b 1
