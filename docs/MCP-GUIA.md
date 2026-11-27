# Guia MCP de kestrel64 (para otra sesion que depura/optimiza un juego)

> **English summary.** Guide for a Claude session working on ANOTHER project (e.g. optimizing a game
> decomp) that uses kestrel64 as a test bench through its built-in telemetry server and MCP bridge.
> - Rules: only USE kestrel64, never edit it; the ares MCP is dead, use `mcp__kestrel64__*` only.
> - Executable: `build-gpu-static\kestrel64.exe` is the normal one; `build-static` uses SoftRDP.
> - Launch: telemetry on port 9128 (`--port N`). No flag = paused with a black window (use
>   `run_control('resume')`); `--play` = running with window; `--run` = running without window.
> - Always use `timeout` plus `KESTREL_MAXFLIPS` or `KESTREL_MAXINSN`; no VI field progress in ~5 s
>   means a hang.
> - Bridge: `tools/mcp/kestrel_mcp.py` (needs the Python `mcp` package; `--selftest` available).
> - Tool groups: status/control, savestates, memory (`coherent=True` for D-cache), CPU/RSP/RCP
>   registers, `rdp_stats`, breakpoints, controller, screenshots/video, netplay, profiling.
> - Useful env vars: `KESTREL_HEARTBEAT`, `KESTREL_GPCPROF`, `KESTREL_SPEEDMODE=hw`. Also a Perfect
>   Dark A/B workflow and a list of known pitfalls.
> The rest of this document is in Spanish.

Pensada para una sesion de Claude que trabaja en OTRO proyecto (p. ej. optimizar la decomp
de Perfect Dark en `<workspace>\perfect_dark`) y usa kestrel64 como banco de pruebas:
arrancar la ROM que acaba de compilar, llevarla a un punto concreto, mirar memoria/CPU/RCP
y perfilar. Todo por el servidor de telemetria del propio emulador.

**Reglas para esa sesion**
- **Solo se USA kestrel64, no se edita.** Si falta una capacidad, anotarla y pedirla; el
  arbol `<workspace>\kestrel64` es de otra sesion.
- **El MCP de ares esta MUERTO** (`mcp__ares64__*`, fork congelado). Usar solo
  `mcp__kestrel64__*`.
- Respetar las reglas del proyecto del juego (en PD: `perfect_dark/docs/perf/`).

## 1. Que ejecutable

| exe | para que |
|---|---|
| `build-gpu-static\kestrel64.exe` | **el normal**: RDP por GPU (GPU-RDP), JIT de CPU y de RSP, hilos |
| `build-static\kestrel64.exe` | igual con SoftRDP (rasterizador de referencia por software, sin Vulkan) |
| `dist\kestrel64.exe` | la copia del paquete publicado (= build-gpu-static) |

No compilar kestrel64 desde la otra sesion: `sh scripts/release.sh` es de su dueno.

## 2. Arrancar

El servidor de telemetria arranca SIEMPRE, en el puerto 9128 (`--port N` para cambiarlo).

```sh
EXE=<workspace>/kestrel64/build-gpu-static/kestrel64.exe
"$EXE" "<rom>"            # PAUSADO con ventana: espera run_control('resume'). Ventana negra = normal.
"$EXE" "<rom>" --play     # corriendo y con ventana (lo normal para mirar)
"$EXE" "<rom>" --run      # corriendo SIN ventana (lotes, medidas)
```

Desde Bash de Claude Code lanzarlo en segundo plano (`run_in_background`) o con
PowerShell `Start-Process`; nunca en primer plano, porque no termina solo.

**Topes obligatorios en pruebas automaticas** (si no, corre para siempre):
- `timeout <s>` delante. Un juego arrancado da campos de VI en 1-5 s; si en ~5 s no
  avanzan `viFields` en `emu_status`, es CUELGUE, no lentitud. No subir el timeout.
