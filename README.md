# kestrel64 — N64 emulator

Multithreaded, telemetry-native Nintendo 64 emulator, written from scratch in C++20.
Built to run N64 games (especially Perfect Dark) fast on weak-single-thread / idle-GPU
hosts, where cycle-accurate cooperative-single-thread emulators (ares, cen64) hit an
architectural ceiling — without giving up determinism or hardware accuracy.

**State: playable.** n64-systemtest scores **0 of 3721 failures** (plus 0/2 timing, 0/6
cycle). Super Mario 64, Perfect Dark, Donkey Kong 64 and libdragon homebrew boot, render
and play, with audio, four controllers, save types, save states, rewind and TAS movies.

## Why another emulator

A single-threaded cooperative cothread core runs CPU, RSP and RDP one after another on
one host thread, so on an old CPU with a weak single thread (this workspace's host is an
i7-870, 2009 Nehalem, with an RX570 mostly idle) the low-level RSP cost per cycle sets the
ceiling, however many cores sit idle. That is a design limit, not a bug: no code or flag
lever inside such a core moves it.

kestrel64's bet is architectural:

- **Multithreaded from line one.** Real OS threads for CPU / RSP / RDP / audio, not
  cooperative cothreads.
- **Deterministic anyway.** Threading is not allowed to buy speed with drift: the RCP runs
  in two modes, `Lockstep` (the oracle) and `Threaded` (default), and both must produce the
  *same guest state hash and the same framebuffer*. Everything the guest can observe —
  DPC registers, MI interrupts, DMA visibility — is dated on a guest-time schedule taken by
  the thread that issued the work, never by whichever host thread happens to finish first.
- **Telemetry-native core.** A purpose-built length-framed JSON+binary server is baked into
  the core. Bulk data — RAM dumps, framebuffers — rides as raw bytes with zero hex/base64
  overhead. A Python MCP bridge (`tools/mcp/kestrel_mcp.py`) exposes it to an agent.
- **Own rasterizers, bit for bit.** The GPU rasterizer is **GPU-RDP** (own, Vulkan
  compute) and it matches the CPU **SoftRDP** rasterizer exactly; SoftRDP is the oracle and
  the path for hosts with no usable GPU. The RSP vector unit follows the shared SSE4.1
  reference.

## Performance

Same host (i7-870, 2009; RX570), GPU rasterizer of the time (a third-party Vulkan backend, since replaced by GPU-RDP), threaded RCP + both dynarecs,
measured 2026-09-17 as wall clock for a fixed amount of guest work:

| Benchmark | Wall clock |
|-----------|-----------|
| junkrunner64 (libdragon), 200 buffer swaps | 8.1 s |
| Perfect Dark, 600 buffer swaps | 13.4 s |
| Super Mario 64, 300 buffer swaps | 8.3 s |
| Donkey Kong 64, 1500 M instructions | 13.2 s |

Those numbers move most when a *host* cost is removed without touching guest semantics -
one recent example: the RSP thread was polling the CPU thread's retired-instruction
counter on every spin turn while waiting for a rendezvous, stealing that cache line from
the thread that is the actual bottleneck; sampling it once every 64 turns bought 12.8% on
junkrunner64 and 9.2% on Perfect Dark with a bit-identical framebuffer. The log of what
worked, what regressed and what was reverted lives in `docs/history/STATUS-2026.md` and
`docs/baselines/timings.md`.

## What is implemented

| Area | State |
|------|-------|
| **CPU** | R4300i interpreter (full ISA, FPU, TLB, exceptions) **+ x86-64 dynarec** (default ON, oracle = interpreter): block linking, indirect-target cache, soft TLB, guest idle-loop skipping |
| **Caches / timing** | I-cache and D-cache emulated *and charged*; configurable CPI (default 1.4), cartridge/PI bus latch, physical cycle model mode |
| **RSP** | LLE interpreter with SSE4.1 vector unit **+ RSP dynarec** (default ON, oracle = RSP interpreter), per-microcode-image code cache |
| **RDP** | **GPU-RDP** (own, Vulkan compute, default) and own SoftRDP rasterizer, bit-identical (CPU oracle; fill/shade/texture triangles, z-buffer, texrects, all tile modes, combiner, blender, TLUT, 4-bit, YUV, coverage/AA subsamples) |
| **RDP timing** | GCLK cost model per span, DPC counters, SYNC_FULL fence semantics, FIFO backpressure |
| **VI / video** | Real scanout clock, filters, scaling/aspect, GLFW window, framebuffer capture |
| **Audio** | AI DAC model + host sink (waveOut on Windows, miniaudio elsewhere), audible in all supported games |
| **Peripherals** | PIF/joybus, four controllers, Controller Pak (`.mpk`), Rumble/Transfer dialog, EEPROM 4k/16k, SRAM 256k/768k, FlashRAM |
| **Player features** | Save states, rewind, TAS movies (`.k64m`), GameShark cheats, overclock per clock domain, graphical launcher + installer |
| **Introspection** | Telemetry/MCP server, host sampling profiler, guest hot-path profiler, event ring, write tags, corruption canaries |

