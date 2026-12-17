# kestrel64 — variables de entorno `KESTREL_*`

> **English summary.** Reference for the `KESTREL_*` environment variables, moved out of CLAUDE.md
> on 2026-10-23. Entries are dense Spanish paragraphs mixing the knob, its default, measurements and
> rationale.
> - Core/performance: `KESTREL_THREADS` (threaded RCP, default ON), `KESTREL_JIT` (CPU dynarec,
>   default ON; `=0` turns off), `KESTREL_RSPJIT` and its A/B switches, many `KESTREL_JIT_*` knobs.
> - Host/RCP pacing and sync: `KESTREL_SPLEAD`, `KESTREL_RSPTANDA`, `KESTREL_DPLOG`,
>   `KESTREL_RDPSPIN`, `KESTREL_RDVPOLL`, `KESTREL_PACESLACK`, etc. Mostly host tuning, A/B and
>   bisection switches.
> - Diagnostics: `KESTREL_HEARTBEAT`, `KESTREL_MAXINSN`, `KESTREL_MAXFLIPS`, `KESTREL_GPCPROF`,
>   `KESTREL_RSPTRACE`, `KESTREL_DPSYNCLOG`, RDP validators and corruption canaries.
> - Product options: `KESTREL_OC*`, `KESTREL_WINSCALE`, `KESTREL_RDRAM`, `KESTREL_CHEATS`,
>   `KESTREL_REWIND`, movies (TAS), accessories and Transfer Pak.
> - Newer sections: debugger and USB, captures/recording (`KESTREL_RECORD*`), netplay
>   (`KESTREL_NETPLAY_*`), homebrew header (`KESTREL_HBPADS`, `KESTREL_LANG`).
> - Python note: use the Windows python (`PY` in `scripts/local.env`) for `scripts/validate.py`.
> The rest of this document is in Spanish.

Movido desde CLAUDE.md (2026-10-23) sin cambios de contenido.


