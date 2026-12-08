@echo off
rem OlympusPort: from your PS4 dump to the Switch package (gerar.py does it all; this only starts it).
rem   gerar.bat                    the window (a double click does the same)
rem   gerar.bat <dump> [options]   the command line (gerar.bat --help)
where py >nul 2>nul
if %errorlevel%==0 (
    if "%~1"=="" (start "" pyw -3 "%~dp0gerar.py") else (py -3 "%~dp0gerar.py" %*)
    exit /b
)
echo Precisa do Python 3 / Python 3 is needed / Se necesita Python 3: https://www.python.org/downloads/
echo (marque / check / marca "Add python.exe to PATH")
pause
