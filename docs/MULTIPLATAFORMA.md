# Multiplataforma (GAPS #8)

> **English summary.** kestrel64 builds and runs on Windows and Linux x86-64: SoftRDP, GPU-RDP
> (Vulkan), both dynarecs, threaded RCP, window, in-emulator menu, ROM library and audio.
> n64-systemtest and the reference frame hash match Windows. macOS x86-64 (Rosetta 2 on Apple
> Silicon) has a CI job and packaging script but has **not been run on a Mac yet**. Open: aarch64
> (interpreter + NEON first, then an ARM JIT) and a libretro core.

Fecha de este estado: 2026-12-25.

## Estado

| | Windows | Linux x86-64 | macOS x86-64 |
|---|---|---|---|
| Compilar, pruebas unitarias | si | si | trabajo de CI escrito, sin ejecutar |
| Dynarec CPU/RSP, hilos | si | si | mismo codigo, sin probar |
| GPU-RDP | si | si (probado con lavapipe) | por MoltenVK, sin probar |
| Presentacion | Vulkan; respaldo GDI | Vulkan; respaldo OpenGL | igual que Linux, sin probar |
| Menu y biblioteca | Win32 | ImGui dentro de la ventana | ImGui, sin probar |
| Audio | `waveOut` | miniaudio (PulseAudio, ALSA, JACK) | miniaudio (CoreAudio), sin probar |
| Descarga de la base de trucos | si | no | no |
| Ventana del depurador (D3D11) | si | no; queda el servidor MCP | no; queda el servidor MCP |

## Como se compila y empaqueta

Linux (Ubuntu 24.04: `clang-18 lld-18 llvm-18 libc++-18-dev libc++abi-18-dev ninja-build cmake
glslang-tools libglfw3-dev`) y macOS (`brew install ninja glslang glfw`; para GPU-RDP, ademas
`vulkan-loader molten-vk`):

```sh
cmake -B build-gpu -G Ninja -DCMAKE_BUILD_TYPE=Release -DKESTREL_GPU=ON -DKESTREL_BUILD_LOCAL=OFF \
      -DCMAKE_C_COMPILER=clang-18 -DCMAKE_CXX_COMPILER=clang++-18 \
      -DCMAKE_CXX_FLAGS=-stdlib=libc++ -DCMAKE_EXE_LINKER_FLAGS=-fuse-ld=lld   # estas 4, solo Linux
cmake --build build-gpu
sh scripts/dist_unix.sh build-gpu      # kestrel64-<version>-{linux,macos}-x86_64.tar.gz
```

Los mismos pasos estan en el trabajo `unix` de `.github/workflows/build.yml`.

## Reglas al tocar codigo comun

- **ABI de los JIT**: los emisores generan codigo Win64 (argumentos en rcx/rdx/r8/r9,
  rsi/rdi/xmm6-15 conservados). Toda funcion C++ llamada desde codigo emitido, y todo tipo de
  puntero a ella, lleva `KJIT_ABI` (`src/core/types.hpp`); en Windows la macro esta vacia. Si
  falta, Windows sigue bien y Linux muere con SIGSEGV. Paso con `lwc2Thunk`/`swc2Thunk`/`cop2Thunk`
  de `src/rsp/rsp.cpp`: era el "cuelgue de threaded-jit" en "Running RSP SSV".
- **Sockets**: `close` no despierta a un hilo bloqueado en `accept`/`recv`; hace falta `shutdown`
  antes (`src/net/tcp.cpp`). Sin el, el proceso no terminaba al cerrar. `SIGPIPE` se ignora en `main`.
- **Menu**: `*_win32.cpp` es la UI de Windows y `menu_imgui.cpp` la del resto, con las mismas
  acciones (`src/ui/overlay.hpp`). Una opcion nueva hay que ponerla en las dos.
- **GPU**: si el unico Vulkan es por CPU (lavapipe) se usa SoftRDP, que es mas rapido;
  `KESTREL_GPURDP=1` fuerza GPU-RDP.
- **Audio**: miniaudio carga las bibliotecas de sonido con `dlopen`. Si no hay ninguna, sale
  `[audio] sin dispositivo de salida` y el emulador sigue mudo.

## Entorno de pruebas (WSL)

- Arbol de compilacion y copia de las fuentes en el disco de WSL (por `/mnt/<unidad>` es lento).
- `KESTREL_EXE=<exe linux> KESTREL_TESTROMS=<carpeta> python3 scripts/validate.py systemtest --mode interp`.
- Desde Git Bash, `MSYS_NO_PATHCONV=1 wsl ... bash <script>`: sin la variable destroza las rutas.
- Ventana por WSLg (`DISPLAY=:0`). Sonido: `PULSE_SERVER=unix:/mnt/wslg/PulseServer` y `libpulse0`.
  WSLg para la salida de sonido unos 10 s cada vez que se abre una ventana, sea cual sea el
  programa que suena: medir el audio pasado ese rato.

## Pendiente (orden)

0. **Probar en un Mac de verdad** y ejecutar los trabajos `unix` de CI.
1. **aarch64 (macOS Apple Silicon, Android)**:
   - Fase A: el JIT x86 no existe en ARM -> solo interprete (CPU y RSP) con
     `#if defined(__x86_64__)` alrededor de los emisores. La VU usa SSE4.1: traducir a NEON
     (o escalar como respaldo) con compilacion condicional. Validar con compilacion cruzada
     `--target=aarch64-linux-gnu` y `qemu-aarch64` en WSL (systemtest interp).
   - Fase B: JIT aarch64 propio (emisor nuevo). **Despues de la refactorizacion del JIT**
     (PLAN-CALIDAD): separar frontend/IR de emisor abarata mucho un segundo backend.
   - macOS: hoy va por Rosetta 2 con el binario x86-64. Falta `.app`, firma y notarizado.
   - Android: NDK, ventana/entrada nativas (sin GLFW), Vulkan nativo, audio AAudio/Oboe.
     Probablemente via el core libretro (punto 2) antes que una app propia.
2. **Core libretro (RetroArch)**: viable. Cabecera libretro MIT; `retro_run` por cuadro,
   video por `video_refresh` o render HW Vulkan (negociar contexto para GPU-RDP), audio por
   lotes, entrada por sondeo. Requiere aislar `present.cpp`/GLFW/UI Win32 detras de una
   interfaz de frontend. Da Android, consolas y Linux/macOS de golpe.
