# SummerCart64 + tarjeta SD

Homebrew que usa **libcart** (ports PSX, reproductores, cargadores) busca un flashcart con
tarjeta SD. kestrel64 emula el **SummerCart64 v2** en la parte que libcart necesita, y por
defecto la tarjeta es **la carpeta donde esta la ROM**: el juego ve en la raiz de la SD los
ficheros que tiene al lado (p.ej. `ISS98/STREAM.BIN` junto a `iss98.z64`).

```
(sin variable)         tarjeta = carpeta de la ROM
KESTREL_SD=<carpeta>   otra carpeta del host vista como FAT32
KESTREL_SD=<fichero>   imagen de tarjeta (.img); lectura/escritura
KESTREL_SD=0           sin flashcart
```

Un juego que no abre la llave del SC64 no nota nada: los registros no responden y no se lee
nada del disco. La carpeta se recorre la primera vez que el juego inicia la tarjeta.

- **Carpeta**: se genera al vuelo un volumen FAT32 (sectores de 512 B, clusters de 4 KiB,
  nombres largos LFN, subcarpetas, sin MBR). No se copia nada: cada sector de datos se lee
  del fichero del host cuando se pide. Las escrituras del juego van a una capa en memoria y
  se pierden al cerrar. Ficheros de mas de 4 GiB se omiten (no caben en FAT32). El arbol es
  el del momento del montaje.
- **Imagen**: se abre `r+b` (o `rb` si es de solo lectura) y se lee/escribe tal cual.

Ejemplo (port PSX): `kestrel64.exe --run test_roms/psx/out/iss98.z64` encuentra
`ISS98/STREAM.BIN` y `ISS98/CDDA.BIN` sin configurar nada.

Limite: el estado del SC64 (llave, sector, buffer) no viaja en los savestates.

## Lo que se emula

Registros en `0x1FFF0000` (protocolo del firmware SC64 v2, tal como lo usa libcart):

| Dir | Lectura | Escritura |
|-----|---------|-----------|
| +0x00 | STATUS (bit 30 = error; nunca BUSY) | COMMAND |
| +0x04 | DATA0 | DATA0 |
| +0x08 | DATA1 | DATA1 |
| +0x0C | IDENTIFIER `SCv2` | - |
| +0x10 | - | KEY |

- Llave: `0`, `_UNL`, `OCK_` abre; `0xFFFFFFFF` cierra. Cerrado, solo KEY escucha; el resto
  del rango 0x1FD00000+ se queda como sin flashcart.
- Comandos: `c`/`C` (config; solo `ROM_WRITE` tiene efecto, `DD_MODE` y `SAVE_TYPE` dan 0),
  `i` (SD op: deinit, init, status, info, byteswap on/off), `I` (sector), `s`/`S` (leer/escribir
  N sectores hacia/desde el buffer `0x1FFE0000` de 8 KiB o la SDRAM `0x10000000`).
- La SDRAM es la propia ROM, que con `ROM_WRITE` crece a 64 MiB y el DMA del PI escribe en
  ella (`cart_card_rd_cart` deja ahi los sectores).
- Los comandos terminan en el acto (STATUS nunca muestra BUSY): instante valido para el HW,
  el software sondea hasta que baja.

Codigo: `src/core/sdcard.hpp` (tarjeta: imagen o FAT32 virtual), `Memory::sc*` y
`attachSdCard` en `src/core/memory.cpp` (registros, comandos, ramales en
`cartRead`/`cartWrite`/`piDma`).

## USB y red (NetLib)

El SC64 emulado tambien tiene el USB. Sin red, `USB_WRITE` ('M') guarda los paquetes (orden
`usb.log`, `KESTREL_USB=1` para el texto) y `USB_READ_STATUS` ('u') dice "nada pendiente".
Con `--net host:puerto` (o `KESTREL_NET`) el USB se une a un socket UDP y kestrel64 hace de
**cliente de PC de N64-NetLib** (github.com/buu342/N64-NetLib, WTFPL):

```
ROM --USB tipo 0x27--> kestrel64 --UDP--> servidor NetLib
ROM <--'u' + 'm'------ kestrel64 <--UDP-- servidor NetLib
```

- Consola -> PC: un `USB_WRITE` de tipo `0x27` es un paquete NetLib (cabecera "NLP" de 18 bytes +
  datos). kestrel64 le pone numero de secuencia, ack y mapa de acks (estado de secuencia como el
  `UDPHandler` del cliente real: numeros de 16 bits con vuelta, 16 acks por paquete, historial
  de 18, ack explicito con un paquete de tipo 0) y lo manda por UDP. El tipo `0x05` (latido de
  UNFLoader: protocolo 2, latido 1) se lee y se anota; el texto (tipo 1) sigue yendo a `usb.log`.
- PC -> consola: cada datagrama NetLib nuevo entra en una cola (1024 paquetes). `USB_READ_STATUS`
  ('u') devuelve `DATA0` = tipo (bits 7..0; bit 31 = ocupado, nunca) y `DATA1` = longitud, como lo
  decodifica la libreria USB de UNFLoader; `USB_READ` ('m', `DATA0` = direccion, `DATA1` = bytes)
  copia el paquete al buffer de 8 KiB o a la SDRAM y lo saca de la cola. Un duplicado fiable, un
  paquete malformado o de version mayor que 1 no llegan a la consola.
- Solo habla con la direccion del servidor (el resto de datagramas se ignoran). Los paquetes
  "S64" del navegador de servidores no se tocan.
- Dos diferencias con el cliente real, ambas locales: un paquete NO fiable no toca el estado de
  secuencia (la wiki de NetLib lo manda; el cliente real si lo toca), y el reenvio de lo fiable que
  manda la consola es opcional (`KESTREL_NET_RESEND=1`; el cliente real no reenvia nada en juego).
- Coste: apagado = un puntero nulo comprobado en los comandos 'M', 'u' y 'm'. Encendido, cada
  `USB_READ_STATUS` hace un `recvfrom` sin bloqueo.

Codigo: `src/core/cartnet.{hpp,cpp}` y los ramales en `Memory::scCommand`. Prueba con varias
instancias: `kestrel64-sdk/tools/k64netsim.py` (guia `docs/NET.md` del SDK).
Limite: la cola y los numeros de secuencia no viajan en los savestates.
