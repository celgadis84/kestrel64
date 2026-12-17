// kestrel64 — USB del flashcart emulado <-> UDP, con el protocolo de N64-NetLib.
//
// Hace lo que hace el cliente de PC de NetLib ("NetLib Browser"): lo que la consola escribe por
// USB con el tipo 0x27 sale por UDP hacia el servidor del juego, y lo que llega de ahi por UDP
// entra en la cola de lectura USB de la consola. Una ROM sin tocar que use NetLib (netlib.c +
// la libreria USB de UNFLoader) no nota la diferencia, y un servidor NetLib habla con
// kestrel64 como con el cliente real. El numero de secuencia, los acks y el filtro de
// duplicados viven aqui, igual que en el UDPHandler del cliente: la consola los ignora.
//
// Apagado por defecto: sin `--net host:port` (o KESTREL_NET) no se crea nada y el SummerCart64
// emulado se comporta como antes. Hilo: lo usa solo el hilo de CPU (los comandos del SC64).
// Variables: KESTREL_NET=host:port, KESTREL_NET_BIND=<puerto local UDP> (0 = el que toque),
// KESTREL_NET_RESEND=1 (reenvia lo fiable sin ack tras 1 s, hasta 5 envios; el cliente real no
// lo hace), KESTREL_NET_LOG=1 (eventos y un resumen al salir). Ver docs/FLASHCART-SD.md.
#pragma once
#include "types.hpp"

#include <deque>
#include <string>
#include <vector>

namespace kestrel {

class CartNet {
 public:
  // nullptr si KESTREL_NET no esta puesta o no se puede abrir el socket.
  static auto fromEnv() -> CartNet*;
  ~CartNet();

  // Tipos de dato USB (UNFLoader) que esta clase atiende.
  static constexpr u8 kTypeNetPacket = 0x27;
  static constexpr u8 kTypeHeartbeat = 0x05;
  static auto handles(u32 type) -> bool { return type == kTypeNetPacket || type == kTypeHeartbeat; }

  // Consola -> PC: un paquete USB que el juego acaba de escribir.
  auto fromConsole(u8 type, const u8* data, u32 len) -> void;
  // PC -> consola: atiende el socket y dice si hay un paquete esperando (tipo y longitud).
  auto pending(u8& type, u32& len) -> bool;
  // Saca el paquete que `pending` anuncio.
  auto take(std::vector<u8>& out) -> bool;

  struct Stats {
    u64 udpTx = 0, udpTxBytes = 0, udpRx = 0, udpRxBytes = 0;   // datagramas UDP
    u64 usbTx = 0, usbRx = 0;                                   // paquetes NetLib consola->PC / PC->consola
    u64 dup = 0, bad = 0, resent = 0, acked = 0, qdrop = 0;
  };
  auto stats() const -> const Stats& { return st_; }

 private:
  CartNet() = default;
  struct Tx { std::vector<u8> bytes; u16 seq; u32 sentMs; u8 attempts; };
  auto open(const std::string& host, u16 port) -> bool;
  auto nowMs() const -> u32;
  auto sendPacket(std::vector<u8>& pkt, bool first) -> void;       // pkt = paquete NetLib completo
  auto sendUdp(const std::vector<u8>& pkt) -> void;
  auto service() -> void;                                          // recibe, reenvia
  auto onDatagram(const u8* d, u32 n) -> void;
  auto ackBits() const -> u16;
  auto sendAck() -> void;

  long long sock_ = -1;
  alignas(8) unsigned char dest_[32]{};                            // sockaddr_in del servidor
  int destLen_ = 0;
  u16 localSeq_ = 0, remoteSeq_ = 0;
  std::deque<u16> rxHist_;                                         // fiables recibidos (18 como mucho)
  std::vector<Tx> tx_;                                             // fiables enviados sin ack
  std::deque<std::vector<u8>> toConsole_;
  bool resend_ = false, log_ = false, usbProto_ = false;
  u32 lastLogMs_ = 0;
  Stats st_;
};

}  // namespace kestrel
