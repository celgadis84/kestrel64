# kestrel64 — Estado actual

Estado a 2026-10-30. Este fichero es la referencia corta del estado del emulador: qué
funciona hoy en cada subsistema, las cifras vigentes, dónde está la documentación de
profundidad y cuál es la limitación principal de cada parte. No es un diario: el registro
cronológico de lo hecho hasta ahora está en `docs/history/STATUS-2026.md`, y la lista de
huecos abiertos, con su número, en `docs/GAPS.md`. Cuando un subsistema cambie, se actualiza
su sección aquí y el detalle va al documento de profundidad correspondiente.

## Resumen

- Emulador N64 LLE en C++20 (clang, MSYS2 CLANG64), con hilos reales para CPU, RSP, RDP y
  audio, dynarec de CPU y de RSP activos de fábrica, y dos rasterizadores propios: SoftRDP
  (oráculo bit a bit) y GPU-RDP (Vulkan compute, el de fábrica).
- Fidelidad: n64-systemtest sin fallos (0/3721, Timing 0/2, Cycle 0/6); Super Mario 64 en
  SoftRDP idéntico bit a bit a GPU-RDP; batería krom de 371 ROMs con media exacta ~89.
- Se distribuye como un único `kestrel64.exe` enlazado estático, con menú propio, biblioteca
  de juegos, servidor MCP para telemetría y depuración, y juego en red.

## CPU (VR4300)

- **Intérprete** (`src/cpu/cpu*.cpp`): MIPS III de 64 bits con delay slots, COP0 completo,
  FPU con redondeo y banderas, TLB de 32 entradas con sus excepciones, cachés I y D modeladas
  con tags, y excepción Watch. Es el oráculo: el dynarec llama a sus helpers en lo difícil.
- **Dynarec x86-64** (`src/cpu/jit*.cpp`), activo de fábrica (`KESTREL_JIT=0` lo apaga):
  residencia de registros, memoria rápida con guardas, enlace de bloques, caché de destinos
  indirectos, bloques que cruzan página, COP0 en bloque y control de código automodificable
  por línea de I-caché. El nivel 2 del plan se cerró el 2026-10-01.
- **Modelo de ciclos**: de fábrica, CPI plano de 1,4 (`KESTREL_CPI=2` es el valor histórico).
  Existe un modelo físico opcional (modo `phys`: CPI 1,0 más coste de fallo de I-caché,
  D-caché y acceso sin caché, latencias de MULT/DIV y FPU por tabla, y enclavamientos), con
  sus perillas `KESTREL_ICACHECOST`, `DCACHECOST`, `UNCACHEDCOST`, `FPUCOST`, `MULDIVCOST` e
  `INTERLOCK`. Está apagado de fábrica y cubierto por los modos `phys` de `gate_all.sh`.
  **Costes de caché calibrados en consola (2026-12-10, `97_cachebench`, ciclos de CPU):** fallo de
  I$ 43,67; fallo de D$ 34,51 y +32 si la víctima está sucia (66,5; también al escribir una
  línea sucia con `CACHE` writeback / writeback-invalidate); lectura sin caché 32,50; ALU 1,04
  (sale solo con CPI 1,0). `phys` usa estos valores y es el ÚNICO modelo de coste de caché:
  `KESTREL_CACHECOST=1` es un alias que activa los mismos (el plano de 60 ciclos ya no existe) y
  las perillas `ICACHECOST`/`DCACHECOST`/`UNCACHEDCOST`/`DCWBCOST` solo sobrescriben a mano.
  Cuándo usar cada cosa: de fábrica (sin coste, CPI 1,4) para velocidad y jugar; `phys` o
  `CACHECOST=1` para medir tiempo de consola. Los costes llevan decimales (1/16 de ciclo, resto
  en `stallFrac`, savestate v24).