Docs: start with the architecture overview, [`docs/ARCHITECTURE.md`](docs/ARCHITECTURE.md)
(Spanish: [`docs/ARQUITECTURA.md`](docs/ARQUITECTURA.md)); the full index is
[`docs/README.md`](docs/README.md). Current status per subsystem in `docs/STATUS.md` (the
chronological log is `docs/history/STATUS-2026.md`), remaining gaps in `docs/GAPS.md`, design
notes in
`docs/ARCH-THREADING.md`, `docs/JIT-PLAN.md`, `docs/RDP-TIMING.md`, `docs/RSP-JIT.md`,
`docs/VI-CLOCK.md`, `docs/GPU-RDP.md`, and the rest of `docs/`.

## Build

Windows and Linux x86-64 are supported; macOS x86-64 builds from the same sources but is untested
(no native ARM64 yet: Apple Silicon needs Rosetta 2). Per-platform status:
[`docs/MULTIPLATAFORMA.md`](docs/MULTIPLATAFORMA.md).

### Windows

Toolchain is clang from MSYS2 CLANG64; the build is CMake + Ninja.

```bash
export PATH=/c/msys64/clang64/bin:$PATH
sh scripts/release.sh        # all build trees + launcher + packaged dist/
```

Individual trees, when a single A/B build is enough:

```bash
cmake -B build      -G Ninja -DKESTREL_GPU=OFF      # SoftRDP only (no GPU needed)
cmake -B build-gpu -G Ninja -DKESTREL_GPU=ON       # GPU-RDP (Vulkan) backend
cmake --build build-gpu -j8
```

`-DKESTREL_STATIC=ON` produces a self-contained `.exe` (libc++/GLFW linked in).

### Linux / macOS

Ubuntu 24.04 packages: `clang-18 lld-18 llvm-18 libc++-18-dev libc++abi-18-dev ninja-build cmake
glslang-tools libglfw3-dev`. macOS (Homebrew): `ninja glslang glfw`, plus `vulkan-loader molten-vk`
for GPU-RDP, and drop the last four flags.

```bash
cmake -B build-gpu -G Ninja -DCMAKE_BUILD_TYPE=Release -DKESTREL_GPU=ON -DKESTREL_BUILD_LOCAL=OFF \
      -DCMAKE_C_COMPILER=clang-18 -DCMAKE_CXX_COMPILER=clang++-18 \
      -DCMAKE_CXX_FLAGS=-stdlib=libc++ -DCMAKE_EXE_LINKER_FLAGS=-fuse-ld=lld
cmake --build build-gpu
sh scripts/dist_unix.sh build-gpu     # portable .tar.gz
```

## Run

```bash
build-gpu/kestrel64.exe game.z64 --run       # free-run; without --run it starts paused
build-gpu/kestrel64 game.z64 --play          # Linux / macOS; --library opens the ROM library
```

Behaviour is driven by `KESTREL_*` environment variables — the full, annotated list lives
in `CLAUDE.md`. The ones worth knowing first:

| Variable | Meaning |
|----------|---------|
| `KESTREL_GPURDP=0` | use SoftRDP instead of the default GPU-RDP |
| `KESTREL_THREADS=0` | Lockstep RCP — the determinism oracle |
| `KESTREL_JIT=0` / `KESTREL_RSPJIT=0` | fall back to the interpreters |
| `KESTREL_MAXINSN`, `KESTREL_MAXFLIPS` | stop caps (always use one in scripted runs) |
| `KESTREL_HEARTBEAT=1` | live MIPS, % of N64 speed, worker occupancy, audio starvation |
| `KESTREL_VIDEO=1` | open the video window |

## Validation

Every change has to survive the gates before it counts:

```bash
sh scripts/gate_all.sh      # systemtest (interp/JIT/threaded), krom RDP suite, game hashes
sh scripts/gate_gpurdp.sh   # the same material against GPU-RDP (Vulkan compute)
```

