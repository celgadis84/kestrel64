# HW-GAPS — fallos de la consola real que kestrel64 no reproduce

Consola de referencia: N64 + Expansion Pak (8 MB) + flashcart EverDrive-64 con SD. Segundo oraculo:
ares (fork congelado, solo se ejecuta). Por entrada: que hace HW/ares, que hace kestrel, ROM
afectada y donde se arregla en kestrel. (Repo publico: ROMs comerciales solo por alias.)

## 2026-12-11 — port PSX del SDK, juego de lucha (bench "TK3")

Fallos en HW: texturas CI del pool con rayas horizontales (fondo de menu y de pelea), musica
ralentizada, un Start en la intro avanza varias pantallas.

**ares no puede reproducir ninguno.** ares no emula ningun flashcart (ni EverDrive, ni SC64,
ni 64drive; solo ISViewer). La ROM es imagen partida (`K64PSXD2`): peliculas y musica XA estan en
un fichero de la SD. Sin tarjeta, el juego se para en la primera lectura de SD (pelicula de
intro) y no voltea nunca (pantalla negra). kestrel con `KESTREL_SD=0` hace exactamente lo mismo
(`[psx] disc: SD read failed`, `flips 0` hasta el campo 512), asi que ares y kestrel coinciden.
Sin SD no se llega a ningun fallo.

- La build de ares de octubre (`ares.exe`) da negro a 40 s, coherente con lo anterior.
- La build de ares de junio (`ares_no_mcp.exe`) entra en panico en el campo PSX 0: `aot: no code for
  guest a000dfac ... ra 40019464`. HW y kestrel pasan de ahi, asi que es un fallo de ese ares viejo.
  No sirve de oraculo para el port PSX.

## GAP-1: modelo de flashcart — kestrel emula SummerCart64 y la consola usa EverDrive-64

- **HW:** EverDrive-64 (V1-V3). En el SDK (`src/hal/sd.c`, libcart), la lectura va de la tarjeta a
  la SDRAM del cartucho por la transferencia propia del ED, sondeando sus registros, y luego de la
  SDRAM a la RDRAM por DMA PI (granularidad 2 KiB). La latencia y la velocidad son las del EverDrive.
- **kestrel:** solo SummerCart64 (`src/core/memory.hpp` `sc*`, `src/core/sdcard.hpp`,
  `memory_cart.cpp::attachSdCard`). La tarjeta responde practicamente al instante. **El driver
  EverDrive de libcart no se ejecuta nunca en kestrel.**
- **ROMs afectadas:** todos los ports PSX con disco partido (el juego de lucha, el de snowboard y
  el RPG). Son justo los caminos donde la consola falla y kestrel no:
  - musica XA leida de la SD, ralentizada;
  - la tercera pelicula del juego de snowboard se cuelga;
  - el Start de la intro, que corre mientras se leen las peliculas.

  Las rayas del pool quiza no tengan relacion, porque el pool esta en la ROM. La build del
  2026-11-05 que se colgo en la pantalla VS en consola fue la primera con `PSX_SD_ASYNC` (nota en
  `private/ports/psx/n64/disc.c` del SDK).
- **Arreglo en kestrel (no es pequeno):**
  1. Emular los registros EverDrive-64 que usa libcart (bloque `ED_*` en 0x08040000+: ID/version,
     puerto SPI/SD, DMA de la tarjeta a la SDRAM, bit de ocupado), con un selector
     `KESTREL_SD_CART=ed64|sc64`. Defecto `ed64`, que es el hardware del usuario.
  2. Coste realista: unos MB/s de la tarjeta a la SDRAM y latencia por comando, cobrados como
     tiempo de ocupado en el registro de estado del ED. Asi el streaming de XA y de peliculas va por
     detras igual que en la consola.

  Aqui kestrel debe ser mas fiel que ares, que no tiene flashcart. Hasta entonces, ningun
  emulador ve los fallos que dependen del tiempo de la SD.

## Pendiente (usuario 2026-12-16, para despues del DM de Unreal): ROM de ajuste de tiempos

ROM propia que mida en consola los tiempos de RSP, RDP y contencion de RDRAM, como 97_cachebench hizo
con la cache de CPU (commit d0cd1c6), para calibrar kestrel64 con esas cifras. Dato de partida, DM de
Unreal: RSP 13,9 ms/cuadro en el emulador (3 bots, 2026-12-08) frente a 31-33 ms en el perfhud de
consola; no es la misma escena ni el mismo build. Sin empezar.
