@echo off
echo === Compilando RPi C11 Hi-Fi Audio Sender para Windows ===

where x86_64-w64-mingw32-gcc >nul 2>&1
if %ERRORLEVEL% EQU 0 (
    x86_64-w64-mingw32-gcc -O3 -Wall -Wextra -std=c11 -static -s -I. pc_sender_windows.c -o rpi_streamer_windows.exe -lws2_32 -lole32 -lwinmm -luuid -ladvapi32 -lm
    if %ERRORLEVEL% EQU 0 (
        echo [OK] Ejecutable generado: rpi_streamer_windows.exe
        goto :done
    )
)

where gcc >nul 2>&1
if %ERRORLEVEL% EQU 0 (
    gcc -O3 -Wall -Wextra -std=c11 -static -s -I. pc_sender_windows.c -o rpi_streamer_windows.exe -lws2_32 -lole32 -lwinmm -luuid -ladvapi32 -lm
    if %ERRORLEVEL% EQU 0 (
        echo [OK] Ejecutable generado: rpi_streamer_windows.exe
        goto :done
    )
)

where cl >nul 2>&1
if %ERRORLEVEL% EQU 0 (
    cl /O2 /std:c11 /I. pc_sender_windows.c /Fe:rpi_streamer_windows.exe ws2_32.lib ole32.lib winmm.lib uuid.lib advapi32.lib
    if %ERRORLEVEL% EQU 0 (
        echo [OK] Ejecutable generado: rpi_streamer_windows.exe
        goto :done
    )
)

echo [!] Instala MinGW-w64 o Visual Studio C++.
:done
pause