`KESTREL_THREADS` (threaded RCP, **default ON**) · `KESTREL_JIT` (dynarec, **default ON**, oracle=interp;
los dos leen VALOR: `=0` apaga. Medido honesto en SM64, `bench` de 200 intercambios de
buffer: **threaded-jit 9.2 s = 131% de tiempo real**, threaded (CPU interp) 26.6 s = 38%,
jit lockstep 30.6 s = 35%, interp lockstep 39.6 s = 27%. Los tres ultimos son oraculos de
correctitud, no configuraciones de uso. Las cifras viejas (33.9%/11.0%) salian de contar
un intercambio de buffer como un campo de video, cuando SM64 gasta tres; ver
`docs/PERF-CPU.md` §12-bis;
block linking is ON inside it, `KESTREL_JIT_NOLINK=1` / `KESTREL_JIT_CHAIN=<n>` to bisect,
`KESTREL_JIT_TRACE=1` superblocks = measured negative; `KESTREL_JIT_BUFMB=<1..1024>` / `KESTREL_JIT_SLOTBITS=<12..22>` (cache de codigo del JIT: por defecto 64 MB y 2^17 ranuras; a 16 MB Perfect Dark en juego la vaciaba entera sin parar, 248 k compilaciones -> 35 k) · `KESTREL_JIT_NOITC=1` apaga la cache de
destinos indirectos JR/JALR -- A/B medido ~2,5 % de pared en SM64, `KESTREL_JIT_ITCBITS=<8..20>`
su tamano (por defecto 14 = 16384 entradas = 256 KB, elegido por A/B; 16 pierde), ver
`docs/PERF-CPU.md` §20) ·
`KESTREL_DPLOGLEAD=0|1|auto` (adelanto de la CPU en las citas de lectura de DPC de `dpLogWait`: PD en juego ~20 -> ~38 fps pero threaded deja de coincidir con lockstep. De fabrica `auto` = PUESTO en velocidad libre y QUITADO con `KESTREL_SPEEDMODE=hw`; `scripts/validate.py` lo fija a 0, asi que las puertas siguen siendo el oraculo determinista. Ver STATUS 2026-09-22 (c)) ·
`KESTREL_HEARTBEAT=1` (cada 5 s: Mips, % de velocidad N64, ocupacion de los workers, trabajos/s y **hambre de audio en vivo** -- silencio acumulado, descartes y colchon minimo DE ESA VENTANA; `KESTREL_AUDIOSTAT` solo habla al cerrar y con ventana el emulador no cierra solo) · `KESTREL_HOSTPROF=<ms>` (host sampler) · `KESTREL_JIT_STATS=<n>`
(volcado cada n despachos, por defecto 4 M; con enlace+ITC una tanda entera de SM64 no llega
a 4 M, asi que hay que bajarlo para ver nada; ademas de los contadores de siempre saca
`[retorno] salto/completo/corto` = como termina el bloque que devuelve el control,
`[salidas] enlace/itc/lentaDirecta/lentaIndirecta` = por donde sale cada terminador de salto
--se emiten EN LINEA en el codigo generado, o sea que con STATS puesto el JIT emite codigo
distinto-- y `[cadena] rotasPorTramp`; con ellos se mato la hipotesis del enlace secuencial,
ver `docs/PERF-CPU.md` §20.5) ·
`KESTREL_WATCHDOG=<s>` (liveness + stuck-thread RIP) · `KESTREL_DPLOG=0` (el RSP vuelve a esperar a la CPU en cada escritura DPC -- cita `spReadSync` -- en vez de apuntarla en el diario `Memory::dpLogPush` para que la CPU la aplique al llegar a su instante; de fabrica diario, junkrunner64 -20 % de pared, mismo md5. Telemetria `[dplog]` al cerrar) · `KESTREL_SPLOG=0` (las escrituras del microcodigo a SP_STATUS vuelven a caer en el registro en el acto en vez de ir al diario con su instante; de fabrica diario, arregla el statehash variable de junkrunner64) · `KESTREL_DMARDV=<mask>` (cita del RSP con la CPU antes de lanzar un DMA del SP: bit0 SP_RD_LEN, bit1 SP_WR_LEN; de fabrica 3. Sin ella el DMA lee/escribe RDRAM en un instante al que la CPU aun no ha llegado y Threaded no da el statehash de Lockstep; `=0` mas rapido, solo para bisecar) · `KESTREL_DMALOG=0` (los DMA SP_WR_LEN del RSP vuelven a la cita en vez de ir al diario con sus bytes ya copiados; de fabrica diario, junkrunner64 -4,5 % de pared, mismo statehash) · `KESTREL_RSPTANDA=<n>` (instrucciones por tanda de `Rsp::step` = grano con que el RSP publica su reloj a la barrera del SP; de fabrica **4096** desde el 2026-09-24 (era 1024); el 8192 original dejaba a la CPU parada en la barrera mientras el RSP la esperaba en `spReadSync` -- junkrunner64 -12 % de pared al bajar a 512, y otro -1,6 % en SM64 al subir de 512 a 1024 tras el re-barrido del 2026-09-18, que el optimo se movio arriba cuando los diarios quitaron las citas. Mismo statehash y mismo md5. RE-BARRIDO 2026-09-24 al bajar `KESTREL_SPLEAD` de 8192 a 256: el optimo se movio ARRIBA, que es lo esperable -- con menos adelanto la CPU se para mas veces en la barrera, y publicar el reloj mas a menudo no la desbloquea antes, solo anade vueltas al bucle del RSP. Parejas intercaladas, mismo statehash en todas: SM64 400 swaps 1024 7440-7595 ms, 2048 7333-7374, 4096 7254-7359, 8192 7265-7277; PD en juego 1024 6206-6311, 2048 6202-6331, 4096 6191-6212, 8192 6191-6229; DK64 plano en todos. 4096 y 8192 empatan, se coge 4096) · `KESTREL_DPCFAST=0` (quita el camino rapido del sondeo de DPC_CURRENT del microcodigo: mientras el motor del RDP este drenado, `dpSubSeq` no se mueva y el instante del RSP no pase del ultimo borde de grano al que la CPU ya llego, la respuesta esta fijada y el camino largo -- division del reloj, `cartNow`, buzon y dos barridos del anillo -- no hace falta. La ventana va guardada en CICLOS del RSP para que comprobarla no pase por la division. FIEL: mismo `[statehash]`. PD en juego -3,6 % de pared, 95 % de aciertos de 26,8 M sondeos; SM64 y DK64 planos. Telemetria `[dpcfast]`. Ver STATUS 2026-09-24 (d)) · `KESTREL_DPCJUMP=0` (el microcodigo vuelve a dar una a una las vueltas del bucle de espera del FIFO en vez de cobrarlas de golpe. Mientras vale la ventana de `KESTREL_DPCFAST` el motor sigue drenado y la respuesta es constante, y todas esas lecturas caen en granos que la CPU ya retiro: se saltan k vueltas COMPLETAS de longitud `len`, asi que el reloj aterriza en la misma rejilla y la vuelta de salida la sigue fijando la escritura de la CPU. FIEL: mismo `[statehash]`. PD en juego -5,6 % de pared, 25,7 M de vueltas absorbidas en 6796 saltos. Telemetria `[dpcfast]` campos `saltos`/`vueltas`. Ver STATUS 2026-09-24 (e)) · `KESTREL_RSPDPAWAIT=1` (el RSP vuelve a esperar al worker del RDP antes de leer DPC_CURRENT/STATUS; por defecto no: salen del horario de invitado) · `KESTREL_DMASPAN=0` (un DMA del RSP espera al RDP drenado SIEMPRE que haya trabajo en vuelo, no solo si solapa color/z image) · `KESTREL_RCPWAIT=<ms>` (cada cuanto da parte una espera del hilo de CPU sobre un worker del RCP -- `rspAwaitIdle`, el kick del RSP y `rdpDrain`; por defecto 2000, `=0` = espera muda de antes. No abandona la espera, la parte en rondas e imprime el estado del dominio: asi un worker que deja de publicar se ve como lo que es en vez de parecer lentitud) · `KESTREL_FIELDHASH=1` /
`KESTREL_FIELDDUMP=<n>` (localise a divergence) · `KESTREL_MAXFLIPS=<n>` (stop after n buffer swaps) ·
`KESTREL_VITICKS=<n>` (cada cuanto vuelve el bucle a mirar el RCP, en subtramos por campo; de fabrica 16 — ver `docs/VI-CLOCK.md`. Desde el 2026-09-18 es ajuste de ANFITRION puro: `MI_VI` y `MI_AI` tienen plazo propio y caen en la instruccion exacta, asi que cambiarlo NO mueve el `[statehash]` del invitado. Esa invariancia es la prueba de que los plazos son exactos, y se comprueba con `KESTREL_IRQTRACE`. OJO: subirlo NO es gratis en PARED. Barrido 16/64/256: SM64 +12,5 %/+43,3 %, DK64 +4,0 %/+23,1 %, jr +3,6 %/+6,9 %. El subtramo es tambien la cadencia con la que el bucle atiende audio, presentacion y a los workers del RCP. 16 se queda) ·
`KESTREL_IRQTRACE=<n>` (imprime las n primeras subidas de CADA interrupcion con el INSTANTE de invitado en que caen: `[irq] VI #3 at=... mask=.. intr=..`. Es la sonda con la que se comprueba que un plazo es exacto -- dos corridas con ajustes de anfitrion distintos tienen que dar la MISMA lista. Aviso: con JIT y `KESTREL_MAXINSN` el `[statehash]` final SI puede diferir aunque las listas sean identicas, porque el tope corta a mitad de cadena; eso es la sonda, no el emulador) ·
`KESTREL_CPI=<n>` (ciclos de CPU por instruccion retirada; **de fabrica 1,4**, que es la parte
alta del rango real del VR4300. De el cuelgan el ritmo del reloj Count y el presupuesto de
instrucciones por campo. `=2` = modelo historico bit a bit, un tick de Count por op; no se
admite mas de 2 porque las guardas de borde de timer del JIT cuentan ops. Ver `docs/history/STATUS-2026.md`) ·
`KESTREL_SIINSTANT=1` (la transaccion del SI/joybus vuelve a terminar en la misma instruccion
que la arranco, como antes del 2026-09-08. De fabrica el SI factura el tiempo de la linea
joybus -- 4 us por bit, parada de consola 3 us, parada del mando 4 us -- y remata el DMA en
diferido levantando `MI_SI` al vencer el plazo; ver `docs/GAPS.md`) ·
`KESTREL_PIINSTANT=1` (igual para el PI: el DMA del cartucho vuelve a terminar en la
instruccion que lo arranca, como antes del 2026-09-18. De fabrica el PI factura la duracion
real del traslado con los tiempos que programan `PI_BSD_DOM*` -- bus de 16 bits por paginas
de `2^(PGS+2)` bytes, `LAT+1` al entrar en la pagina, `(PWD+1)+(RLS+1)` por palabra de 16
bits; con los valores de cabecera de un cartucho normal salen 5,375 MB/s -- y levanta
`MI_PI` al vencer. `loadRom` programa ademas `PI_BSD_DOM1_*` desde los bytes 0x01..0x03 de
la cabecera, que es lo que hace el IPL2 y aqui no hacia nadie por ser HLE el arranque; ver
`docs/history/STATUS-2026.md`) ·
`KESTREL_GPURDP=0/1` (`0` = SoftRDP, lo fijan las puertas; `1`/defecto = GPU-RDP, el rasterizador de fabrica si hay Vulkan) · `KESTREL_MAXINSN=N` · `KESTREL_FBDUMP=path` · `KESTREL_WAVDUMP=path` (WAV s16 estéreo de todo lo que emite el AI, también con `KESTREL_AUDIO=0`; cabecera reescrita en cada buffer, vale tras un timeout) ·
`KESTREL_CPUIDLE=0` (apaga el cobro en bloque del hilo ocioso del invitado -- `beq $0,$0,-1`
con NOP en la ranura de retardo; el salto usa el MISMO permiso que una cadena enlazada del JIT,
asi que no cambia cuando se mira cada evento. -14 % de pared en SM64 threaded-jit; se niega con
`Status[2:0] != 1` y en Threaded sin plazos de RCP. Telemetria `[ocioso]` dentro de
`KESTREL_JIT_STATS`) ·
`KESTREL_NOFETCHFAST=1` (disable I-cache-line fetch memoization) · `KESTREL_JIT_NOFPKNOW=1` (A/B: el JIT vuelve a comprobar CU1/FR/modo de redondeo en cada op COP1 en vez de una vez por bloque; ver `FpKnow` en `src/cpu/jit_compile.cpp`, DK64 -0,6 % / SM64 -1 % de pared, mismo statehash) · `KESTREL_JIT_NOCOLD=1` (A/B: el camino lento de las ops COP1 en linea y MTC0 Status vuelve a ir en linea en vez de a la seccion fria al final del bloque; ver `ColdCall` en `src/cpu/jit_compile.cpp`, DK64 -0,35 % / SM64 -0,3 % de pared, mismo statehash) · `KESTREL_JIT_NOCOLDMEM=1` (A/B: igual para el camino lento de las mem-ops con camino rapido -- ajuste de reloj, CALL, salidas bail/MMIO --; ver `ColdMem`, SM64 -2,7 % / DK64 -0,5 % de pared, mismo statehash) · `KESTREL_JIT_NOSHORTIMM=1` (A/B: el Emitter vuelve a codificar siempre imm32/movabs en vez de las formas cortas imm8/mov r32; -4,5 % de codigo, SM64 -0,9 % de pared, DK64 ruido) · `KESTREL_JIT_NOKSUKNOW=1` (A/B: cada mem-op vuelve a comprobar Status.KSU en su camino rapido en vez de solo la primera del bloque; SM64 -1,3 %, DK64 plano) · `KESTREL_JIT_NOEXPRANGE=1` (A/B: el rango normal-simple de `roundTail` vuelve a la comparacion exacta con dos movabs en vez de mirar solo el exponente; SM64 -0,7 %, DK64 plano) · `KESTREL_RDRAM=4|8|12|16|32|devkit` (MB de RDRAM: 8 = Expansion Pak, por defecto; 4 = consola de serie; 12/16/32 = modo devkit, mas RAM que la consola como las placas de desarrollo, `devkit` = 12; el IPL3 solo cuenta hasta 8 y el SDK sondea por encima. Se decide al arrancar y no cambia en caliente; el invitado lo lee en 0x318/0x3F0 y el JIT lo acota con `jitRdramSz`) · `KESTREL_SAVETYPE` · `KESTREL_PADACC=<4 digitos>` (accesorio por puerto: 0 nada, 1 Controller Pak, 2 Rumble Pak, 3 Transfer Pak) + `KESTREL_TPAK_ROM1..4=<rom GB>` (`KESTREL_TPAK_ROM` = puerto 1; cartucho de Game Boy del Transfer Pak, MBC1/2/3+RTC/5 en `src/core/gbcart.hpp`, `.sav` al lado de la ROM de GB) · `KESTREL_CHEATS=<fichero .cht>` (trucos GameShark, ver `docs/CHEATS.md`) · `KESTREL_MOVIE_REC=<f.k64m>` / `KESTREL_MOVIE_PLAY=<f.k64m>` (peliculas TAS: graba/reproduce lo que el JUEGO LEE en cada comando 0x01 del joybus, no lo que aprieta el jugador; reproducir comprueba los CRC del cartucho y se niega si son de otro; ver `docs/TAS.md`) · `KESTREL_REWIND=1` + `KESTREL_REWIND_FIELDS=<n>` / `KESTREL_REWIND_MB=<n>` (rebobinado con la tecla de retroceso; APAGADO de fabrica porque cada foto para el RCP y recorre el estado entero: +28 % de pared con foto cada 2 campos desde la diferencia en caliente del 2026-09-30 (`codec::DeltaSink`; era +107 %, `KESTREL_REWIND_NOSINK=1` vuelve al camino viejo para A/B). La foto espera al reposo natural del RCP, `System::rcpAtRest`; `KESTREL_REWIND_RTT=1` recarga cada foto en el acto para probar que el estado guardado esta completo, modo de gate `rewind-rtt`. Ver `docs/REWIND.md`) ·
Una ROM dentro de un `.zip` o un `.gz` se abre directamente, sin variable ninguna: el desempaquetado va en `src/core/archive.cpp` (DEFLATE propio, ver `docs/ROMS-COMPRIMIDAS.md`), y las partidas/estados/trucos cuelgan del nombre SIN la extension del contenedor ·
`KESTREL_CACHESTAT=1` (cuenta tambien los ACCESOS a las caches primarias, no solo los fallos, y con eso el cierre saca la tasa de acierto de verdad -- SM64 60 campos: D$ 93,97 %, I$ 98,18 % -- en vez de solo fallos por instruccion retirada. APAGADO de fabrica y por una razon: el sitio donde hay que contarlos es `dcRead`/`dcWrite`, y el camino rapido de RDRAM del JIT no pasa por ahi, asi que con la variable puesta ese camino se apaga entero (`g_noFastMem = 255`) para que la muestra no salga sesgada hacia lo que ya era lento. O sea: mide, no corre. La cifra de I$ cuenta solo lo que pasa por `icFetch`, que es el interprete: el JIT no busca instruccion por instruccion. Los fallos a secas se cuentan SIEMPRE y desde 2026-09-22 salen tambien en el latido, `[hb] cache`, con fallos/kop y ciclos de parada por op) · `KESTREL_AUDIOSTAT=1` (al cerrar: muestras empujadas/servidas/de relleno/tiradas y nivel del anillo; con el se diagnostico el audio entrecortado) · `KESTREL_MEMPAK=0` (desenchufa el Controller Pak del mando 1; por defecto va puesto) ·
`KESTREL_DUEWATCH=0` (el prologo en linea del dynarec deja de comparar el mapa de plazos del RCP
(`Memory::rcpPend`) con el que tenia cuando se calculo el permiso de la cadena. De fabrica lo compara:
un plazo que ARMA EL OTRO HILO a mitad de cadena -- fin de tarea del SP, fin del RDP, escritura DPC del
diario -- no entraba en el permiso, y entonces `MI_SP` caia donde acabase el permiso, que lo recorta
`rcpPace` con el reloj VIVO del RSP = host-dependiente. Con el adelanto de fabrica SM64 daba TRES
estados finales distintos en ocho corridas del mismo binario; con la comprobacion, 8/8 el mismo.
Cuesta ~1,3 % de pared. Ver STATUS 2026-09-24 (j)) · `KESTREL_SPLEAD=<ops>|auto` (adelanto FIJO de la CPU sobre la barrera del SP, para romper la
alternancia estricta CPU<->RSP; `auto` = **512** en velocidad libre (8192 hasta el 2026-09-24, luego 256, y 512 desde la barrera de escritura, ver abajo) y 0 en `KESTREL_SPEEDMODE=hw`,
las puertas lo fijan a 0. PD -25 % de pared, DK64 -15 %, SM64 -8 %. Determinista (el fin de tarea
del SP se arma con la MISMA L sumada, ver `Memory::spEndArm`) pero NO fiel: `MI_SP` sube L ops mas
tarde y threaded deja de coincidir con lockstep. MEDIDO 2026-09-24: ESE adelanto es la UNICA causa de que SM64 no de el mismo estado en los dos modos -- con `=0` el modo de hilos sale identico al Lockstep (volcado completo de estado y las 6630 excepciones del arranque, una a una) y ademas el statehash deja de depender de `KESTREL_RSPTANDA`. Cuesta +22 % de pared en PD en juego (6,07 -> 7,43 s) y la tanda no lo recupera. Es el modo 'fiel al oraculo' para auditar cambios. CORREGIDO 2026-09-24 (g): con 8192 la corrida NO era reproducible. SM64 a 400 swaps daba cinco statehash distintos en ocho corridas del MISMO binario, con el contador de ops identico (o sea divergencia de verdad, no el tope): el RSP quemaba ciclos distintos y hacia otro numero de DMA, y el rastro acababa en el bit BD de Cause. La cita de DMA obliga a la CPU a LLEGAR al reloj del RSP pero no a no haberse pasado, asi que con adelanto L la CPU ya escribio RDRAM hasta L ops en el futuro del RSP. Barrido en SM64 (6 corridas por valor): 0/64/256 dan UN solo statehash, 512/1024/4096 dan dos. Coste en PD en juego: 8192 6041 ms, 256 6235 (+3 %), 0 7423 (+23 %) -- casi toda la ganancia esta en el adelanto pequeno. Y 0 tampoco compra fidelidad: threaded-0 NO es lockstep (PD 0a64f386 vs 14995cfa, SM64 b6f55124 vs b5f10ec4). De ahi el defecto 256. SUBIDO a 512 el 2026-09-24 con la barrera de escritura CPU->RSP (STATUS (i)), y `KESTREL_DUEWATCH` (STATUS (j)) le quita la mayor parte de la varianza -- sin esa comprobacion SM64 da TRES estados distintos en ocho corridas --, **pero NO la cierra: CORREGIDO 2026-09-24 (l), a 512 y con due-watch puesta SM64 da DOS estados en 12 corridas (8 + 4). Solo L=0 es reproducible.** Por encima no se puede: 768 y 1024 se parten aun con ella, aunque 1024 valdria -2,6 % en PD -- con adelanto L la CPU puede haberse PASADO del instante en que el RSP lee, y por cuanto depende del anfitrion. Ver STATUS 2026-09-23 (e), 2026-09-24 (f) y 2026-09-24 (g)) · `KESTREL_RDVSLEEP=<ops>` (hueco de invitado a partir del cual la cita del RSP DUERME en vez de girar: apunta su instante en `Memory::rspWaitAt` y el hilo de CPU lo despierta al pasar por el. De fabrica **0 = no dormir nunca**, porque la medida del 2026-09-24 es PLANA: dos rondas intercaladas de min-de-4 en PD en juego dan 6090/6095 ms con 0 contra 6089/6061 con 2048, y SM64/DK64 empatan. El invitado sale identico. Se queda como instrumento de A/B. OJO al medir: la siesta va con cadencia propia, 1 de cada 1024 vueltas; ponerla detras del portillo de `KESTREL_RDVYIELD` (1 de cada 65536) la deja sin ejecutar y la medida sale plana por eso, no por el efecto. Ver STATUS 2026-09-24 (l)) · `KESTREL_DMABARRIER=0` (quita la barrera de escritura en las transferencias que escriben RDRAM desde el hilo de CPU: `Memory::piDma` en cartucho->RDRAM y guardado->RDRAM, y `Memory::siFinish` en PIF->RDRAM. De fabrica ENCENDIDA porque es la misma semantica que la de los stores -- esas transferencias traen los datos NUEVOS que luego lee el RSP --, pero la medida del 2026-09-24 es PLANA: SM64 8/8 con ella y 6/6 sin ella a adelanto 512, PD 4/4 y pared empatada, DK64 4/4. Y NO desbloquea subir el adelanto: 1024 sigue dando dos estados en 8 corridas con ella puesta. Ver STATUS 2026-09-24 (k)) · `KESTREL_SPDATE=<ops>` (PRUEBA: separa el adelanto de la BARRERA del desplazamiento con que se FECHA el fin de tarea del SP; de fabrica los dos valen `SPLEAD`. Con barrera 8192 y fecha 0 el plazo nace vencido y el numero de vencidos depende del anfitrion -- 107 y 108 en dos corridas del mismo binario --, asi que NO es determinista. Documentado para que no se vuelva a intentar) · `KESTREL_STATEDUMP=1` (al llegar al tope de `KESTREL_MAXINSN` vuelca los 32 gpr + 32 cop0 + 32 fpr + pc/nextPc/hi/lo, uno por linea, mas `[sd] cnt` con las ops cobradas a Count, las retiradas, el resto y los ciclos parados. El statehash dice SI dos modos acabaron igual; esto dice EN QUE se separaron, y el `cnt` distingue divergencia de verdad de pasarse del tope) · `KESTREL_SPINPAUSE=0` (quita la pista `PAUSE` de las esperas activas: la CPU se vigila con el RSP y el RDP girando sobre contadores que escribe el otro hilo, y `_mm_pause` le dice al nucleo que eso es una espera para que no le robe la linea de cache ni las ranuras de emision al hermano SMT. Va a una de cada 16 vueltas a proposito: PAUSE cuesta ~9 ciclos en Nehalem y ~140 de Skylake en adelante. Es SOLO una pista de anfitrion, el resultado del invitado sale identico; medido NEUTRO en este anfitrion -- ver `docs/baselines/timings.md`) · `KESTREL_BARSPIN=<n>` (vueltas que gira la CPU en la barrera del SP antes de dormir; 0 = el defecto, **16384** desde el re-barrido del 2026-09-18 -- con los diarios puestos la barrera se abre antes y la espera cabe en el giro, -1,6 % en SM64; el 2048 viejo se midio plano de 2048 a 1 M y ya no lo es, 131072 cobra +1,9 % en junkrunner64) · `KESTREL_RDPSPIN=<n>` (vueltas que gira el worker del RDP ocioso antes de dormir en `rdpCv`; defecto **131072** desde el re-barrido del 2026-09-18, 0 = dormir enseguida. -13 % de pared con Parallel-RDP, -6 % con SoftRDP: evita despertar el hilo por el kernel en cada DPC_END. La meseta sigue empezando en 32768 -- 8192 se hunde en los cuatro juegos -- pero ya no es plana por arriba: con los diarios puestos el RSP archiva el tramo y sigue, asi que los tramos llegan mas seguidos y mas pequenos y el hueco entre dos no cabe en 32768 vueltas. Dos tandas independientes de min-de-5, 32768 -> 131072: jr 7266 -> 7105 (-2,2 %, lecturas disjuntas), PD 11501 -> 11475, SM64 7496 -> 7466 (disjuntas), DK64 11761 -> 11716. 524288 cobra +1,4 % en jr) · `PARALLEL_RDP_SINGLE_THREADED_COMMAND=0|1` (lo pone kestrel a 1 si no esta: parallel-rdp procesa los comandos en el worker del RDP sin su hilo `CommandRing`, -1,6 % de pared; 0 = anillo de siempre) · `KESTREL_RDVPOLL=<n>` (potencia de dos, defecto 64: una de cada n vueltas mira el bucle de espera del HILO DEL RSP el reloj de la CPU. `cartNow()` lee el contador de instrucciones retiradas, que el hilo de CPU escribe sin parar; mirarlo en cada vuelta le robaba la linea en exclusiva al hilo que es el cuello. -12,8 % de pared en junkrunner64, -9,2 % en PD, md5 identico. Afecta a `spReadSync`, `dpLogWait` y al giro previo a dormir de `rspParkWait`; NO al lado de la CPU, donde medido es regresion) · `KESTREL_RDVTIGHT=<n>` (vueltas iniciales en que ese bucle mira el reloj a pelo antes de espaciar; defecto 0, ~0 = comportamiento viejo) · `KESTREL_RDVYIELD=<n>` (potencia de dos, defecto **65536**: una de cada n vueltas ese mismo bucle CEDE EL NUCLEO. En Windows `std::this_thread::yield()` es `SwitchToThread()`, una llamada al kernel, y en este anfitrion -- 4 nucleos / 8 hilos con tres hilos calientes -- casi siempre no hay a quien cederselo: vuelve enseguida sin haber hecho nada. En el perfil del hilo del RSP del 2026-09-18 el 20,3 % de las muestras cae FUERA de la imagen con `dpLogWait` de llamante, y es justo ese yield: el microcodigo sondea DPC 1,81 M de veces por corrida y cada sondeo es una cita con la CPU. Dos tandas intercaladas de min-de-4, 256 -> 65536: jr -0,51 / -0,47, PD -0,65 / +0,04, SM64 -1,00 / -0,60, DK64 -0,37 / -0,29, siete de ocho a favor y md5 identico; la primera ademas sale monotona en los cuatro juegos (256 -> 4096 -> 65536). Por arriba se acaba: 262144 empata y 1 M ya es PEOR en PD (+0,46 %), porque detras del yield van el aviso al hilo de CPU (`rspCv.notify_all`) y el salvavidas de pared (`rdvWaiveDue`) y espaciarlo los retrasa. 256 = comportamiento viejo) · `KESTREL_RDVCHEAP=0` (vuelve a mirar en CADA vuelta del bucle de cita el aviso de vaciado del diario (`dpLogFlush`, que solo escribe la CPU al pararse) y la parada del anfitrion (`rspStop`/`hostStop`, que solo se escribe al cerrar). De fabrica van a la MISMA cadencia que la condicion de salida (1 de cada 64, `KESTREL_RDVPOLL`): son dos lineas compartidas que no cambian mas de un punado de veces por corrida, y sondearlas en cada vuelta es trafico de coherencia puro. El cierre se retrasa como mucho 63 vueltas de unos pocos ns. Dos tandas intercaladas de min-de-4: PD -2,94 % / -2,73 %, SM64 -1,77 % / -2,17 % con las cuatro lecturas de cada brazo DISJUNTAS en los dos juegos y las dos tandas; jr y DK64 planos. md5 identico) · `KESTREL_RSPSPIN=<n>` (igual para el worker del RSP entre tareas; defecto 0, medido neutro) · `KESTREL_DPSPIN=<n>` (vueltas que gira quien espera al RDP -- `dpBarrierWait` en la CPU, `rdpAwaitGuest` en el RSP -- antes de dormir en `rdpCv`; defecto 262144, 0 = dormir enseguida; -2 % con Parallel-RDP y -3 % con SoftRDP, meseta desde 262144. RE-BARRIDO 2026-09-18 con los diarios puestos y SIGUE PLANO: 1 M parecia ganar 0,7 % en PD y 1,2 % en SM64 en la primera tanda y la segunda no lo reprodujo -- 262144 ganaba esos mismos dos juegos --, asi que se queda) ·
`KESTREL_RSPJIT` (RSP dynarec, **default ON**, oracle=RSP interp; `=0` off) /
`KESTREL_RSPJIT_STATS=1` (coverage, ver `docs/RSP-JIT.md`) / `KESTREL_RSPJIT_LINK=0`
(A/B: bloques de RSP sin encadenar; modo `rspnolink`) / `KESTREL_RSPJIT_NOVECMEM=1`
(A/B: LWC2/SWC2 vuelven al CALL) / `KESTREL_RSPJIT_NOVECMOVE=1` (A/B: MFC2/CFC2/MTC2/CTC2 igual) / `KESTREL_RSPJIT_NOVECPACK=1` (A/B: LPV/LUV/LRV vuelven al CALL) / `KESTREL_RSPJIT_WAYS=<n>`
(imagenes de microcodigo cacheadas, por defecto 16) / `KESTREL_RSPJIT_NEWWAY=<n>`
(trozos de 8 B de IMEM que justifican estrenar imagen, por defecto 8) · fuzz diferencial de la VU:
`--rspfuzz N` (escalar vs SSE) y `--rspjitfuzz N` (VU en linea del dynarec vs interprete) · `KESTREL_NORSPSSE=1` (VU escalar en vez de SSE4.1) ·
`KESTREL_VIDEO=1` · `KESTREL_VIDEO_TEST` · `KESTREL_FAULTSTOP=1` (halt on a guest fault with
the RCP event ring intact) · `KESTREL_WATCHP=<phys>` (store watchpoint hooked in the D-cache;
bus-level `KESTREL_WATCH` misses cacheable CPU stores) · `KESTREL_EVDUMP=<n>` ·
`KESTREL_DPSYNCLOG=1` (camino del RDP entero: direccion de cada SYNC_FULL retirado,
`[dpkick]` por cada arranque del command processor y `[dpwr]` por cada escritura a un
registro DPC con el estado antes de aplicarla -- con esta traza se vio que Perfect Dark
perdia el FIFO al congelar el RDP) · `KESTREL_RSPTRACE=1` (KICK y FIN de cada tarea del
RSP: cabecera OSTask de DMEM 0xFC0, PC del BREAK, ciclos, ventana DPC) ·
`KESTREL_RSPHANG=1` (si el RSP agota el presupuesto: OSTask, los 32 GPR y +-8 instrucciones
de IMEM alrededor del PC) ·
`KESTREL_GPCPROF=<topN>` (perfil por PC de INVITADO del dynarec, muestreado por TIEMPO -- una
muestra cada 1024 ops retiradas, no por entrada al bloque, que sesga hacia los bloques cortos --
y con las 12 instrucciones de cada sitio desensambladas. Con el se vio que el 65,6 % del tiempo
de invitado de Perfect Dark cae en el hilo ocioso de libultra) · `[ociosoquien]` dentro de
`KESTREL_JIT_STATS` (reparto de ese ocio segun quien trabajaba: nadie / solo RSP / solo RDP /
los dos; en PD sale 98,2 % solo RSP) · `KESTREL_RSPPROF=<topN>` (perfil de ranura de IMEM del
microcodigo; solo cuenta el camino del interprete, asi que pide `KESTREL_RSPJIT=0`. Saca ademas
`[rspgiro]`: en que instruccion gira el microcodigo, cuantos ciclos y el volcado de IMEM
alrededor) · `KESTREL_RSPSHOW=<n>` (las n primeras vueltas saltadas por `Rsp::idleSkip`, con PC,
valor leido y registros) · `KESTREL_RSPTASKS=1` (reparto de tareas y ciclos del RSP por
`OSTask.type`) · `KESTREL_PARKLOG=1` (una linea por aparcamiento del RSP con `until`, tope, por
donde salio y el salto; con ella se vio que 38 de 38 salian por el tope del regulador, ver
STATUS 2026-09-23 (b))