- **Hueco de fidelidad de velocidad (2026-12-03)**: el modelo de fábrica (fallos de caché
  gratis) sobrestima ~3x un programa de código/datos grandes. Port de un motor de PC grande (r8,
  desde savestate, en partida): 17,4 fps de fábrica, 5,2 con `KESTREL_CACHECOST=1`, 6,5 con `phys`
  completo; en consola real el usuario ve 1-2 fps. Queda un resto de ~3x sin explicar entre
  `phys` y la consola (candidatos: contención de RDRAM con RSP/RDP en los fallos, coste de
  escritura de líneas sucias, latencia real del relleno de línea). Sin corregir aún: medir
  ports grandes con `phys` y calibrar contra hardware cuando haya una medida de consola.
  Medida de consola (2026-12-04, mismo port y ROM, linea de perf en pantalla, ms por cuadro):
  consola 15,0 fps / 66,6 ms con CPU 64, RSP 31, RDP 52; kestrel64 de fabrica 18 / 12 / 24.
  CPU 3,5x (fallos de cache, ya conocido), pero tambien RSP 2,6x y RDP 2,2x: el emulador
  subestima el tiempo de RSP y RDP, y eso no se explica por la cache de la CPU (candidatos:
  contencion de RDRAM entre CPU/RSP/RDP, coste de DMA de la RSP, coste por pixel/carga de
  textura del RDP). Anotado, sin corregir.
- **Reloj de invitado del RSP (2026-12-05, hueco PARCIAL, sin cerrar)**: el RSP avanza su reloj una
  instruccion = un ciclo (`Rsp::step`); el modelo de ciclos (`KESTREL_RSP_TIMING=1`: pares SU/VU, esperas,
  burbujas, DMA) solo alimentaba el perfil. Nuevo `KESTREL_RSPCLOCK=model` (con `KESTREL_RSP_TIMING=1`): el
  reloj de invitado sigue al modelo (`publishModel`, `exactCycles`; idle-skip ya va apagado con el modelo).
  Medido en un port grande (Vortex2, fase fisica, mismo estado): el modelo da 0,84-0,87 del tiempo de
  instrucciones (28,7 ms frente a 33,6 por cuadro); la tarea grafica acaba 33,6-34,5 ms tras el lanzamiento
  en vez de 40-41, pero campos/tick no cambia (2,72 con modelo, 2,70 sin el: sigue por encima de 2 campos).
  Validacion contra consola: el perfhud de consola da RSP 31-33 ms por cuadro (DmDeck16, 2 bots) donde el
  modo fisico con un reloj de instrucciones ya daba ~25: el chip va MAS LENTO que una instruccion por ciclo,
  y el modelo (mas rapido) aleja el emulador de la consola. Por eso queda opt-in y el modo por defecto y el
  fisico no cambian (statehash igual). Falta en el modelo lo que hace al chip mas lento: latencia y
  contencion de RDRAM de las DMA del RSP (y de las del RDP / CPU a la vez), coste real de `mfc0` de estado.
- **Memoria de 4 MB** seleccionable con `KESTREL_RDRAM=4|8`.
- **PGO de fábrica**: perfil `pgo/kestrel.profdata` commiteado. Medido el 2026-09-24 en un
  i7-870: Perfect Dark -7,1 %, Super Mario 64 -8,6 %, DK64 -4,2 %, con statehash idéntico.
  Se regenera con `sh scripts/pgo.sh`; es solo de desarrollo (no está en la interfaz).
- **Velocidad** (2026-09-24, i7-870, antes del PGO): Perfect Dark PAL en juego 1,13x tiempo
  real, Super Mario 64 2,24x, DK64 2,70x. La velocidad se mide con `bench`, nunca con Mips.
- Profundidad: `docs/CORES-CPU-RSP.md` (§2-3), `docs/PERF-CPU.md`, `docs/JIT-PLAN.md`
  (plan original, histórico).
- Sin comparativa de velocidad contra ares: descartada el 2026-11-03 (GAPS, Rendimiento);
  el README no da cifras de ares. Pendiente de baja prioridad: enlace y EPC con direcciones
  virtuales de 64 bits (GAPS, Fidelidad).

### Brecha emu/HW abierta: TK3 port PSX (2026-11-22, sin resolver)

