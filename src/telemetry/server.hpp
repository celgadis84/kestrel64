#pragma once
// Telemetry server -- in-core half of the MCP bridge (JSON + binary frames over TCP).
//
// Binds 127.0.0.1 and dispatches command requests (memory, CPU, RSP/RDP, state, profiling,
// netplay, pad injection...) against the live System. The debugger window uses the same
// dispatch through call(), so there is a single access path to the core.
//
// Invariants:
// - One thread per client, but DISPATCH is serialised by dispatchMx, so each command sees a
//   consistent state. Commands that wait on the core (frame.advance, cpu.run_until,
//   rewind.step, state.save/load) skip dispatchMx so they do not freeze other clients.
// - CPU control/inspection handlers take coreMutex; the server never runs on the core thread.
// - stop() closes the listener and every live connection to wake threads blocked in recv.
//
// Threads: serve() blocks on a dedicated thread (System::teleThread) and spawns the per-client
// workers; it ends on stop() or system shutdown. call() may be invoked from the debugger
// thread. `stopping` is atomic; `clients` is guarded by clientsMx.
// kestrel64 — telemetry server. Length-framed JSON(+binary) over TCP; the in-core
// half of the MCP bridge. Runs on its own thread, dispatches command requests
// against the live System state.

#include "../core/types.hpp"
#include "../net/tcp.hpp"
#include "json.hpp"
#include "../gpurdp/gpurdp.hpp"
#include <atomic>
#include <memory>
#include <mutex>
#include <vector>

namespace kestrel {

struct System;

namespace telemetry {

struct Server {
  explicit Server(System& sys) : system(sys) {}

  // Bind + serve on 127.0.0.1:port. Blocks (run this on a dedicated thread) until
  // stop() is called or the system shuts down. Returns after the socket closes.
  auto serve(u16 port) -> void;
  auto stop() -> void;

  // Despacho EN PROCESO: la ventana del depurador llama por aqui con las mismas ordenes que
  // el MCP, bajo el mismo dispatchMx, asi que ve exactamente lo mismo que un cliente TCP.
  auto call(const json::Value& req, const std::vector<u8>& reqBlob, json::Value& reply,
            std::vector<u8>& blob) -> void;

private:
  System& system;
  net::TcpServer tcp;
  std::atomic<bool> stopping{false};

  // Un hilo por cliente (el puente MCP, scripts, el lanzador...), pero el DESPACHO va
  // serializado: cada orden ve el mismo estado consistente que cuando solo habia un
  // cliente. Las conexiones vivas se guardan para poder cerrarlas desde stop() y
  // despertar a los hilos que estan bloqueados en recv.
  std::mutex dispatchMx;
  std::mutex clientsMx;
  std::vector<std::shared_ptr<net::TcpConn>> clients;

  // Atiende una conexion hasta que se cierra. Corre en su propio hilo.
  auto serveClient(std::shared_ptr<net::TcpConn> conn) -> void;

  // Dispatch one request; fills `reply` JSON and optional `blob`.
  auto dispatch(const json::Value& req, const std::vector<u8>& reqBlob, json::Value& reply,
                std::vector<u8>& blob) -> void;
  // Ordenes del depurador y de carga en caliente (server_dbg.cpp). Devuelve false si `cmd`
  // no es suya; si es suya, `err` vacio = exito.
  auto dispatchDbg(const std::string& cmd, const json::Value& args, const std::vector<u8>& reqBlob,
                   json::Value& data, std::vector<u8>& blob, std::string& err) -> bool;
  auto dbgFb(const json::Value& args, json::Value& data, std::vector<u8>& blob, std::string& err) -> void;
  auto dbgCodeLoad(const json::Value& args, const std::vector<u8>& reqBlob, json::Value& data, std::string& err) -> void;
  auto dbgRspLoad(const json::Value& args, const std::vector<u8>& reqBlob, json::Value& data, std::string& err) -> void;
  auto dbgRomLoad(const json::Value& args, json::Value& data, std::string& err) -> void;
  auto dbgRomReload(const json::Value& args, json::Value& data, std::string& err) -> void;
  auto dbgUsb(const std::string& cmd, const json::Value& args, const std::vector<u8>& reqBlob, json::Value& data, std::vector<u8>& blob, std::string& err) -> void;

  // Command handlers.
  auto cmdStatus(const json::Value& args, json::Value& data) -> void;
  auto cmdMemRegions(const json::Value& args, json::Value& data) -> void;
  auto cmdMemRead(const json::Value& args, json::Value& data, std::vector<u8>& blob) -> bool;
  auto cmdMemWrite(const json::Value& args, const std::vector<u8>& blob, json::Value& data) -> bool;
  auto cmdMemWrtag(const json::Value& args, json::Value& data) -> std::string;

  // CPU control/inspection (all take coreMutex).
  auto cmdCpuRegs(const json::Value& args, json::Value& data) -> void;
  auto cmdCpuStep(const json::Value& args, json::Value& data) -> void;
  auto cmdCpuDisasm(const json::Value& args, json::Value& data) -> bool;
  auto cmdRunControl(const std::string& cmd, json::Value& data) -> void;
  auto cmdFrameAdvance(const json::Value& args, json::Value& data) -> void;
  auto cmdRewind(const json::Value& args, json::Value& data) -> bool;
  auto cmdState(const std::string& cmd, const json::Value& args, json::Value& data) -> bool;
  auto cmdRcpRegs(const json::Value& args, json::Value& data) -> void;
  auto cmdRdpStats(const std::string& cmd, json::Value& data) -> void;
  gpurdp::Stats gpuStats0{};   // contadores de GPU-RDP al ultimo rdp.stats.reset
  auto cmdRspRegs(const json::Value& args, json::Value& data) -> void;
  auto cmdRspTasks(json::Value& data) -> void;
  // Decode the live VI framebuffer to RGBA8888 (blob) + geometry (data).
  auto cmdViCapture(const json::Value& args, json::Value& data, std::vector<u8>& blob) -> bool;
  auto cmdCapture(const std::string& cmd, const json::Value& args, json::Value& data) -> bool;
  auto cmdNetplay(const std::string& cmd, const json::Value& args, json::Value& data) -> bool;
  auto cmdBpAdd(const json::Value& args, json::Value& data) -> void;
  auto cmdBpDel(const json::Value& args, json::Value& data) -> void;
  auto cmdBpList(const json::Value& args, json::Value& data) -> void;
  auto cmdRspBp(const std::string& cmd, const json::Value& args, json::Value& data) -> void;
  auto cmdRunUntil(const json::Value& args, json::Value& data) -> void;
  auto cmdProfControl(const std::string& cmd, json::Value& data) -> void;
  auto cmdProfCpu(const json::Value& args, json::Value& data) -> void;
  auto cmdSym(const std::string& cmd, const json::Value& args, json::Value& data) -> bool;
  auto cmdProfRsp(const json::Value& args, json::Value& data) -> void;
  auto cmdPad(const std::string& cmd, const json::Value& args, json::Value& data) -> bool;
};

}  // namespace telemetry
}  // namespace kestrel
