@echo off
rem Uncharted: The Nathan Drake Collection - opens the launcher, no console window.
rem Uses the package's own Python when there is one; otherwise the first pythonw on PATH, which must
rem be Python 3.10 or newer. A machine whose PATH starts with Python 2.7 opened nothing at all
rem before (24 Nov 2026): this checks the version and says what is wrong instead.
cd /d "%~dp0"

set "PYW=%~dp0python\pythonw.exe"
if not exist "%PYW%" set "PYW=pythonw"

"%PYW%" -c "import sys; raise SystemExit(0 if sys.version_info >= (3, 10) else 1)" 2>nul
if errorlevel 1 goto oldpython

start "" "%PYW%" "launcher\uncharted_launcher.pyw"
exit /b 0

:oldpython
echo This port needs Python 3.10 or newer, with Tkinter and Pillow.
echo.
echo The package's own Python is missing and "pythonw" on PATH is older than that or absent.
echo Install Python 3.12, or start the packaged "Uncharted Launcher.exe" instead.
pause
exit /b 1