- En HW: bis16/fixA/HEAD se cuelgan al empezar la pelea (bis15/fixB no), texturas corruptas
  (fondo de menú, suelo) y parpadeo con VI scan stride 1024. kestrel64 no reproduce nada.
- Revisado: la hipótesis "cachés coherentes" NO vale. Ya hay D$ 8 KB write-back e I$ 16 KB
  funcionales siempre activos (`dcache[512]`/`icache[512]`, instrucción CACHE, el JIT valida
  cada bloque contra la línea de I$, no contra RDRAM; DMA/RDP/VI leen solo RDRAM).
  `KESTREL_WRTAG=1` ya avisa de SP-DMA sobre línea sucia: bis16 100 s (1696 campos PSX, aún
  en menú/attract) sin avisos.
- Pendiente (siguientes pistas, por orden): (1) detector de fetch de I$ sobre línea SUCIA en
  D$ (código nx no volcado) y de lecturas RSP-DMA/RDP/VI sobre líneas sucias, ampliando
  `wrtag::dirtyProbe` a todos los lectores; (2) interrupciones a mitad de bloque JIT (en HW
  caen en cualquier instrucción; si el JIT solo las entrega en bordes, una ventana del stub nx
  con registros "muertos" por la liveness de aae738c4 no se ve aquí); (3) hazard MFHI/MFLO→
  MULT/DIV y MULT con operandos no extendidos en signo; (4) VI_CTRL/serrate/Y-scale con stride
  1024 para el parpadeo. Llegar a la pelea desde arranque necesita pad (patrón
  `tk_run.py`, ~7 min): falta savestate en pelea de las ROM HW para cumplir ≤2 min.

## RSP

- **LLE puro**: intérprete con unidad vectorial en SSE4.1 (`src/rsp/rsp.cpp`) y **RSP JIT**
  activo de fábrica (`KESTREL_RSPJIT=0` lo apaga), con las etapas 1, 2, 2b y 3 hechas:
  línea recta, saltos absorbidos, COP0 en bloque y enlace por tabla directa de 1024 ranuras.
  Partes de COP2 se emiten en línea. Mismo md5 de framebuffer con el JIT encendido y apagado
  en todos los modos de `gate_all.sh`.
- **Modelo de tiempos del pipeline** opcional (`KESTREL_RSP_TIMING=1`, desde 2026-10-01):
  solo contabiliza ciclos, fuerza el intérprete y no mueve el reloj global.