- `KESTREL_MAXFLIPS=<n>` (para tras n intercambios de buffer) o `KESTREL_MAXINSN=<n>`.

Cerrar: `taskkill //F //IM kestrel64.exe`. Un proceso vivo bloquea el puerto: matarlo antes
de lanzar otro.

## 3. Conectar el MCP

Ya esta registrado en `<workspace>\.mcp.json`:

```json
{ "mcpServers": { "kestrel64": {
    "command": "python",
    "args": ["<workspace>/kestrel64/tools/mcp/kestrel_mcp.py"],
    "env": { "KESTREL_TELEMETRY_HOST": "127.0.0.1", "KESTREL_TELEMETRY_PORT": "9128" } } } }
```

Una sesion abierta en otra carpeta (p. ej. `perfect_dark/`) necesita ese mismo bloque en su
`.mcp.json`. El puente necesita el paquete `mcp` de Python. Prueba sin MCP, con el emulador
vivo: `python <workspace>/kestrel64/tools/mcp/kestrel_mcp.py --selftest`.

El puente reconecta solo. Si el emulador se reinicia, la siguiente llamada vuelve a
conectar. El servidor acepta varios clientes a la vez (MCP + `scripts/pad.py`).

## 4. Herramientas (`mcp__kestrel64__*`)

**Estado y control**
- `emu_status`: velocidad (`speed.cpuPct`, 100 = tiempo real), `occupancy.fps`,
  `rdpBusyPct`/`rspBusyPct`/`cpuWaitPct`, `viFields`, `viFlips`, pausado/parado.
  Es la primera llamada para saber si la cosa avanza.
- `run_control(action)`: `'pause' | 'resume' | 'reset'`. No existe `'run'`.
- `rom.reload(path)` (telemetria, sin wrapper MCP): cambia de ROM dentro del proceso, sin reiniciar
  ni cerrar ventana/contexto Vulkan. Para los hilos en reposo del RCP, restaura una instantanea
  "power-on sin ROM" (tomada en el primer `init`), vacia JIT/RSP JIT, carga la ROM y hace reset
  en frio. Mide ~15 ms dentro (44-47 ms con ida y vuelta TCP). Determinista: el hash FNV del
  estado CPU por campo (`KESTREL_FIELDHASH=1`, lineas `[fh]`) y las lineas `[k64e]` de la ROM
  recargada coinciden con un arranque limpio (`scripts/reload_smoke.py <exe> <romA> <romB>`,
  fight2d -> plat2d, 240 campos identicos). Respuesta `{path, msg}`; error si la ROM no carga
  (la anterior sigue). Diferencia con `rom.load`: este restaura el estado de maquina completo.
- `frame_advance(fields)`: avanza N campos de video y vuelve a pausar.
- `cpu_step(count)`: paso a paso de instrucciones.
- `state_save(slot)` / `state_load(slot)`: savestate completo, slots 0..9 (los mismos
  ficheros que F5/F7 en la ventana). **La forma buena de volver una y otra vez al mismo
  punto de un nivel entre experimentos.** El savestate va ligado a la ROM: si se recompila
  el juego y cambia el codigo, el estado viejo no sirve, hay que rehacerlo.
- `rewind_step(steps)`: solo con el rebobinado activo (`KESTREL_REWIND=1` u `options_live(rewind=1)`).
- `options_live(cheats=, texfx=, texdump=, texpack=, rewind=, rewind_mb=, rewind_fields=)`: lo que
  el nucleo cambia sin relanzar (lo mismo que Opciones > Aplicar). Solo cambian las claves dadas;
  se aplica en el proximo reposo del RCP.

**Memoria**
- `memory_regions`: lista de regiones (`rdram`, `dmem`, `imem`...).
- `read_memory(region, addr, length, coherent)`: `addr` fisica o KSEG0. **`coherent=True`**
  lee a traves de la D-cache de la CPU. Sin eso, las estructuras que la CPU escribio y aun
  no ha volcado (hilos de libultra, colas de mensajes, globales recien escritas) salen
  VIEJAS.