The repository ships no ROMs: [`docs/TESTING.md`](docs/TESTING.md) (Spanish:
[`docs/PRUEBAS.md`](docs/PRUEBAS.md)) lists where to get each public test suite, where to put
it and what checks it; commercial games are optional local checks only.
`scripts/validate.py` is the engine underneath; `docs/baselines/timings.md` records the
wall-clock baseline of each battery, because a gate that normally takes 17 s and is still
running at 300 s is a deadlock, not slowness.

The two invariants that decide whether a change is acceptable:

1. **Lockstep == Threaded** — same guest state hash and same framebuffer md5.
2. **Interpreter == dynarec** — for both the CPU and the RSP.

Accuracy references: n64-systemtest (0/3721), the krom RDP suite (371 ROMs, per-pixel
against PNG references; mean 96.47 on the static subset), and Thar0's RDP-Timing-Tests.

## Telemetry / MCP protocol

Purpose-built for agent-driven development: JSON for structure, raw bytes for bulk. TCP,
default port **9128**, length-prefixed frames (no line scanning; binary-safe).

```
[u32 LE totalLen][totalLen bytes payload]
payload = [u32 LE jsonLen][jsonLen bytes JSON][ (totalLen-4-jsonLen) bytes binary blob ]
```

- Request:  JSON `{"id": <n>, "cmd": "<name>", "args": {...}}`, no blob.
- Reply OK:  JSON `{"id": <n>, "ok": true, "data": {...}}`, optional trailing blob.
- Reply err: JSON `{"id": <n>, "ok": false, "error": "<msg>"}`.

Bulk replies (`mem.read`, `fb.read`) put metadata in `data` and the raw bytes in the blob,
so a 4 KB RAM dump is 4 KB on the wire, not 8 KB of hex. The Python bridge reassembles
frames and only hexes at the tool boundary. Commands cover CPU/RSP/RCP registers, memory
(including cache-coherent reads), disassembly, stepping and breakpoints, frame advance,
framebuffer capture, controller injection and the hot-path profilers.

## Layout

```
src/core/     memory map, RCP bus, DMA, scheduler, system loop
src/cpu/      R4300i interpreter + dynarec
src/rsp/      RSP LLE interpreter, vector unit, RSP dynarec
src/rdp/      SoftRDP rasterizer
src/gpurdp/   GPU-RDP (Vulkan compute rasterizer)
src/video/    VI scanout, presentation, window
src/audio/    AI + host sink
src/ui/       launcher and in-emulator UI
src/telemetry/ length-framed JSON+binary server
tools/mcp/    Python MCP bridge
scripts/      build, gates, packaging, profiling helpers
docs/         status, design notes, baselines
test/         unit and subsystem tests
```

## License

MIT, see [LICENSE](LICENSE). Bundled and statically linked third-party code keeps its own
license, all of them permissive; [THIRD-PARTY.txt](THIRD-PARTY.txt) carries the notices and
ships inside the release zip, because the released executables are statically linked and the
code is therefore *in* the binary:

| Component | License |
|---|---|
| `third_party/rdp-luts/` (blender divider table from parallel-rdp) — Themaister | MIT |
| `third_party/miniaudio/` (Linux/macOS audio) — David Reid | MIT-0 / public domain |
| `third_party/volk/` — Arseny Kapoulkine | MIT |
| `third_party/vulkan-headers/` — The Khronos Group | Apache-2.0 |
| libc++ / libc++abi / libunwind — the LLVM project | Apache-2.0 WITH LLVM-exception |
| GLFW — Marcus Geelnard, Camilla Löwy | zlib |

Some source comments cite how other emulators (ares, cen64, angrylion, Project64) document a
specific hardware detail — a cycle count, the 5-to-8-bit channel expansion, the RDP command
length table. Those are citations of hardware behaviour, not copied code: none of those
projects is vendored and none ends up in the binary.

This repository contains no ROM images, BIOS images or other copyrighted game data, and
none are needed to build it. Running a game requires a ROM image you own.

Patches are welcome; [CONTRIBUTING.md](CONTRIBUTING.md) has the build steps, the accuracy
and determinism rules, and the gates a change has to pass.

## Credits

- **parallel-rdp** — Hans-Kristian Arntzen (Themaister); the RDP blender divider table is taken from it.
- **n64-systemtest** — Lemmy, the hardware conformance suite this core is held to.
- **krom / PeterLemon** N64 demos and **Thar0**'s RDP-Timing-Tests, used as RDP oracles.
- **n64brew**, **n64.dev** and the **libdragon** and **MiSTer N64** projects for the
  hardware documentation this emulator is written against.