- Puntos de ruptura y desensamblado del RSP disponibles en el depurador (2026-10-23).
- Profundidad: `docs/RSP-JIT.md`, `docs/CORES-CPU-RSP.md` (§4-5).
- Limitación: no hay HLE de microcódigo gráfico, por decisión consciente (GAPS #7).

## RDP

- **SoftRDP** es el oráculo bit a bit: LOD y mipmaps, corrección de perspectiva,
  interpolación entera, delta-z, intercambio de filas impares en TMEM y antialiasing por
  cobertura. Super Mario 64 es idéntico a la referencia (md5 en
  `docs/baselines/sm64.txt`). En la batería krom (371 ROMs) la media exacta ronda 89.
- **GPU-RDP** propio (Vulkan compute, `src/gpurdp/`), rasterizador de fábrica desde
  2026-10-06. Escalado interno x2, x4 y x8 (x8 desde 2026-10-30), cambiable en caliente, y 4x
  automático al partir pantalla.
- **Modo sombra** (2026-10-30): la CPU pinta a 1x y la GPU produce la copia de alta
  resolución de forma asíncrona. Super Mario 64, 100 intercambios: x2 5,9 s, x4 5,9-6,0 s,
  x8 7,2 s. `KESTREL_GPURDP_HISYNC=1` vuelve al camino anterior.
- **Texturas HD** en formato Rice/GLideN64 (`KESTREL_TEXPACK`, `TEXDUMP`, `TEXFX`), en
  SoftRDP y GPU-RDP, activables en caliente desde 2026-10-30.
- **parallel-RDP retirado (2026-11-02)**: el código se borró del árbol (historia en git,
  commits anteriores a esa fecha). Quedan `third_party/volk`, `vulkan-headers` y
  `rdp-luts/luts.hpp` (tabla del divisor del blender, MIT). Opción cmake
  `-DKESTREL_GPU=ON|OFF`; `KESTREL_GPURDP=0` elige SoftRDP. Contexto Vulkan compartido:
  `gpurdp::sharedVk()` + `gpurdp::queueLock`. GAPS #15 cerrado; ver `docs/GPU-RDP.md`, Fase 7.
- **Coste del RDP en tiempo de invitado**: modelo actual con rmse 0,1332 contra las medidas
  de Thar0; falta el coste de setup por primitiva y por span. Hay datos de consola
  (2026-10-24) pero no se calibra todavía. Escribir DPC_START/END durante un SYNC_FULL avisa
  siempre (`[rdp] HW hazard`); `KESTREL_RDP_STRICT=1` además congela el RDP como la consola.
  `KESTREL_RDPVALID` comprueba los SYNC con las reglas del validador de libdragon (tile y
  palabras de TMEM ocupadas por primitivas texturizadas; FILL_RECT o triángulo sin textura
  no ocupan nada). Desde 2026-11-02 el paseo de coste lleva sombra de z
  (píxeles muertos por el test de z ya no se cobran como escritos; `KESTREL_RDPCOST_Z=0`) y
  `rdp.stats` da `pixelDetail` (px por chunk/línea, gclk/px, parte de z, IM_RD, primitivas
  por tamaño).
- Profundidad: `docs/GPU-RDP.md`, `docs/FIDELITY.md`, `docs/RDP-COVERAGE-AA.md`,
  `docs/RDP-TIMING.md`, `docs/TEXTURAS-HD.md`, `docs/TEXTURE-FORMATS.md`.
- Limitaciones: falta el contorno cel por profundidad en texturas HD (GAPS #6); casos
  abiertos de snapper64; calibración del coste del RDP (GAPS, «Coste del RDP»).

## VI, vídeo y presentación

- Presentador GLFW/Vulkan; sin Vulkan, presentación GDI (`KESTREL_FORCEGDI=1` la fuerza).
- El filtro del VI (antialiasing, dedither, divot) se aplica en el presentador.
- Filtros de imagen en caliente con `KESTREL_FILTER`: FSR 1.0, Anime4K, nitidez, CRT, cel y
  óleo (`docs/FILTROS-IMAGEN.md`). Aspecto 4:3, 16:9 o estirado, y SSAA
  (`docs/ESCALADO-Y-ASPECTO.md`). Reloj del VI: `docs/VI-CLOCK.md`.
- **Captura** (2026-10-30): PNG con F9; vídeo con F8, en MP4 H.264 + AAC por Media
  Foundation o AVI MJPEG + PCM, a tiempo de invitado. También por MCP (`screenshot`,
  `video_*`) y con `KESTREL_RECORD` (`src/video/capture.hpp`).
- **Brecha emu/HW abierta: VI con stride 1024** (anotado 2026-12-09, sin resolver). El port
  PSX del SDK con el VI leyendo directo de su VRAM (imagen 1024x512 RGBA5551, `VI_WIDTH`
  1024, origen = área visible, 320x240 escalado) muestra en N64 real rayas verticales de
  color desde la intro (2026-11-05); kestrel64 lo pinta bien. Hipótesis, por orden: (1)
  fetch del VI: con stride 1024 cada línea cae en otra página/banco de RDRAM y el VI no
  llega a tiempo (o recoge mal el burst) mientras el RDP escribe en el mismo banco, y aquí
  el VI lee RDRAM gratis; (2) restricción de `VI_WIDTH` > 640 con `X_SCALE`/AA (el filtro
  lee la línea anterior a 2 KB de distancia); (3) escrituras del RDP concurrentes sobre la
  línea que el VI está leyendo. ROM mínima para la consola: demo `98_viwide` del SDK
  (cuatro modos: stride 320/1024, con o sin el RDP rellenando otra zona del mismo búfer
  cada cuadro; A/B cambia de modo). Pendiente de que el usuario la corra en HW.

## Audio

- Salida waveOut desacoplada del núcleo; AI_LEN y AI_STATUS se mantienen al día
  (2026-10-23). Con el CPI de fábrica de 1,4 el silencio medido es 0 %.
- Bug de HW del DMA del AI modelado (2026-12-09): si un búfer acaba justo en frontera de
  8 KB, el siguiente empieza 0x2000 más allá de AI_DRAM_ADDR (acarreo del contador; fuentes:
  libultra `osAiSetNextBuffer`, ares `dmaAddressCarry`). Aviso `[ai] HW:` las 4 primeras veces.
  Estado guardado v23 (`ai_carry`; se aceptan v14..v22).
- Diagnóstico: `KESTREL_AUDIOSTAT` y volcado a WAV con `KESTREL_WAVDUMP`.
- Salida: `waveOut` en Windows, miniaudio (PulseAudio/ALSA/JACK/CoreAudio) en el resto
  (`docs/MULTIPLATAFORMA.md`).

## Hilos y modelo de tiempo

- Hilos reales para CPU, RSP, RDP y audio, activos de fábrica (`KESTREL_THREADS`). El modo
  lockstep es el oráculo determinista.
- Agenda de eventos por instante (VI, AI, SI y plazos de PI, desde 2026-09-18); los DMA de SI
  y PI tienen duración, y el RDP cuesta tiempo de invitado (`rdpPace`).
- **Adelantos**: `KESTREL_SPLEAD` (auto = 512) y `KESTREL_DPLOGLEAD` se usan en velocidad
  libre y valen 0 con `KESTREL_SPEEDMODE=hw` («fiel a consola») y en las puertas. Con ambos a
  0, threaded da el mismo statehash que lockstep. SPLEAD acelera Perfect Dark un 25 %, DK64 un
  15 % y Super Mario 64 un 8 %, pero no es fiel ni reproducible.
- Profundidad: `docs/ARCH-THREADING.md`, `docs/ARCH-SYNC.md`, `docs/PERF-RCP-SYNC.md`,
  `docs/HW-RCP-COMM.md`.
- Limitación: el reparto diario y la cita del DMA del SP aún dependen del anfitrión (GAPS,
  sección 2026-09-24).

## Memoria, bus, DMA, PIF, partidas y SummerCart64

- Cuatro mandos con Rumble Pak, Controller Pak y Transfer Pak (MBC1/2/3 con RTC y MBC5).
  Regiones PAL, NTSC y MPAL.
- Partidas: EEPROM, SRAM (incluida la de 768K en bancos de 256 KiB), FlashRAM con el
  protocolo de libultra, y sram1m. Cabecera ED de homebrew y metadatos de n64brew
  (2026-10-30). ROMs sueltas o dentro de zip/gzip (`docs/ROMS-COMPRIMIDAS.md`).
- PIF con modo de arranque, suma IPL2 real y CIC detectado por firma (GAPS #14 cerrado:
  `pif_test` 23/23 y 59/59 ROMs locales). Botón de reset.
- **SummerCart64 v2** con tarjeta SD: la carpeta de la ROM se presenta como FAT32 virtual
  (`KESTREL_SD`, `docs/FLASHCART-SD.md`). El estado del SC64 no viaja en los savestates.
- Trucos GameShark (`docs/CHEATS.md`).
- Limitación: falta el 64DD (GAPS #9).

## Savestates, rebobinado y TAS

- Savestates en versión 22 (carga v14 a v21), ranuras 0-9, atajos F5, F6 y F7. Solo se toman
  en un reposo natural del RCP (`docs/SAVESTATES.md`).
- Rebobinado apagado de fábrica; con foto cada 2 campos cuesta un +28 % (`docs/REWIND.md`).
- Grabación y reproducción TAS en formato `.k64m` (`docs/TAS.md`).
- Limitaciones: falta un mapa de páginas sucias para abaratar el rebobinado (GAPS,
  Rendimiento); un estado guardado antiguo de Perfect Dark en juego ya no carga (GAPS,
  2026-09-24).

## Telemetría, MCP y depurador

- Servidor MCP propio en el puerto 9128 con puente `tools/mcp/kestrel_mcp.py`
  (`docs/MCP-GUIA.md`). Símbolos con `--symbols`, estadísticas `rdp.stats` y profilers
  (`profile_cpu` con métricas de fallos de caché, solo con `KESTREL_JIT=0`).
- **Depurador** (2026-10-23): grabadora de RDP y RSP, línea de tiempo, visor de TMEM y TLB,
  `ev.log`, `mem.watch`, `usb.log` del SC64, carga en caliente (`code`/`rsp`/`rom.load`) y
  ventana ImGui con `--debugger` (`docs/DEBUGGER.md`).

## Interfaz

- Menú Win32 en el propio exe, biblioteca con carátulas y ficha de juego (información,
  manual, trucos, partidas y pestaña Homebrew). Biblioteca de trucos (libretro-database,
  CC BY-SA) y de manuales; las descargas en línea están apagadas de fábrica.
- Opciones en caliente (trucos, rebobinado, texturas HD) por `options_live`.
- La carpeta de ROMs se explora de forma recursiva (hasta 8 niveles).
- Lanzador web Python congelado, `kestrel64-gui.exe` (`docs/LAUNCHER.md`).
- Limitación: queda retirar el lanzador y llevar todo al exe (GAPS, anotado 2026-10-24).

## Juego en red

- Lockstep de entradas con retardo `KESTREL_NETPLAY_DELAY` (2 de fábrica), anfitrión más
  hasta 3 invitados, estado común al empezar y hash cada 60 campos con resincronización.
- Pantalla partida (F4) a elección del anfitrión. Relé con código de sala
  (`kestrel64 --relay`, puerto 6465) y UPnP. GAPS #10 cerrado el 2026-10-30.
- Limitaciones: sin rollback ni NAT sin relé; el mapeo UPnP real está sin probar en una red
  con UPnP.

## Build y distribución

- clang de MSYS2 CLANG64, todo estático desde 2026-09-30: solo se importa `vulkan-1.dll` del
  sistema, y `cmake/check_static.cmake` rompe el build si aparece libc++, libunwind, glfw3 o
  libwinpthread.
- `sh scripts/release.sh` regenera los cuatro árboles (build, build-gpu, build-static,
  build-gpu-static), el lanzador congelado, el zip y el instalador Inno Setup, y deja
  `dist/VERSION.txt`. Opciones: `--gates` (gate_all + gate_gpurdp), `--quick`, `NOISS=1`.
- El paquete trae un solo exe desde 2026-10-05; GPU-RDP y SoftRDP se eligen en
  Video > Rasterizador, y sin Vulkan cae a SoftRDP con presentación GDI. Doble clic arranca
  jugando (`--play`); desde la consola arranca en pausa para el MCP.
- Para cerrar procesos propios, `scripts/killown.sh` (nunca por nombre de imagen).
- Profundidad: `docs/distribucion.md`.

## Verificación

- `scripts/validate.py`: systemtest, Super Mario 64, krom y bench. Fija los adelantos a 0.
- `scripts/gate_all.sh`: oráculo SoftRDP en los modos interp, jit, jit-nolink, threaded y
  threaded-jit, más rspinterp, rspnolink, rewind-rtt, phys y phys-threaded, krom y tests
  unitarios.
- `scripts/gate_gpurdp.sh`: puerta específica del GPU-RDP.
- `scripts/gate_quick.sh [krom] [lock] [phys] [thar0]`: puerta rápida, ~1,5 min.
- Política desde 2026-10-06: probar solo lo cambiado con una prueba dirigida; las baterías
  completas solo cuando se piden.
- Baselines en `docs/baselines/` (`sm64.txt`, `krom-interp.tsv`,
  `timings.md`, `pd-opt.md`). El invariante es la igualdad entre modos, no
  un hash literal: el statehash se compara con SPLEAD=0 y DPLOGLEAD=0, threaded contra
  lockstep.