- `write_memory(region, addr, hexbytes)`: para escribir globales del juego (ver 6).
  Ojo: la palabra del mando se sobrescribe; para el mando usar `controller_set`.

**CPU / RSP / RCP**
- `cpu_registers`: gpr, hi/lo, COP0 y desensamblado en pc.
- `cpu_disasm(addr, count)`.
- `rsp_registers(vpr)`: escalares, y los vectoriales si `vpr=True`.
- `rsp_task_stats`: ciclos del RSP por tipo de OSTask (1 = grafica, 2 = audio) desde
  `profile_reset`/`profile_start`, sin modelo de tiempo: `byType` (tareas, ciclos enteros de
  cada tarea acabada en BREAK, media, %), `partial` (tarea en curso) y `other`; total = suma.
- `rcp_registers`: MI/SP/DPC/VI/AI/PI/SI. Sirve para ver si el RSP esta parado, si el RDP
  tiene FIFO pendiente, y el estado del VI.
- `sym_load(path)` / `sym_lookup(addr|name)`: simbolos del invitado desde un map de GNU ld
  (o `--symbols <map>` al lanzar). Con ellos `profile_cpu` y `cpu_disasm` anaden `sym`
  (`funcion+off`); `profile_cpu` ademas `va`, resuelta por el TLB si la pagina esta mapeada.
- `rdp_stats(action)`: histograma del RDP por ventana. `'reset'` (cero + encender) → dejar
  correr → `'read'` → `'off'`. Cuenta por opcode, GCLK en pixel/fill/tmem/sync, pixeles por
  modo de ciclo, SYNC_* y cargas TMEM redundantes, SET_OTHER_MODES/SET_COMBINE repetidos, y
  `perFlip` (dividido por intercambios de framebuffer). `redundant.syncPipe` = SYNC sin
  primitiva desde el anterior; `syncPipePure`/`syncLoadPure`/`syncTilePure` = ni primitiva NI
  carga de TMEM (los que sobran sin discusion). Detalle en `PD64_pending.md` P3; banco que lo
  usa por ROM: `scripts/pdbench.py` (`docs/baselines/pd-opt.md`).
  `guest` = reparto en TIEMPO DE INVITADO de la ventana (no pared del anfitrion):
  `seconds`/`ms`, `cpuOps`, `rdpBusyPct` (GCLK / 62,5 MHz), `rspRunPct` (ciclos que el RSP
  ejecuto), `rspPollPct` (ciclos del RSP absorbidos en bucles de sondeo reconocidos),
  `cpuIdlePct` (instrucciones de CPU en el bucle ocioso del kernel), `msPerFlip`. Cotas
  inferiores del modelo: el RSP cuenta 1 ciclo por instruccion sin paradas del vectorial.
- `breakpoint_add/del/list`, `run_until(addr, timeout_ms)`: se para en una PC. Con
  breakpoints armados la CPU pasa por el interprete y va mas lenta; quitarlos al acabar.

**Mando**
- `controller_set(buttons, stick_x, stick_y, polls)`: `buttons` = `"start"`, `"a,b"`,
  `"z+cup"` o una palabra de 16 bits. La pulsacion dura `polls` LECTURAS DEL JOYBUS, no
  milisegundos: son los mismos fotogramas de juego a cualquier velocidad, y al acabarse el
  juego ve la suelta.
- `controller_state`: lo que el juego leera en el proximo sondeo.
- Alternativa por linea de ordenes: `python scripts/pad.py
  start:8 wait:120 a:6 shot:/tmp/x.png` (usar el python de Windows,
  `PY` de `scripts/local.env`).

**Imagen**
- `capture_framebuffer(path)`: PNG de lo que esta mostrando el VI, mas un histograma de
  color. Para comprobar que se ve lo esperado. Leer el PNG con la herramienta Read.
