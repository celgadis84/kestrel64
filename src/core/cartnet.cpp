// kestrel64 — USB del flashcart <-> UDP con el protocolo N64-NetLib. Ver cartnet.hpp.
//
// Reglas copiadas del codigo de NetLib (cliente de PC, packets.cpp: UDPHandler):
//  - Cabecera de 18 bytes: "NLP", version(1), tipo, flags, seq u16, ack u16, bits u16,
//    destinatarios u32, longitud u16 (todo big endian); paquete entero <= 4096 bytes.
//  - Al enviar un paquete por primera vez: seq = numero local, ack = mayor numero recibido,
//    bits = cuales de los 16 anteriores a `ack` tenemos. Un paquete fiable (flag 1 apagado)
//    consume un numero de secuencia y espera su ack; uno no fiable lleva el numero actual sin
//    consumirlo.
//  - Al recibir: un fiable cuyo numero ya esta entre los 18 ultimos se descarta (y se contesta
//    con un paquete de tipo 0 si pide ack explicito, flag 2); los demas liberan lo que
//    reconocen, suben el numero remoto y, si son fiables, entran en el historial.
//  - Lo que llega del servidor se entrega a la consola tal cual (cabecera incluida: la consola
//    se salta los 6 bytes de secuencia).
// Dos diferencias deliberadas, ambas locales (no se ven en el cable):
//  - Un paquete no fiable no toca el estado de secuencia (la wiki de NetLib lo dice; el codigo
//    del cliente si lo toca y asi "reconoce" un numero que aun no ha recibido).
//  - El cliente real nunca reenvia lo que la consola le manda (solo lo hace el navegador de
//    servidores); aqui es opcional con KESTREL_NET_RESEND=1.
#include "cartnet.hpp"

#include <chrono>
#include <cstdio>
#include <cstring>

#if defined(_WIN32)
  #include <winsock2.h>
  #include <ws2tcpip.h>
  using socklen_t = int;
  static auto closesock(long long s) -> void { closesocket((SOCKET)s); }
#else
  #include <arpa/inet.h>
  #include <fcntl.h>
  #include <netdb.h>
  #include <netinet/in.h>
  #include <sys/socket.h>
  #include <unistd.h>
  static auto closesock(long long s) -> void { ::close((int)s); }
#endif

#if defined(_WIN32)
  #define SK(x) ((SOCKET)(x))
#else
  #define SK(x) ((int)(x))
#endif

