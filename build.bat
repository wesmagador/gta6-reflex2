@echo off
setlocal
cd /d "%~dp0"

set "ZIG=D:\Programas\Zip\zig.exe"
set "ZIG_GLOBAL_CACHE_DIR=%~dp0build\zig-global"
set "ZIG_LOCAL_CACHE_DIR=%~dp0build\zig-local"

if not exist build mkdir build
if not exist dist mkdir dist

set "BUILD_WARN=0"

echo [1/3] Gerando sdk\libViceHook.a...
"%ZIG%" dlltool -m i386:x86-64 -d sdk\ViceHook.def -l sdk\libViceHook.a -D ViceHook.dll
if errorlevel 1 exit /b 1

echo [2/3] Compilando dist\Reflex2.asi...
"%ZIG%" c++ -target x86_64-windows-gnu -std=c++17 -O2 -shared -DWIN32_LEAN_AND_MEAN -DNOMINMAX -Wall -Wextra -Wno-unknown-pragmas src\reflex2.cpp src\latewarp_engine.cpp sdk\libViceHook.a -o build\Reflex2.asi -ld3d12 -ldxgi -luser32
if errorlevel 1 exit /b 1
copy /Y "build\Reflex2.asi" "dist\Reflex2.asi" >nul
if errorlevel 1 (
    echo [AVISO] Nao foi possivel sobrescrever dist\Reflex2.asi ^(feche o GTA 6 se quiser atualizar^).
    set "BUILD_WARN=1"
)
if exist "%LOCALAPPDATA%\larp\mods" (
    copy /Y "build\Reflex2.asi" "%LOCALAPPDATA%\larp\mods\Reflex2.asi" >nul
    if errorlevel 1 (
        echo [AVISO] Nao foi possivel copiar para %LOCALAPPDATA%\larp\mods\Reflex2.asi ^(feche o GTA 6 se estiver aberto^).
        set "BUILD_WARN=1"
    ) else (
        echo [OK] Copiado para %LOCALAPPDATA%\larp\mods\Reflex2.asi
    )
)

echo [3/3] Compilando build\test_reflex2.exe...
"%ZIG%" c++ -target x86_64-windows-gnu -std=c++17 -O2 -DWIN32_LEAN_AND_MEAN -DNOMINMAX -Wall -Wextra -Wno-unknown-pragmas tests\test_reflex2.cpp src\latewarp_engine.cpp -o build\test_reflex2.exe -ld3d12 -ldxgi
if errorlevel 1 exit /b 1

if "%BUILD_WARN%"=="1" (
    echo Build concluido com avisos ^(algum arquivo em uso foi ignorado^).
) else (
    echo Build concluido com sucesso!
)
exit /b 0