- `screenshot(path)`: PNG escrito por el propio emulador (como F9), sin pasar pixeles por el
  socket. Ruta vacia = `KESTREL_CAPTURE_DIR` o Imagenes\kestrel64. Funciona en pausa.
- `video_start(path, format, every, quality, scale, audio)` / `video_stop()` / `video_status()`:
  video en tiempo de invitado (como F8). `format` "mp4" (H.264 + AAC, Media Foundation; para
  YouTube con scale=3/4) o "avi" (MJPEG + PCM); vacio = por extension, sin ruta = mp4 en
  Videos\kestrel64.

**Juego en red**
- `emu_status` -> `game.homebrew` (solo ROMs con cabecera avanzada "ED": que va en cada
  puerto, partida, rtc, regionFree, embeddedMeta) y `game.meta` (metadatos de n64brew del zip
  final o del `<rom>.meta`: name, author, website..., `longDescText`, `source`).
- `netplay_host(port, relay="")` / `netplay_join("ip:puerto" | "rele:puerto/SALA")` /
  `netplay_stop()` / `netplay_status()`: lockstep de entradas, anfitrion + hasta 3 invitados
  (jugadores 2-4). `status`: synced, slot, players, field, epoch, desyncs/checks (hash de CPU
  cada 60 campos), waitMs, view, `room` (sala en el rele) y `publicAddr` (UPnP).
- `netplay_view(mode)` (solo anfitrion): `full|rows|cols|quad|auto`. Pantalla partida: cada
  maquina presenta solo el trozo de su jugador; viaja en las entradas, asi que todas cambian
  en el mismo campo. Encender en juego, apagar en los menus. Solo presentacion.

**Perfilado**
- `profile_start` → dejar correr la carga → `profile_cpu(top)` / `profile_rsp(top)` →
  `profile_stop`. `profile_reset` abre una ventana nueva sin parar.
- `profile_cpu`: cubos de 16 B por direccion FISICA, con el desensamblado de la primera
  instruccion. Hay que cruzarlo con `cpu_disasm` y con el `.map` del juego para dar
  nombre a la funcion.
  Bajo el JIT (de fabrica, desde 2026-10-30) cuenta el 100 % de lo retirado, pero cada
  bloque entero cae en su PC de ENTRADA y una cadena enlazada en su bloque de cabeza (el
  `warn` lo recuerda). `KESTREL_JIT_NOLINK=1` da reparto por bloque (top-10 de regiones de
  1 KB igual que el interprete); `KESTREL_JIT=0` da reparto por instruccion y es el unico
  con `metric=dmiss|imiss|dline`. `metric=vexec` (solo interprete) cuenta por PC VIRTUAL
  del codigo mapeado por TLB en 0xC0000000..+32 MB (codigo paginado bajo demanda, `k64/vm.h`
  del SDK): el marco fisico cambia a cada fallo de pagina, asi que el cubo fisico no dice
  que funcion corrio; las entradas traen `va` en vez de `pc` y sin desensamblado.
- `profile_rsp`: ranura de IMEM del microcodigo; el propio perfilado pasa el RSP al
  interprete, asi que sale fiel. Sirve para ver donde gasta el ucode grafico/audio. `word`
  = la palabra que hay AHORA en el hueco (la del ultimo microcodigo cargado).

## 5. Variables de entorno utiles para medir un juego

Se ponen ANTES de lanzar el exe:
- `KESTREL_HEARTBEAT=1`: cada 5 s, por consola, Mips, % de velocidad N64, ocupacion de los
  workers y hambre de audio. Es la vista rapida de "llega o no a tiempo real".
- `KESTREL_GPCPROF=<topN>`: perfil por PC de invitado bajo el JIT (ver arriba). Con el se
  vio que el 65 % del tiempo de invitado de PD se va en el hilo ocioso de libultra, o sea
  esperando al RCP.