namespace kestrel {

namespace {
constexpr u32 kHdr = 18, kMaxPacket = 4096, kHist = 18, kAckBits = 16, kResendMs = 1000, kMaxAttempts = 5;
constexpr usize kQueueMax = 1024;
CartNet* gNet = nullptr;

auto gt(u16 a, u16 b) -> bool { return (a > b && (u32)(a - b) <= 0x8000u) || (a < b && (u32)(b - a) > 0x8000u); }
auto delta(u16 a, u16 b) -> u16 { return (u16)(a - b); }
auto rd16(const u8* p) -> u16 { return (u16)(p[0] << 8 | p[1]); }
auto wr16(u8* p, u16 v) -> void { p[0] = (u8)(v >> 8); p[1] = (u8)v; }

struct Hdr { u8 version, type, flags; u16 seq, ack, bits; u32 rcpt; u16 len; };
auto parse(const u8* d, u32 n, Hdr& h) -> bool {
  if(n < kHdr || d[0] != 'N' || d[1] != 'L' || d[2] != 'P' || d[3] > 1) return false;
  h = Hdr{d[3], d[4], d[5], rd16(d + 6), rd16(d + 8), rd16(d + 10),
          (u32)rd16(d + 12) << 16 | rd16(d + 14), rd16(d + 16)};
  return h.len <= kMaxPacket - kHdr && (u32)h.len <= n - kHdr;
}
auto acks(u16 ack, u16 bits, u16 seq) -> bool {
  if(ack == seq) return true;
  const u16 d = delta(ack, seq);
  return d <= kAckBits && ((bits >> (d - 1)) & 1);
}
}  // namespace

auto CartNet::nowMs() const -> u32 {
  using namespace std::chrono;
  return (u32)duration_cast<milliseconds>(steady_clock::now().time_since_epoch()).count();
}

auto CartNet::fromEnv() -> CartNet* {
  const char* e = std::getenv("KESTREL_NET");
  if(!e || !*e || std::string(e) == "0") return nullptr;
  std::string spec = e, host;
  const auto colon = spec.rfind(':');
  if(colon == std::string::npos || colon == 0) { std::fprintf(stderr, "[net] KESTREL_NET='%s': se espera host:puerto\n", e); return nullptr; }
  host = spec.substr(0, colon);
  const int port = std::atoi(spec.c_str() + colon + 1);
  if(port < 1 || port > 65535) { std::fprintf(stderr, "[net] puerto invalido en '%s'\n", e); return nullptr; }
  auto* n = new CartNet();
  const char* r = std::getenv("KESTREL_NET_RESEND"); n->resend_ = r && *r && *r != '0';
  const char* l = std::getenv("KESTREL_NET_LOG");    n->log_ = l && *l && *l != '0';
  if(!n->open(host, (u16)port)) { delete n; return nullptr; }
  std::fprintf(stderr, "[net] USB del SummerCart64 <-> UDP %s:%d (NetLib%s)\n", host.c_str(), port, n->resend_ ? ", con reenvio" : "");
  gNet = n;
  if(n->log_) std::atexit([] {
    if(!gNet) return;
    const auto& s = gNet->st_;
    std::fprintf(stderr, "[net] fin: udp tx %llu pkts %llu B, rx %llu pkts %llu B; usb tx %llu rx %llu; dup %llu bad %llu resent %llu acked %llu qdrop %llu\n",
                 (unsigned long long)s.udpTx, (unsigned long long)s.udpTxBytes, (unsigned long long)s.udpRx, (unsigned long long)s.udpRxBytes,
                 (unsigned long long)s.usbTx, (unsigned long long)s.usbRx, (unsigned long long)s.dup, (unsigned long long)s.bad,
                 (unsigned long long)s.resent, (unsigned long long)s.acked, (unsigned long long)s.qdrop);
  });
  return n;
}

CartNet::~CartNet() {
  if(sock_ >= 0) closesock(sock_);
  if(gNet == this) gNet = nullptr;
}

auto CartNet::open(const std::string& host, u16 port) -> bool {
#if defined(_WIN32)
  static const bool wsaOk = [] { WSADATA w; return WSAStartup(MAKEWORD(2, 2), &w) == 0; }();
  if(!wsaOk) { std::fprintf(stderr, "[net] WSAStartup fallo\n"); return false; }
#endif
  addrinfo hints{}, *res = nullptr;
  hints.ai_family = AF_INET;
  hints.ai_socktype = SOCK_DGRAM;
  const std::string ps = std::to_string(port);
  if(::getaddrinfo(host.c_str(), ps.c_str(), &hints, &res) != 0 || !res) { std::fprintf(stderr, "[net] no se resuelve %s\n", host.c_str()); return false; }
  std::memcpy(dest_, res->ai_addr, (usize)res->ai_addrlen);
  destLen_ = (int)res->ai_addrlen;
  ::freeaddrinfo(res);
  long long s = (long long)::socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
  if(s < 0) { std::fprintf(stderr, "[net] no se pudo crear el socket UDP\n"); return false; }
#if defined(_WIN32)
  u_long nb = 1; ::ioctlsocket((SOCKET)s, FIONBIO, &nb);
  DWORD ret = 0; BOOL off = FALSE;                                 // SIO_UDP_CONNRESET: no queremos el error ICMP
  ::WSAIoctl((SOCKET)s, 0x9800000Cu, &off, sizeof off, nullptr, 0, &ret, nullptr, nullptr);
#else
  ::fcntl(SK(s), F_SETFL, ::fcntl(SK(s), F_GETFL, 0) | O_NONBLOCK);
#endif
  sockaddr_in me{};
  me.sin_family = AF_INET;
  const auto* dst = reinterpret_cast<const sockaddr_in*>(dest_);
  const bool loop = (ntohl(dst->sin_addr.s_addr) >> 24) == 127;
  me.sin_addr.s_addr = loop ? htonl(INADDR_LOOPBACK) : htonl(INADDR_ANY);
  const char* bp = std::getenv("KESTREL_NET_BIND");
  me.sin_port = htons((u16)(bp && *bp ? std::atoi(bp) : 0));
  if(::bind(SK(s), reinterpret_cast<sockaddr*>(&me), sizeof me) != 0) { std::fprintf(stderr, "[net] bind fallo\n"); closesock(s); return false; }
  sock_ = s;
  return true;
}

auto CartNet::ackBits() const -> u16 {
  u16 bits = 0;
  for(u16 h : rxHist_) {
    if(!gt(remoteSeq_, h)) continue;
    const u16 d = delta(remoteSeq_, h);
    if(d <= kAckBits) bits |= (u16)(1u << (d - 1));
  }
  return bits;
}

auto CartNet::sendUdp(const std::vector<u8>& pkt) -> void {
  const int r = ::sendto(SK(sock_), reinterpret_cast<const char*>(pkt.data()), (int)pkt.size(), 0,
                         reinterpret_cast<const sockaddr*>(dest_), destLen_);
  if(r > 0) { st_.udpTx++; st_.udpTxBytes += (u64)r; }
}

auto CartNet::sendPacket(std::vector<u8>& pkt, bool first) -> void {
  const bool reliable = !(pkt[5] & 1);
  if(first) {
    wr16(&pkt[6], localSeq_); wr16(&pkt[8], remoteSeq_); wr16(&pkt[10], ackBits());
  }
  sendUdp(pkt);
  if(first && reliable) {
    if(tx_.size() >= 64) tx_.erase(tx_.begin());                   // sin reenvio, solo sirve para casar acks
    tx_.push_back(Tx{pkt, localSeq_, nowMs(), 1});
    localSeq_ = (u16)(localSeq_ + 1);
  }
}

auto CartNet::sendAck() -> void {
  std::vector<u8> a(kHdr, 0);
  a[0] = 'N'; a[1] = 'L'; a[2] = 'P'; a[3] = 1; a[4] = 0; a[5] = 1;     // tipo 0, no fiable
  sendPacket(a, true);
}

auto CartNet::fromConsole(u8 type, const u8* d, u32 n) -> void {
  if(type == kTypeHeartbeat) {
    if(n >= 4 && !usbProto_) {
      usbProto_ = true;
      if(log_) std::fprintf(stderr, "[net] latido USB de la consola: protocolo %u, latido %u\n", rd16(d), rd16(d + 2));
    }
    return;
  }
  Hdr h;
  if(!parse(d, n, h)) { st_.bad++; if(log_) std::fprintf(stderr, "[net] paquete NetLib malformado de la consola (%u bytes)\n", n); return; }
  st_.usbTx++;
  std::vector<u8> pkt(d, d + kHdr + h.len);
  sendPacket(pkt, true);
}

auto CartNet::onDatagram(const u8* d, u32 n) -> void {
  if(n >= 3 && !std::memcmp(d, "S64", 3)) return;                   // paquetes del navegador de servidores
  Hdr h;
  if(!parse(d, n, h)) { st_.bad++; return; }
  const bool reliable = !(h.flags & 1), wantAck = (h.flags & 2) != 0;
  if(reliable) {
    for(u16 s : rxHist_) if(s == h.seq) { st_.dup++; if(wantAck) sendAck(); return; }
  }
  for(auto it = tx_.begin(); it != tx_.end();) {                    // lo que este paquete reconoce
    if(acks(h.ack, h.bits, it->seq)) { it = tx_.erase(it); st_.acked++; } else ++it;
  }
  if(reliable) {
    if(gt(h.seq, remoteSeq_)) remoteSeq_ = h.seq;
    if(rxHist_.size() >= kHist) rxHist_.pop_front();
    rxHist_.push_back(h.seq);
  }
  if(wantAck) sendAck();
  if(toConsole_.size() >= kQueueMax) { toConsole_.pop_front(); st_.qdrop++; }
  toConsole_.emplace_back(d, d + kHdr + h.len);
  st_.usbRx++;
}

auto CartNet::service() -> void {
  alignas(8) u8 buf[8192];
  for(int i = 0; i < 256; i++) {
    sockaddr_storage from{};
    socklen_t fl = sizeof from;
    const int r = ::recvfrom(SK(sock_), reinterpret_cast<char*>(buf), sizeof buf, 0, reinterpret_cast<sockaddr*>(&from), &fl);
    if(r <= 0) break;
    const auto* a = reinterpret_cast<const sockaddr_in*>(&from);
    const auto* b = reinterpret_cast<const sockaddr_in*>(dest_);
    if(a->sin_addr.s_addr != b->sin_addr.s_addr || a->sin_port != b->sin_port) continue;   // solo el servidor
    st_.udpRx++; st_.udpRxBytes += (u64)r;
    onDatagram(buf, (u32)r);
  }
  if(!resend_) return;
  const u32 now = nowMs();
  for(auto it = tx_.begin(); it != tx_.end();) {
    if((u32)(now - it->sentMs) <= kResendMs) { ++it; continue; }
    if(it->attempts >= kMaxAttempts) {
      if(log_) std::fprintf(stderr, "[net] paquete %u sin ack tras %u envios: descartado\n", it->seq, it->attempts);
      it = tx_.erase(it); continue;
    }
    it->attempts++; it->sentMs = now; st_.resent++;
    sendUdp(it->bytes);
    ++it;
  }
}

auto CartNet::pending(u8& type, u32& len) -> bool {
  service();
  if(toConsole_.empty()) return false;
  type = kTypeNetPacket; len = (u32)toConsole_.front().size();
  return true;
}

auto CartNet::take(std::vector<u8>& out) -> bool {
  if(toConsole_.empty()) return false;
  out = std::move(toConsole_.front());
  toConsole_.pop_front();
  return true;
}

}  // namespace kestrel