**Bisecar el enlace de bloques y el regulador** (todos A/B, sin efecto cuando no se ponen):
`KESTREL_JIT_NOTLBLINK=1` (no enlazar bloques cuyo destino sale de una pagina mapeada por TLB
-- Perfect Dark ejecuta desde `0x70000000`, y el enlace ahi vale ~4x) · `KESTREL_JIT_NOTLBSTATIC=1`
(solo la ITC, sin destino estatico, en rutas TLB) · `KESTREL_JIT_NOTLBXPAGE=1` (volver a exigir
que el destino de un enlace TLB caiga en el MISMO marco de 4 KB que la entrada del bloque; de
fabrica se resuelve por `tlbProbePhys`, y como PD ejecuta desde `0x70000000` esa restriccion
dejaba sin enlazar cualquier JAL: 1,28 M de salidas lentas directas por corrida, -12 % de pared
al quitarla) · `KESTREL_JIT_NOPREARM=1` (el driver vuelve a entrar al primer bloque de la cadena
por el trampolin en vez de llamar a `jitReenterProceed` directo; -3,7 % de pared al quitarlo) ·
`KESTREL_JIT_NORSPGUARD=1` (quita del camino rapido la guarda "hay tarea de RSP en vuelo".
MEDIDO 2026-09-03: sigue haciendo falta -- sin ella PD cuelga 1 de cada 16 arranques y SM64 emite
1804 campos VI por 300 intercambios en vez de 1024, o sea la CPU gasta lo ganado girando.
Desde 2026-09-17 solo importa en Lockstep: en Threaded con plazos la guarda ya no esta, la barrera
del SP acota en tiempo de invitado) · `KESTREL_JIT_RSPGUARD=1` (vuelve a poner esa guarda en Threaded,
para bisecar) ·
`KESTREL_PACESLACK=<n>` (holgura del regulador CPU<->RSP; **DOS defectos** desde el 2026-09-18:
**65536** cuando las barreras de invitado son la autoridad -- Threaded con `SPBARRIER`, `DPBARRIER`
y `RCPDEADLINE` puestas, o sea la configuracion normal -- y **4096 = `jit::kGuardMaxOps`** cuando
alguna de esas escotillas esta apagada y el regulador vuelve a ser el unico freno. Poner la
variable fija las dos. Razon: lo que el hardware no justifica es el ADELANTO EN TIEMPO DE INVITADO,
y con las barreras puestas ese adelanto lo clava `spBarrierWait` en `spBarrierAt()` en cada retiro,
holgura aparte; entonces la holgura solo decide cada cuanto interviene el freno del ANFITRION. Ver
el comentario largo sobre `kPaceSlack`/`paceSlack()` en `src/core/memory.cpp`. 1 M sigue descartado:
es el valor que descarrilaba Perfect Dark 1 de cada 8 arranques) · `KESTREL_PACEGRAIN=<n>` (grano del PERMISO que devuelve el regulador, por defecto 1024) · `KESTREL_PACEASK=<n>` (cada cuantas ops de invitado le PREGUNTA `System::stepCpu` al regulador tras un bloque JIT; de fabrica **1024**, `=0` = tras cada bloque, que es como estaba hasta el 2026-09-18. Preguntar cuesta leer `rspBusy`, `rsp.cyclesRun` y `rdpBusy`, tres lineas que los workers reescriben sin parar, y quien acota el adelanto en tiempo de invitado es la barrera del SP, no esto. Barrido intercalado, minimos de 4-6: PD -2,5 %, SM64 -1,4 %, junkrunner64 -1,1 %, DK64 -0,3 %; meseta desde 1024, 8192 y "casi nunca" empatan. Mismo md5 en los cuatro).

