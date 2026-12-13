# GTA 6 NVIDIA Reflex 2 (`Reflex2.asi`)

Mod `.asi` em C++17 para **GTA VI (Vodka / ViceHook)** inspirado em [chasmlol/reflex2-framewarp-reshade](https://github.com/chasmlol/reflex2-framewarp-reshade), combinando **NVIDIA Reflex Low Latency (NVAPI)** e **Reflex 2 Frame Warp em D3D12** para reduzir a latência de entrada sem incluir nenhuma DLL proprietária da NVIDIA no repositório.

## Como funciona

1. **NVIDIA Reflex Low Latency (`nvapi64.dll`)**:
   - Carrega dinamicamente as interfaces oficiais do driver NVIDIA (`NvAPI_D3D_SetSleepMode`, `NvAPI_D3D_Sleep`, `NvAPI_D3D_SetLatencyMarker` e `NvAPI_D3D_GetLatency`) usando os layouts `NV_SET_SLEEP_MODE_PARAMS_V1` / `NV_LATENCY_RESULT_PARAMS_V1`.
   - Ativa **Low Latency + Boost** (`Reflex Mode: LIGADO + BOOST`), sincroniza a fila CPU-GPU e mede a **Latência PC (ms)** e tempo de GPU em tempo real.
2. **Reflex 2 Frame Warp em D3D12 (`LatewarpEngine`)**:
   - Intercepta a fila Direct3D 12 (`ExecuteCommandLists`, `Present`, `ResizeBuffers` e `Present1`).
   - Logo antes do `Present`, reamostra o backbuffer via Compute Shader D3D12 (`FrameWarpCS`) usando a matriz de homografia de rotação de câmera (`M = inv(VP_target) * VP_rendered`), alimentada por **Raw Input do mouse** (`RIDEV_INPUTSINK`) e analógico direito XInput com **Draw Ahead** configurável (padrão `0.70`, inspirado diretamente no slider do `chasmlol/reflex2-framewarp-reshade`).
   - Detecta automaticamente `nvngx_latewarp.dll` caso você coloque sua própria cópia na pasta `mods` ou `mods\reflex2\`.

## Instalação (Vodka / ViceHook)

1. Certifique-se de que `ViceHook.dll` esteja na pasta `mods` do Vodka (`%LOCALAPPDATA%\larp\mods`).
2. Copie [`dist/Reflex2.asi`](dist/Reflex2.asi) para `%LOCALAPPDATA%\larp\mods\Reflex2.asi` (o [`build.bat`](build.bat) já copia automaticamente).
3. Inicie o GTA VI pelo Vodka e entre no jogo.

## Controles e Menu (`F9`)

- **`F9`**: Abre/fecha o menu de configuração in-game do **NVIDIA Reflex 2**.
- **`Page Up` / `Page Down`**: Aumenta ou diminui o **Draw Ahead** (`±0.10`, padrão `0.70`, `0.00` desliga a predição).
- **Opções salvas em `Reflex2.ini`**:
  - `reflex_mode` (`0` Desligado, `1` Ligado, `2` Ligado + Boost)
  - `frame_warp` (`1` / `0`)
  - `draw_ahead` (`0.70` padrão, faixa `0.00`–`2.00`)
  - `mouse_sens` (`0.35`)
  - `input_delay_ms` (`0`–`30 ms`)
  - `edge_blur` (`0.25`, faixa `0.00`–`3.00`)
  - `use_controller` (`1` / `0`)
  - `fps_cap` (`0` ilimitado ou limite em FPS via Reflex Sleep)
  - `show_hud` (`1` / `0`, exibe FPS, Latência PC, GPU e ângulo do warp no canto superior direito)

Logs detalhados de sessão são gravados em `Reflex2.log` na mesma pasta `mods`.

## Compilação e Teste em Hardware (GPU NVIDIA D3D12 + NVAPI)

Requer **Zig C++** configurado em [`build.bat`](build.bat):

```bat
build.bat
build\test_reflex2.exe
```

O executável [`tests/test_reflex2.cpp`](tests/test_reflex2.cpp) valida na GPU real a inversão de matriz do Frame Warp, os calls reais da `nvapi64.dll` (`SetSleepMode`, `SetLatencyMarker`, `Sleep`, `GetLatency`) e o deslocamento de pixels pelo Compute Shader em D3D12.
