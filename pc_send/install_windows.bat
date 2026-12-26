@echo off
setlocal
set "SCRIPT_DIR=%~dp0"
set "EXE=%SCRIPT_DIR%rpi_streamer_windows.exe"

if not exist "%EXE%" (
    echo [ERROR] No se encontro "%EXE%". Descarga la ultima release o compila con build_windows.bat.
    pause
    exit /b 1
)

if /I "%~1"=="uninstall" (
    "%EXE%" --uninstall-startup
    taskkill /IM rpi_streamer_windows.exe /F >nul 2>&1
    echo Desinstalado.
    exit /b 0
)

echo Comprobando dispositivo virtual VB-Cable...
"%EXE%" --list-devices
echo.
echo Registrando auto-arranque en Windows y lanzando en segundo plano...
"%EXE%" --install-startup
start "" "%EXE%" --daemon
echo Listo. En Windows selecciona "CABLE Input (VB-Audio Virtual Cable)" como salida para las apps que quieras enviar al SMSL SU-1.
pause