**Python**: `scripts/validate.py` pide numpy y el python de MSYS (`/c/msys64/clang64/bin/python`,
el primero del PATH cuando se exporta clang64) NO lo tiene. Usar siempre el de Windows,
`PY` de `scripts/local.env` (plantilla `scripts/local.env.example`), que cargan
`scripts/gate_all.sh`, `gate_gpurdp.sh` y demas via `scripts/localenv.sh`.

**RCP enhebrado, semantica y biseccion**: el consumidor del FIFO del RDP NO lee los
comandos de la RDRAM viva sino de una **instantanea** que el productor copia al encolar el
tramo (`Memory::rdpSnapshot`, OCHO buffers indexados por generacion de buffer de
comandos; `KESTREL_RDPGENS=<2..8>`, 2 = los dos alternos historicos). El productor ya habia escrito esos bytes antes del kick, o sea que leerlos en el
kick es un instante de lectura que el hardware tambien puede elegir; dentro de una generacion
protege el control de flujo del propio juego (DPC_CURRENT) y entre generaciones el buffer
alterno. Solo se redirigen los COMANDOS: pixeles, texturas y TLUT siguen leyendo RDRAM viva.
Sin esto Perfect Dark descarrila 3 de cada 4 tandas (ver `docs/PD-DERAIL.md`).
Dos generaciones NO bastan: si el productor se adelanta dos buffers, la tercera copia
reescribe comandos que el rasterizador aun no ha leido y el invitado acaba ejecutando datos
(bug #2 de junkrunner64, ver `docs/history/STATUS-2026.md` 2026-09-18). Al instalar un START fresco se
coge la generacion LIBRE mas baja; si no hubiera ninguna se drena (lento pero correcto) y
`[dpgen]` cuenta esos drenados forzosos, que en junkrunner64 son 0-2 por corrida. `KESTREL_RDPDRAIN=1` recupera el drenado del RDP en cada START fresco, que fue
la primera cura -- SOLO para bisecar: medido cuesta 13-15 % de pared y aleja la fidelidad del
oraculo lockstep · `KESTREL_SYNCRDP=1` / `KESTREL_SYNCRSP=1` dejan uno de los dos
workers en su hilo y el otro sincrono, para bisecar de quien es una corrupcion.

**Quien escribio esto** (caros, solo para depurar): `KESTREL_WRTAG=1` mantiene un tag de
ultimo escritor por bloque de 16 B de RDRAM (CPU-uncached / D-cache / SP-DMA / PI-DMA /
SI-DMA / RDP) con el PC del guest (SP-DMA: `0x04001000|pc` del RSP), lo imprime en el volcado de fallo, se consulta en vivo por MCP (`mem.wrtag` / `mem_wrtag(addr, length, group='' | 'who' | 'pc')`; agrupado barre 8 MiB en unos cientos de tramos; el RDP solo se marca con SoftRDP, `KESTREL_GPURDP=0`), y chiva (`[fifo!]`)
cualquier escritura dentro del FIFO del RDP aun sin consumir (el volcado de una linea de D$ solo
cuenta si CAMBIA bytes dentro de la ventana), y `[dirty!]` cuando un DMA del SP escribe RDRAM
bajo una linea que la D$ de la CPU tiene sucia (fallo de coherencia independiente del ritmo del
RDP), y `[stale!]` cuando un DMA del SP o una carga de textura del RDP (LOAD_TILE/BLOCK) LEE RDRAM
bajo una linea sucia y distinta en la D$ (falta un writeback antes del DMA: en consola sale o no
segun cuando se expulse la linea) · `KESTREL_SPDMACHK=1` (con `KESTREL_RSPJIT=0`): kestrel hace
cada DMA del SP de golpe y la consola en muchos ciclos con el RSP corriendo; avisa `[spdma!]`
cuando el microcodigo lee o escribe DMEM dentro de un DMA aun en vuelo (sin leer SP_DMA_BUSY /
SP_STATUS desde que lo lanzo y con menos ciclos pasados de los que tarda: 16 + bytes/8 + 2 por
fila) · `tools/rdpcap.py ROM OUTDIR` graba un cuadro RDP y la RDRAM entera para reproducirlo en
consola (kestrel64-sdk demo 111_rdpreplay) · `KESTREL_RDPVALID=<n>` valida el stream RDP contra los cuelgues/corrupciones conocidos del
HW (triangulo en COPY/FILL, LOAD de 4bpp, falta de SYNC_*: SYNC_TILE si se reconfigura una
tile que usa una primitiva texturizada o un LOAD, SYNC_LOAD si se carga sobre palabras de TMEM
que lee una primitiva pendiente; reglas de rdpq_debug de libdragon), vuelca los 24 comandos previos al
aviso n y los saltos del puntero de lectura · `KESTREL_RDPMODES=1` imprime una vez cada valor
distinto de los comandos de estado (modos, combinador, imagenes, tile, colores): diff entre dos
programas que deberian pintar igual · `[rdp!]` (siempre) avisa de un comando cortado entre dos
buffers DPC, que en HW cuelga el RDP; `[rdp] HW hazard` (siempre, una vez) avisa de una
escritura de DPC_START/DPC_END mientras el RDP ejecuta un SYNC_FULL, que en HW cuelga el RDP
(DPC_STATUS 0x740, CURRENT parado a mitad de comando); `KESTREL_RDP_STRICT=1` ademas congela
el RDP como la consola (START/END ignorados, STATUS fijo, sin MI_DP) ·
`KESTREL_RDPTRACE=<n>` imprime los n primeros comandos RDP con su direccion, para casarlos con
el volcado de una pantalla de panico; `KESTREL_SPLITLOG=1` lista ademas los cortes dentro del
mismo buffer · `KESTREL_RDPGUARD=<lo>:<hi>`
chiva cualquier escritura del RDP a RDRAM en ese rango fisico · `KESTREL_CIFLOOR=<phys>`
baja el suelo por debajo del cual un SET_COLOR_IMAGE se considera basura (por defecto los
vectores de excepcion).

**Canarios de corrupcion** (caros, solo para depurar): `KESTREL_CODEWATCH=<n>` compara cada n
campos el codigo del guest contra una copia de referencia y dice el primer byte que cambio
(`_LO`/`_HI` acotan el rango fisico, `_AFTER` retrasa el armado) · `KESTREL_DMAGUARD=<lo>:<hi>`
chiva cualquier DMA del SP que escriba dentro de ese rango fisico · `KESTREL_REGCHK=1` hace que
el JIT compruebe los registros contra el interprete · `KESTREL_EXCODD=<n>` vuelca contexto y los 32
GPR en las <n> primeras excepciones IMPOSIBLES en un juego sano -- instruccion reservada,
coprocesador no usable, error de direccion, y tambien TLBL/TLBS cuando el TLB no tiene NI UNA
entrada valida (ahi no es paginacion, es puntero salvaje) · `KESTREL_GUESTTHREADS=1` anade el volcado de OSThread
al latido del watchdog.

La ventana del emulador lleva **barra de menu nativa con el catalogo entero de opciones**,
el mismo que el lanzador (`docs/LAUNCHER.md`). Fuente unica = `tools/launcher/options.py`;
al tocarla hay que **`python tools/gen_optdefs.py`** (regenera `src/ui/optdefs.cpp`, que NO
se edita a mano). Lo que se puede cambiar en marcha vive en `src/core/runtime.hpp`, sembrado
del entorno por `rt::initFromEnv()` para que lote y gates sean bit-identicos a antes; el
resto se guarda en `profile.json` y el emulador se relanza a si mismo.

Producto (ver `docs/LAUNCHER.md`): `KESTREL_OC` / `KESTREL_OC_CPU` / `KESTREL_OC_RSP` /
`KESTREL_OC_RDRAM` (multiplicadores de reloj por dominio) · `KESTREL_WINSCALE=N` /
`KESTREL_WINSIZE=WxH` / `KESTREL_FULLSCREEN=1` (presentacion; el guest sigue en 320x240) ·
`KESTREL_PAD1=<fichero>` (mapa de mando; sin fichero, teclado de siempre). Todo esto lo
escribe el lanzador grafico `tools/launcher/run_launcher.cmd`.

## Añadidas 2026-10-23 (existían en código sin documentar aquí)

- `KESTREL_CACHECOST=1|on` — ALIAS que activa los costes de cache del modelo `phys` calibrado en consola (`97_cachebench`, 2026-12-10): fallo de I$ 43,67 ciclos, fallo de D$ 34,51 (+32 si expulsa una linea sucia, 66,5 en total) y lectura sin cache 32,50. NO existe ya un segundo modelo plano de 60 ciclos. Un numero (`KESTREL_CACHECOST=44`) fija ese coste en ciclos (decimales admitidos) para I, D y sin cache, sin victima sucia (modo antiguo a mano). Default 0 = fallos gratis (CPI plano de 1,4, rapido; no es un modo de medida). Obligatorio para medir el port PSX; para medir el CPI fisico completo usar `phys` (`KESTREL_CPI=1.0 KESTREL_CACHECOST=1 KESTREL_FPUCOST=block KESTREL_MULDIVCOST=1 KESTREL_INTERLOCK=on`, con CPI 1,0 el `97_cachebench` mide alu 1,04 como la consola). Detalle: `docs/STATUS.md` (Modelo de ciclos).
- `KESTREL_RDPCOST_Z=0` — apaga la sombra de z del paseo solo-coste del RDP (los pixeles vuelven a cobrarse todos como escritos). Default 1: la sombra se aprende de los FILL de 16 bits y del propio Z_UPD, y no viaja en los savestates.
- `KESTREL_RSP_TIMING=1` — modelo de ciclos del pipeline RSP; `profile_rsp metric=cycles|stalls` y `rsp_registers().timing` por MCP.
- `KESTREL_TELEMETRY_PORT` — lo lee solo el puente Python `tools/mcp/kestrel_mcp.py` (y los smoke `dbg_smoke.py`/`debugger_smoke.py`), default 9128. El emulador NO la lee: su puerto se fija con `--port <n>` (`src/main.cpp`, default 9128).
- `KESTREL_USB=1` — USB del SummerCart64 (registros USB_*, salida de depuracion del homebrew); se lee por MCP `usb.log` y en el panel USB del depurador. Ver `docs/DEBUGGER.md`.
- `KESTREL_DEBUGGER=1` (o `--debugger`) — abre la ventana del depurador al arrancar. Menu Depurar > Depurador... la abre en marcha.
- `KESTREL_DEBUGGER_SHOT=<ruta.bmp>` — la ventana del depurador vuelca su backbuffer a los 180 cuadros (pruebas sin pantalla, `scripts/debugger_smoke.py`).

## Capturas (2026-10-30, `src/video/capture.{hpp,cpp}`)

- `KESTREL_CAPTURE_DIR=<carpeta>` — destino de fotos y videos sin ruta. Por defecto
  `%USERPROFILE%\Pictures\kestrel64` (PNG) y `%USERPROFILE%\Videos\kestrel64` (MP4/AVI), nombre
  `<rom>_<AAAAMMDD>_<HHMMSS>.png/.mp4/.avi`.
- `KESTREL_RECORD=<fichero.mp4|.avi>` (vacio o `1` = carpeta por defecto, MP4) — graba video desde el
  primer campo, para ejecuciones sin ventana; se cierra al salir. `KESTREL_RECORD_EVERY=N`
  (un cuadro de cada N campos), `KESTREL_RECORD_QUALITY=1..100` (JPEG, 90),
  `KESTREL_RECORD_SCALE=1..4` (ampliacion entera), `KESTREL_RECORD_FORMAT=mp4|avi` (manda
  sobre la extension). MP4 = H.264 + AAC 48 kHz por Media Foundation (Windows; sin ella cae a
  AVI), QUALITY = tasa de bits (0,08..0,40 bits/pixel). AVI = MJPEG + PCM, sin perdidas de
  audio y legible aunque el proceso muera; el MP4 solo es valido si se cierra bien.

## Juego en red (2026-10-30, `src/net/netplay.{hpp,cpp}`)

- `KESTREL_NETPLAY_HOST=<puerto>` — abre partida al arrancar, escuchando en todas las
  interfaces (6464 si vale 0). Sin rele intenta abrir ese puerto en el router por UPnP
  (status `publicAddr` = IP publica:puerto).
- `KESTREL_NETPLAY_RELAY=<rele[:puerto]>` — con HOST: abre ademas sala en un rele
  (`kestrel64 --relay [puerto]`, 6465 por defecto) y los invitados entran por el sin abrir
  puertos. Tambien rellena el campo "con rele" del dialogo Red.
- `KESTREL_NETPLAY_UPNP=0` — no intentar abrir el puerto por UPnP.
- `KESTREL_NETPLAY_JOIN=<host:puerto | rele[:puerto]/SALA>` — se une al arrancar, directo o
  por la sala de un rele. Misma ROM (hash) y misma version de protocolo, si no el anfitrion
  rechaza.
- `KESTREL_NETPLAY_DELAY=N` (2, max 30) — retardo de entrada en campos que fija el
  anfitrion: margen de la red antes de que una maquina tenga que esperar. ~1 campo por cada
  16 ms de ida y vuelta.
- `KESTREL_SPLIT_UPSCALE=N` (4; 0 = no tocar) — con pantalla partida GPU-RDP sube en caliente
  su escalado interno a N mientras dura (el trozo propio se amplia a toda la ventana) y al
  volver a pantalla completa recupera el de arranque.
- `KESTREL_GPURDP_HISYNC=1` (apagado) — con escalado interno de GPU-RDP, desactiva el modo
  sombra (CPU pinta la 1x, GPU solo la copia de alta, asincrona) y vuelve al camino anterior:
  todo a la GPU con un vaciado sincrono por tramo (SM64 x4 100 intercambios ~6 s -> 13-20 s).
  Solo para A/B. Mismos bytes en la RDRAM.

## Cabecera de homebrew (2026-10-30, `src/core/hbmeta.{hpp,cpp}`)

- `KESTREL_HBPADS=0` — no aplicar los mandos y accesorios que pide la cabecera avanzada
  ("ED", bytes 0x34-0x37). Por defecto mandan sobre el perfil en los puertos con dato.
- `KESTREL_LANG=<xx>` — idioma (ISO 639-1) de los metadatos de homebrew (`[meta.xx]` encima
  de `[meta]`). Por defecto el del sistema, si no `LANG`, si no `en`.

## RDRAM de encendido (2026-11-01)

`KESTREL_RDRAM_FILL=<semilla>` (distinta de 0): la RDRAM arranca con basura pseudoaleatoria (xorshift de esa semilla) en vez de ceros, como la consola, que no la borra. Para reproducir fallos que solo salen en HW por leer memoria sin inicializar (bordes del framebuffer, bufferes de audio). Determinista por semilla. `src/core/memory.cpp` `Memory::reset`.

## Variables sin documentar hasta 2026-11-02 (auditoria de `src/`)

Convencion: salvo que se diga otra cosa, una variable "de presencia" se activa con cualquier valor (incluido `0`); las marcadas "default ON" se apagan con `0`/`off`. Lo que no esta claro en el codigo se marca "sin uso claro".

### Presentacion, ventana y opciones de producto

- `KESTREL_ASPECT=4:3|16:9|estirar|W:H|WxH` — relacion de aspecto de la ventana (default 4:3). Tambien se cambia desde el menu. `src/core/runtime.hpp`.
- `KESTREL_FILTER=nearest|bilinear|sharp|fsr|crt|cel|oleo|a4k` (o su numero) — filtro de escalado/postproceso al presentar. Opcion del lanzador.
- `KESTREL_UPSCALE=1|2|4|8` — escala interna del RDP en GPU-RDP (1 = off). Es el valor de reserva de `KESTREL_GPURDP_UPSCALE`; si falta memoria vuelve a 1x. Opcion del lanzador.
- `KESTREL_THROTTLE=0|1` — limitador de velocidad explicito (0 off, 1 on); gana al automatico.
- `KESTREL_VOLUME=0..100` — volumen de audio.
- `KESTREL_HUD_OFF` — oculta el HUD al presentar.
- `KESTREL_VSYNC=1` — fuerza modo de presentacion FIFO en Vulkan (default MAILBOX/IMMEDIATE).
- `KESTREL_FORCEGDI` — distinto de `0`: fuerza la ruta de presentacion GDI sin Vulkan (solo si no hay contexto GPU-RDP compartido).
- `KESTREL_NOPRESENT=1` — no toca la cola Vulkan al presentar (biseca el coste del present).
- `KESTREL_NOVIDEO` — `0` = quiere ventana; cualquier otro valor fuerza sin ventana. `KESTREL_VIDEO` (ya documentada) la fuerza con ventana.
- `KESTREL_VIDEO_DUMP=<ruta>` — vuelca un BMP de cada fotograma presentado.
- `KESTREL_FXDUMP=<f.ppm>` + `KESTREL_FXDUMP_AT=<n>` — vuelca UNA vez la salida del filtro postfx en el fotograma presentado n (default 300).
- `KESTREL_TVTYPE=pal|ntsc|mpal` (o 0/1/2) — fuerza la region de video.
- `KESTREL_LAUNCHER` — lo pone el lanzador al lanzar el juego, para no contar dos veces la sesion en la ficha del juego.
- `KESTREL_PROFILE=<ruta>` — ruta del `profile.json` (el menu la fija al relanzar).
- `KESTREL_PGO_NAME=<nombre>` — solo en compilacion PGO_GEN: etiqueta del `.profraw`.

### Volcados de framebuffer y texturas

- `KESTREL_FBSEQ=<patron printf>` — un BMP numerado por campo cerrado, en tiempo guest (p. ej. `frame_%05u.bmp`). Complementos: `KESTREL_FBSEQ_EVERY=<n>` (uno de cada n campos, default 1), `KESTREL_FBSEQ_FROM=<campo>` (salta el inicio), `KESTREL_FBSEQ_GUEST=1` (en vez de por campo, vuelca los fotogramas que el guest pide escribiendo N en `0x13FF001C`; N copias; lo usa el port PSX).
- `KESTREL_FBFRAME=1` — con FBDUMP/FBSEQ en modo entrelazado (SERRATE), vuelca el cuadro completo en vez de un campo.
- `KESTREL_VIFILTER=1` — aplica el filtro del VI al volcar con FBDUMP (A/B).
- `KESTREL_TEXFX=scale4x|cel|poster` (o 1/2/3) — mejora de texturas. `KESTREL_TEXDUMP=<dir>` vuelca texturas a `<dir>/<ident ROM>`. `KESTREL_TEXPACK=<dir>` carga un pack de reemplazo. `src/rdp/texpack.cpp`.

### Entrada

- `KESTREL_PAD1..4` (PAD1 ya documentada) y `KESTREL_PADDEV1..4=<dispositivo>` — dispositivo asignado a cada puerto; los nombres se construyen con `%d` (no existe `KESTREL_PAD` suelta ni `KESTREL_PAD4` como caso especial). `src/video/present.cpp`.
- `KESTREL_PADS=1101` — un digito por puerto (0/1): que puertos tienen mando.
- `KESTREL_PADTYPE=0200` — tipo por puerto (0/1 mando, 2 raton; id 0x0200).
- `KESTREL_BUTTONS=<mascara hex>` — mascara fija de botones del jugador 1 cuando no hay ventana (por MCP es preferible `controller_set`).

### Cartucho, RTC, SD y estados

- `KESTREL_RTC=1|0` — reloj del cartucho (canal 4 de joybus); sin la variable, bit 0 de `0x3F` de la cabecera ED.
- `KESTREL_SD=<carpeta|.img>|0` — tarjeta SD del SummerCart64. Default: carpeta de la ROM; `0` la quita.
- `KESTREL_LOADSTATE=<slot>` — carga un savestate al arrancar.
- `KESTREL_HLE_IPL3=1` — fuerza la via antigua de arranque HLE (biseccion). `KESTREL_LLE_IPL3=1` — fuerza ejecutar el IPL3 (LLE). Un IPL3 desconocido va a LLE solo. `src/cpu/cpu_boot.cpp`.
- `KESTREL_PIFBOOTWAIT=0` — quita el plazo de arranque del PIF (solo biseccion).
- `KESTREL_SILOG` — log del desafio PIF/CIC y de SI.

### Paradas, limites y trazas de ejecucion

- `KESTREL_MAXFIELDS=<n>` — para tras n campos de video. `KESTREL_MAXSYNCS=<n>` — para tras n SYNC_FULL del RDP (animaciones que no hacen flip). `KESTREL_STABLE=<insns>[,<checks>]` — para cuando el framebuffer del VI queda identico n comprobaciones tras haber cambiado al menos una vez.
- `KESTREL_HANGDOG=<s>` — guardian: s segundos sin flip de VI (tras al menos uno) provoca volcado y salida. Off por defecto.
- `KESTREL_HALT_UNIMPL` — ante un op desconocido, para y vuelca en vez de lanzar RI (comportamiento antiguo).
- `KESTREL_BP=<addr>` — para cuando pc llega por primera vez a addr. `KESTREL_BPTRACE` — con BP, registra registros en cada paso en vez de parar.
- `KESTREL_PCRING` — anillo de los ultimos 4096 (pc, op) ejecutados, volcado al salir.
- `KESTREL_EXCTAIL` — anillo de las ultimas 40 excepciones, volcado al salir.
- `KESTREL_EXCTRACE=<n>` — sube el tope de la traza de excepciones (default 80).
- `KESTREL_TLBHIST=<n>` — histograma de fallos TLB (refill/invalid/Mod, codigos 1-3) por unidad de 8 KiB de BadVAddr: cada `<n>` fallos vuelca a stderr `[tlbhist] <n> faults, <k> units:` + las 24 unidades mas frecuentes (`va:cuenta`) y reinicia. Para ver si un programa paginado sufre por alcance de la TLB (muchas unidades repartidas) o por pocas paginas calientes.
- `KESTREL_FAULTTRACE` — traza las primeras 24 excepciones que no son Int/Sys, con banco de registros.
- `KESTREL_TRAPRI` — traza excepciones con excCode 10/2/3/11 (RI, TLBL, TLBS, CpU).
- `KESTREL_TRAPWILD` — trampa: salto o fetch a MMIO del RCP (`0xA4000000..0xA4900000`), puntero corrupto; vuelca el rastro de saltos y para.
- `KESTREL_TRAPZERO` — trampa: salto a `nextPc < 0x1000`, una sola vez, con rastro de saltos.
- `KESTREL_TRAPSPREG` — trampa en las escrituras de CPU a registros de SP.
- `KESTREL_NOINT` — suprime la entrega de interrupciones (diagnostico).
- `KESTREL_INTLOG=2` — registra TODAS las interrupciones con instrucciones retiradas y MI (comparar modos linea a linea).
- `KESTREL_STATTRACE` — traza los MTC0 a Status que cambian CU1.
- `KESTREL_JLOG_NOSPIN` — sin uso claro (se lee como bandera en `src/cpu/cpu.cpp`, ligada al registro de saltos).
- `KESTREL_PCLO=<n>`/`KESTREL_PCHI=<n>` — rango decimal de instrucciones retiradas en que se imprimen lineas `[pc]` (ad hoc; fija gpr[14]).
- `KESTREL_PCSAMPLE=<0|0x80000000..>` — muestreo de paginas de pc; un valor >= `0x80000000` desglosa esa pagina instruccion a instruccion.
- `KESTREL_MEMDUMP=<...>` — vuelca palabras guest de RDRAM al llegar al tope de `KESTREL_MAXINSN` (vistas cruda y coherente). Formato del valor: ver `src/cpu/cpu.cpp` (MEMDUMP).
- `KESTREL_THREADSCAN` — en el volcado, escanea estructuras OSThread por su forma (no depende de simbolos).
- `KESTREL_QCHK=<addr>` — vigila el invariante de las colas de hilos de libultra (p. ej. `__osRunQueue`). `KESTREL_QCHKN=<n>` (default 1024 instrucciones) y `KESTREL_QCHKAFTER=<n>` (default 30). `src/core/system.cpp`.
- `KESTREL_SEENADDR=<phys>` — anillo de 24 transiciones de una palabra de RDRAM. `KESTREL_LEAKDUMP` — con SEENADDR, vuelca el anillo si el veredicto xlog contiene "with exception".
- `KESTREL_CODEWATCH_LO=<hex>`/`KESTREL_CODEWATCH_HI=<hex>`/`KESTREL_CODEWATCH_AFTER=<n>` — ajustan `KESTREL_CODEWATCH`: rango fisico vigilado (default `0x8000..0x50000`) e instrucciones retiradas antes de armarse (default 30000000).
- `KESTREL_WATCHLEN=<n>` — longitud vigilada por `KESTREL_WATCH`.
- `KESTREL_FIELDTRACE=1|2` — una linea `[ft]` por campo (`f= ret= ops=`), comparable por md5 entre ejecuciones; `2` anade `rsp=`/`gclk=` (dependen del host, no valen para diff). `0` o vacio = off.
- `KESTREL_FLIPLOG` — registra cuantos campos de VI costo cada fotograma.
- `KESTREL_VILOG` — log muestreado de lecturas/escrituras de registros VI.
- `KESTREL_AUDIOHOOK=<vaddr>` — vaciado de `n_alAudioFrame` (reproductor de secuencias de un juego): lo sustituye por un retorno vacio. Depuracion.
- `KESTREL_AUDIO_TRACE` — imprime los primeros 12 empujes de AI (`[audio] push #n addr len rate`).
- `KESTREL_ARGDBG` / `KESTREL_FPDBG` / `KESTREL_FPTRACE` — depuracion de FPU: FPDBG es la base; ARGDBG imprime los argumentos FPU (requiere FPDBG); FPTRACE traza excepciones FPU (excCode 15).
- `KESTREL_FPORACLE` — oraculo: compara las rutas rapidas FPU del JIT con el interprete (desactiva el FP en linea del JIT).
- `KESTREL_DCWT` — D-cache en escritura directa (diagnostico).
- `KESTREL_CITRACE` — imprime `[rdp!] SET_COLOR_IMAGE bajo` en cada SET_COLOR_IMAGE (no solo por debajo del suelo). `src/rdp/rdp_cmd.cpp`.

### Coste y reloj guest

- `KESTREL_DCACHECOST=<n|on|off>` / `KESTREL_ICACHECOST=<n|on|off>` — solo SOBRESCRIBEN a mano el coste de fallo de cada cache del modelo calibrado; `0`/`off` = 0, `1`/`on` = valor calibrado (D$ 34,51 + 32 de victima sucia, I$ 43,67), otro numero = ciclos (decimales admitidos, hasta 1024; con numero no se cobra victima sucia salvo `KESTREL_DCWBCOST`). Si faltan, valen `KESTREL_CACHECOST`. Los costes se guardan en 1/16 de ciclo con el resto arrastrado (`stallFrac`, savestate v24).
- `KESTREL_DCWBCOST=<n|on|off>` — ciclos extra por escribir a RDRAM una linea de D$ SUCIA al expulsarla (fallo) o con `CACHE` writeback / writeback-invalidate / create-dirty-exclusive. Por defecto 32 con el modelo calibrado (`1`/`on`), 0 con un numero a mano.
- `KESTREL_ITRACE=<fichero>` — traza de lineas de la I-cache entre `prof.start` y `prof.stop` (interprete, `KESTREL_JIT=0`): cada vez que el fetch pasa a otra linea de 32 bytes apunta `phys >> 5` (u32 LE); al `prof.stop` escribe el fichero. `KESTREL_ITRACE_MAX=<n>` tope de entradas (64 M por defecto). Sirve para simular la I-cache con otra colocacion del codigo sin volver a correr la ROM.
- `KESTREL_UNCACHEDCOST=<n|on|off>` — ciclos por lectura no cacheada (KSEG1); `1`/`on` = 32,50 (calibrado), numero = ciclos (decimales, max 1024). Si falta, vale `KESTREL_CACHECOST`. Default 0.
- `KESTREL_FPUCOST` / `KESTREL_INTERLOCK` / `KESTREL_MULDIVCOST` — coste de FPU / interlocks / mul-div: `stat` cuenta sin cobrar, `0`/`off` apaga, otro valor cobra (FPUCOST admite ademas `block`). Default 0.
- `KESTREL_STALLCLOCK=0|off|vi|cart` — si las esperas cuentan como tiempo guest: `0`/`off` ninguna, `vi` solo VI, `cart` solo plazos PI/SI. Default ambas.
- `KESTREL_RDPCOST=0` — apaga el modelo de coste del RDP (A/B).
- `KESTREL_TMEMSETUP=<gclk>` — coste fijo de carga de TMEM (default 14; 0 = modelo antiguo).
- `KESTREL_RSPBUDGET=<instr>` — tope duro por tarea RSP (default 0: solo avisa y rearma).
- `KESTREL_RSPIDLE=0` — apaga `idleSkip` del RSP (el md5 debe coincidir).
- `KESTREL_IDLEPACE` — default ON; `0` es una prueba (regulador dependiente del host). `src/cpu/jit_run.cpp`.
- `KESTREL_RTC` — ver Cartucho.

### Sincronizacion RCP y enhebrado

Todas en `src/core/rcp_sync.cpp` salvo indicacion; "default ON" se apaga con `0`/`off` (compuertas de biseccion).

- `KESTREL_DPBARRIER` (barrera guest del RDP), `KESTREL_SPBARRIER` (barrera de SP), `KESTREL_RCPDEADLINE` (plazos guest del RCP, solo Threaded), `KESTREL_WRBARRIER` (barrera de escritura CPU->RSP) — default ON.
- `KESTREL_DPGUEST` — default ON; `0` vuelve al modelo host en lecturas de registros DP.
- `KESTREL_DPRDV=1` — default OFF; encuentro CPU-RSP al sondear DPC_CURRENT con una pasada abierta por delante de la CPU.
- `KESTREL_DPSCHED` — traza las planificaciones en tiempo guest (comparables por md5).
- `KESTREL_DPSUBPROF` — tiempo de pared dentro de `rdpSubmit` (`src/core/rcp_rdp.cpp`).
- `KESTREL_EVLOG=1|2` — anillo de eventos RCP (16384); `2` sin eventos RDP; lo vuelca el watchdog.
- `KESTREL_SPRELAUNCH=0` — A/B: siempre se detiene (reaparece el fallo de libdragon).
- `KESTREL_SPSIGQ=<log2>` — cuanto de senales SP (default 14; 0 = exacto).
- `KESTREL_RDPINLINE` — RDP en el hilo de CPU incluso en Threaded (biseccion). `src/core/memory_internal.hpp`.
- `KESTREL_RSPINLINE` — arranca el RSP en linea en el escritor. `src/core/memory_mmio.cpp`.
- `KESTREL_RDVPAUSE=<mascara>` — mascara de PAUSE en los giros (0 default, 15 = comportamiento antiguo). `src/core/rcp_rdp.cpp`.
- `KESTREL_OCC=<us>` — muestreador de solape RSP/RDP (default 200 us).
- `KESTREL_DMAWARN` — aviso opcional de DMA con vectores (16 lineas max; falsos positivos de libdragon).
- `KESTREL_AFFINITY` — solo Windows: fija hilos a nucleos fisicos. OFF por defecto; se activa si existe y no es `0`/`off`.
- `KESTREL_HOSTPROF_OUT=<fichero>` — vuelca el histograma completo. `KESTREL_HOSTPROF_WHO=rdp|rsp` — muestrea el host de ese hilo (opt-in).
- `KESTREL_GPUFLUSHSTAT` — al salir, por que se vacio la cola GPU.

### RSP

- `KESTREL_NOVECFAST` — apaga las cargas vectoriales rapidas (A/B).
- `KESTREL_RSPMIX=<cop2|cop2one|cop2one0|vecld|alu1|alu|nop|scald>` + `KESTREL_RSPMIXFN=<hex>` (default `0x0e`, VMADN) + `KESTREL_VUOP=<hex>` — mezcla de ops del microbench de VU (`Rsp::benchVU`, se lanza con `--vubench`).
- `KESTREL_VUSTAT=1` — mezcla de instrucciones RSP; solo con compilacion `-DKESTREL_VUSTAT=1`.

### SoftRDP

- `KESTREL_NOAA`, `KESTREL_NOBLEND`, `KESTREL_NOFILTER`, `KESTREL_NORASTER` — de presencia: apagan antialias, mezcla, filtro; NORASTER omite rasterizar (mide su coste).
- `KESTREL_TRIDBG` — depuracion de triangulos de SoftRDP.
- `KESTREL_RDPOPS=<n>` — histograma de opcodes RDP cada n pasadas DP (default 512; `1` para demos de un solo buffer).

### GPU-RDP (Vulkan)

- `KESTREL_GPURDP_UPSCALE=2|4|8` — escala interna (1 = off; si falta, `KESTREL_UPSCALE`).
- `KESTREL_GPURDP_MINPX=<px>` — reparto CPU/GPU por pasada (default 4096; 0 = todo a GPU).
- `KESTREL_GPURDP_HDMB=<MB>` — tamano del buffer HD (default 64, 1..1024).
- `KESTREL_GPURDP_ALLBAR=1` — barrera entre todas las unidades (A/B). `KESTREL_GPURDP_NOBATCH=1` — un despacho por primitiva (A/B). `KESTREL_GPURDP_FILLLIN=1` — relleno lineal (A/B).
- `KESTREL_GPURDP_GPUTIME=1` — marcas de tiempo GPU por vaciado.
- `KESTREL_GPURDP_LOCAL=1` — gemelos DEVICE_LOCAL (fase 5).
- `KESTREL_GPURDP_PIPECACHE=<fichero>` — `VkPipelineCache` de tri/tri_hd en disco (defecto
  `%LOCALAPPDATA%\kestrel64\gpurdp-pipelines.bin`; `0` lo apaga). Con la cache del driver fria
  compilar los shaders cuesta ~60 s en una RX 570; la ventana espera a GPU-RDP mientras arranca
  (hasta 5 min, con aviso cada 5 s) en vez de rendirse a los 15 s sin imagen.
- `KESTREL_GPURDP_SPIN=1` — espera de fence por giro en vez de dormir.

### JIT de CPU (biseccion y diagnostico)

Todas `KESTREL_JIT_*`; `1` desactiva la parte indicada salvo que se diga otra cosa.

- `NOALU64`, `NOBRANCH`, `NOJMP`, `NOCOP0`, `NODIV`, `NOC0INLINE`, `NOREGCACHE`, `NOSMC`, `NOXPAGE`, `NOFAST` (via rapida del prologo), `NOFPINLINE` — A/B por parte del compilador.
- `NOFASTMEM=<mascara>` — 1=LW 2=SW 4=los stores lo hacen todo 8=LWC1 16=SWC1 32=otras cargas int 64=otros stores 128=LDC1/SDC1.
- `NOTRAPALU=<n>` — 0 ADDI+ADD/SUB (default), 1 ninguno, 2 solo ADDI, 3 solo ADD/SUB.
- `BRDIFF` — compara bloques de rama ALU puros con el interprete. `BRDIFF_PHYS=0x..` — fuerza ese bloque. `BRSEL=<mascara>` — clases de rama: 1 BEQ/BNE, 2 BLEZ/BGTZ/REGIMM, 4 likely, 8 J/JAL, 16 JR/JALR (default todas).
- `DIFF` — compara bloques sin memoria ni ramas. `DIFFGO` — no parar ante un desacuerdo.
- `DUMP=<fichero>` — vuelca bloques calientes con opcodes MIPS + x86. `DUMPSEL=<phys>[,..]` — limita a esas direcciones.
- `PCCHK` — comprueba que pc sea extension de signo (modo 32 bits). `REGCHK=<gpr>`, `REGCHK_FROM`, `REGCHK_VAL` — lo mismo para un gpr concreto (`src/cpu/jit_run.cpp`).
- `SMOKE` — autotest del JIT al arrancar (`src/main.cpp`).
- `KESTREL_BRFAIL` — imprime los primeros 200 lideres de rama que el JIT no absorbe.

Nombres que aparecen en comentarios o en el catalogo del lanzador pero que ningun codigo de `src/` lee (no son variables vivas): `KESTREL_DMAGRAIN` (comentario "probado y descartado" en `rsp.cpp`), `KESTREL_FPU` (errata de `KESTREL_FPUCOST`), `KESTREL_JIT_LINK` (comentario; el enlace de bloques ya es fijo, ver `KESTREL_JIT_NOLINK`), `KESTREL_SSAA` (quitada del menu y del lanzador). `KESTREL_NO` y `KESTREL_X` son solo prefijo/comentario. Retiradas el 2026-11-02 por ser depuracion con direcciones fijas de una biseccion vieja: `KESTREL_DIS`, `KESTREL_HDUMP`, `KESTREL_HUFT`, `KESTREL_UNARMED`, `KESTREL_SEENFIND`, `KESTREL_JIT_ONLY1`.

## Red por el USB del flashcart (NetLib)

`KESTREL_NET=host:puerto` (o `--net host:puerto`) — pone el USB del SummerCart64 emulado en un socket UDP y habla el protocolo de N64-NetLib con el servidor de esa direccion. Apagado de fabrica: sin la variable no se crea nada y el cartucho se comporta como antes. Con ella el SC64 existe aunque `KESTREL_SD=0`. Ver `docs/FLASHCART-SD.md`, seccion "USB y red". · `KESTREL_NET_BIND=<puerto>` — puerto UDP local (0 = el que asigne el sistema, por defecto). · `KESTREL_NET_RESEND=1` — reenvia los paquetes fiables de la consola sin ack tras 1 s, hasta 5 envios (el cliente de PC real no lo hace). · `KESTREL_NET_LOG=1` — avisa de latidos, paquetes malformados y descartes, y al salir imprime un resumen de contadores (`[net] fin: ...`).