- `KESTREL_RSPTASKS=1`: reparto de tareas y ciclos del RSP por tipo (grafico/audio).
- `KESTREL_RSPTRACE=1`: KICK y FIN de cada tarea del RSP.
- `KESTREL_DPSYNCLOG=1`: camino del RDP (SYNC_FULL, arranques, escrituras DPC).
- `KESTREL_SPEEDMODE=hw`: ritmo fiel al hardware en vez de "lo mas rapido posible".
  **Usarlo para medir el efecto de una optimizacion DEL JUEGO**: en velocidad libre el
  emulador se adapta y oculta parte de la diferencia.
- `KESTREL_RDRAM=4`: consola sin Expansion Pak (de fabrica 8 MB).
- `KESTREL_SAVETYPE=...`: forzar el tipo de guardado si la ROM modificada cambio de ID.

Lista completa: `CLAUDE.md`, seccion "Env-var toggles".

## 6. Perfect Dark en concreto

`docs/local/PD-GAMEPLAY.md` (local, no versionado) tiene los dos caminos para llegar a jugar un
nivel sin tocar el menu a mano:
1. Navegar el menu con el mando inyectado (`controller_set` o `scripts/pad.py`).
2. Escribir el nivel en RAM: `g_MissionConfig`, y despues `g_MainChangeToStageNum`. Las
   direcciones salen del `.map` del BUILD (`perfect_dark/build/<version>/pd.map`). Con una
   ROM compilada desde la decomp el mapa es el propio y vale. Comprobacion barata: en el
   titulo `g_StageNum` tiene que valer `0x5A`. La ROM PAL comercial NO coincide con el mapa
   de `ntsc-final`.

Flujo recomendado para A/B de una optimizacion del juego:
1. Lanzar la ROM base con `--play`, llegar al nivel y hacer `state_save(1)`. El savestate
   solo vale para ESA ROM; con la ROM optimizada hay que llegar otra vez al nivel.
2. Medir con `emu_status`/heartbeat en `KESTREL_SPEEDMODE=hw` varias veces, y quedarse con
   el minimo o la mediana.
3. Repetir con la ROM optimizada en el mismo nivel y el mismo punto.
4. Perfil de CPU del juego: `KESTREL_JIT=0` + `profile_*`, o `KESTREL_GPCPROF`.
5. Ver que la imagen esta bien: `capture_framebuffer` y comparar las dos ROMs.

## 7. Trampas conocidas

- Arrancar sin `--play`/`--run` deja el emulador PAUSADO y la ventana NEGRA. No es un
  cuelgue: falta `run_control('resume')`.
- `read_memory` sin `coherent=True` sobre estado del kernel = datos viejos.
- No declarar "colgado" por un log cortado; mirar `viFields` en `emu_status` dos veces.
- En modo hilos (de fabrica) el numero de instrucciones que gasta la CPU girando depende
  del anfitrion. Para comparar, usar campos de video o intercambios de buffer, no
  instrucciones.
- Leer texto volcado con `tr -d '\0'`: los volcados van rellenos de NUL.

## Audio por telemetria: `ai.pull`

`ai.pull` (sin argumentos) devuelve en el blob el PCM s16 little-endian estereo entrelazado que la
AI ha sacado desde la llamada anterior; `data` = `{rate, frames, dropped}` (`dropped` = muestras
tiradas por desbordamiento del anillo, acumulado). Anillo acotado de ~1,5 s (65536 tramas). La
primera llamada arma la toma: hasta entonces `pushRdram` solo mira un atomico, sin copiar nada, y
el hilo CPU solo toma un mutex corto para copiar, nunca espera al cliente. No depende de que haya
dispositivo de sonido (vale con `--run` o `KESTREL_AUDIO=0`) y no toca estado emulado ni RDRAM.
Lo usa la vista N64 del editor del engine (Web Audio). Medido con plat2d: 99,2 % del sample rate
en 6 s (GPU-RDP a velocidad real).
