#include "server.hpp"
#include "../core/runtime.hpp"
#include "symbols.hpp"
#include "../core/savestate.hpp"
#include "../core/system.hpp"
#include "../core/wrtag.hpp"
#include "../core/hbmeta.hpp"
#include "../core/movie.hpp"
#include "../gpurdp/gpurdp.hpp"
#include "../video/capture.hpp"
#include "../audio/audio.hpp"
#include <cstring>
#include "../net/netplay.hpp"
#include <algorithm>
#include <cctype>
#include <chrono>
#include <cstdio>
#include <mutex>
#include <thread>

namespace kestrel::telemetry {

// Ordenes que esperan al nucleo (hasta timeout_ms o varios segundos) sin coger nada del
// servidor: solo atomicos, stateMsgMutex y coreMutex en tramos cortos. Van FUERA de
// dispatchMx para que la espera no congele a los demas clientes (ventana del depurador,
// pad.py) durante segundos.
static auto waitsOnCore(const std::string& cmd) -> bool {
  return cmd == "frame.advance" || cmd == "cpu.run_until" || cmd == "rewind.step" ||
         cmd == "state.save" || cmd == "state.load";
}

auto Server::stop() -> void {
  stopping.store(true);
  tcp.close();
  // Cerrar tambien las conexiones vivas: sus hilos estan bloqueados en recv y solo
  // despiertan si el socket se les cae debajo.
  std::vector<std::shared_ptr<net::TcpConn>> snap;
  { std::lock_guard<std::mutex> lk(clientsMx); snap = clients; }
  for(auto& c : snap) c->close();
}

auto Server::serveClient(std::shared_ptr<net::TcpConn> conn) -> void {
  for(;;) {
    std::string reqJson;
    std::vector<u8> reqBlob;
    if(!conn->recvFrame(reqJson, reqBlob)) break;

    bool ok = false;
    json::Value req = json::parse(reqJson, ok);
    json::Value reply = json::Value::object();
    std::vector<u8> blob;

    if(!ok || !req.isObject()) {
      reply.set("ok", false).set("error", "malformed request JSON");
    } else {
      reply.set("id", req.get("id"));
      // Una orden cada vez contra el estado vivo, igual que cuando solo se atendia a un
      // cliente: lo unico que pasa a ir en paralelo es esperar en la red.
      if(waitsOnCore(req.get("cmd").asString())) dispatch(req, reqBlob, reply, blob);
      else { std::lock_guard<std::mutex> lk(dispatchMx); dispatch(req, reqBlob, reply, blob); }
    }

    if(!conn->sendFrame(json::dump(reply), blob.empty() ? nullptr : blob.data(), (u32)blob.size()))
      break;
  }
  conn->close();
  std::lock_guard<std::mutex> lk(clientsMx);
  clients.erase(std::remove(clients.begin(), clients.end(), conn), clients.end());
}

auto Server::serve(u16 port) -> void {
  if(!tcp.listen(port)) {
    std::fprintf(stderr, "[telemetry] failed to bind port %u\n", port);
    return;
  }
  std::printf("[telemetry] listening on 127.0.0.1:%u\n", port);
  std::fflush(stdout);

  // Un hilo por cliente. Hacen falta varios a la vez porque el puente MCP deja su
  // conexion abierta toda la sesion: con un solo cliente, cualquier otra herramienta
  // (scripts/pad.py, el lanzador) se quedaba esperando en el accept para siempre.
  std::vector<std::thread> workers;
  while(!stopping.load() && !system.shutdown.load()) {
    net::TcpConn c = tcp.accept();
    if(!c.valid()) break;  // listen socket closed -> shutting down

    auto conn = std::make_shared<net::TcpConn>(std::move(c));
    { std::lock_guard<std::mutex> lk(clientsMx); clients.push_back(conn); }
    workers.emplace_back([this, conn] { serveClient(conn); });
  }

  stop();
  for(auto& t : workers) if(t.joinable()) t.join();
}

auto Server::call(const json::Value& req, const std::vector<u8>& reqBlob, json::Value& reply,
                  std::vector<u8>& blob) -> void {
  reply.set("id", req.get("id"));
  if(waitsOnCore(req.get("cmd").asString())) { dispatch(req, reqBlob, reply, blob); return; }
  std::lock_guard<std::mutex> lk(dispatchMx);
  dispatch(req, reqBlob, reply, blob);
}

auto Server::dispatch(const json::Value& req, const std::vector<u8>& reqBlob, json::Value& reply,
                      std::vector<u8>& blob) -> void {
  std::string cmd = req.get("cmd").asString();
  json::Value args = req.get("args");
  json::Value data = json::Value::object();

  auto fail = [&](const std::string& msg) { reply.set("ok", false).set("error", msg); };
  auto done = [&]() { reply.set("ok", true).set("data", data); };

  if(cmd == "ping") {
    data.set("pong", true);
    done();
  } else if(cmd == "status") {
    cmdStatus(args, data); done();
  } else if(cmd == "mem.regions") {
    cmdMemRegions(args, data); done();
  } else if(cmd == "mem.read") {
    if(cmdMemRead(args, data, blob)) done(); else fail("mem.read: bad region or range");
  } else if(cmd == "mem.wrtag") {
    std::string err = cmdMemWrtag(args, data);
    if(err.empty()) done(); else fail("mem.wrtag: " + err);
  } else if(cmd == "mem.write") {
    // Bytes en el blob de la peticion (sin coste de hex) o, si no hay blob, en args.data.
    if(cmdMemWrite(args, reqBlob, data)) done(); else fail("mem.write: bad region or range");
  } else if(cmd == "cpu.regs") {
    cmdCpuRegs(args, data); done();
  } else if(cmd == "cpu.step") {
    cmdCpuStep(args, data); done();
  } else if(cmd == "cpu.disasm") {
    if(cmdCpuDisasm(args, data)) done(); else fail("cpu.disasm: bad range");
  } else if(cmd == "reset.soft") {
    // Boton RESET de la consola (pre-NMI + NMI a los 0,5 s, arranque en caliente). No bloquea.
    rt::resetReq.store(true, std::memory_order_release);
    done();
  } else if(cmd == "pause" || cmd == "resume" || cmd == "reset") {
    cmdRunControl(cmd, data); done();
  } else if(cmd == "frame.advance") {
    cmdFrameAdvance(args, data); done();
  } else if(cmd == "rewind.step") {
    if(cmdRewind(args, data)) done(); else fail(data.has("msg") ? data.get("msg").asString() : "rewind");
  } else if(cmd == "options.live") {
    // Lo mismo que Opciones > Aplicar del menu para lo que el nucleo recoge en caliente.
    // Solo se cambian las claves dadas: cheats, texfx, texdump, texpack (texto, "" = quitar),
    // rewind (0/1), rewind_mb, rewind_fields. Se aplica en el proximo reposo del RCP.
    rt::LiveOpts o;
    {
      std::lock_guard<std::mutex> lk(rt::liveMx);
      rt::LiveOpts& c = rt::liveCurrentLocked();
      if(args.has("cheats"))  c.cheats  = args.get("cheats").asString();
      if(args.has("texfx"))   c.texfx   = args.get("texfx").asString();
      if(args.has("texdump")) c.texdump = args.get("texdump").asString();
      if(args.has("texpack")) c.texpack = args.get("texpack").asString();
      if(args.has("rewind"))  c.rewind  = args.get("rewind").asU32() != 0;
      if(args.has("rewind_mb"))     c.rewindMb     = args.get("rewind_mb").asU32(256);
      if(args.has("rewind_fields")) c.rewindFields = args.get("rewind_fields").asU32(2);
      o = c;
    }
    rt::liveReq.store(true, std::memory_order_release);
    data.set("cheats", o.cheats).set("texfx", o.texfx).set("texdump", o.texdump)
        .set("texpack", o.texpack).set("rewind", (u64)o.rewind)
        .set("rewind_mb", (u64)o.rewindMb).set("rewind_fields", (u64)o.rewindFields);
    done();
  } else if(cmd == "rcp.regs") {
    cmdRcpRegs(args, data); done();
  } else if(cmd == "rdp.stats" || cmd == "rdp.stats.reset" || cmd == "rdp.stats.off") {
    cmdRdpStats(cmd, data); done();
  } else if(cmd == "rsp.regs") {
    cmdRspRegs(args, data); done();
  } else if(cmd == "rsp.tasks") {
    cmdRspTasks(data); done();
  } else if(cmd == "vi.capture") {
    if(cmdViCapture(args, data, blob)) done(); else fail("vi.capture: VI blanked or bad geometry");
  } else if(cmd == "ai.pull") {
    // PCM de la AI acumulado desde la ultima llamada: blob = s16 LE estereo entrelazado.
    // La primera llamada arma la toma (anillo ~1,5 s); sin llamadas no cuesta nada.
    std::vector<s16> pcm; u32 rate = 0; u64 dropped = 0;
    audio::tapPull(pcm, rate, dropped);
    blob.resize(pcm.size() * 2);
    if(!pcm.empty()) std::memcpy(blob.data(), pcm.data(), blob.size());
    data.set("rate", (u64)rate).set("frames", (u64)(pcm.size() / 2)).set("dropped", dropped);
    done();
  } else if(cmd.rfind("capture.", 0) == 0) {
    if(cmdCapture(cmd, args, data)) done(); else fail(cmd + ": " + data.get("msg").asString());
  } else if(cmd.rfind("netplay.", 0) == 0) {
    if(cmdNetplay(cmd, args, data)) done(); else fail(cmd + ": " + data.get("msg").asString());
  } else if(cmd == "cpu.bp.add") {
    cmdBpAdd(args, data); done();
  } else if(cmd == "cpu.bp.del") {
    cmdBpDel(args, data); done();
  } else if(cmd == "cpu.bp.list") {
    cmdBpList(args, data); done();
  } else if(cmd == "rsp.bp.add" || cmd == "rsp.bp.del" || cmd == "rsp.bp.list") {
    cmdRspBp(cmd, args, data); done();
  } else if(cmd == "cpu.run_until") {
    cmdRunUntil(args, data); done();
  } else if(cmd == "prof.start" || cmd == "prof.stop" || cmd == "prof.reset") {
    cmdProfControl(cmd, data); done();
  } else if(cmd == "prof.cpu") {
    cmdProfCpu(args, data); done();
  } else if(cmd == "sym.load" || cmd == "sym.lookup") {
    if(cmdSym(cmd, args, data)) done(); else fail(data.get("msg").asString());
  } else if(cmd == "prof.rsp") {
    cmdProfRsp(args, data); done();
  } else if(cmd == "pad.set" || cmd == "pad.get") {
    if(cmdPad(cmd, args, data)) done(); else fail(data.get("msg").asString());
  } else if(cmd == "state.save" || cmd == "state.load") {
    if(cmdState(cmd, args, data)) done(); else fail(data.get("msg").asString());
  } else {
    std::string err;
    if(!dispatchDbg(cmd, args, reqBlob, data, blob, err)) fail("unknown command: " + cmd);
    else if(err.empty()) done();
    else fail(cmd + ": " + err);
  }
}

auto Server::cmdStatus(const json::Value&, json::Value& data) -> void {
  data.set("emulator", "kestrel64");
  data.set("version", System::kVersion);
  data.set("system", "Nintendo 64");
  data.set("paused", (bool)system.paused.load());
  // Realtime speed, expressed as % of a real N64 (100 = full console speed),
  // per hardware domain. Overclock multipliers are the tunable targets.
  {
    json::Value sp = json::Value::object();
    sp.set("cpuPct",   system.n64SpeedPct.load(std::memory_order_relaxed));
    sp.set("rspPct",   system.rspSpeedPct.load(std::memory_order_relaxed));
    sp.set("rdramPct", system.rdramSpeedPct.load(std::memory_order_relaxed));
    sp.set("insns",    (u64)system.retiredInsns.load(std::memory_order_relaxed));
    json::Value oc = json::Value::object();
    oc.set("cpu",   system.clocks.cpuOc);
    oc.set("rsp",   system.clocks.rspOc);
    oc.set("rdram", system.clocks.rdramOc);
    sp.set("overclock", oc);
    // CPI del modelo: ciclos de CPU por instruccion retirada. 2 = de fabrica (Count avanza un
    // tick por op). Se publica porque cambia el significado de "instrucciones por campo", que
    // es la unidad de todas las medidas de presupuesto.
    sp.set("cpi", (double)system.cpu.cpi256 / 128.0);
    // Ocupacion de los workers: en modo threaded el % de CPU sube cuando la CPU gira
    // esperando al RCP, asi que sin esto el estado enganaria. cpuWait alto = el palo
    // largo es un worker; rdp/rsp altos dicen cual.
    json::Value oc2 = json::Value::object();
    oc2.set("rdpBusyPct", system.rdpBusyPct.load(std::memory_order_relaxed));
    oc2.set("rspBusyPct", system.rspBusyPct.load(std::memory_order_relaxed));
    oc2.set("cpuWaitPct", system.cpuWaitPct.load(std::memory_order_relaxed));
    oc2.set("fps", system.fieldsPerSec.load(std::memory_order_relaxed));
    sp.set("occupancy", oc2);
    data.set("speed", sp);
  }
  // Pelicula TAS en marcha, si la hay. El contador de sondeos es el "numero de fotograma"
  // de una repeticion: sin el, quien graba no puede decir en que punto de la cinta esta ni
  // comprobar que un estado guardado la rebobino con el juego.
  if(system.rewinder.enabled) {
    json::Value rw = json::Value::object();
    rw.set("steps", (u64)system.rewinder.steps());
    rw.set("bytes", (u64)system.rewinder.bytes());
    rw.set("interval", (u64)system.rewinder.interval);
    rw.set("budget", (u64)system.rewinder.budget);
    data.set("rewind", rw);
  }
  if(movie::mode != movie::Mode::Off) {
    json::Value mv = json::Value::object();
    mv.set("mode", std::string(movie::mode == movie::Mode::Rec ? "rec" : "play"));
    mv.set("polls", (u64)movie::polls.load(std::memory_order_relaxed));
    mv.set("total", (u64)movie::total);
    mv.set("ended", movie::ended.load(std::memory_order_relaxed));
    mv.set("path", movie::path);
    data.set("movie", mv);
  }
  // Mando: estado publicado del mando 1 y cuantas veces lo ha leido el juego. La cuenta de
  // sondeos es la unica forma de ver desde fuera si una pulsacion corta se pierde porque el
  // juego no esta preguntando, en vez de suponerlo.
  {
    json::Value pd = json::Value::object();
    pd.set("buttons", (u64)system.memory.padPort[0].buttons);
    pd.set("stickX", (s64)system.memory.padPort[0].stickX);
    pd.set("stickY", (s64)system.memory.padPort[0].stickY);
    pd.set("polls", (u64)system.memory.padPolls.load(std::memory_order_relaxed));
    // Los cuatro conectores, para ver de un vistazo quien esta enchufado y con que.
    json::Value ports = json::Value::array();
    for(const auto& pp : system.memory.padPort) {
      json::Value e = json::Value::object();
      e.set("connected", pp.connected);
      e.set("accessory", (s64)pp.accessory);
      e.set("buttons", (u64)pp.buttons);
      e.set("stickX", (s64)pp.stickX);
      e.set("stickY", (s64)pp.stickY);
      e.set("rumble", pp.rumble);
      ports.push(e);
    }
    pd.set("ports", ports);
    data.set("pad", pd);
  }
  if(system.rom.valid()) {
    json::Value g = json::Value::object();
    g.set("name", system.rom.header.name);
    g.set("entryPoint", system.rom.header.entryPoint);
    g.set("crc1", system.rom.header.crc1);
    g.set("crc2", system.rom.header.crc2);
    char cc[3] = { system.rom.header.cartId[0], system.rom.header.cartId[1], 0 };
    g.set("cartId", std::string(cc));
    const char* ord = system.rom.originalOrder == Rom::Order::Z64 ? "z64" :
                      system.rom.originalOrder == Rom::Order::N64 ? "n64" :
                      system.rom.originalOrder == Rom::Order::V64 ? "v64" : "unknown";
    g.set("romOrder", ord);
    g.set("romBytes", (u64)system.rom.data.size());
    using ST = Memory::SaveType;
    ST st = system.memory.saveType;
    const char* sv = st == ST::Eeprom4k  ? "eeprom4k"  : st == ST::Eeprom16k ? "eeprom16k" :
                     st == ST::Sram256k  ? "sram256k"  : st == ST::Sram768k  ? "sram768k"  :
                     st == ST::Flash1m   ? "flash1m"   : st == ST::Sram1m    ? "sram1m"    : "none";
    g.set("saveType", std::string(sv));
    g.set("saveBytes", (u64)system.memory.saveSize());
    // Cabecera avanzada de homebrew + metadatos (n64brew). Los metadatos se leen del disco
    // una vez por ROM: pueden pedir leer la ROM entera.
    if(system.rom.data.size() >= 0x40) {
      const hb::Header h = hb::parseHeader(system.rom.data.data());
      if(h.ed) {
        json::Value hbv = json::Value::object();
        json::Value ports = json::Value::array();
        for(int i = 0; i < 4; i++) ports.push(json::Value(std::string(hb::ctrlName(h.ctrl[i]))));
        hbv.set("ports", ports);
        hbv.set("saveType", std::string(hb::saveTypeName(h.saveType)));
        hbv.set("rtc", h.rtc);
        hbv.set("regionFree", h.regionFree);
        hbv.set("embeddedMeta", h.hasMeta);
        g.set("homebrew", hbv);
      }
      static std::string metaFor;
      static hb::Meta meta;
      if(metaFor != system.romPath) { metaFor = system.romPath; meta = hb::load(system.romPath); }
      if(meta.ok) {
        json::Value mv = json::Value::object();
        mv.set("source", meta.source);
        for(const auto& e : meta.kv) mv.set(e.first, e.second);
        if(!meta.longDesc.empty()) mv.set("longDescText", meta.longDesc);
        g.set("meta", mv);
      }
    }
    data.set("game", g);
  } else {
    data.set("game", json::Value{});
  }
}

auto Server::cmdMemRegions(const json::Value&, json::Value& data) -> void {
  json::Value list = json::Value::array();
  for(auto& r : system.memory.regions) {
    json::Value e = json::Value::object();
    e.set("name", r.name);
    e.set("base", r.base);
    e.set("size", r.size);
    list.push(std::move(e));
  }
  data.set("regions", list);
}

auto Server::cmdMemRead(const json::Value& args, json::Value& data, std::vector<u8>& blob) -> bool {
  Region* r = system.memory.findRegion(args.get("region").asString());
  if(!r || !r->data) return false;
  u32 addr = args.get("addr").asU32();
  u32 len  = args.has("len") ? args.get("len").asU32() : 64;
  if(addr >= r->size) return false;
  len = std::min(len, r->size - addr);
  // coherent=true reads RDRAM through the CPU's write-back D-cache, so kernel
  // structs the CPU wrote but has not flushed are visible (dirty line shadows RAM).
  bool coherent = args.has("coherent") && args.get("coherent").asU32() != 0;
  if(coherent && r->name == "RDRAM") {
    // La D-cache es del hilo de CPU: leerla mientras rellena/expulsa lineas da bytes mezclados.
    std::lock_guard<System::CoreMutex> lk(system.coreMutex);
    blob.resize(len);
    for(u32 i = 0; i < len; i++) blob[i] = system.cpu.peekPhysCoherent(addr + i);
  } else {
    blob.assign(r->data + addr, r->data + addr + len);
  }
  data.set("region", r->name);
  data.set("coherent", coherent);
  data.set("addr", addr);
  data.set("len", len);
  data.set("bytes", len);   // blob carries the raw data
  return true;
}

// mem.wrtag: mapa de ultimo escritor (KESTREL_WRTAG=1, ver core/wrtag.hpp) de los bloques de
// 16 B que tocan [addr, addr+len) fisico. Sin `group` = un registro por bloque (tope 1 MiB por
// peticion); `group=who` junta bloques consecutivos del mismo tipo de escritor (pc = el del
// primero, npc = PCs distintos dentro del tramo) y `group=pc` exige ademas el mismo pc. Asi un
// barrido de 8 MiB sale en unos pocos tramos. Se lee sin parar al invitado: tags racy, es de
// depuracion.
auto Server::cmdMemWrtag(const json::Value& args, json::Value& data) -> std::string {
  if(!wrtag::tag) return "KESTREL_WRTAG=1 not set at launch";
  u32 addr = args.get("addr").asU32() & 0x1fffffff;
  u32 len  = args.has("len") ? args.get("len").asU32() : 16;
  std::string group = args.has("group") ? args.get("group").asString() : "";
  if(group != "" && group != "who" && group != "pc") return "group must be '', 'who' or 'pc'";
  u32 b0 = addr >> 4;
  if(b0 >= wrtag::blocks || !len) return "address out of RDRAM";
  u32 b1 = std::min<u64>(((u64)addr + len + 15) >> 4, wrtag::blocks);
  if(group.empty() && b1 - b0 > 65536) return "per-block mode capped at 1 MiB, use group=who|pc";
  json::Value list = json::Value::array();
  u32 nruns = 0;
  for(u32 b = b0; b < b1;) {
    u8 who = wrtag::tag[b];
    u32 pc = wrtag::pcOf[b];
    u32 e = b + 1, npc = 1, lastPc = pc;
    if(!group.empty()) {
      while(e < b1 && wrtag::tag[e] == who && (group == "who" || wrtag::pcOf[e] == pc)) {
        if(wrtag::pcOf[e] != lastPc) { npc++; lastPc = wrtag::pcOf[e]; }
        e++;
      }
    }
    json::Value r = json::Value::object();
    r.set("phys", b << 4);
    if(!group.empty()) r.set("len", (e - b) << 4);
    r.set("who", std::string(wrtag::name(who)));
    r.set("pc", pc);
    if(group == "who") r.set("npc", npc);   // cambios de pc dentro del tramo
    list.push(std::move(r));
    b = e;
    if(++nruns >= 200000) { data.set("truncated", true); break; }
  }
  data.set("addr", b0 << 4);
  data.set("blocks", b1 - b0);
  data.set("entries", list);
  return "";
}

auto Server::cmdMemWrite(const json::Value& args, const std::vector<u8>& reqBlob, json::Value& data) -> bool {
  Region* r = system.memory.findRegion(args.get("region").asString());
  if(!r || !r->data) return false;
  u32 addr = args.get("addr").asU32();
  if(addr >= r->size) return false;
  // Bytes: el blob binario de la peticion si viene; si no, args.data (hex o array JSON).
  std::vector<u8> bytesIn;
  json::Value bytes = args.get("data");
  if(!reqBlob.empty()) {
    bytesIn = reqBlob;
  } else if(bytes.type == json::Value::Type::Array && bytes.arr) {
    for(auto& v : *bytes.arr) bytesIn.push_back((u8)v.asU32());
  } else if(bytes.isString()) {
    const std::string& h = bytes.str;
    auto nib = [](char c) -> int { if(c>='0'&&c<='9')return c-'0'; if(c>='a'&&c<='f')return c-'a'+10; if(c>='A'&&c<='F')return c-'A'+10; return 0; };
    for(usize i = 0; i + 1 < h.size(); i += 2) bytesIn.push_back((u8)(nib(h[i])<<4 | nib(h[i+1])));
  }
  u32 written = (u32)std::min<usize>(bytesIn.size(), r->size - addr);
  {
    // Bajo coreMutex: la CPU no puede estar a mitad de instruccion mirando estos bytes.
    std::lock_guard<System::CoreMutex> lk(system.coreMutex);
    if(r->data == system.memory.rdram.data()) {
      // RDRAM por defecto coherente con las caches de la CPU (la linea residente tambien se
      // actualiza); code=1 ademas tira lo compilado por el dynarec.
      system.cpu.hostPoke(addr, bytesIn.data(), written, args.get("code").asU32() != 0);
    } else {
      std::memcpy(r->data + addr, bytesIn.data(), written);
      if(r->data == system.memory.imem.data() && system.memory.rsp.jc)
        system.memory.rsp.jitInvalidate(addr, written, system.memory.imem.data());
    }
  }
  data.set("region", r->name);
  data.set("addr", addr);
  data.set("written", written);
  return true;
}

static const char* kGprName[32] = {
  "zero","at","v0","v1","a0","a1","a2","a3","t0","t1","t2","t3","t4","t5","t6","t7",
  "s0","s1","s2","s3","s4","s5","s6","s7","t8","t9","k0","k1","gp","sp","fp","ra"};

// Palabra de instruccion en una direccion VIRTUAL del invitado. Memory::read32 toma fisica (solo
// enmascara 29 bits), asi que un PC en kuseg/TLB leia otra pagina. Traduccion en modo sondeo:
// sin excepcion, sin tocar BadVAddr ni el atributo de cache. No mapeada -> 0.
static auto guestOp(System& s, u64 va) -> u32 {
  CPU& c = s.cpu;
  const bool sc = c.xlatCacheable;
  const u64 p = c.tlbProbePhys(va);
  c.xlatCacheable = sc;
  return p == ~0ull ? 0u : s.memory.read32((u32)p);
}

auto Server::cmdCpuRegs(const json::Value&, json::Value& data) -> void {
  std::lock_guard<System::CoreMutex> lk(system.coreMutex);
  CPU& c = system.cpu;
  data.set("pc", c.pc);
  data.set("nextPc", c.nextPc);
  data.set("hi", c.hi);
  data.set("lo", c.lo);
  data.set("halted", c.halted);
  if(c.halted) data.set("haltReason", c.haltReason);
  data.set("retired", c.retired);
  json::Value g = json::Value::object();
  for(int i = 0; i < 32; i++) g.set(kGprName[i], c.gpr[i]);
  data.set("gpr", g);
  json::Value c0 = json::Value::object();
  c0.set("Status",  c.cop0[CPU::C0_Status]);
  c0.set("Cause",   c.cop0[CPU::C0_Cause]);
  c0.set("EPC",     c.cop0[CPU::C0_EPC]);
  c0.set("Count",   c.cop0[CPU::C0_Count]);
  c0.set("Compare", c.cop0[CPU::C0_Compare]);
  c0.set("BadVAddr",c.cop0[CPU::C0_BadVAddr]);
  data.set("cop0", c0);
  json::Value f = json::Value::object();
  for(int i = 0; i < 32; i++) { char nm[8]; std::snprintf(nm,sizeof nm,"f%d",i); f.set(nm, c.fpr[i]); }
  data.set("fpr", f);
  // disasm of the instruction at pc
  u32 op = guestOp(system, c.pc);
  data.set("op", (u64)op);
  data.set("disasm", CPU::disasm(op, c.pc));
  // control-transfer ring buffer, oldest → newest
  json::Value jl = json::Value::array();
  for(int k = 0; k < CPU::kJumpLog; k++) {
    int i = (c.jlogIdx + k) % CPU::kJumpLog;
    if(c.jlogSrc[i] == 0 && c.jlogDst[i] == 0) continue;
    json::Value e = json::Value::object();
    e.set("src", c.jlogSrc[i]);
    e.set("dst", c.jlogDst[i]);
    e.set("op",  (u64)c.jlogOp[i]);
    e.set("ins", CPU::disasm(c.jlogOp[i], c.jlogSrc[i]));
    jl.push(std::move(e));
  }
  data.set("jumplog", jl);
}

auto Server::cmdCpuStep(const json::Value& args, json::Value& data) -> void {
  u64 n = args.has("count") ? args.get("count").asU64() : 1;
  if(n == 0) n = 1;
  // Con el candado puesto el emulador y el resto de clientes esperan: un count enorme por
  // error congelaba todo minutos. Tope ~1 s de interprete; para mas, cpu.run_until.
  constexpr u64 kMaxStep = 64ull << 20;
  if(n > kMaxStep) { n = kMaxStep; data.set("capped", true); }
  std::lock_guard<System::CoreMutex> lk(system.coreMutex);
  u64 taken = system.stepCpu(n);
  data.set("stepped", taken);
  data.set("pc", system.cpu.pc);
  data.set("halted", system.cpu.halted);
  if(system.cpu.halted) data.set("haltReason", system.cpu.haltReason);
  u32 op = guestOp(system, system.cpu.pc);
  data.set("disasm", CPU::disasm(op, system.cpu.pc));
}

auto Server::cmdCpuDisasm(const json::Value& args, json::Value& data) -> bool {
  u32 addr = args.get("addr").asU32();
  u32 count = args.has("count") ? args.get("count").asU32() : 16;
  if(count == 0 || count > 4096) count = 16;
  std::lock_guard<System::CoreMutex> lk(system.coreMutex);
  const Symbols& syms = globalSymbols();
  json::Value list = json::Value::array();
  for(u32 i = 0; i < count; i++) {
    u32 a = addr + i * 4;
    u32 op = guestOp(system, (u64)(s64)(s32)a);
    json::Value e = json::Value::object();
    e.set("addr", (u64)a);
    e.set("op", (u64)op);
    e.set("text", CPU::disasm(op, a));
    if(syms.loaded()) { auto h = syms.code(a); if(h.ok) e.set("sym", Symbols::format(h)); }
    list.push(std::move(e));
  }
  data.set("addr", (u64)addr);
  data.set("insns", list);
  return true;
}

auto Server::cmdRunControl(const std::string& cmd, json::Value& data) -> void {
  if(cmd == "pause") {
    system.paused.store(true);
  } else if(cmd == "resume") {
    // Primero soltar un RSP congelado en un punto de ruptura, SIN candado: en Threaded la CPU
    // puede estar en su barrera esperando al RSP con coreMutex tomado.
    system.memory.rsp.bpHit.store(false, std::memory_order_release);
    std::lock_guard<System::CoreMutex> lk(system.coreMutex);
    if(system.cpu.halted) { system.cpu.halted = false; system.cpu.haltReason.clear(); }
    system.paused.store(false);
  } else if(cmd == "reset") {
    std::lock_guard<System::CoreMutex> lk(system.coreMutex);
    system.paused.store(true);
    system.cpu.fastBoot(system.rom.header.entryPoint);
  }
  data.set("paused", (bool)system.paused.load());
}

// Avanza N campos de video y vuelve a parar. Es el gemelo de cpu.step para TAS: la unidad
// no es la instruccion sino el campo, que es donde el juego lee el mando, asi que un
// avance = una entrada de la pelicula y una pulsacion se coloca en el campo exacto.
//
// Bloquea hasta que el nucleo termina (o hasta el plazo) por la misma razon que cpu.run_until:
// quien lo llama quiere mirar el estado DESPUES, y sin bloquear tendria que sondear.
// No se coge coreMutex mientras se espera -- el hilo del nucleo lo necesita para correr.
auto Server::cmdFrameAdvance(const json::Value& args, json::Value& data) -> void {
  u32 n = args.has("fields") ? args.get("fields").asU32() : 1;
  if(n == 0) n = 1;
  if(n > 100000) n = 100000;
  u32 timeoutMs = args.has("timeout_ms") ? args.get("timeout_ms").asU32() : 5000;
  {
    std::lock_guard<System::CoreMutex> lk(system.coreMutex);
    if(system.cpu.halted) { system.cpu.halted = false; system.cpu.haltReason.clear(); }
    system.paused.store(true);                 // el avance manda por encima de la pausa
    system.stepFields.store(n, std::memory_order_relaxed);
  }
  auto t0 = std::chrono::steady_clock::now();
  bool timedOut = false;
  for(;;) {
    if(system.stepFields.load(std::memory_order_relaxed) == 0) break;
    if(system.cpu.halted || system.shutdown.load()) break;
    auto el = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
    if(el >= (double)timeoutMs) { timedOut = true; break; }
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  }
  {
    std::lock_guard<System::CoreMutex> lk(system.coreMutex);
    u32 left = system.stepFields.exchange(0, std::memory_order_relaxed);
    data.set("fields", (u64)(n - left));
    data.set("timedOut", timedOut);
    data.set("paused", (bool)system.paused.load());
    data.set("halted", system.cpu.halted);
    data.set("viFields", (u64)system.memory.rcp.viFields);
    data.set("viFlips", (u64)system.memory.rcp.viFlips);
    data.set("pc", system.cpu.pc);
  }
}

// rewind.step {steps}. Como state.load: el rebobinado mete un estado entero en la maquina,
// asi que no se hace aqui sino en el bucle de ejecucion, con el RCP parado. Se deja la
// peticion en el contador y se espera al parte, que el bucle publica en stateMsg.
auto Server::cmdRewind(const json::Value& args, json::Value& data) -> bool {
  u32 n = args.has("steps") ? args.get("steps").asU32() : 1;
  if(n == 0) n = 1;
  if(n > 10000) n = 10000;
  if(!system.rewinder.enabled) {
    data.set("msg", std::string("el rebobinado no esta activo (KESTREL_REWIND=1)"));
    return false;
  }
  const u64 seq0 = system.stateSeq.load(std::memory_order_acquire);
  system.rewindReq.fetch_add(n, std::memory_order_release);
  for(int i = 0; i < 1000; i++) {
    if(system.stateSeq.load(std::memory_order_acquire) != seq0) {
      std::string msg;
      { std::lock_guard<std::mutex> ml(system.stateMsgMutex); msg = system.stateMsg; }
      std::lock_guard<System::CoreMutex> lk(system.coreMutex);
      data.set("msg", msg);
      data.set("steps", (u64)system.rewinder.steps());
      data.set("bytes", (u64)system.rewinder.bytes());
      data.set("interval", (u64)system.rewinder.interval);
      data.set("viFields", (u64)system.memory.rcp.viFields);
      data.set("pc", system.cpu.pc);
      return msg.rfind("rebobinado", 0) == 0 && msg.find(": ") == std::string::npos;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
  }
  data.set("msg", std::string("el bucle de ejecucion no atendio la peticion (10 s)"));
  return false;
}

// Dump the RCP MMIO register file (memory.rcp). This is the state the boot code /
// scheduler polls: MI mask/intr drive CPU IP2; VI current/intr drive the retrace
// interrupt; SP status/pc the RSP; DPC the RDP FIFO. interruptPending() folds MI.
// state.save / state.load {slot}. NO guarda aqui: el estado solo se puede tomar con el RCP
// quieto, y quien puede pararlo es el bucle de ejecucion. Asi que esto deja la peticion en
// el buzon y espera a que la atienda -- el bucle la mira tambien en pausa, que es como la
// va a usar el lanzador. Si nadie contesta en 5 s es que no hay bucle corriendo, y eso se
// dice en vez de colgar al cliente.
auto Server::cmdState(const std::string& cmd, const json::Value& args, json::Value& data) -> bool {
  // Ranura obligatoria: sin ella valia 0, que es la ranura rapida del jugador, y un cliente
  // que olvidaba el argumento le pisaba (o le cargaba) la partida.
  if(!args.has("slot")) { data.set("msg", "falta slot (0..9)"); return false; }
  int slot = (int)args.get("slot").asInt();
  if(slot < 0 || slot > 9) { data.set("msg", "slot fuera de rango (0..9)"); return false; }
  auto& box = (cmd == "state.save") ? system.stateSaveReq : system.stateLoadReq;
  const u64 seq0 = system.stateSeq.load(std::memory_order_acquire);
  box.store(slot, std::memory_order_release);
  for(int i = 0; i < 500; i++) {
    if(system.stateSeq.load(std::memory_order_acquire) != seq0) {
      std::string msg;
      { std::lock_guard<std::mutex> ml(system.stateMsgMutex); msg = system.stateMsg; }
      data.set("slot", (u64)slot);
      data.set("msg", msg);
      data.set("path", stateSlotPath(system, slot));
      // El bucle deja el motivo en el mensaje; "fallo" delante es el unico marcador que
      // hay, y basta: el cliente quiere saber si hay fichero, no parsear el error.
      return msg.rfind("fallo", 0) != 0;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
  }
  data.set("msg", "el bucle de ejecucion no atendio la peticion (5 s)");
  return false;
}

// rdp.stats (PD64_pending P3): histograma del RDP por ventana. `rdp.stats.reset` pone a cero
// y enciende, `rdp.stats` lee (totales y por intercambio de framebuffer), `rdp.stats.off`
// apaga. Solo cuenta el paseo que cobra cada tramo (ver RdpStats en rdp.hpp).
auto Server::cmdRdpStats(const std::string& cmd, json::Value& data) -> void {
  auto& st = system.memory.rdpStats;
  auto& rcp = system.memory.rcp;
  const auto r = std::memory_order_relaxed;
  if(cmd == "rdp.stats.reset") {
    for(auto& a : st.op) a.store(0, r);
    for(auto& a : st.px) a.store(0, r);
    for(auto& a : st.syncRedundant) a.store(0, r);
    for(auto& a : st.syncPure) a.store(0, r);
    for(auto* a : {&st.gclkPixel, &st.gclkFill, &st.gclkTmem, &st.gclkSync, &st.pxWritten,
                   &st.pxImRd, &st.pxZCmp, &st.pxZUpd, &st.loads, &st.loadBytes,
                   &st.loadRedundant, &st.loadRedundantBytes, &st.otherModesSame, &st.combineSame,
                   &st.gpuTramos, &st.cpuTramos, &st.gpuFallTri, &st.gpuFallRect,
                   &st.pxLines, &st.pxChunks, &st.gclkZ, &st.gclkImRd, &st.gclkMemBound})
      a->store(0, r);
    for(auto& a : st.primBin) a.store(0, r);
    for(auto& a : st.gclkBin) a.store(0, r);
    gpuStats0 = gpurdp::stats();
    st.viFlips0 = rcp.viFlips; st.viFields0 = rcp.viFields;
    st.guestOps0 = system.memory.cartNow(); st.retired0 = system.cpu.retired;
    st.idleOps0 = system.cpu.idleSkipOps; st.rspCyc0 = system.memory.rsp.cyclesRun.load(r);
    st.rspPoll0 = system.memory.rsp.idleCyc.load(r);
    st.on.store(true, r);
  } else if(cmd == "rdp.stats.off") {
    st.on.store(false, r);
  }
  static const char* names[64] = {
    "NOOP",0,0,0,0,0,0,0,"TRI_FILL","TRI_FILL_Z","TRI_TXTR","TRI_TXTR_Z","TRI_SHADE","TRI_SHADE_Z",
    "TRI_SHADE_TXTR","TRI_SHADE_TXTR_Z",0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
    "TEXRECT","TEXRECT_FLIP","SYNC_LOAD","SYNC_PIPE","SYNC_TILE","SYNC_FULL","SET_KEY_GB",
    "SET_KEY_R","SET_CONVERT","SET_SCISSOR","SET_PRIM_DEPTH","SET_OTHER_MODES","LOAD_TLUT",0,
    "SET_TILE_SIZE","LOAD_BLOCK","LOAD_TILE","SET_TILE","FILL_RECT","SET_FILL_COLOR",
    "SET_FOG_COLOR","SET_BLEND_COLOR","SET_PRIM_COLOR","SET_ENV_COLOR","SET_COMBINE",
    "SET_TEXTURE_IMAGE","SET_Z_IMAGE","SET_COLOR_IMAGE"};
  const u32 flips = rcp.viFlips - st.viFlips0, fields = rcp.viFields - st.viFields0;
  const double pf = flips ? 1.0 / flips : 0.0;
  data.set("on", st.on.load(r));
  data.set("flips", (u64)flips);
  data.set("fields", (u64)fields);
  json::Value ops = json::Value::object();
  for(int i = 0; i < 64; i++)
    if(u64 n = st.op[i].load(r)) {
      char k[8]; std::snprintf(k, sizeof k, "%02x", i);
      ops.set(names[i] ? names[i] : k, n);
    }
  data.set("ops", ops);
  json::Value g = json::Value::object();
  const u64 gp = st.gclkPixel.load(r), gf = st.gclkFill.load(r), gt = st.gclkTmem.load(r), gs = st.gclkSync.load(r);
  g.set("pixel", gp).set("fill", gf).set("tmem", gt).set("sync", gs).set("total", gp + gf + gt + gs);
  data.set("gclk", g);
  // Desglose de gclk.pixel (1/2 ciclos): ver RdpStats.
  {
    json::Value d = json::Value::object();
    d.set("lines", st.pxLines.load(r)).set("chunks", st.pxChunks.load(r)).set("gclkZ", st.gclkZ.load(r))
     .set("gclkImRd", st.gclkImRd.load(r)).set("gclkMemBound", st.gclkMemBound.load(r));
    static const char* bn[5] = {"lt16", "lt64", "lt256", "lt1024", "ge1024"};
    json::Value pb = json::Value::object(), gb = json::Value::object();
    for(int i = 0; i < 5; i++) { pb.set(bn[i], st.primBin[i].load(r)); gb.set(bn[i], st.gclkBin[i].load(r)); }
    d.set("prims", pb).set("gclkBySize", gb);
    data.set("pixelDetail", d);
  }
  // Tiempo de INVITADO de la ventana (PD64_pending P4). No es pared del anfitrion como
  // rdpBusyPct/rspBusyPct de emu_status: sale del reloj de la CPU emulada (ops / insnTarget).
  // rdpBusyPct = GCLK del modelo de coste / (s * 62,5 MHz); rspRunPct = ciclos del RSP sin
  // parar / (s * reloj RSP); cpuIdlePct = ops del bucle ocioso del kernel (beq $0,$0,-1)
  // cobradas de golpe por el dynarec / retiradas -- cota inferior: el ocio que corre
  // instruccion a instruccion (interprete, KESTREL_CPUIDLE=0) no entra. rspPollPct = parte
  // de rspRunPct que el microcodigo paso en bucles de sondeo (DPC/SP) que Rsp::idleSkip y
  // dpcFastJump cobraron de golpe: tambien cota inferior. rspRunPct - rspPollPct ~ trabajo.
  {
    const auto& ck = system.clocks;
    const u64 dOps = system.memory.cartNow() - st.guestOps0;
    const double sec = ck.insnTarget() > 0 ? (double)dOps / ck.insnTarget() : 0.0;
    const u64 dRet = system.cpu.retired - st.retired0, dIdle = system.cpu.idleSkipOps - st.idleOps0;
    const u64 dRsp = system.memory.rsp.cyclesRun.load(r) - st.rspCyc0;
    const u64 dPoll = system.memory.rsp.idleCyc.load(r) - st.rspPoll0;
    json::Value gu = json::Value::object();
    gu.set("seconds", sec).set("ms", sec * 1000.0).set("cpuOps", dOps);
    gu.set("rdpBusyPct", sec > 0 ? 100.0 * (double)(gp + gf + gt + gs) / (sec * 62'500'000.0) : 0.0);
    gu.set("rspRunPct", sec > 0 ? 100.0 * (double)dRsp / (sec * ck.rspTarget()) : 0.0);
    gu.set("rspPollPct", sec > 0 ? 100.0 * (double)dPoll / (sec * ck.rspTarget()) : 0.0);
    gu.set("cpuIdlePct", dRet ? 100.0 * (double)dIdle / (double)dRet : 0.0);
    if(flips) gu.set("msPerFlip", sec * 1000.0 / flips);
    data.set("guest", gu);
  }
  json::Value px = json::Value::object();
  px.set("1cyc", st.px[0].load(r)).set("2cyc", st.px[1].load(r)).set("copy", st.px[2].load(r))
    .set("fill", st.px[3].load(r)).set("written", st.pxWritten.load(r)).set("imRd", st.pxImRd.load(r))
    .set("zCmp", st.pxZCmp.load(r)).set("zUpd", st.pxZUpd.load(r));
  data.set("pixels", px);
  // Que rasterizador pinto. Con SoftRDP y GPU-RDP `written` y `zUpd` salen del resultado real
  // de cada pixel (prueba de z, alpha compare): siempre exactos.
  const bool gpu = gpurdp::active();
  data.set("backend", gpu ? "gpurdp" : "soft");
  data.set("exactPixels", true);
  if(gpu) {
    const gpurdp::Stats a = gpurdp::stats(), &b = gpuStats0;
    json::Value gv = json::Value::object();
    const u64 fl = a.flushes - b.flushes;
    gv.set("flushes", fl).set("fills", a.fills - b.fills).set("tris", a.tris - b.tris)
      .set("texTris", a.texTris - b.texTris).set("prims", a.prims - b.prims)
      .set("dispatches", a.dispatches - b.dispatches)
      .set("tramosGpu", st.gpuTramos.load(r)).set("tramosCpu", st.cpuTramos.load(r))
      .set("fallbackTri", st.gpuFallTri.load(r)).set("fallbackRect", st.gpuFallRect.load(r));
    const double up = (a.upNs - b.upNs) / 1e6, rec = (a.recNs - b.recNs) / 1e6,
                 wt = (a.waitNs - b.waitNs) / 1e6, dn = (a.downNs - b.downNs) / 1e6;
    json::Value ms = json::Value::object();
    ms.set("upload", up).set("record", rec).set("wait", wt).set("download", dn).set("total", up + rec + wt + dn);
    gv.set("hostMs", ms);
    if(fl) gv.set("usPerFlush", (up + rec + wt + dn) * 1000.0 / fl);
    if(flips) gv.set("flushesPerFlip", (double)fl * pf);
    data.set("gpurdp", gv);
  }
  json::Value red = json::Value::object();
  red.set("syncLoad", st.syncRedundant[0].load(r)).set("syncPipe", st.syncRedundant[1].load(r))
     .set("syncTile", st.syncRedundant[2].load(r))
     .set("syncLoadPure", st.syncPure[0].load(r)).set("syncPipePure", st.syncPure[1].load(r))
     .set("syncTilePure", st.syncPure[2].load(r)).set("loads", st.loads.load(r))
     .set("loadBytes", st.loadBytes.load(r)).set("loadRedundant", st.loadRedundant.load(r))
     .set("loadRedundantBytes", st.loadRedundantBytes.load(r))
     .set("otherModesSame", st.otherModesSame.load(r)).set("combineSame", st.combineSame.load(r));
  data.set("redundant", red);
  // Lo que se mira a diario, ya dividido por intercambio de framebuffer.
  json::Value per = json::Value::object();
  auto opn = [&](int o) { return (double)st.op[o].load(r) * pf; };
  per.set("gclk", (double)(gp + gf + gt + gs) * pf).set("gclkSync", (double)gs * pf)
     .set("gclkTmem", (double)gt * pf).set("syncPipe", opn(0x27)).set("syncLoad", opn(0x26))
     .set("syncTile", opn(0x28)).set("syncPipeRedundant", (double)st.syncRedundant[1].load(r) * pf)
     .set("loads", (double)st.loads.load(r) * pf)
     .set("loadsRedundant", (double)st.loadRedundant.load(r) * pf);
  data.set("perFlip", per);
}

auto Server::cmdRcpRegs(const json::Value&, json::Value& data) -> void {
  std::lock_guard<System::CoreMutex> lk(system.coreMutex);
  Rcp& r = system.memory.rcp;
  json::Value mi = json::Value::object();
  mi.set("mode", (u64)r.mi_mode);
  mi.set("mask", (u64)r.mi_mask);
  mi.set("intr", (u64)r.mi_intr.load());
  mi.set("intrPending", (r.mi_intr.load() & r.mi_mask) != 0);
  data.set("mi", mi);
  json::Value sp = json::Value::object();
  sp.set("mem_addr", (u64)r.sp_mem_addr);
  sp.set("dram_addr", (u64)r.sp_dram_addr);
  sp.set("rd_len", (u64)r.sp_rd_len);
  sp.set("wr_len", (u64)r.sp_wr_len);
  sp.set("status", (u64)r.sp_status.load());
  sp.set("semaphore", (u64)r.sp_semaphore);
  sp.set("pc", (u64)r.sp_pc);
  data.set("sp", sp);
  json::Value dp = json::Value::object();
  dp.set("start", (u64)r.dpc_start);
  dp.set("end", (u64)r.dpc_end);
  dp.set("current", (u64)r.dpc_current.load());
  dp.set("clock", (u64)system.memory.dpcClockNow());
  dp.set("bufbusy", (u64)r.dpc_bufbusy.load());
  dp.set("pipebusy", (u64)r.dpc_pipebusy.load());
  dp.set("tmem", (u64)r.dpc_tmem.load());
  dp.set("status", (u64)r.dpc_status.load());
  data.set("dp", dp);
  json::Value vi = json::Value::object();
  vi.set("ctrl", (u64)r.vi_ctrl);
  vi.set("origin", (u64)r.vi_origin);
  vi.set("width", (u64)r.vi_width);
  vi.set("intr", (u64)r.vi_intr);
  vi.set("current", (u64)r.vi_current);
  vi.set("vstart", (u64)r.vi_vstart);
  vi.set("vburst", (u64)r.vi_vburst);
  vi.set("xscale", (u64)r.vi_xscale);
  vi.set("yscale", (u64)r.vi_yscale);
  // Contadores de progreso del video. Son lo unico que distingue "va lento" de "colgado"
  // desde fuera, y lo que usa la prueba de estado guardado para saber que la maquina sigue
  // avanzando: flips = buffers mostrados, fields = campos emitidos, syncs = listas de RDP.
  vi.set("flips", (u64)r.viFlips);
  vi.set("fields", (u64)r.viFields);
  vi.set("syncs", (u64)r.dpSyncs);
  data.set("vi", vi);
  json::Value ai = json::Value::object();
  ai.set("dram", (u64)r.ai_dram);
  ai.set("len", (u64)r.ai_len);
  ai.set("ctrl", (u64)r.ai_ctrl);
  ai.set("status", (u64)r.ai_status);
  ai.set("dacrate", (u64)r.ai_dacrate);
  ai.set("bitrate", (u64)r.ai_bitrate);
  ai.set("fifoCount", (u64)r.ai_fifo_count);
  data.set("ai", ai);
  json::Value pi = json::Value::object();
  pi.set("dram_addr", (u64)r.pi_dram_addr);
  pi.set("cart_addr", (u64)r.pi_cart_addr);
  pi.set("rd_len", (u64)r.pi_rd_len);
  pi.set("wr_len", (u64)r.pi_wr_len);
  pi.set("status", (u64)r.pi_status);
  // Latch del bus del cartucho (IO_BUSY): valor, si sigue vivo y cuanto le queda en ops.
  {
    const Memory& m = system.memory;
    const u64 now = m.cartNow();
    pi.set("latch", (u64)m.cartLatch);
    pi.set("latchValid", m.cartLatchValid);
    pi.set("latchLeft", (s64)(m.cartLatchExpiry - now));
    pi.set("cartNow", now);
  }
  data.set("pi", pi);
  json::Value si = json::Value::object();
  si.set("dram_addr", (u64)r.si_dram_addr);
  si.set("status", (u64)r.si_status);
  data.set("si", si);
}

// Decode the live VI framebuffer to RGBA8888. Reads VI origin/width/ctrl straight
// from the RCP register file (the exact buffer the console would be scanning out),
// then expands the pixels the same way the DAC does: 5/5/5/1 for 16bpp, direct
// 8/8/8/8 for 32bpp. Height is not a hardware register — it falls out of the active
// scan window, so we accept an optional `height` arg and default to what the VI scans.
// capture.screenshot {path?} / capture.video.start {path?,format?,every?,quality?,scale?,audio?} /
// capture.video.stop / capture.video.status. Los ficheros los escribe el emulador (PNG, MP4 y AVI
// MJPEG+PCM, ver src/video/capture.hpp); aqui solo se encargan y se espera el parte.
auto Server::cmdCapture(const std::string& cmd, const json::Value& args, json::Value& data) -> bool {
  auto stats = [&](const capture::VideoStats& s) {
    data.set("recording", s.recording).set("path", s.path).set("format", s.format)
        .set("width", s.width).set("height", s.height)
        .set("frames", s.frames).set("audioFrames", s.audioFrames).set("audioRate", s.audioRate)
        .set("fps", s.fps).set("seconds", s.seconds).set("bytes", s.bytes)
        .set("segments", s.segments).set("queued", s.queued);
  };
  if(cmd == "capture.screenshot") {
    // La atiende el hilo del nucleo al cerrar el campo o, en pausa, en su vuelta de espera.
    u64 id = capture::requestScreenshot(args.get("path").asString());
    std::string path, err;
    u32 w = 0, h = 0;
    bool ok = capture::waitScreenshot(id, args.has("timeout_ms") ? args.get("timeout_ms").asU32() : 5000, path, w, h, err);
    if(!ok) { data.set("msg", err); return false; }
    data.set("path", path).set("width", w).set("height", h).set("format", "png");
    return true;
  }
  if(cmd == "capture.video.start") {
    capture::VideoOpts o;
    o.path = args.get("path").asString();
    o.every = args.get("every").asU32(1);
    o.quality = args.get("quality").asU32(90);
    o.scale = args.get("scale").asU32(1);
    o.format = args.get("format").asString();
    const json::Value& a = args.get("audio");
    if(a.type == json::Value::Type::Bool) o.audio = a.b;
    std::string err;
    if(!capture::startVideo(o, err)) { data.set("msg", err); return false; }
    stats(capture::videoStats());
    return true;
  }
  if(cmd == "capture.video.stop") {
    if(!capture::recording()) { data.set("msg", "no hay grabacion en marcha"); return false; }
    stats(capture::stopVideo());
    return true;
  }
  if(cmd == "capture.video.status") { stats(capture::videoStats()); return true; }
  data.set("msg", "comando desconocido");
  return false;
}

// netplay.host {port?, relay?} / netplay.join {addr: host:puerto | rele/CODIGO} / netplay.stop / netplay.status. Juego en red por
// sincronizacion de entradas (src/net/netplay.hpp). Todas devuelven el estado de la sesion.
auto Server::cmdNetplay(const std::string& cmd, const json::Value& args, json::Value& data) -> bool {
  std::string err;
  if(cmd == "netplay.host") {
    if(!netplay::host(system, (u16)args.get("port").asU32(netplay::kDefaultPort), err,
                      args.get("relay").asString())) { data.set("msg", err); return false; }
  } else if(cmd == "netplay.join") {
    if(!netplay::join(system, args.get("addr").asString(), err)) { data.set("msg", err); return false; }
  } else if(cmd == "netplay.stop") {
    netplay::stop();
  } else if(cmd == "netplay.view") {
    // mode: full|rows|cols|quad|auto (o 0..4). Solo el anfitrion.
    const std::string m = args.get("mode").asString();
    static const char* kNames[5] = {"full", "rows", "cols", "quad", "auto"};
    int mode = -1;
    for(int i = 0; i < 5; i++) if(m == kNames[i]) mode = i;
    if(mode < 0 && m.size() == 1 && m[0] >= '0' && m[0] <= '4') mode = m[0] - '0';
    if(mode < 0) { data.set("msg", "mode: full|rows|cols|quad|auto"); return false; }
    if(!netplay::setView(mode, err)) { data.set("msg", err); return false; }
  } else if(cmd != "netplay.status") {
    data.set("msg", "comando desconocido");
    return false;
  }
  const netplay::Status s = netplay::status();
  data.set("active", s.active).set("host", s.host).set("synced", s.synced)
      .set("slot", (u64)s.slot).set("players", (u64)s.players).set("delay", s.delay)
      .set("field", s.field).set("epoch", s.epoch).set("desyncs", s.desyncs).set("checks", s.checks)
      .set("waitMs", s.waitMs).set("peer", s.peer).set("msg", s.msg).set("view", (u64)s.view)
      .set("room", s.room).set("publicAddr", s.publicAddr);
  return true;
}

auto Server::cmdViCapture(const json::Value& args, json::Value& data, std::vector<u8>& blob) -> bool {
  u32 origin, width, ctrl, autoH, visRows;
  {
    std::lock_guard<System::CoreMutex> lk(system.coreMutex);
    Rcp& r = system.memory.rcp;
    // frame=1: en entrelazado, el cuadro de los dos campos (ver Rcp::viFrameOrigin).
    origin = args.has("frame") && args.get("frame").asU32() ? r.viFrameOrigin()
                                                             : r.vi_origin & 0x00FFFFFF;
    width  = r.vi_width & 0xFFF;
    ctrl   = r.vi_ctrl;
    // Alto sin argumento: lo que el VI barre, como framebufferHash -- 240/288 lineas segun
    // NTSC/PAL (VI_V_SYNC) por Y_SCALE (2.10). Fijo a 240 cortaba PAL y 480i y leia de mas
    // con Y_SCALE < 1.
    const u32 ysc = r.vi_yscale & 0xfff;
    const u32 baseH = (r.viHalflines() >= 550) ? 288 : 240;
    autoH = ysc ? ((baseH * ysc) >> 10) : baseH;
    if(autoH == 0 || autoH > 576) autoH = baseH;
    // Filas por debajo de la ventana V_VIDEO: la tele saca borde negro, no la RDRAM que sigue
    // al framebuffer (PD: 218 lineas activas, las filas 219+ salian como ruido). Solo campo
    // simple; el cuadro entrelazado (frame=1) se deja como estaba.
    visRows = (args.has("frame") && args.get("frame").asU32()) || (ctrl & 0x40) ? 0 : r.viVisibleRows();
  }
  u32 type = ctrl & 0x3;                  // 0/1 blank, 2 = 16bpp 5551, 3 = 32bpp 8888
  if(width == 0 || (type != 2 && type != 3)) return false;
  u32 height = args.has("height") ? args.get("height").asU32() : autoH;
  if(height == 0 || height > 576) height = autoH;
  u32 bpp = (type == 3) ? 4 : 2;
  auto& ram = system.memory.rdram;
  // Solo se leen las filas que el VI barre: un framebuffer pegado al final de la RDRAM (PD,
  // 0x7DDC80 con 218 lineas) no tiene 240 filas detras y la captura fallaba.
  const u32 readRows = visRows && visRows < height ? visRows : height;
  u64 need = (u64)origin + (u64)width * readRows * bpp;
  if(need > ram.size()) return false;

  // El ultimo byte (32bpp) / el bit 0 (16bpp) del pixel NO es alfa: es la COBERTURA que el
  // VI usa para el antialias de bordes, y el DAC saca siempre imagen opaca. Meterlo en el
  // canal alfa del PNG hacia invisible todo lo que dibuja la CPU (que deja cobertura 0):
  // el menu de snapper64 salia en blanco -- fondo negro con alfa 0 -- y solo se veia lo que
  // habia pintado el RDP. La captura va opaca; la cobertura, si algun dia hace falta, es un
  // plano aparte, no el alfa.
  blob.resize((usize)width * height * 4);
  usize o = 0;
  const u32 blackFrom = visRows && visRows < height ? visRows * width : width * height;
  for(u32 i = 0; i < width * height; i++) {
    u32 p = origin + i * bpp;
    u8 R, G, B;
    if(i >= blackFrom) {
      R = G = B = 0;
    } else if(type == 3) {
      R = ram[p]; G = ram[p+1]; B = ram[p+2];
    } else {
      u16 px = (u16)((ram[p] << 8) | ram[p+1]);   // big-endian halfword
      u8 r5 = (px >> 11) & 0x1f, g5 = (px >> 6) & 0x1f, b5 = (px >> 1) & 0x1f;
      R = (r5 << 3) | (r5 >> 2);
      G = (g5 << 3) | (g5 >> 2);
      B = (b5 << 3) | (b5 >> 2);
    }
    blob[o++] = R; blob[o++] = G; blob[o++] = B; blob[o++] = 0xff;
  }
  data.set("width", (u64)width);
  data.set("height", (u64)height);
  data.set("origin", (u64)origin);
  data.set("bpp", (u64)(bpp * 8));
  data.set("format", "rgba8888");
  data.set("source", "rdram");
  data.set("visRows", (u64)visRows);
  return true;
}

// Dump the low-level RSP core: scalar GPRs, PC (into IMEM), running flag, and the
// 32 vector registers as 8×u16 lanes each (hex). Lets us inspect a stuck/parked
// microcode without a separate disassembler.
// Resumen del modelo de ciclos del RSP (rsptiming.hpp): ventana desde el ultimo prof.reset /
// prof.start (o el arranque), la ultima tarea terminada en BREAK y el reparto por OSTask.type.
static auto rspTimingJson(const RspTiming& t) -> json::Value {
  json::Value o = json::Value::object();
  const u64 cyc = t.cycle - t.cyc0;
  o.set("cycles", cyc);
  o.set("insns", t.insns);
  o.set("ipc", cyc ? (double)t.insns / (double)cyc : 0.0);
  o.set("stalls", t.stalls);
  o.set("pairs", t.pairs);
  o.set("bubbles", t.bubbles);
  o.set("dmaStall", t.dmaStall);
  o.set("dmas", t.dmas);
  o.set("tasks", t.tasks);
  json::Value l = json::Value::object();
  l.set("type", t.last.type); l.set("insns", t.last.insns); l.set("cycles", t.last.cycles);
  l.set("stalls", t.last.stalls); l.set("pairs", t.last.pairs); l.set("bubbles", t.last.bubbles);
  l.set("dmaStall", t.last.dmaStall);
  o.set("lastTask", l);
  json::Value by = json::Value::array();
  for(u32 i = 0; i < 8; i++) if(t.typeN[i]) {
    json::Value e = json::Value::object();
    e.set("type", (u64)i); e.set("tasks", t.typeN[i]); e.set("cycles", t.typeCyc[i]); e.set("insns", t.typeIns[i]);
    e.set("avgCycles", (double)t.typeCyc[i] / (double)t.typeN[i]);
    by.push(e);
  }
  o.set("byType", by);
  return o;
}

auto Server::cmdRspRegs(const json::Value& args, json::Value& data) -> void {
  // Con el RSP aparcado en un punto de ruptura su estado esta quieto y se lee sin candado (en
  // Threaded la CPU puede estar esperandolo en su barrera con coreMutex tomado).
  std::unique_lock<System::CoreMutex> lk(system.coreMutex, std::defer_lock);
  if(!system.memory.rsp.bpHit.load(std::memory_order_acquire)) lk.lock();
  Rsp& s = system.memory.rsp;
  data.set("pc", (u64)s.pc);
  data.set("running", s.running);
  data.set("sp_status", (u64)system.memory.rcp.sp_status.load());
  data.set("sp_pc", (u64)system.memory.rcp.sp_pc);
  if(s.tm) data.set("timing", rspTimingJson(*s.tm));   // KESTREL_RSP_TIMING=1
  json::Value g = json::Value::array();
  for(int i = 0; i < 32; i++) g.push(json::Value((u64)s.r[i]));
  data.set("gpr", g);
  // Vector file only when asked (verbose); default omits to keep the frame small.
  if(args.has("vpr") && (args.get("vpr").b || args.get("vpr").asU32() != 0)) {
    json::Value v = json::Value::array();
    for(int i = 0; i < 32; i++) {
      json::Value lanes = json::Value::array();
      for(int e = 0; e < 8; e++) lanes.push(json::Value((u64)s.vpr[i].uc(e)));
      v.push(std::move(lanes));
    }
    data.set("vpr", v);
  }
}

auto Server::cmdBpAdd(const json::Value& args, json::Value& data) -> void {
  u32 addr = args.get("addr").asU32();
  std::lock_guard<System::CoreMutex> lk(system.coreMutex);
  auto& bps = system.breakpoints;
  if(std::find(bps.begin(), bps.end(), addr) == bps.end()) bps.push_back(addr);
  data.set("addr", (u64)addr);
  data.set("count", (u64)bps.size());
}

auto Server::cmdBpDel(const json::Value& args, json::Value& data) -> void {
  std::lock_guard<System::CoreMutex> lk(system.coreMutex);
  auto& bps = system.breakpoints;
  if(args.has("addr")) {
    u32 addr = args.get("addr").asU32();
    bps.erase(std::remove(bps.begin(), bps.end(), addr), bps.end());
  } else {
    bps.clear();   // no addr → clear all
  }
  data.set("count", (u64)bps.size());
}

auto Server::cmdBpList(const json::Value&, json::Value& data) -> void {
  std::lock_guard<System::CoreMutex> lk(system.coreMutex);
  json::Value list = json::Value::array();
  for(u32 b : system.breakpoints) list.push(json::Value((u64)b));
  data.set("breakpoints", list);
  data.set("lastHit", (u64)system.lastBpHit.load());
}

// Puntos de ruptura del RSP: addr = direccion de IMEM (0x000..0xFFC; se acepta 0x04001xxx).
// rsp.bp.del sin addr los quita todos. rsp.bp.list da la lista y, si el RSP esta congelado en
// uno, hit/hitPc; se sigue con `resume`.
auto Server::cmdRspBp(const std::string& cmd, const json::Value& args, json::Value& data) -> void {
  // rsp.bp.list va sin candado: con el RSP congelado en Threaded la CPU puede tener coreMutex
  // tomado en su barrera. Solo lee atomicos.
  std::unique_lock<System::CoreMutex> lk(system.coreMutex, std::defer_lock);
  if(cmd != "rsp.bp.list") lk.lock();
  Rsp& r = system.memory.rsp;
  if(cmd == "rsp.bp.add" || (cmd == "rsp.bp.del" && args.has("addr"))) {
    const u32 slot = (args.get("addr").asU32() >> 2) & 1023;
    const bool add = cmd == "rsp.bp.add";
    const u8 was = r.bpMap[slot].exchange(add ? 1 : 0, std::memory_order_relaxed);
    if(add && !was) r.bpCount.fetch_add(1, std::memory_order_relaxed);
    if(!add && was) r.bpCount.fetch_sub(1, std::memory_order_relaxed);
  } else if(cmd == "rsp.bp.del") {
    for(auto& b : r.bpMap) b.store(0, std::memory_order_relaxed);
    r.bpCount.store(0, std::memory_order_relaxed);
  }
  const u32 n = r.bpCount.load(std::memory_order_relaxed);
  if(lk.owns_lock()) system.rspBpArmed = n != 0;
  json::Value list = json::Value::array();
  for(u32 i = 0; i < 1024; i++)
    if(r.bpMap[i].load(std::memory_order_relaxed)) list.push(json::Value((u64)(i << 2)));
  data.set("breakpoints", list);
  data.set("count", (u64)n);
  const bool hit = r.bpHit.load(std::memory_order_acquire);
  data.set("hit", hit);
  if(hit) data.set("hitPc", (u64)r.bpHitPc.load(std::memory_order_relaxed));
}

// Resume and block until PC reaches `addr` (or halt / timeout). Uses a temporary
// breakpoint so it composes with any user breakpoints. Never holds coreMutex
// while waiting — the run() thread needs it to step. Leaves the core paused at
// the stop point so the caller can inspect immediately.
auto Server::cmdRunUntil(const json::Value& args, json::Value& data) -> void {
  u32 addr = args.get("addr").asU32();
  u32 timeoutMs = args.has("timeout_ms") ? args.get("timeout_ms").asU32() : 5000;
  bool added = false;
  {
    std::lock_guard<System::CoreMutex> lk(system.coreMutex);
    auto& bps = system.breakpoints;
    if(std::find(bps.begin(), bps.end(), addr) == bps.end()) { bps.push_back(addr); added = true; }
    system.lastBpHit.store(0);
    if(system.cpu.halted) { system.cpu.halted = false; system.cpu.haltReason.clear(); }
    system.paused.store(false);
  }
  auto t0 = std::chrono::steady_clock::now();
  bool hit = false, timedOut = false;
  for(;;) {
    if(system.cpu.halted) break;
    if(system.paused.load()) { hit = (system.lastBpHit.load() == addr); break; }
    if(system.shutdown.load()) break;
    auto el = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
    if(el >= (double)timeoutMs) { timedOut = true; break; }
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  }
  {
    std::lock_guard<System::CoreMutex> lk(system.coreMutex);
    if(added) {
      auto& bps = system.breakpoints;
      bps.erase(std::remove(bps.begin(), bps.end(), addr), bps.end());
    }
    system.paused.store(true);
    data.set("hit", hit);
    data.set("timedOut", timedOut);
    // Si paro en OTRO punto de ruptura (o en un mem.watch), quien pregunta necesita saber cual.
    data.set("lastBpHit", system.lastBpHit.load());
    if(system.cpu.hostWatchHit) {
      data.set("watchPc", system.cpu.hostWatchHitPc);
      data.set("watchAddr", system.cpu.hostWatchHitAddr);
      data.set("watchWrite", system.cpu.hostWatchHitW);
    }
    data.set("pc", system.cpu.pc);
    data.set("halted", system.cpu.halted);
    if(system.cpu.halted) data.set("haltReason", system.cpu.haltReason);
    u32 op = guestOp(system, system.cpu.pc);
    data.set("op", (u64)op);
    data.set("disasm", CPU::disasm(op, system.cpu.pc));
  }
}

// Hotpath profiler control: prof.start (enable + clear both samplers), prof.stop
// (disable, keep counts), prof.reset (zero counts, keep enabled state). The CPU
// sampler buckets by physical address (16-byte resolution); the RSP sampler counts
// per IMEM instruction. Turn on, run the workload, then query prof.cpu / prof.rsp.
// Ciclos del RSP por OSTask.type (DMEM 0xFC0, 1 = grafica, 2 = audio) desde el ultimo
// prof.reset/prof.start. Sin modelo de tiempo: son los ciclos que ya cuenta el RSP. La tarea
// en curso va aparte (`partial`) y `other` es lo que no cae en ninguna de las dos (tareas
// paradas por la CPU sin BREAK): total = suma de cubos + partial + other.
auto Server::cmdRspTasks(json::Value& data) -> void {
  std::lock_guard<System::CoreMutex> lk(system.coreMutex);
  Rsp& s = system.memory.rsp;
  const u64 now = s.exactCycles();
  const u64 total = now > s.taskFrom ? now - s.taskFrom : 0;
  const bool run = !(system.memory.rcp.sp_status.load() & 1);
  const u64 kick = system.memory.spKickCycles > s.taskFrom ? system.memory.spKickCycles : s.taskFrom;
  const u64 partial = run && now > kick ? now - kick : 0;
  u64 sum = 0;
  json::Value by = json::Value::array();
  for(u32 i = 0; i < 8; i++) if(s.taskN[i]) {
    json::Value e = json::Value::object();
    e.set("type", (u64)i); e.set("tasks", s.taskN[i]); e.set("cycles", s.taskCyc[i]);
    e.set("avgCycles", (double)s.taskCyc[i] / (double)s.taskN[i]);
    e.set("pct", total ? 100.0 * (double)s.taskCyc[i] / (double)total : 0.0);
    by.push(e);
    sum += s.taskCyc[i];
  }
  data.set("total", total);
  data.set("running", run);
  data.set("partial", partial);
  data.set("other", total > sum + partial ? total - sum - partial : (u64)0);
  data.set("byType", by);
}

auto Server::cmdProfControl(const std::string& cmd, json::Value& data) -> void {
  std::lock_guard<System::CoreMutex> lk(system.coreMutex);
  if(cmd == "prof.start") {
    system.cpu.profEnable(true);
    system.memory.rsp.profOn = true; system.memory.rsp.profClear();
    system.memory.rsp.taskClear();
    if(system.memory.rsp.tm) system.memory.rsp.tm->clearStats();
  } else if(cmd == "prof.stop") {
    system.cpu.profEnable(false);
    system.memory.rsp.profOn = false;
  } else {  // prof.reset
    system.cpu.profClear();
    system.memory.rsp.profClear();
    system.memory.rsp.taskClear();
    if(system.memory.rsp.tm) system.memory.rsp.tm->clearStats();
  }
  data.set("profiling", system.cpu.profOn);
}

// metric: "exec" (por defecto, instrucciones ejecutadas por cubo de PC), "dmiss"/"imiss"
// (fallos de D$/I$ atribuidos al PC que los provoco, mismo cubo) o "dline" (fallos de D$
// por LINEA de datos de 16 B: que estructuras se pisan en la D$ direct-mapped de 8 KB).
// Los fallos solo se atribuyen bien con el interprete (KESTREL_JIT=0): se avisa en "warn".
auto Server::cmdProfCpu(const json::Value& args, json::Value& data) -> void {
  u32 topN = args.has("top") ? args.get("top").asU32() : 20;
  const std::string metric = args.has("metric") ? args.get("metric").asString() : "exec";
  std::lock_guard<System::CoreMutex> lk(system.coreMutex);
  CPU& c = system.cpu;
  const std::vector<u32>* src = &c.profBuckets;
  u64 mtotal = c.profTotal;
  bool dline = false;
  if(metric == "dmiss")      { src = &c.profDMiss; mtotal = c.profDMissTotal; }
  else if(metric == "imiss") { src = &c.profIMiss; mtotal = c.profIMissTotal; }
  else if(metric == "dline") { src = &c.profDLine; mtotal = c.profDMissTotal; dline = true; }
  else if(metric == "stall") { src = &c.profStall; mtotal = c.profStallTotal; }
  bool vexec = false;
  if(metric == "vexec") { src = &c.profVirt; mtotal = c.profVirtTotal; vexec = true; }
  std::vector<u32> timeBuf;   // "time": ciclos = instrucciones + paradas, por cubo
  if(metric == "time" && !c.profStall.empty()) {
    timeBuf.resize(c.profBuckets.size());
    for(size_t i = 0; i < timeBuf.size(); i++) timeBuf[i] = c.profBuckets[i] + c.profStall[i];
    src = &timeBuf; mtotal = c.profTotal + c.profStallTotal;
  }
  else if(metric != "exec" && metric != "stall" && metric != "dmiss" && metric != "imiss" && metric != "dline" && metric != "time" && metric != "vexec")
    data.set("warn", std::string("metric desconocida, uso exec"));
  // El interprete muestrea en CPU::step(); el JIT, por bloque en su driver (jit_run.cpp).
  if(envFlag("KESTREL_JIT", true))
    data.set("warn", std::string(metric == "exec"
        ? (envFlag("KESTREL_JIT_NOLINK", false) ? "JIT sin enlaces: cada bloque cuenta entero en su PC de entrada (16 B)" : "JIT activo: un bloque cuenta entero en su PC de entrada y una cadena enlazada en la del bloque cabeza; KESTREL_JIT_NOLINK=1 reparte por bloque")
        : "JIT activo: los fallos de cache solo se atribuyen con KESTREL_JIT=0"));
  std::vector<std::pair<u32, u32>> hot;   // (count, bucket)
  hot.reserve(4096);
  for(u32 i = 0; i < (u32)src->size(); i++)
    if((*src)[i]) hot.push_back({(*src)[i], i});
  if(hot.size() > topN)
    std::partial_sort(hot.begin(), hot.begin() + topN, hot.end(),
                      [](auto& a, auto& b){ return a.first > b.first; });
  else
    std::sort(hot.begin(), hot.end(), [](auto& a, auto& b){ return a.first > b.first; });

  json::Value list = json::Value::array();
  u64 total = mtotal ? mtotal : 1;
  for(u32 k = 0; k < hot.size() && k < topN; k++) {
    u32 phys = hot[k].second << CPU::kProfShift;
    if(vexec) {   // PC virtual de kseg2 (codigo paginado): sin desensamblado (el marco cambia)
      json::Value e = json::Value::object();
      e.set("va", (u64)(CPU::kProfVBase + (hot[k].second << CPU::kProfShift)));
      e.set("count", (u64)hot[k].first);
      list.push(e);
      continue;
    }
    if(dline) {   // linea de DATOS: sin desensamblado; simbolo mas cercano si hay mapa
      json::Value e = json::Value::object();
      e.set("phys", (u64)phys);
      e.set("kseg0", (u64)(0x8000'0000u | phys));
      e.set("set", (u64)((phys >> 4) & 0x1ff));   // linea de la D$ (8 KB / 16 B = 512)
      e.set("count", (u64)hot[k].first);
      e.set("pct", 100.0 * (double)hot[k].first / (double)total);
      list.push(e);
      continue;
    }
    json::Value e = json::Value::object();
    e.set("phys", (u64)phys);
    e.set("kseg0", (u64)(0x8000'0000u | phys));            // convenience VA for disasm/lookup
    e.set("count", (u64)hot[k].first);
    e.set("pct", 100.0 * (double)hot[k].first / (double)total);
    u32 op = system.memory.read32(0x8000'0000u | phys);    // first instr in the 16-byte bucket
    e.set("disasm", CPU::disasm(op, 0x8000'0000u | phys));
    // Con --symbols / sym.load: funcion+off, y la VA por la que se ejecuta (TLB o KSEG0)
    if(globalSymbols().loaded()) {
      u32 va = 0;
      auto h = globalSymbols().codePhys(c, phys, va);
      if(h.ok) { e.set("sym", Symbols::format(h)); e.set("va", (u64)va); }
    }
    list.push(e);
  }
  data.set("metric", metric);
  data.set("total", (u64)mtotal);
  data.set("execTotal", (u64)c.profTotal);
  data.set("dmissTotal", c.profDMissTotal);
  data.set("imissTotal", c.profIMissTotal);
  data.set("enabled", c.profOn);
  data.set("resolutionBytes", (u64)(1u << CPU::kProfShift));
  data.set("hot", list);
}

// Con KESTREL_RSP_TIMING=1 cada ranura lleva ademas `cycles` (ciclos del modelo de pipeline
// cargados a esa instruccion: emision + paradas + burbuja + espera de DMA), `stalls` (paradas
// RAW y store-tras-load) y `pairs` (veces que salio en pareja SU+VU), y `metric=cycles|stalls`
// ordena por ellos. Ver src/rsp/rsptiming.hpp.
auto Server::cmdProfRsp(const json::Value& args, json::Value& data) -> void {
  u32 topN = args.has("top") ? args.get("top").asU32() : 20;
  const std::string metric = args.has("metric") ? args.get("metric").asString() : "count";
  std::lock_guard<System::CoreMutex> lk(system.coreMutex);
  Rsp& s = system.memory.rsp;
  const RspTiming* t = s.tm;
  const u32* key = s.profPc;
  if(t && metric == "cycles") key = t->slotCyc;
  else if(t && metric == "stalls") key = t->slotStall;
  else if(metric != "count") data.set("warn", std::string(t ? "metric desconocida, uso count" : "cycles/stalls piden KESTREL_RSP_TIMING=1"));
  std::vector<std::pair<u32, u32>> hot;   // (clave, imem slot)
  for(u32 i = 0; i < 1024; i++) if(key[i]) hot.push_back({key[i], i});
  std::sort(hot.begin(), hot.end(), [](auto& a, auto& b){ return a.first > b.first; });

  json::Value list = json::Value::array();
  u64 total = s.profTotal ? s.profTotal : 1;
  for(u32 k = 0; k < hot.size() && k < topN; k++) {
    json::Value e = json::Value::object();
    const u32 sl = hot[k].second;
    e.set("imem", (u64)(sl << 2));   // IMEM byte address
    e.set("count", (u64)s.profPc[sl]);
    e.set("pct", 100.0 * (double)s.profPc[sl] / (double)total);
    if(t) {
      e.set("cycles", (u64)t->slotCyc[sl]);
      e.set("stalls", (u64)t->slotStall[sl]);
      e.set("pairs", (u64)t->slotPair[sl]);
      const u64 tc = t->cycle - t->cyc0;
      e.set("cyclesPct", 100.0 * (double)t->slotCyc[sl] / (double)(tc ? tc : 1));
    }
    // Palabra que hay AHORA en ese hueco (big-endian). Cada tarea recarga el IMEM: si el
    // hueco lo comparten varios microcodigos, la palabra es la del ultimo cargado.
    const auto& im = system.memory.imem;
    u32 o = hot[k].second << 2;
    if(o + 4 <= im.size())
      e.set("word", (u64)((u32)im[o] << 24 | (u32)im[o + 1] << 16 | (u32)im[o + 2] << 8 | im[o + 3]));
    list.push(e);
  }
  json::Value tagged = json::Value::array();
  const Rsp::ProfTag* pt = s.profT.get();
  for(u32 sl = 0; pt && sl < 1024; sl++) for(u32 w = 0; w < 4; w++) {
    if(!pt->cnt[sl][w]) continue;
    json::Value e = json::Value::object();
    e.set("imem", (u64)(sl << 2));
    e.set("word", (u64)pt->tag[sl][w]);
    e.set("count", (u64)pt->cnt[sl][w]);
    e.set("cycles", (u64)pt->cyc[sl][w]);
    tagged.push(e);
  }
  data.set("tagged", tagged);
  data.set("taggedOverflow", (u64)(pt ? pt->over : 0));
  data.set("total", (u64)s.profTotal);
  data.set("enabled", s.profOn);
  data.set("hot", list);
  if(t) data.set("timing", rspTimingJson(*t));
}

// --- pad.set / pad.get -------------------------------------------------------
// Inyecta el mando 1 desde la red. Existe porque el estado del mando lo publica el bucle
// de la ventana cada cuadro: escribir los botones "a pelo" por mem.write no sirve de nada,
// el siguiente cuadro los pisa. Aqui la capa remota manda mientras le queden sondeos.
//
// La duracion se mide en SONDEOS del joybus del mando 1, no en milisegundos. Es la unica
// unidad que el juego percibe: un juego que lee el mando una vez por cuadro ve `polls`
// cuadros de pulsacion sea cual sea la velocidad a la que corra el emulador, y al agotarse
// vuelve el mando del anfitrion, o sea que el juego ve el FLANCO DE BAJADA -- que es lo que
// esperan los menus, y lo que una variable de entorno fija (KESTREL_BUTTONS) no puede dar.
//
// args: buttons  = palabra de 16 bits del mando (A=0x8000 ... C-der=0x0001, START=0x1000),
//                  o una lista por nombre: "START,A" / "dup+z".
//       stick_x/stick_y = -80..80 (rango analogico que reporta el mando N64).
//       polls    = sondeos que dura; 0 = soltar ya (devuelve el mando al anfitrion),
//                  -1 = hasta nueva orden. Por defecto 6 (~6 cuadros = una pulsacion).
auto Server::cmdPad(const std::string& cmd, const json::Value& args, json::Value& data) -> bool {
  Memory& m = system.memory;
  // `pad` elige el conector, 1..4. Por defecto el 1, que es lo que quiere quien solo
  // conduce un mando y no quiere saber que hay cuatro.
  int idx = args.has("pad") ? args.get("pad").asInt() : 1;
  if(idx < 1 || idx > 4) { data.set("msg", "pad: el conector va de 1 a 4"); return false; }
  idx -= 1;
  if(cmd == "pad.get") {
    s32 left = m.padRemotePolls[idx].load();
    s32 st   = m.padRemoteStick[idx].load();
    data.set("pad", (s64)(idx + 1));
    data.set("connected", m.padPort[idx].connected);
    data.set("accessory", (s64)m.padPort[idx].accessory);
    data.set("rumble", m.padPort[idx].rumble);
    data.set("remote", left != 0);
    data.set("polls_left", (s64)left);
    data.set("buttons", (u64)(left != 0 ? m.padRemoteButtons[idx].load() : m.padPort[idx].buttons));
    data.set("stick_x", (s64)(left != 0 ? (s8)(st & 0xff) : m.padPort[idx].stickX));
    data.set("stick_y", (s64)(left != 0 ? (s8)((st >> 8) & 0xff) : m.padPort[idx].stickY));
    return true;
  }
  // Nombres tal y como los llama el SDK (CONT_*), en minusculas y sin prefijo.
  static const struct { const char* n; u32 bit; } kNames[] = {
    {"a",0x8000},{"b",0x4000},{"z",0x2000},{"start",0x1000},
    {"dup",0x0800},{"ddown",0x0400},{"dleft",0x0200},{"dright",0x0100},
    {"l",0x0020},{"r",0x0010},
    {"cup",0x0008},{"cdown",0x0004},{"cleft",0x0002},{"cright",0x0001},
  };
  u32 btn = 0;
  json::Value bv = args.get("buttons");
  if(bv.isString()) {
    std::string s = bv.asString(), tok;
    for(usize i = 0; i <= s.size(); i++) {
      char c = i < s.size() ? s[i] : ',';
      if(c == ',' || c == '+' || c == ' ' || c == '|') {
        if(!tok.empty()) {
          u32 hit = 0;
          for(auto& e : kNames) if(tok == e.n) hit = e.bit;
          if(!hit) { data.set("msg", "pad.set: boton desconocido '" + tok + "'"); return false; }
          btn |= hit; tok.clear();
        }
      } else tok += (char)std::tolower((unsigned char)c);
    }
  } else btn = bv.asU32() & 0xffff;

  int sx = args.has("stick_x") ? args.get("stick_x").asInt() : 0;
  int sy = args.has("stick_y") ? args.get("stick_y").asInt() : 0;
  if(sx >  80) sx =  80; else if(sx < -80) sx = -80;
  if(sy >  80) sy =  80; else if(sy < -80) sy = -80;
  s32 polls = args.has("polls") ? args.get("polls").asInt() : 6;

  m.padRemoteButtons[idx].store(btn, std::memory_order_relaxed);
  m.padRemoteStick[idx].store(((s32)(u8)(s8)sy << 8) | (u8)(s8)sx, std::memory_order_relaxed);
  m.padRemotePolls[idx].store(polls, std::memory_order_release);   // publica el resto antes
  data.set("pad", (s64)(idx + 1));
  data.set("buttons", (u64)btn);
  data.set("stick_x", (s64)sx);
  data.set("stick_y", (s64)sy);
  data.set("polls", (s64)polls);
  return true;
}

// Simbolos del invitado (PD64_pending P5). sym.load {path} carga un map de GNU ld (tambien
// `--symbols` al arrancar); sym.lookup {addr} -> funcion+off (codigo si cae en .text, si
// no el simbolo mas cercano), sym.lookup {name} -> direccion.
auto Server::cmdSym(const std::string& cmd, const json::Value& args, json::Value& data) -> bool {
  Symbols& syms = globalSymbols();
  if(cmd == "sym.load") {
    std::string err;
    if(!syms.load(args.get("path").asString(), err)) { data.set("msg", err); return false; }
    data.set("path", syms.path());
    data.set("symbols", (u64)syms.count());
    return true;
  }
  if(!syms.loaded()) { data.set("msg", "no symbols loaded (--symbols <map> or sym.load)"); return false; }
  if(args.has("name")) {
    u32 va = 0;
    std::string n = args.get("name").asString();
    if(!syms.find(n, va)) { data.set("msg", "symbol not found: " + n); return false; }
    data.set("name", n);
    data.set("addr", (u64)va);
    return true;
  }
  u32 va = args.get("addr").asU32();
  auto h = syms.code(va);
  bool isCode = h.ok;
  if(!h.ok) h = syms.any(va);
  data.set("addr", (u64)va);
  data.set("code", isCode);
  if(h.ok) { data.set("sym", Symbols::format(h)); data.set("base", (u64)h.addr); }
  return true;
}

}  // namespace kestrel::telemetry
