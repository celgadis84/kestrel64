# kestrel64 — status

## M0 — DONE (2026-07-25)

Skeleton + memory + telemetry. Builds static (clang MSYS CLANG64), runs standalone,
MCP bridge green.

### Delivered
- **Build**: CMake + Ninja, C++20, clang. `-march=native` (host-tuned) default, static-linked
  (`-static`) so `kestrel64.exe` runs outside the MSYS shell. 841 KB exe.
- **Memory map** (`src/core/memory.{hpp,cpp}`): RDRAM (8 MB, Expansion Pak), SP DMEM/IMEM (4 KB),
  PIF RAM (64 B), CART_ROM. KSEG0/KSEG1 → physical masking. Big-endian bus (8/16/32/64).
  MMIO register blocks reserved, land in M2.
- **ROM loader** (`src/core/rom.{hpp,cpp}`): detects z64/n64/v64 by magic, normalizes to
  big-endian, parses header (entry/crc/name/cartId/country/version).
- **Telemetry server** (`src/telemetry/server.{hpp,cpp}`, `src/net/tcp.{hpp,cpp}`): own optimal
  protocol — length-framed JSON+binary over TCP (port 9128). Bulk data (RAM dumps) rides as raw
  bytes, zero hex overhead. Runs on its own thread. Commands: `ping`, `status`, `mem.regions`,
  `mem.read`, `mem.write`.
- **MCP bridge** (`tools/mcp/kestrel_mcp.py`): fresh, reassembles frames, FastMCP tools
  (`emu_status`, `memory_regions`, `read_memory`, `write_memory`). `--selftest` validates the
  full loop.

### Validated
`kestrel64 n64-systemtest.z64` → bridge selftest:
- status: name "n64-systemtest", entry 0x800a15f8, z64.
- regions: correct N64 physical bases.
- ROM magic 80371240 (big-endian normalized), header name correct.
- RDRAM write/read round-trip (deadbeef) OK.

## M1 — DONE (2026-07-25)

R4300i interpreter. Fetch/decode/execute across RDRAM + SP DMEM, correct branch
delay slots, exact 64-bit register telemetry, HLE fast-boot. Steps + free-runs the
real n64-systemtest IPL over MCP.

### Delivered
- **CPU core** (`src/cpu/cpu.{hpp,cpp}`): 64-bit GPRs (32-bit ops sign-extend),
  pc/nextPc delay-slot model, hi/lo, COP0 (Status/Cause/EPC/Count/Compare/PRId/Config),
  COP1 register file (FP load/store/move; FP *arithmetic* stubbed → M1.5). Full integer
  ISA: SPECIAL, REGIMM, immediates, loads/stores incl. unaligned L/SWL/R + L/SDL/R,
  mult/div + 64-bit d-variants, jumps/branches + likely (nullifying) branches, LL/SC,
  CACHE/SYNC no-ops, ERET. Unimplemented op → `halt(reason)`, surfaced over telemetry
  (never crashes).
- **Address translation**: kernel-segment shortcut (`paddr = vaddr & 0x1fffffff`), exact
  for KSEG0/KSEG1. TLB → M2.
- **HLE fast-boot** (`CPU::fastBoot`): copies boot segment (≤1 MB from ROM+0x1000) to RDRAM
  at the entry's physical address, sets CIC-6102 register hand-off (sp/ra/s4/s6), PC=entry.
- **System wiring** (`src/core/system.cpp`): owns the CPU, runs it in batches on the run
  thread; `coreMutex` serializes CPU/memory access against the telemetry thread. Starts
  **paused** (deterministic stepping); `--run` for free-run.
- **Telemetry**: `cpu.regs` (all GPRs by name + pc/hi/lo/COP0 + disasm@pc), `cpu.step`
  {count}, `cpu.disasm` {addr,count}, `pause`/`resume`/`reset`. New MCP tools land next.
- **disasm**: compact mnemonics for the common ops (telemetry-only).

### Bugs fixed this milestone
- **JSON number precision**: `json::Value` stored every number as `double` — 64-bit register
  values lost precision and `(s64)double` overflow printed `0x8000000000000000`. Added an
  exact-integer path (`isInt`/`sign`/`u`), fixed serialize + parse. Register telemetry is now
  bit-exact.
- **step() double-execute**: original `nextPc = OLDpc+4` re-fetched each sequential instruction
  (every op ran twice, then diverged). Corrected to `pc = nextPc; nextPc = pc + 4;`.

### Validated
`kestrel64 n64-systemtest.z64` → over MCP: reset, single-step trace shows clean sequential
execution + correct delay slots (bne→delay slot→back-edge), 64-bit regs bit-exact
(sp=…a4001ff0, t1=…a4000000). Boot copy loop runs, `jr` hands off into RSP DMEM (0xa40004xx),
execution continues back into RDRAM. Free-run ~78 MIPS interpreted, **zero** unimplemented-op
halts. Further progress now blocks on RCP MMIO polls (status bits read 0) → M2.

## Next — M2: RCP registers + RSP + DMA
- MMIO register blocks: MI, SP, DP, VI, AI, PI, SI (currently read 0). Wire PI DMA
  (cart→RDRAM), SP DMA (RDRAM↔DMEM/IMEM), SI (PIF).
- RSP: LLE core reusing the audited SSE4.1 VU reference; scalar SU + vector VU.
- TLB (deferred from M1) + full exception model (interrupts via MI, Count/Compare timer).
- Milestone: systemtest advances past the IPL hardware handshake.

## Architecture reminders
- Multithread from the start: telemetry already on its own thread. When CPU/RSP land on their
  own threads, telemetry handlers reading shared core state get proper sync (atomics/seqlock);
  M0 is single-mutator so none needed yet.
- Reuse, don't rewrite: parallel-rdp (RDP, M3), SSE4.1 VU reference (RSP, M2).
- Protocol is ours (not ares'): binary-framed, so framebuffer/RAM pulls stay cheap for the agent.

---

## M2 → PD boots (2026-07-28)

RCP MMIO + DMA + full interrupt/exception model landed (MI aggregation → IP2, Count/Compare
timer → IP7, PI/SP/SI DMA, VI field tick). **Perfect Dark now boots and runs the game loop**:
free-run reaches **10.5 B+ instructions with no crash, no unimplemented-op halt**, PC cycling
through libultra + game code (frame loop servicing VI interrupts). Full video awaits the LLE
RSP/RDP (M3, HLE-stubbed today), so this is the *CPU* boot milestone.

### The bug that blocked PD boot — missing COP1 usability enforcement (CU1)

**Symptom.** ~283 M instructions in, PD's rzip/inflate decompressor built a corrupt Huffman
table: `buildHufts` (0x80006054) received a distance-table pointer `a0 = ll_base + 512*4`
where it should have been `ll_base + nl*4` (nl≈282, and 512 is impossible for deflate — max
286 literal codes). The bad pointer read stale huft-table data as code-lengths, overran the
stack `count[]`, and a runaway store walked up into the SP DMA registers at 0x04040000 →
garbage DMA zeroed the interrupt dispatch table → every subsequent IP2 did `jr 0` → exception
storm.

**Root cause.** IDO keeps `nl`/`nd` in FP registers `f0`/`f1` as callee-saved scratch across
the `buildHufts` calls (`MTC1 t2,f0` before, `MFC1 t2,f0` after). Mid-decompress a **VI
interrupt** fired (exc code 0, IP2/MI_VI, EPC inside buildHufts) and its handler ran float-
heavy game code that clobbers `f0`. On real hardware the decode thread runs with **Status.CU1
set**, so libultra's `__osException` saves/restores the thread's full FP register file across
the interrupt and `f0` survives. kestrel64's `cop1op` **never checked CU1** — it happily ran
FP ops for a thread whose context has CU1=0 (`SR=0x0400ff01`), so `__osException` saw CU1=0,
**skipped the FP-context save**, and the handler's `f0` clobber was never undone. `nl` came
back as 512 → corrupt table → storm.

**Fix** (`src/cpu/cpu.cpp`, `cop1op`): enforce coprocessor-1 usability. If `Status.CU1`
(bit 29) is clear, raise **Coprocessor Unusable** (ExcCode 11) with `Cause.CE = 1` and return
without executing the FP op. PD's OS then manages FP per thread as designed; the interrupt no
longer eats `f0`. Decompression is clean, PD advances from 283 M → billions of instructions.

Lesson: an emulator being *too permissive* (running privileged/guarded ops the real CPU would
trap) is as fatal as being too strict — here it silently broke the guest OS's FP-context
contract. Diagnosis path: bisected the bad `buildHufts` arg → traced `nl` to the `f0` stash →
`fpr[0]` change-log pinned the clobber to a game function reached via a VI interrupt whose
saved `SR` had CU1=0.

## Boot accuracy — CIC detection + LLE IPL3 (2026-07-28)

Two-step tightening of the boot path.

**Step 1 — real CIC detection (HLE hand-off).** `fastBoot` used to hardcode CIC-6102
(seed `0x3f`, `osCicId=0x3f`). PD NTSC is actually **CIC-6105** (seed `0x91`). Added
`detectCic()` (`src/cpu/cpu.cpp`): CRC32 of the cart's IPL3 image (ROM `0x40..0xFFF`) matched
against the community table → picks the right seed for `s6` and writes the numeric `osCicId`
(6101/6102/6103/6105/6106) to the boot globals. PD now boots with the correct 6105 hand-off;
verified `[boot] CIC detected: 6105 (seed 0x91)` and a steady game loop (RSP gfx task dispatched
each field), no regression.

**Step 2 — LLE IPL3 (`KESTREL_LLE_IPL3=1`).** Instead of faking IPL3's *result*, run the cart's
own CIC-signed IPL3: copy the 0xFC0-byte image to SP DMEM `0x04000040`, set the IPL2→IPL3
register hand-off (`s3..s7` + seed, `sp=0xA4001FF0`), and start the CPU at `0xA4000040`.
- **Works for self-contained IPL3 (libdragon homebrew).** n64-systemtest (libdragon-linked,
  6102): its open IPL3 is plain MIPS — inits RDRAM (clears each 1 MB bank via RSP DMA), copies
  the boot segment, verifies its checksum, and **reaches the game entry `0x800a15f8` in 5636
  instructions**. LLE hand-off proven.
- **Does NOT work for retail PD (6105) standalone — by design, not a bug.** PD's IPL3 body at
  ROM `0x84+` is **high-entropy/scrambled**; the head (`0x40..0x78`) is a self-modifying
  descramble loop that expects registers (t1/t3) **seeded by IPL2**. IPL2 lives in the
  proprietary **PIF ROM** (not in the cartridge, not dumped here), so the real boot code never
  materializes and raw execution hits garbage at `0x84`. True LLE of a retail cart needs IPL1/2.
  → Retail ROMs stay on the (now CIC-accurate) HLE `fastBoot`; LLE is the path for open
  homebrew and a future PIF-ROM/CIC-serial milestone.

Net: HLE boot is now correct per-CIC for retail; LLE is a validated, opt-in path for
self-contained IPL3 (the libdragon case — a stated workspace target).

## M3 — real video (goal: PD renders). M3.1 done (2026-07-28)

Priority: get **Perfect Dark** displaying, homebrew later. PD boots and runs its game loop
(billions of instructions, RSP gfx tasks dispatched each field) but shows nothing because
RSP/RDP are HLE-stubbed — the SP task "finishes" instantly and DP_END just raises the DP
interrupt; **no pixels are ever written to RDRAM**. M3 fills that in, in three increments:

- **M3.1 — VI presentation (DONE, cross-platform Vulkan).** `src/video/present.{hpp,cpp}`: a
  **Vulkan + GLFW** window (not Win32 GDI — the presenter must be portable; the dev box GPU is a
  Radeon RX 570). Each ~16 ms it reads the VI framebuffer from RDRAM (VI_ORIGIN / VI_WIDTH /
  VI_CTRL pixel type: 16bpp RGBA5551 or 32bpp RGBA8888), packs it into a host-visible LINEAR
  `R8G8B8A8` `VkImage`, and `vkCmdBlitImage`s it (scaled, NEAREST, FIFO/vsync) to the swapchain —
  no shaders. This is the same Vulkan stack `parallel-rdp` will render into at M3.2. Opt-in
  `KESTREL_VIDEO=1`; closing the window shuts the emulator down.

  **Threading (critical):** GLFW/Vulkan own the **main thread** (`System::runLoop`); the CPU
  emulation runs on a **worker**. And Vulkan is brought up **before** the worker starts —
  `presenter.open()` then spawn CPU thread then loop `presenter.pumpFrame()`. On this box a
  CPU-bound sibling thread stalls the AMD driver's instance/device bring-up *indefinitely*
  (empirically: paused → init completes; `--run` during init → hang). Two more driver quirks
  worked around: (a) `vkCreateInstance` hangs if `glfwInit()` ran first → create the instance
  first with hardcoded surface extensions, then `glfwInit`; (b) if the surface is unusable
  (`vkGetPhysicalDeviceSurfaceCapabilitiesKHR` returns `VK_ERROR_UNKNOWN`), the presenter drops
  to **compose-only** (`presentable=false`, no swapchain) instead of crashing in
  `vkAcquireNextImageKHR`.

  Verified headless via `KESTREL_VIDEO_TEST` (RGB gradient + 32px grid) dumped to BMP
  (`KESTREL_VIDEO_DUMP`) → channel order and blit path correct. PD runs stable with the presenter
  attached (12 s+, no crash). **Caveat:** surface *presentation* couldn't be self-validated —
  processes spawned from this non-interactive shell get a window-station with no usable desktop
  surface (`surfaceCaps rc=-13`), so init degrades to compose-only. A real interactive launch
  (`KESTREL_VIDEO=1 kestrel64.exe <rom> --run` from the user's own terminal) gets the full
  swapchain path. Needs a runtime `vulkan-1.dll` (system) + `glfw3.dll`/`libc++.dll` (clang64/bin
  on PATH); the build is no longer `-static`.

## M1.5 — ISA/exception accuracy so n64-systemtest runs its whole suite (2026-07-28)

n64-systemtest is the HW-accuracy baseline ("proves the emulator behaves like the hardware"), so
its `--run` host crash was a real, priority bug — not a side issue. Diagnosed with a permanent
**SEH crash filter** (`main.cpp`, `SetUnhandledExceptionFilter`) that dumps guest pc/nextPc +
jumplog on any host fault.

- **Root cause of the "crash":** it was `0xC0000095` STATUS_INTEGER_OVERFLOW, not an access
  violation. MIPS `div`/`ddiv` never trap on divide-by-zero or `INT_MIN / -1`; they yield defined
  R4300i results. The host x86 `idiv` faults (#DE) on both. `cpu.cpp` only guarded `/0` (and even
  then left HI/LO untouched, which is wrong). Fixed DIV/DIVU/DDIV/DDIVU with exact VR4300 results:
  `/0` → LO=(a<0?1:-1) [unsigned: LO=~0], HI=a; `INT_MIN/-1` → LO=INT_MIN, HI=0.
- Then walked the halt-by-halt gaps the test ROM exposes and implemented, in `cpu.cpp`:
  - FP int64 conversions `.L` (ROUND/TRUNC/CEIL/FLOOR.L for S and D) — were missing.
  - `CVT.W`/`CVT.L` now honor the FCSR rounding mode (roundRM helper).
  - Invalid COP1 encodings (e.g. `CVT.S.S`) raise the FP **Unimplemented-Operation** exception
    (FCSR Cause E=bit17, ExcCode 15) instead of halting.
  - **COP2** (`cop2op`): VR4300 latch model (no functional unit — MxC2 read/write `cp2latch`,
    CFC2=0, CTC2 nop), CU2 gate (Status bit30) → Coprocessor-Unusable CE=2, reserved sub-op → RI.
  - **Trap** instructions: TGE/TGEU/TLT/TLTU/TEQ/TNE (SPECIAL) + TGEI…TNEI (REGIMM) → ExcCode 13.
  - **`unimplemented()` now raises Reserved Instruction (ExcCode 10) by default** — the real
    VR4300 behavior for an unrecognized encoding — instead of a machine halt. `KESTREL_HALT_UNIMPL=1`
    restores the halt+dump for hunting genuine op gaps.
- Added an **IS-Viewer** debug channel in `memory.cpp` (phys 0x13FF0000 overlay: chars staged at
  0x13FF0020, a length write to 0x13FF0014 flushes to stdout). systemtest does not use it here (it
  renders results to the framebuffer), but it's the standard homebrew/libdragon text path.

**Result:** `n64-systemtest --run` now executes **1.2B+ instructions with no host crash**,
exercising AdEL(4) / Coprocessor-Unusable(11, CE=2) / Reserved-Instruction(10) / Trap(13)
exceptions and TLB-mapped code, then parks in its terminal spin (`j 0x00114a24` to itself, a
TLB-mapped address) — i.e. it ran the suite to the end. The actual pass/fail verdict is drawn as
glyphs into the framebuffer, so **reading it requires the RDP (M3.2)** — there is no ASCII result
text in RDRAM to scrape. Iteration method: build → run headless with a timeout → read the `[halt]`
opcode from stderr → implement → repeat; use `KESTREL_MAXINSN` to stop cleanly (frees `coreMutex`)
then inspect over the telemetry MCP.

- **M3.2 — RDP (NEXT).** Rasterize the DPC command FIFO (`DPC_START..DPC_END`, currently faked
  to finish instantly) into the RDRAM framebuffer/z-buffer. Plan: a **software RDP** first
  (fill rects, shaded/textured triangles, SET_* state, sync) for debuggable first-light, since
  it needs no Vulkan and its output is directly inspectable via the BMP dump. `parallel-rdp`
  (Vulkan, vendored in ares-64) is the later accuracy/perf path once first-light works.
- **M3.3 — RSP gfx (LLE).** Produce the RDP command stream from PD's display lists by running
  the actual gfx microcode on an LLE RSP (reuse the audited SSE4.1 VU + scalar interpreter from
  ares-64 `n64/rsp`). PD ships a *custom* F3DEX2-derived ucode, so LLE is the faithful route
  (HLE'ing Rare's custom microcode is fragile). This is the from-scratch core piece.

Iterate M3.2↔M3.3 until PD's intro/menus render. Reuse assets confirmed on disk:
`ares-64/ares/n64/rsp/interpreter-vpu.cpp` (VU) and `ares-64/ares/n64/vulkan/parallel-rdp`.

## M1.5b — systemtest now scores itself as text; COP1 CVT accuracy pass (2026-07-30)

n64-systemtest emits its pass/fail verdict as ASCII over the **emu-extension channel**
(`emuxOp`, xlog) — so `--run` prints `Running <name>...`, per-value `Test '<name>' ... failed: <why>`,
and a final `Base: Failed N of 3721 tests`. No RDP needed to read the score. Iteration is now
build → `kestrel64.exe n64-systemtest.z64 --run 2>&1 | tr -d '\0'` → grep the fails.
(Run the binary with `PATH=/c/msys64/clang64/bin:$PATH` or Windows can't find its DLLs → exit 127.)

**Measured baseline (COP1 input-NaN/subnormal fix built): `Failed 295 of 3721` (92%).**

Two COP1 CVT accuracy fixes this session (`cpu.cpp` `cop1op`), both matching VR4300 exactly and
verified against `tests/cop1/mod.rs` value tables:

- **CVT.D.S / CVT.S.D input operand check.** The NaN/subnormal→Unimplemented operand guard was
  gated `fn <= 0x07`, so the two float→float converts (fn 0x21 / 0x20) bypassed it and only
  checked the *result*. Now a subnormal or signalling-NaN **source** raises Unimplemented (E),
  and a quiet-NaN source raises Invalid + yields the canonical qNaN **in the destination format**
  (CVT changes format — single↔double — so the canonical pattern must follow the dest, not src).
- **CVT.S.L / CVT.D.L input range check.** The VR4300 only converts a 64-bit integer whose
  bits [63:55] all equal the sign bit — i.e. it fits in a signed 56-bit field, range
  `[-2^55, 2^55-1]`. Anything larger raises Unimplemented (the convert hardware doesn't handle it).
  Implemented as `s64 top = v >> 55; if(top != 0 && top != -1) unimpl()`. Clears all 13 CVT
  "Exception expected but none seen" value-fails; **`COP1: CVT.D.fmt` now passes fully.**

**RESOLVED — the "hang" was two RSP jump-register bugs, NOT a CVT-timing race.**
Earlier notes blamed `RSP SW (unaligned)` and a CPU↔RSP scheduling race; both were wrong. Full
`KESTREL_RSPTRACE` capture showed `RSP SW (unaligned)` *passes* (`halt=1`). The real time-sink was
the `RSP JR/JALR` block: 5+ tests hit `budget exhausted at pc=0x…` (RSP ran the full 40M-insn
budget without ever reaching BREAK) and the `RSP hidden flag register` test does a 65 536-iteration
`run_and_wait` loop — so the suite wasn't deadlocked, just crawling through ~200M wasted interp
insns. Two root-cause fixes:
- **`take()` (rsp.hpp) masked jump targets `& 0xfff` instead of `& 0xffc`.** The JR test loads
  `AT = 0xFFFFF00B` ("target 0x008 with unnecessary bits"); real RSP PC is word-aligned so
  `0xFFFFF00B & 0xFFC = 0x008`. My mask gave `0x00B` → `imword` read a misaligned/garbage opcode →
  runaway loop → 40M budget. Fix aligns to `& 0xffc` (J/relative branches already aligned, no-op).
- **`JALR` (rsp.cpp) linked `rd` before reading `rs`.** When `rd == rs` (`JALR ra,at` with
  `ra==at`) `setR(rd,…)` clobbered the target before `take(r[rs])` read it. Fixed by capturing
  `tgt = r[rs]` first. Clears "JALR: return register is equal to target register".
All `RSP JR`/`RSP JALR` tests now pass, zero `budget exhausted`. The CVT-L fix was never implicated
and stays. **Full re-measure: `Base: Failed 272 of 3721 (92%)` in 6.55s** (was 295 failed → the two
RSP jump fixes cleared ~23 tests and, more importantly, removed the ~200M-insn budget-exhaust drag
so the suite finishes in seconds). Note: the exe does not self-exit after the summary — it wedges at
~0% CPU in headless Vulkan teardown (known quirk); `taskkill` it. Read output via
`tr -d '\0' < file` (binary NULs).

**Next accuracy targets (from the 272-fail breakdown):** biggest bucket is still the FP
**exception-leak** — `MUL.S`/`DIV.S`/`CVT.W` with sNaN or denormal operands expect `Err(())`
(Unimplemented, fcr31 bit17) but the emu raises a real FPE instead (~30+ cases). Then 8× "SP
Set/Clear Signal" (SP_STATUS signal set+clear in one write must be a no-op), 4× RDP-status timeout
(RDP unimplemented), 4× TLB EntryHi, a few PIFRAM reads.

Remaining COP1 buckets (from the partial, all cop1 runs before RSP): ~47 `failed with exception:
FPE` (the exception-**leak** divergence — guest reports an FPE it didn't arm for; hardest bucket,
carried over) and ~17 `CVT.L/CVT.W … a == b` (wrong FCSR flags / rounding on the int converts).

---

## 2026-08-08 — n64-systemtest 100% (0 of 3721 failed)

Suite passes completely: `Base: Failed 0 of 3721 tests (100% success rate)` in ~6.9s.
The path from the 272-fail snapshot above closed the FP exception-leak, SP signal,
TLB EntryHi and PIFRAM buckets in intervening work; this session cleared the last
11 → 0. The final fixes, all genuine VR4300/RCP hardware semantics (no test-specific
hacks):

**CPU D-cache write path (11 → 6).** `CPU::write32`/`write64` — the helpers behind
SWL/SWR/SDL/SDR/SWC1/SDC1/SC — bypassed the D-cache while `SW`/`SD` (inline) and every
read helper went through it. That asymmetry let a stack slot stay cached with a value
that no longer matched RDRAM, derailing a dispatch table (`jalr $t9` where `$t9`=0 →
jump-to-0 exception storm, "no tests executed"). Fix routes those helpers through
`dcWrite` when the address is cacheable + in RDRAM, so *all* CPU stores share one
coherent cache view — exactly hardware behaviour. D+I caches now fully enabled.

**TLB C-field honored in `cacheable()` (6 → 5).** `cacheable()` decided by segment
only and treated a `C==2` (uncached) useg/xkphys mapping as cached, returning a stale
line a prior test had cached at the same physical address. `translate()`/`tlbLookup()`
now record the matched entry's cache-coherency attribute (`xlatCacheable`, `C==2` →
uncached) and `cacheable()` consults it for mapped segments. Standard MIPS semantics.

**RSP↔CPU interleaved execution (5 → 4).** The RSP previously ran atomically to BREAK
inside the SP_STATUS write handler, so a microcode spinning on a SIGNAL the CPU sets
mid-run (and vice-versa) could never resolve. Refactored `Rsp::run()` into
`start()` + `step(maxInsns)` with a persistent branch-delay latch, and `System::stepCpu`
now advances the RSP interleaved at the true 2:3 clock ratio (RSP 62.5 MHz : CPU
93.75 MHz). Fixes "RSP running in parallel to the CPU". No regression to the other 3716.

**RDP status flags + xbus (4 → 0).** The soft RDP ran synchronously on DPC_END but
never modelled DP_STATUS, so `wait_for_status(...)` spun forever. Added the flag model:
COMMAND_BUFFER_READY (0x80) always set (the synchronous RDP is always ready);
START_GCLK|PIPE_BUSY (0x28) set when the FIFO is kicked and cleared when a SYNC_FULL
drains the pipe — reproducing the exact 0xa8→0x80 sequence the "Flags during a run"
test polls. And `SoftRdp::run` gained an `xbus` mode: with DP_STATUS_XBUS set, command
words are fetched from DMEM (12-bit wrapping, so the overflow variant reads past 0xFFF
and wraps) instead of RDRAM; pixel output still lands in the RDRAM color image. Clears
all four "RDP STATUS: Run from DMEM (xbus)" / "Flags during a run" tests.

### 2026-08-08 — validación cruzada con krom (PeterLemon/N64)

Segundo oráculo HW además de n64-systemtest: las test-ROMs de PeterLemon/N64 (en
`<workspace>\N64\`) renderizan tablas PASS/FAIL a framebuffer y traen PNG de
referencia (salida de consola real). Volcado headless vía `KESTREL_MAXINSN` +
`KESTREL_FBDUMP=<archivo.bmp>` (path relativo — MSYS mangle paths con `:`; convertir
BMP→PNG con `py`, no la python de clang64 que no trae PIL). Resultados:

- **RDRAMTest** — arranca y renderiza (texto RDRAM/Address/Result).
- **CP1 ADD/DIV/SQRT** (.S y .D) — todas las filas PASS. FP exacto.
- **RSP CP2 LTV/STV** — todas PASS. Load/store vectorial + DMEM correctos.
- **CP0 COP0Register** — 3 FAIL → **arreglados**, ahora todo PASS (= referencia).

**Fix (genuino, global): estado COP0 post-IPL3 en `fastBoot` (HLE).** El test lee
`mfc0` de los 32 registros CP0 y compara `(valor & máscara) == esperado` contra los
valores que el IPL3 real deja al entrar el juego. Nuestro HLE dejaba tres mal:
`Status=0x34000000` (era CU1|CU0|FR) debía ser **0x241000E0** = CU1|FR|SR + 64-bit
addressing en todos los modos (KX|SX|UX) — el estado documentado del hand-off CIC-6102
(coincide con n64brew "initial register state"); y `EPC`/`ErrorEPC` debían conservar su
valor power-on **0xFFFFFFFF** (la cadena de arranque nunca los escribe), no 0. Añadidos
en el path HLE de `fastBoot` justo antes de saltar al entry. En modo kernel CU0 es
innecesario, así que quitarlo no afecta acceso a COP0. **n64-systemtest sigue 0/3721**
(sin regresión) y COP0Register pasa completo.

## 2026-08-09 — Medidor de velocidad realtime (% N64) + PD pinta boot screen

**Contador de rendimiento estilo "% de N64 real"** (sustituye la métrica contraintuitiva
tipo vps): en vez de instrucciones/seg crudas, se reporta velocidad como **% de una N64
real (100% = tiempo real)**, **por dominio hardware**.

- Modelo de reloj en `System::Clocks` (system.hpp): `cpuHz=93.75M`, `rspHz=62.5M`,
  `rdramHz=250M`, con multiplicadores de **overclock** por dominio (`cpuOc/rspOc/rdramOc`,
  1.0 = stock). El objetivo contra el que se mide es `hz*oc`, así que subir un multiplicador
  reescala el 100% de ese dominio — base lista para "overclock por región" a futuro.
- El intérprete modela **1 ciclo CPU emulado por instrucción retirada** (CPI≈1 baseline);
  `speed% = ciclos_emulados/seg ÷ reloj_objetivo × 100`. Ventana deslizante (~4/seg) →
  refleja velocidad *actual*, no promedio de vida. Tiempo en pausa NO se cuenta.
- Dominios: **CPU** (=instrucciones), **RSP** (=pasos RSP interleaved 2:3, cuenta en
  `stepCpu`), **RDRAM** (0 hasta modelar transacciones/ciclo).
- Superficie: heartbeat `[hb] ... | N64 speed: CPU x%  RSP y%` (env `KESTREL_HEARTBEAT`),
  y objeto `speed{cpuPct,rspPct,rdramPct,insns,overclock{}}` en telemetría `status`.

**Medido en PD**: CPU ~18% realtime (16.5 MIPS ÷ 93.75 MHz = 17.6% ✓), RSP 0% (PD gira en
spin-loop de boot, tarea RSP inactiva — correcto, no falseado).

**PD renderiza**: el soft-RDP pinta la pantalla "Nintendo 64 Product Identification"
(Product Code NUS-NPDE-USA). Arranca, corre game loop, pinta texto; luego spin `b .`
esperando (no llega a in-game aún). El cambio de Status boot (0x34000000→0x241000E0) NO
rompió PD.

## 2026-08-09 — Optimización intérprete +21% (protegido 0/3721) + plan dynarec

Host i7-870: baseline 16.5 MIPS ≈ 18% realtime = ~180 ciclos host/instr emulada (un
intérprete normal hace 30-50). Bloat identificado y recortado, TODO sin tocar 0/3721:
- **`debugArmed`**: OR de todos los traps de debug (bp/wild/pcwin/pcsample/audiohook/huft/
  maxinsn). El prólogo de `step()` (~140 líneas) se salta con UNA rama en vez de ~12. +16%.
- **`stepTraps()` fría** (`[[gnu::noinline, gnu::cold]]`): saca el prólogo debug del cuerpo
  de `step()` → hot loop compacto, mejor I-cache host. +2%.
- **jump-log gated**: `jlog*` solo lo usan dumps debug; se escribía en cada branch tomada
  (~1/6 instr). Ahora bajo `debugArmed`. +~2%.
- CMake: `-O2` incondicional iba DESPUÉS de `-O3` del perfil Release → clang usaba -O2
  (downgrade). Subido a -O3 + thin-LTO (LTO neutral, hot loop en 1 TU).

Total: **16.5 → ~20 MIPS (+21%), CPU ~21.5% realtime**. Techo del intérprete puro en este
host ~25-30%. Camino a 100% = **dynarec** (ver `JIT-PLAN.md`): etapas flag-gated con el
intérprete como oráculo/fallback para no arriesgar el 0/3721.

## 2026-08-09 (cont.) — Techo intérprete confirmado + cimiento dynarec (Etapa 1)

Tras el +21%, bisecté el coste por-instrucción con experimentos A/B/C (revertidos, eran
profiling):
- **A** throttle interrupt-poll 1/32 → +5% PERO rompe modelo Timing (descartado).
- **B** skip fetch (translate+icFetch) → **0%**.
- **C** skip D-cache sim (RDRAM directo) → **0%**.

Quitar fetch = 0, quitar dcache = 0, aislar ALU = 0, pero el agregado son ~150 cyc host/
instr. Diagnóstico: el cuello NO es ninguna operación concreta, es **thrash de I-cache del
host** — `execute()` (~3000 líneas) + `special()/cop1op()/…` gigantes desbordan la L1I
(32 KB). Por eso quitar ops sueltas no mueve nada. Corolario: la Etapa-1 "block-cache que
salta fetch" daría poco (B=0%); el único fix arquitectónico es **codegen** (bloque = código
host recto y diminuto, sin dispatch, gpr calientes en regs host).

Micro-opts extra post-+21% (lossless, **neutrales**, en árbol): interrupt-poll inline con
`deliverInterrupt()` frío; `reserved64` por bitmask (mata un 2º switch-dispatch por instr,
clang ya lo fusionaba). 0/3721 intacto.

**Cimiento dynarec montado (Etapa 1, `src/cpu/jit.{hpp,cpp}`)**: `CodeBuffer` RWX
(VirtualAlloc/mmap + FlushInstructionCache), `Emitter` x86-64 (REX/ModRM, mov/add/ret,
mem-operand disp8/32), `Block` cache. **NO cableado al hot loop** → 0/3721 por construcción.
Self-test (`KESTREL_JIT_SMOKE=1`): emite en runtime una función que suma dos slots y la
ejecuta → **PASS** (13 bytes, resultado correcto). Emisor+buffer+ABI Win64 validados.
Siguiente: Etapa 2 = compilar bloques de guest (ALU/loads/stores/branches) con fallback a
intérprete, validado en modo-diff. Ver `JIT-PLAN.md`.

## Dynarec Etapa 2a — HECHO y byte-exacto (2026-08-09), pero NO acelera PD todavía

Cableado el JIT al hot loop (`System::stepCpu`, gated `KESTREL_JIT`, default OFF → cero
regresión). Un bloque = run secuencial de ops **puras ALU** (ADDIU/ANDI/ORI/XORI/SLTI/
SLTIU/LUI + SPECIAL SLL/SRL/SRA/SLLV/SRLV/SRAV/ADDU/SUBU/AND/OR/XOR/NOR/SLT/SLTU) desde
una PC física KSEG0 alineada, sin fault/branch/mem/cop/HI-LO. Emite x86-64 recto
(`emitSafeOp`), firma `void(u64* gpr)`, base RBX. Guardas: RSP parado, no delay-slot, no
borde de timer/interrupt, revalida cada palabra vs `src[]` (SMC/DMA).

**Validación doble — oracle intacto**:
- Modo diff (`KESTREL_JIT_DIFF`): corre bloque + intérprete K pasos, compara gpr → **0
  mismatches** en systemtest.
- Modo nativo (`KESTREL_JIT=1`): systemtest **Failed 0 of 3721** (Timing 0/2, Cycle 0/6).

**2 bugs HW genuinos hallados+arreglados (generalizan, NO parches al test)**:
1. **SRA/SRAV quirk VR4300**: son shifts aritméticos de **64 bits** (signo de bit63 del
   registro completo), luego low32 sign-extend — NO shift de 32 bits. El intérprete ya lo
   hacía (`(s64)gpr[RT] >> SA`); el codegen inicial hacía 32b → 11 fallos. Fix: `ld64`+
   `shift64_imm/cl` (SAR de 64b). SLL/SRL/SLLV/SRLV sí son 32b.
2. **Guarda KSEG0 de 64 bits**: `(u32)pc` truncaba una dirección TLB de 64b
   (0x000000ff80204000) haciéndola pasar por KSEG0 → 1 fallo. Fix: exigir el rango
   sign-extendido completo `(pc & 0xFFFFFFFF_E0000000) == 0xFFFFFFFF_80000000`.

**Por qué NO acelera PD (medido, definitivo)**: `KESTREL_JIT_STATS` sobre PD →
`cover=0.0% avgK=2.11` (9 bloques en 67M llamadas). Dos causas independientes:
- **PD ejecuta desde memoria TLB-mapeada 0x0000000070xxxxxx**, NO KSEG0 (solo el 1er pc
  0x80001000 del IPL era KSEG0). La guarda KSEG0 correcta rechaza el 100% del código PD.
  Un JIT solo-KSEG0 no puede cubrir PD jamás.
- **avgK≈2**: aun con cobertura, un run de ops puras-ALU entre memoria/branch es ~2 instr;
  el overhead por bloque (sample interrupt + hash + loop de validación) supera 2 pasos de
  intérprete → Stage 2a es net-negativo (~6% más lento en PD con JIT ON).

Conclusión: la Etapa 2a es el **cimiento correcto** (emisor+cache+diff-harness validados) y
prueba el flujo end-to-end, pero un JIT ALU-solo-KSEG0 es **arquitectónicamente incapaz**
de acelerar PD. El win exige Etapa 2b (abajo). JIT sigue default-OFF: el intérprete enviado
es 0/3721 sin cambios.

Diagnósticos retenidos (todos env-gated, off por defecto): `KESTREL_JIT_DIFF`,
`KESTREL_JIT_STATS`, `KESTREL_JIT_ONLY1`, `opSelfTest` (bajo `KESTREL_JIT_SMOKE`).

### Etapa 2b paso 1 — entrada de bloque TLB-mapeada (2026-08-09): cobertura 0%→40%

Primer incremento de la Etapa 2b: permitir que un bloque arranque desde una PC
TLB-mapeada (PD corre desde `0x00000000_70xxxxxx`, no KSEG0). Diseño **sin riesgo al
hot-path** del intérprete:
- **Probe sin efectos**: `CPU::probing` flag + `tlbProbePhys(vaddr)`. Con `probing=true`,
  `translate()`/`tlbLookup()` reusan el match EXACTO pero cualquier path de fallo (AdE /
  TLB Invalid/Modified/Refill) retorna sentinela `~0ull` sin tocar estado (sin BadVAddr/
  EntryHi/memAbort/excepción). Los paths de fallo son COLD → el intérprete no cambia. Cero
  duplicación de lógica = cero drift.
- **jitTryBlock** entrada dual: ckseg0 directo (`pc & 0x1FFFFFFF`) o `tlbProbePhys`; ambas
  exigen RDRAM cacheable (pre-limpio `xlatCacheable` antes del probe → segmentos
  directo-uncached kseg1/ckseg1 declinan).
- **compileBlock** capa el bloque al borde de página 4K: en TLB-map los VA contiguos no son
  phys contiguos al cambiar de página, así que `phys+4*i` dejaría de corresponder. Cap
  correcto también para KSEG0 (solo acorta).

**Validado**: systemtest nativo `KESTREL_JIT=1` **Failed 0/3721** (Timing 0/2, Cycle 0/6) —
prueba fuerte: los resultados JIT REALES condujeron toda la suite (incl. tests TLB) y pasan.

**Medición decisiva** (`KESTREL_JIT_STATS` sobre PD): cover **0%→~40%**, pero **avgK cae a
~1.1** (blocksRun≈opsJIT). El código PD real intercala ALU con memoria/branch → los runs
PUROS-ALU son ~1 instr. Confirma sin ambigüedad: **Stage 2a (ALU-solo) no puede acelerar
aunque cubra el 100%** — el overhead por-bloque se paga por ~1 instrucción → net-negativo.
El siguiente paso obligatorio de la 2b es **compilar basic-blocks reales con loads/stores
(y branches terminales)** para que avgK suba a ~5-7 y el codegen recto amortice.

### Etapa 2b paso 2 — maquinaria call+bail validada aislada (2026-08-09)

Cimiento para loads/stores in-block, construido y self-testeado SIN cablear (oracle 0/3721
por construcción, patrón Etapa-1). Emitter nuevo (`jit.hpp`): `push_reg/pop_reg`,
`sub/add_rsp_imm8` (shadow space), `call_reg`, `test_al_al`, `je/jmp_rel32_placeholder` +
`patchRel32` (saltos hacia delante con parcheo). Self-test `callBailSelfTest`
(`KESTREL_JIT_SMOKE=1`): emite `fn(gpr,ctx)` = [ALU op0][call helper C; si retorna 0 →
**bail** return índice][ALU op2] return K. Verifica los 2 caminos → **PASS/PASS**: sin
fault corre op0+op2 y devuelve K=3; con fault corre solo op0, salta op2 y devuelve 1.
Valida ABI Win64 (RCX/RDX args, alineación RSP 16 en el CALL, shadow 32B) + patch de rel32
+ índice de bail en compile-time.

**Crux pendiente de cablear** (siguiente sesión): el helper `CPU::jitMem(op)` que ejecuta
un load/store espejando EXACTO el intérprete (mismos `readN/writeN`/`dcWrite`/storeRepeat/
storeCart/wordStoreQuirk). Coordinación de fault-en-bloque: si `jitMem` vectoriza la
excepción (cambia pc/EPC), el driver nativo NO debe re-avanzar pc — debe detectar `memAbort`
y contabilizar solo las ops retiradas. Firma de bloque pasa a `u32 fn(u64* gpr, CPU* cpu)`
(rbx=gpr, r12=cpu; ALU codegen intacto). Validar con `KESTREL_JIT_DIFF` antes de activar.

## Dynarec Etapa 2b — loads/stores en bloque: CORRECTO (0/3721) pero SIN speedup todavía

**Hecho.** Los bloques JIT ahora incluyen loads/stores alineados simples
(LB/LH/LW/LBU/LHU/LWU/LD/SB/SH/SW/SD) además de la aritmética ALU. Firma de bloque:
`u32 fn(u64* gpr, void* cpu)` (rbx=gpr, r12=cpu). Cada mem-op emite
`call jitMemThunk(cpu,op)` + `test al,al` + `je bail`. `jitMem` (cpu.cpp) ejecuta el
load/store espejando EXACTO el intérprete pero **nunca vectoriza**: un `translate` en
modo `probing` (sin efectos) decide bail-o-ejecuta; si faultaría (misalign/TLB/ADE, o
LWU/LD/SD reservados en modo no-kernel sin UX/SX) devuelve 0 → el bloque retorna el índice
de la op (retiro parcial) y el intérprete re-ejecuta esa op para levantar la excepción
exacta. El driver avanza pc/Count/retired/Random por el valor de retorno `R` (no por K).
`jitMem` traduce UNA sola vez (captura la phys del probe y la reúsa) para igualar el coste
del intérprete.

**Oráculo verde:** systemtest con `KESTREL_JIT=1` = **Failed 0 of 3721** (Timing 0/2,
Cycle 0/6), tanto en nativo como en `KESTREL_JIT_DIFF` (los bloques con memoria se validan
solo por systemtest; los solo-ALU siguen con diff contra el intérprete). Un bug se pilló y
arregló: LWU/LD/SD son ops de 64b reservadas (RI) en modo no-kernel — se añadió el gate
side-effect-free (mismo criterio que `reserved64()`, sin vectorizar → bail).

**avgK subió de ~1.1 a ~3.2** (KESTREL_JIT_STATS sobre PD): los mem-ops ya no cortan el
bloque, así que un run medio captura ~3 ops guest en vez de ~1.

**PERO: JIT ON es MÁS LENTO que el intérprete en PD** (~13.5 vs ~19.4 Mips en host i7-870).
Bisección por probes de decline (medido, luego revertido):

| Configuración | Mips | Coste incremental |
|---|---|---|
| Intérprete puro | 19.4 | — |
| + call jitTryBlock + guards baratos | 17.3 | dispatch **2.1** |
| + sample de interrupt | 16.6 | sample **0.7** |
| + `tlbProbePhys` (probe TLB por instr) | 13.7 | **probe 2.9** |
| full JIT (ejecuta bloques) | 13.5 | ejecución de bloque **≈0 (neutral)** |

Dos hechos duros:
1. El **probe TLB por instrucción** (2.9) es el mayor impuesto, luego el dispatch (2.1).
   Se pagan en el **58% de los steps que declinan** (delay-slots, branches, cop1, mult/div,
   y leaders cuyo primer op no es compilable). `jitTryBlock` corre en CADA instrucción.
2. **La ejecución de bloque es neutral** (full-JIT 13.5 ≈ probe-solo 13.7): los bloques
   corren a la par del intérprete porque los mem-ops siguen llamando al helper C `jitMem`
   (call indirecto + `translate` completo dentro). El ALU inline SÍ es más barato, pero el
   ~40% de mem-ops lo iguala.

**Conclusión:** recortar overhead no basta — aun con un cache de traducción perfecto se
llegaría a ~16.6, todavía < 19.4, porque el coste por-op del bloque no está por debajo del
intérprete. El speedup real exige **(a) softTLB + fast-path de RDRAM inline en el código
emitido** (sin call C, sin re-traducir: puntero host a rdram + índice), **(b) branches +
delay-slot dentro del bloque** para bajar la tasa de decline del 58%, y **(c) cache de
traducción de la PC de entrada** (invalidado por TLB/ASID/modo). Es Etapa 2c/3, un build
aparte y grande. Hasta entonces **JIT queda default-OFF** (es honestamente más lento hoy);
el intérprete shippeado sigue 0/3721 intacto.

## Dynarec Etapa 2c-parcial — softTLB de entrada + RAÍZ del colapso de cobertura

**softTLB (hecho, 0/3721).** La traducción TLB de la PC de entrada del bloque hacía un scan
lineal de 32 entradas por instrucción (el impuesto "probe 2.9"). Añadida una cache de UNA
entrada `jitTlb{Vpn,Asid,Phys,Cacheable,Valid}` (cpu.hpp): un hit del mismo (vpn,asid) salta
el scan. Tag incluye ASID → cambio de contexto = miss natural que re-prueba. Invalidada solo
en `tlbWrite` (único punto que muta el TLB). Oráculo systemtest **0/3721** con JIT ON. Es la
base correcta para bajar el coste por-entrada, pero **por sí sola no voltea el veredicto**.

**RAÍZ del "JIT ON más lento" en PD (diagnóstico afilado, medido).** A/B mismo build,
MAXINSN, fase: intérprete **16.2 Mips** (CPU ~18% N64) vs JIT ON **~12–14 Mips y bajando**.
El `KESTREL_JIT_STATS` sobre 800M insns lo explica:

```
cover 48.2% avgK 3.31  (temprano, boot)
cover 40.6% ... 31.6% ... y blocksRun/opsJIT CONGELADOS ~56M/191M mientras calls sube a 600M
```

`opsJIT` y `blocksRun` se **congelan**: a partir de ~544M insns `jitTryBlock` declina el
**100%** de las llamadas. No es churn de SMC (los bloques que corren siguen con avgK 3.4). Es
que **la fase steady de PD = game-loop dominado por branches/jumps** (spin esperando RSP/RDP/
VI, dispatch de actores, saltos indirectos). El JIT actual compila SOLO runs rectos y **corta
en el primer branch** → en el boot (memcpy/descompresión) cubre ~48%, pero en el bucle de
juego no encuentra nada recto que compilar → cobertura ≈0%, y queda como puro overhead de
dispatch sobre el intérprete.

**Conclusión honesta.** El techo del block-JIT recto NO es el probe (ya cortado por softTLB)
sino la **cobertura**: sin branches-en-bloque el dynarec no toca el hot-loop real de PD. El
speedup exige DOS builds grandes, ambos necesarios (ninguno solo voltea):
1. **Branches + delay-slot dentro del bloque** (con salidas laterales por condición) → sube la
   cobertura del ~0% steady a la mayoría del game-loop. *Es la palanca dominante para PD.*
2. **Fast-path RDRAM inline en x86** (puntero host directo, sin call C a `jitMem`) → hace que
   los bloques cubiertos corran de verdad por debajo del intérprete.

**JIT sigue default-OFF.** El intérprete shippeado (16.2 Mips, 0/3721) es hoy lo rápido y
correcto. softTLB queda dentro (lossless, off-path cuando JIT off).

---

## Branches-en-bloque + primer speedup del dynarec (2026-08-09)

El block-JIT ahora **absorbe BEQ/BNE + su delay-slot** y escribe el control de flujo directo
(cmov target/fallthrough → pc/nextPc), cerrando el bloque con flag de control. Esto sube la
cobertura del game-loop de PD (que colapsaba a ~0% porque el JIT recto cortaba en cada branch):
avgK 3.4→5.54.

**Resultado:** primer build donde el dynarec **gana** al intérprete en PD:
~23 Mips → **~32 Mips (+~40%)** (misma ventana 35s: 601M vs 965M insns). **systemtest sigue
0/3721** (base/timing/cycle) con JIT ON, RI=6 (los 6 tests intencionales, sin loop).

**Bug root-caused y arreglado (regresión de la feature):** R12 no sobrevivía el `call
jitMemThunk` de forma fiable → `cpu` corrupto tras la 1ª mem-op → (a) part2 escribía pc en
`gpr[]` y (b) la 2ª mem-op mal-direccionaba stores, corrompiendo la copia IPL→DMEM del boot →
RI infinito. Fix genérico y HW-agnóstico: direccionar `cpu` vía RBX (== `&gpr[0]`, con
`static_assert(offsetof(CPU,gpr)==0)`), sin depender de R12. Detalle en docs/JIT-PLAN.md.

JIT sigue **default-OFF** (activar con `KESTREL_JIT=1`); el intérprete shippeado es correcto y
ya no es el único camino rápido.

### Saltos absorbidos + SMC inline (2026-08-09)

Extendida la absorción a **J/JAL/JR/JALR** (retornos/llamadas de PD) y **inlineado el loop de
validación SMC** (mismo comportamiento byte-a-byte, sin K llamadas cross-TU a icFetch). Números
limpios en misma ventana 25s: intérprete **21.2 Mips** → JIT BEQ-solo **26.4** (1.24x) → JIT full
**29.5 Mips (1.39x)**. Jumps = **+12%** limpio (A/B `KESTREL_JIT_NOJMP`), SMC-inline ~+5%.
**systemtest 0/3721** intacto. avgK baja 5.54→~2.5 porque ahora capturamos bloques de retorno
(JR `$ra`) antes 100%-declinados → el cuello se desplaza al **overhead del driver por bloque**.

**Nota honesta sobre "10x":** el dynarec hoy es **~1.4x** el intérprete, no 10x. El 10x es techo
teórico que exige register-allocation cross-op + mem-ops inline + **block linking**. Siguiente
palanca (la de más impacto ahora): **block linking** (bloque→bloque sin volver al driver;
requiere validación SMC por-bloque para invalidar enlaces sin `clear()` global). Ver JIT-PLAN.md.

## 2026-08-10 — Autocorrección: PD SÍ ejecuta RSP+RDP y renderiza (mi "benchmark inválido" era ventana corta)

El usuario cuestionó el benchmark previo ("emulador roto, no ejecuta RSP o tienes bucle stall") y
mi propia nota "6 kicks gfx y silencio, RSP 0%". **Tenía razón en desconfiar, pero la causa que yo
di era falsa.** Diagnóstico con trazas (`KESTREL_RSPTRACE`/`RDPOPS`/`IRQTRACE`, dump CP0 al cap,
`FBDUMP`):

- **Los "6 kicks y silencio" eran artefacto del cap corto (200M instr).** Con cap 800M aparecen
  **20 kicks**: #1-6 `type=1 ucode=0005a0b0` (init RDP, DL 0005dcc8), luego **#7-20 `type=2
  ucode=0005b4d0`** (ucode gfx custom PD) alternando DOS DLs `000df0f0`/`000e2f70` =
  **display-lists double-buffered = game loop renderizando frames**.
- **RSP SÍ ejecuta el ucode gfx custom** y produce stream RDP real. Con RDPOPS: **SET_COLOR_IMAGE
  (0x3f)** addr framebuffer 0x489800, **FILL_RECT (0x36)**, **TEXTURE_RECTANGLE (0x24)**, SET_TILE,
  LOAD_BLOCK, SET_SCISSOR, SET_COMBINE, SET_PRIM_COLOR. (Aún sin triángulos 0x08-0x0f = render 2D,
  no 3D todavía.)
- **Interrupts OK:** `Int(0)=9493` en 800M (el "Int=6" era del run 200M). VI retrace, SP, DP, SI,
  PI todos disparan (`mi_mask=3f`). Status `IE=1 EXL=0 IM=ff`. El spin `b .` en pc=0x70001938 es el
  **idle thread legítimo entre VI fields**, NO un stall bug.
- **FBDUMP** (576x240, origin swapping 0x76a440↔0x400480): pinta la pantalla **"Nintendo 64 Product
  Identification"** vía texture-rects. Emu renderiza el boot 2D de PD correctamente.

**Estado real:** el emu ejecuta RSP+RDP y PD renderiza su boot. PERO se queda en la pantalla
product-ID (frames alternan pero contenido estático) — gate de boot o simplemente lento a ~16%
realtime; **no llega a gameplay 3D**, por eso pocos kicks / RSP-load bajo. NO es "emu roto": es PD
en boot/menú, no en combate.

**Corolario benchmark:** para medir carga RSP/RDP representativa hace falta **PD en gameplay 3D**
(triángulos), no el boot. Vía = autowarp (`mem.write` de `g_MissionConfig` + `g_MainChangeToStageNum`,
documentado) o avanzar el boot. Las cifras Mips/% previas medían boot/idle, no gameplay → no
representativas (el usuario tenía razón en eso).

**"170 vs 30-40" (host-cyc/instr):** CONFIRMADO real y **NO corregido del todo**. Intérprete
~180 cyc/instr vs 30-50 normal; raíz = thrash I-cache host por `execute()` gigante; dynarec da
~1.4x parcial, techo intérprete ~21%. Fix pleno = block-linking dynarec (ver arriba).

systemtest sigue **0/3721** (0/2 Timing, 0/6 Cycle) tras estos cambios (solo diagnósticos:
dump CP0 al cap `[cp0]`, gated).

---
## 2026-08-10 (bis) — Segunda autocorrección: PD NO se queda en product-ID, PROGRESA

**El "se queda en product-ID / pocos kicks" era OTRO artefacto de cap de log**, hermano gemelo
del error RSP-0%. El trace RSP capa el LOG a `kicks<=20 || kicks%100==0` → yo leí "kicks paran en
20". FALSO. Con cap 800M el log muestra **KICK #300** (y subiendo): PD renderiza cientos de frames.

**Evidencia dura (lectura directa RDRAM, KSEG0→phys `&0x1fffffff` big-endian; `read32`-en-cap
estaba roto y devolvía 0 → por eso los thread-walks previos daban basura):**

| Global (addr)                    | cap 300M       | cap 800M        | veredicto        |
|----------------------------------|----------------|-----------------|------------------|
| `__osViIntrCount` (0x80078104)   | 137            | **595**         | VI avanza        |
| `g_TitleMode` (0x800473d0)       | −1             | **4**           | modo avanza      |
| `g_TitleTimer` (0x800473c0)      | 0              | **1**           | avanza           |
| `g_Vars.lvupdate60` (0x80075784) | 0              | **4**           | frame-delta vivo |
| `__osRunningThread` (0x800463e4) | g_MainThread   | g_MainThread    | main vivo        |
| kick ucode                       | 0x0005b4d0     | **0x00041b60**  | ucode gfx juego  |
| kick DL                          | 000df0f0/e2f70 | **20a950/20e7d0** | contexto nuevo |

PD progresó legal(mode −1) → **title mode 4**, ucode cambió al gfx real de juego (0x00041b60),
DLs nuevos. **El emulador ejecuta RSP+RDP y PD avanza correctamente por el arranque. NO está roto
ni colgado. Solo va lento (~16-18% realtime).**

**Lección (3ª vez):** NUNCA concluir "colgado/roto/parado" desde un LOG CAPADO. Los tres sustos
("BLOQUEO SW", "RSP 0%", "freeze en 14 frames") fueron artefactos de instrumentación, no bugs del
emu. Verificar SIEMPRE con lectura de estado real (globals RDRAM, contadores) antes de declarar
patología. El usuario tenía razón las tres veces.

**GOTCHA nuevo:** `read32()` llamado desde el bloque de cap devuelve 0 para todo (KSEG0 incluido)
— path de lectura CPU no válido en ese contexto. Para inspección de memoria en cap usar acceso
DIRECTO a `mem->rdram[va&0x1fffffff]` big-endian (como `dumpFramebufferBmp`). `KESTREL_MEMDUMP`
ya lo hace así.

**Dirección REAL de trabajo:** el único cuello genuino es VELOCIDAD (dynarec block-linking), no
ningún hang. PD ya renderiza y avanza; para llegar a gameplay 3D basta correr más tiempo (o
autowarp). Dejar de cazar hangs fantasma; invertir en dynarec. systemtest sigue 0/3721.

---
## 2026-08-10 (ter) — Dynarec: absorber BLEZ/BGTZ/BLTZ/BGEZ (branches 1-reg vs 0)

Extendida la absorción de branches-en-bloque (`jit.cpp compileBlock`) a los cuatro branches
condicionales de un registro contra cero, que dominan los loops de PD junto a BEQ/BNE:

| op        | encoding            | condición (signed 64b) | setcc |
|-----------|---------------------|------------------------|-------|
| BLEZ      | LO=0x06, rt=0       | rs <= 0                | 0x9E  |
| BGTZ      | LO=0x07, rt=0       | rs >  0                | 0x9F  |
| BLTZ      | REGIMM LO=0x01 rt=0 | rs <  0                | 0x9C  |
| BGEZ      | REGIMM LO=0x01 rt=1 | rs >= 0                | 0x9D  |

Comparten fases B/C con BEQ (mismo target `VA+4(idx+1)+SIMM*4`, fallthrough `VA+4(idx+2)`);
solo cambia la fase A: `ld64 rs; cmp64_imm rs,0; setcc(cc)→[rsp+32]` (cmp vs 0 nunca desborda →
OF=0 → setl/setge/setle/setg válidos). **EXCLUIDAS** las variantes *likely* (BLEZL/BGTZL 0x16/0x17,
REGIMM rt bit1 = BLTZL/BGEZL/…) porque anulan el delay slot cuando NO se toma — semántica distinta
a esta maquinaria (que siempre ejecuta el delay slot); caen al intérprete. Las de enlace
(BLTZAL/BGEZAL) también quedan en intérprete de momento.

**Validación (regla: semántica HW genuina, nada de hacks al test):**
- `KESTREL_JIT=1` systemtest **Base 0/3721, Timing 0/2, Cycle 0/6** — el codegen con bcondz activo
  condujo TODA la suite (incl. tests de branch y TLB de 64-bit).
- `KESTREL_JIT_BRDIFF=1` (valida bloques con branch pure-ALU contra el intérprete paso a paso):
  **0 mismatches** (el único "mismatch" en el log era el NOMBRE de un test TLB).

**Perf PD (i7-870, secuencial limpio, cap 600M, heartbeat Mips):**
`intérprete OFF ~16.0 Mips → JIT ON ~29 Mips = ~1.8x` (avgK 2.55–2.87, ctrl-exits 6.6M/600M).
Mejor que el 1.4x previo: las nuevas condiciones extienden la cobertura del game-loop de PD.
JIT sigue **default-OFF** (intérprete = oráculo enviado, 0/3721). Diag retenido: JIT_BRDIFF,
JIT_NOBRANCH, JIT_NOJMP.

Sig palanca de mayor impacto (JIT-PLAN.md): **block-linking** (bloque→bloque sin volver al driver;
exige invalidación SMC por-bloque) + fast-path RDRAM inline (puntero host, sin `call jitMem`).

---

## M3-thread — Reconstrucción multihilo (paso 1): RDP async + VI continuo (2026-08-10)

Inicio del mandato usuario: reconstruir core a multihilo e implementar todo RSP/RDP/VI/input,
LUEGO optimizar intérprete, LUEGO dynarec, y solo entonces volver a PD. Diseño completo en
`docs/ARCH-THREADING.md` (mapa de puntos de sync + estrategia de determinismo).

### Entregado este paso
- **Modo RCP dual** (`Memory::RcpMode`): `Lockstep` (default, = comportamiento previo exacto,
  ruta determinista que systemtest valida) vs `Threaded` (`KESTREL_THREADS=1`).
- **RDP en hilo propio** (threaded): `DPC_END` ya no rasteriza dentro del store CPU; encola
  `{current,end,xbus}` en una cola SPSC y un worker lo mastica async, subiendo MI_DP en SYNC_FULL
  — como el HW real (el RDP mastica la FIFO mientras el CPU sigue). Ambas rutas pasan por el mismo
  `rdpRunJob` → resultados idénticos, solo difiere el *timing* del interrupt/visibilidad de píxeles.
- **Sincronización**: `mi_intr` y `dpc_status` → `std::atomic<u32>`. El `fetch_or` de `raiseIntr(MI_DP)`
  es la barrera release que publica los writes de píxeles antes de que el CPU observe el interrupt
  (acquire en su load de mi_intr). Contrato HW: el juego espera el interrupt antes de tocar el buffer,
  así que no hace falta coherencia por-píxel.
- **VI_CURRENT continuo** (`mmioRead32` VI 0x10): antes `viTick` avanzaba el contador +2 por batch
  de 750k insns → 125× demasiado lento; un rom que hace spin en `VI_CURRENT==N` (el vsync-wait
  estándar bare-metal) tardaba ~192M insns en pintar. Ahora el valor *leído* se deriva del reloj de
  instrucciones retiradas (CPI≈1) a ~60 campos/s: `hl = (retired/cyclesPerHalfline) % total`. HW-fiel
  (el contador free-runs con el reloj de vídeo). El path de *interrupt* (viTick) NO se toca →
  systemtest Timing intacto.
- **RDP fill-triangle** (`drawTriangle`): en `CYCLE_TYPE_FILL` el triángulo se pinta con el
  `FILL_COLOR` empaquetado (2 píxeles/word, como FILL_RECTANGLE) — es lo que emite el
  `Fill_Triangle` bare-metal. Antes ignoraba fill_color/cycle-type y pintaba un gris fallback.

### Validación (oráculo krom, sin tocar PD)
- `RDP/16BPP/Triangle/FillTriangle` renderiza: rojo/verde/azul/blanco sobre fondo amarillo,
  **98.9% exact-match vs el PNG referencia HW** (el 1.1% restante = píxeles AA de borde que el
  raster no-AA no produce; geometría y color exactos).
- **Lockstep == Threaded byte-a-byte** (mismo md5 del framebuffer) — la ruta threaded es correcta,
  no solo rápida.
- **systemtest intacto: Base 0/3721, Timing 0/2, Cycle 0/6** tras todos los cambios (lockstep default).

- **RDP Gouraud-triangle** (`drawTriangle`): en 1/2-cycle con bloque shade (words≥12) se interpolan
  los RGBA por-vértice. Coeficientes s16.16 partidos int-hi/frac-lo en dos words 64-bit: start=w4/w6,
  DcDx=w5/w7 (por +x), DcDe=w8/w10 (por +y). Por scanline el color arranca en el edge mayor
  (start + DcDe·(y−yh)) y avanza por-píxel (+ DcDx·(x−xA)); byte = clamp(v+0.5, 0, 255). Además
  se arregló el conteo de words del FIFO: shade +8, textura +8, zbuffer +2 (antes +4/+4/+1, mitad →
  desincronizaba el FIFO en triángulos con shade/tex/z; FillTriangle funcionaba por suerte, op 0x08
  sin flags → n=4 correcto).

### Validación (oráculo krom, sin tocar PD)
- `RDP/16BPP/Triangle/FillTriangle` renderiza: **98.9% exact-match vs PNG referencia HW**.
- `RDP/16BPP/Triangle/ShadeTriangle` (Gouraud): **90.5% exact, 98.45% cerca (≤8/canal), RMSE 2.11**
  vs PNG referencia HW (el resto = AA de borde + redondeo subpíxel; el gradiente es correcto).
- **Lockstep == Threaded byte-a-byte** (mismo md5) en ambos roms.
- **systemtest intacto: Base 0/3721, Timing 0/2, Cycle 0/6** tras todos los cambios.

- **RDP textura**: `loadTile` copia texels de la texture-image (RDRAM) a TMEM en LOAD_TILE
  (rectángulo 10.2) y LOAD_BLOCK (run lineal), y **latchea la caja de clamp del tile** (SL/TL/SH/TH),
  que en HW comparte registros con SET_TILE_SIZE — sin esto el sampler clampa todo a (0,0). `sampleTexel`
  decodifica RGBA5551/IA16/I8/IA8/RGBA32 desde TMEM (point-sample, wrap por mask o clamp a la caja).
  Path textura en `drawTriangle`: coeficientes S/T s10.5 (start w0/w2, DsDx w1/w3, DsDe w4/w6; bloque
  tras edge+shade), texel = `floor(S)>>5`, alfa 5551 respetado (A=0 → transparente).
  Validado krom `TextureTriangleRGBA16`: flechas 8×8 renderizan con forma/posición/color/alfa correctos
  (84% exact). **Limitación conocida**: cola negra en flechas magnificadas = clamp de T repite la fila-7
  (stem opaco) donde el triángulo cubre de más — refinamiento de coverage/clamp, NO de decode.

### Validación textura
- `TextureTriangleRGBA16`: **84% exact**, flechas correctas; lockstep==threaded byte-idéntico;
  systemtest sigue **Base 0/3721, Timing 0/2, Cycle 0/6**.

### Input real (teclado → pad P1)
- `pumpFrame` (present.cpp) lee el teclado GLFW cada frame y publica el estado del pad P1 en
  `mem->padButtons` + `padStickX/Y`. Mapa: X=A C=B Space=Z Enter=Start Q=L E=R, flechas=D-pad,
  I/J/K/L=C-buttons, W/A/S/D=stick analógico (±80). El joybus (`pifProcessJoybus` cmd 0x01) ya
  devolvía los 2 bytes de botones; ahora también rellena bytes 2/3 con el stick s8. `KESTREL_BUTTONS`
  sigue sirviendo headless. systemtest intacto (no testea el pad): **Base 0/3721, Timing 0/2, Cycle 0/6**.

### RSP en hilo propio (threaded mode)
- Worker RSP espejo del RDP (`rspWorkerLoop`/`rspSubmitKick`). En threaded, un SP-release del CPU
  (clear-HALT) despierta al worker que ejecuta la tarea completa a BREAK vía `rsp.run()` (sube MI_SP
  él mismo). El interleave 2:3 del hilo CPU se **desactiva** en threaded (`stepCpu` gated en Lockstep)
  para no doble-ejecutar el core. `rspBusy` (atomic) evita re-kick mientras la tarea corre. Los
  DPC_END que emita el microcódigo pasan por `mmioWrite`→`rdpSubmit`, así el RDP pipelinea detrás.
- Mismo contrato productor/consumidor que el RDP: el juego espera el interrupt SP antes de leer la
  salida, así que la barrera release del `raiseIntr(MI_SP)` basta (sin coherencia por-byte). Lockstep
  sigue siendo el default determinista que valida systemtest.
- **Flat-color de triángulo** (op sin shade/tex/fill): sin modelo de combiner/blender, el color
  constante se toma de prim→blend→env→gris. Corrige demos que ponen el color por-triángulo en
  BLEND_COLOR (RSPPlotTriangle).

### Validación RSP threaded (oráculo krom)
- `RSP/Gradient` (RSP escribe framebuffer 32bpp): lockstep==threaded byte-idéntico y **100% exact,
  RMSE 0 vs PNG HW**.
- `RSP/XBUS/RSPPlotTriangle` (RSP→RDP xbus, 8 triángulos fill con blend-color): lockstep==threaded
  byte-idéntico y **100% exact, RMSE 0 vs PNG HW**.
- **systemtest intacto: Base 0/3721, Timing 0/2, Cycle 0/6** tras RSP-thread + flat-color.

### Z-buffer (RDP depth test/update)
- **Formato z N64 genuino** (`SoftRdp::zEncode/zDecode`, rdp.hpp): profundidad de pipeline =
  entero 18-bit (0..0x3FFFF), almacenada en 16 bits como float lineal-a-trozos: exponente 3-bit +
  mantisa 11-bit empaquetados en bits[15:2] (los 2 bits bajos = dz, sin modelar — irrelevante a
  fill/compare). 8 segmentos `zBase`/`zShift`; encode/decode inversos exactos al base del segmento
  → orden preservado como en HW. El clear 0xFFFF decodifica a 0x3FFFF (lo más lejano).
- **Coeffs Z** (bloque op&1, 2×u64 tras edge+shade+tex): word0[63:32]=Z, word0[31:0]=DzDx,
  word1[63:32]=DzDe (por +y en edge mayor). Todos s16.16. Interp per-pixel z = Z + DzDe*(y-yh) +
  DzDx*(x-xA), clamp [0,0x3FFFF].
- **Modos** (other_lo): Z_COMPARE_EN(0x10) gate del test, Z_UPDATE_EN(0x20) gate del write-back,
  Z_SOURCE_SEL(0x04) toma prim-depth constante (SET_PRIM_DEPTH op 0x2e, prim_z=(cmd>>16)&0xffff) en
  vez del z interpolado. Z-mode opaco: pasa si newz < old (estricto). En pass con Z_UPDATE re-encode
  y escribe raw16 a zi_addr. El z-test envuelve los 3 caminos de píxel (textured/gouraud/flat), no
  fillMode; textura respeta alfa antes del z (sin z-update si el texel mata el píxel).
- **Validación krom**: FillZBufferTriangle 16BPP y 32BPP ambos **98.1% exact (1.90% diff), RMSE ~22,
  y crucialmente interior_block_diff=0** (erosión: TODO píxel interior casa con HW; los 1459 diffs
  son 100% bordes de silueta = anti-aliasing no modelado, misma clase que FillTriangle 1.1%).
  Z-compare elige el ganador rojo/verde exacto en cada solape. lockstep==threaded byte-idéntico (md5).

### TEXTURE_RECTANGLE sampleado real + tile shift/mask/mirror/clamp
- **SET_TILE** ahora parsea cmS/maskS/shiftS/cmT/maskT/shiftT (antes solo fmt/size/line/tmem/pal).
- **sampleTexel**: aplica SHIFT (1..10→>>, 11..15→<<) a la coord, luego wrap por eje —
  maskN da periodo 2^mask, cmN bit0=mirror (onda triangular sobre 2·periodo), bit1/sin-máscara=clamp
  a la caja SET_TILE_SIZE.
- **texRect real** (antes pintaba color plano): word0 XL/YL/tile/XH/YH(10.2), word1 S/T(s10.5,
  1/32-texel) + DsDx/DtDy(s5.10, 1/1024 texel/px). S arranca en XH pasos DsDx/px-x, T en YH pasos
  DtDy/px-y; FLIP intercambia ejes S/T. Muestrea el tile por texel, respeta alfa 5551.
- **Validación krom**: TextureRectangle RGBA16 96.4% (3.64% diff), interior_block=27 (solo el rect
  mirror 32×32). TextureTriangle RGBA16 **saltó 84%→96.4%** — el parse shift/mask/clamp de SET_TILE
  arregló la mayor parte de la "cola negra" (era clamp a (0,0) por caja mal). El residual restante
  (~2700 px, uniforme) = filtrado **bilineal** (BI_LERP en other_modes) que HW aplica y aún hacemos
  point-sample → bordes de texel suavizados; misma clase que el AA. lockstep==threaded md5-idéntico.
  systemtest 0/3721 (6.86s) intacto tras tocar sampleTexel/SET_TILE compartidos.

### Filtro de textura 3-point N64 (SAMPLE_TYPE)
- **sampleTexFiltered** (rdp.cpp): point-sample salvo que SAMPLE_TYPE (other_hi bit 13 = full-mode
  bit 45; G_TF_BILERP/AVERAGE ponen bit 13, POINT=0) pida el filtro. El RDP **no es bilineal 4-tap**:
  toma el triángulo de 3 texeles alrededor de la muestra y lerpa por las fracciones. Si sf+tf<=1 usa
  taps (0,0),(1,0),(0,1); si no, (1,1),(1,0),(0,1). **Sin bias -0.5** (eso es GL-ism; el RDP direcciona
  orígenes de texel, sfrac/tfrac = bits fraccionales bajos de S/T). Cableado en textured-triangle y texRect.
- **Validación**: en el oráculo krom Cycle1Texture* el modo es **G_TF_POINT** → el branch de filtro no
  se toma (POINT==FILTER byte-idéntico, md5 igual, 96.36% exact, mismos 2796 diffs = AA de silueta). El
  path point queda intacto. El filtro solo se activa en contenido BILERP real (PD es textura-intensivo);
  matemática de esquinas verificada a mano (continua en la diagonal sf+tf=1). Los 95.94/96.06 vistos en
  runs intermedios fueron **races de captura** (BMP leído a medio escribir), no regresión: el md5 vs
  baseline validado (27f11e77) es idéntico.

### Color combiner (SET_COMBINE) — genuino, 1-ciclo completo + 2-ciclo aprox
- **Decode** (case 0x3c): dos sets `comb[0]`(cyc0)/`comb[1]`(cyc1), cada uno A/B/C/D para RGB y alpha,
  con el packing GBI exacto (aR=hi>>20&f, bR=lo>>28&f, cR=hi>>15&1f, dR=lo>>15&7; alpha aA=hi>>12&7…;
  cyc1 usa hi>>5, lo>>24, hi>>0, lo>>6, y los campos alpha de lo). 
- **combineColor(tex0,tex1,shade)**: por canal `out = (A-B)*C/255 + D` redondeado (el **/255 mantiene la
  identidad (1-0)·x lossless** — con >>8/256 el modo C=TEXEL0 oscurecía 255→254). Mux estándar: sub_a
  {COMBINED,TEX0,TEX1,PRIM,SHADE,ENV,1,NOISE}, sub_b/add sin el 1/noise, mul de 16 con los *_ALPHA
  (idx 7..12) y LOD/K5→0; alpha con su tabla (mul idx0=LOD→0). **1-ciclo evalúa comb[1]** (quirk RDP:
  la pasada única usa la ecuación del 2º ciclo); **2-ciclo** corre comb[0]→COMBINED→comb[1]. LOD/key/K4/K5
  y el offset de texel del 2-ciclo aún no modelados (documentado).
- **Ruteo**: los 3 caminos de triángulo (textured/gouraud/flat) y texRect pasan por el combiner cuando
  está programado, con **fallback al comportamiento viejo si combine_hi|lo==0** (evita negro pre-SET_COMBINE).
  Textura además pasa shade al combiner → MODULATE (texel·shade) ya funciona. **Gate de visibilidad =
  alfa del TEXEL** (bit 5551 de transparencia), NO el alfa combinado (la ecuación alpha suele ser un factor
  de blend, no una máscara de cobertura) — esto arregló el bug de "todo negro" (comb alpha C=LOD=0).
- **Validación**: TextureTriangle **byte-idéntico al baseline** (md5 27f11e77, modo = identidad TEXEL0) →
  cero regresión. ShadeTriangle **RMSE 2.11, close 98.45%** (shade por combiner casa con HW; el exact 90.5%
  es el dither/AA de siempre). lockstep==threaded md5-idéntico (SHADE e7c8471c, TRI 27f11e77). systemtest
  **0/3721** (6.86s) intacto tras tocar drawTriangle/texRect/SET_COMBINE compartidos.

### TLUT + texels 4-bit (CI4/CI8/IA4/I4/IA8/I8) — genuino
- **LOAD_TLUT** (case 0x30): copia entradas 16-bit del texture image a `tlut[256]`; `tlutMode()` = bits
  14-15 de other_hi (2=RGBA5551, 3=IA16). `sampleTexel` decodifica CI4 (`palette*16+nib`) / CI8 (byte)
  vía `tlutLookup`. Formatos 4-bit (size 0): CI4, IA4 (3I/1A), **I4 → intensidad replicada a R,G,B Y ALFA**
  (HW: los formatos I ponen alpha=intensidad, igual que I8 en size 1; antes lo ponía opaco A=255 → rompía
  el blend). loadTile ahora maneja block+tile de 4-bit (nibble granular).

### Blender (alpha-blend contra framebuffer) — genuino, gated en IM_RD
- **blendPixel(src)**: sólo engancha si **IM_RD (bit 0x40 de other_lo)** está set; si no, escribe directo
  (modos opacos sin lectura de FB = cero cambio en ROMs oráculo opacos, cero riesgo). Lee el pixel actual
  del framebuffer como RGBA32, aplica el mux del render-mode: **out = P·a + M·b** con P/M ∈ {CLR_IN, CLR_MEM,
  BLEND, FOG}, a ∈ {A_IN(alfa combinado), FOG_a, SHADE_a, 0}, b ∈ {1-a, MEM_a, 1.0, 0}. Lerp cuando b=1-a.
- **BUG CLAVE del ciclo blender**: **1-cycle usa los campos del CICLO-0** (GBL_c1: m1a<<30, m1b<<26, m2a<<22,
  m2b<<18), NO del ciclo-1. 2-cycle usa cyc1 (<<28/24/20/16). Leer cyc1 en 1-cycle daba M=CLR_IN → out=IN
  → sin blend (arrows negras sobre negro). Con cyc0: olo=0x00404040 → M=CLR_MEM, B=1-A → alpha blend real.
- **LOD_FRACTION = 1.0 (255) en 1-cycle / sin mipmap** (default HW). El alpha combiner de estos ROMs es
  `TEX0a · LOD_FRAC`; con LOD=0 daba alpha combinado 0 → blend a=0 → **todo el framebuffer = MEM (amarillo)**,
  arrows desaparecían. Con LOD=255 el alfa combinado = intensidad del texel → blend correcto (arrows blancas
  sobre amarillo con bordes suaves). aC idx0(LOD) e idx6(PRIM_LOD) → 255.
- **Ruteo**: texRect + los 3 caminos de triángulo → `if(other_lo&0x40) blendPixel else putPixel`. FILL_RECTANGLE
  ahora cycle-aware: FILL(3)/COPY(2) = fill_color crudo; 1-/2-cycle = combiner+blender (primitiva sin shade).
- **Validación** (krom, 16BPP rect): I4 **85→94.91%** (RMSE 65→15.6), IA4 **85→94.98%**, I8 92→**96.30%**,
  TLUT-IA4 89.6%. Sin regresión: RGBA16 rect 96.34%, RGBA16 tri 96.04%, ShadeTri RMSE 2.11, FILL-cycle 98.64%.
  **systemtest 0/3721** (6.86s) y **lockstep==threaded md5-idéntico** (I4 209095ee) intactos.
- **Gap conocido**: Cycle1FillRectangle (fill rect en 1-cycle) sigue 52% — los rects amarillo/cyan no salen;
  fuente del color no es fill/prim/env/combiner obvia; caso niche pre-existente, no regresión. Debug env-gated
  KESTREL_FILLDBG dejado. Residual ~3-5% en TODOS = AA de silueta (coverage) aún no modelado.

### Blender corre SIEMPRE en pipe-mode (fix RAÍZ — cascada en toda la suite)
Descubierto vía el .asm fuente de krom (Rotate FillTriangle): `Set_Other_Modes ...|B_M1A_0_2` +
`Set_Combine_Mode` con RGB=(1,·,TEX0,0) y Alpha=(TEX0a,·,LOD,0), luego `Set_Blend_Color rojo`. El
triángulo/rect NO lleva textura; el color sale por el **BLENDER** (P=BLEND_COLOR), no por el combiner.
Dos bugs míos:
1. **flatTexel = 0xFFFFFFFF** (antes 0): una primitiva SIN bloque de textura presenta el bus de texel en
   todo-unos (opaco blanco). Así el alpha combinado = TEX0a(255)·LOD_FRAC(255)=1 → el peso del blender es 1
   → blend_color sale sólido. Aplica a flat-triangle y a FILL_RECTANGLE en 1-/2-cycle.
2. **blendPixel ya NO se gatea en IM_RD.** El blender corre en TODA primitiva 1-/2-cycle; IM_RD (0x40) sólo
   habilita **lecturas del framebuffer**, o sea sólo importa cuando el mux elige CLR_MEM (M) o MEM_alpha (B).
   Si el mux referencia memoria y las lecturas están off → escribe directo; si no → evalúa el blender con
   memc=0. COPY/FILL lo puentean. Antes, con IM_RD off (olo=0x80000000) saltaba el blender → escribía el
   combiner (negro) en vez de blend_color (rojo).
- **fillRect** pipe-mode ahora: `combineColor(flatTexel,flatTexel,0)` → `blendPixel` (nunca fill_color crudo).
- **Impacto (krom 16BPP, 0 regresiones, mean exact 88.6→91.9):** Cycle1FillRect **52→98.74**, FillZBufferRect
  **58→96.15**, FillZBufferTri **77.6→98.10**, Cube **54.5→71.5**, Cycle1FillTri **86.5→98.97**, Plot L/R
  98.3→99.75, Rotate L/R 48→56/58 (tope por ser test ANIMADO: mi frame-dump ≠ frame ref, no bug rasterizador).
- **Invariantes intactos:** systemtest 0/3721/0/2/0/6 (6.86s), lockstep==threaded md5 (aa52d61a en FillRect).
- Sample-at-center (y+0.5,x+0.5) PROBADO y DESCARTADO: empeoró triángulos; offset de borde real = mediana 0px
  (el "1px" era outlier de fila apex).

### YUV texel format + SET_CONVERT (fmt 1) — IMPLEMENTADO
Formato YUV 4:2:2 (fmt 1) no existía → 89.50% (ambos rect+tri). Añadido:
- SET_CONVERT (cmd 0x2C): parse K0..K5 (9-bit signed) `k0=(cmd>>45)&0x1ff` etc.
- Decode YUV en sampleTexel size==2 fmt==1. Layout TMEM confirmado por brute-force vs ref (UYVY,
  err 11778 vs millones para YUYV/YVYU/VYUY): par de 32-bit = [U, Y0, V, Y1]. Luma en byte impar de
  cada texel, croma en bytes pares compartido por el par (4:2:2).
- Convert: `R=Y+((k0*dV+0x40)>>7)`, `G=Y+((k1*dU+k2*dV+0x40)>>7)`, `B=Y+((k3*dU+0x40)>>7)`, dU/dV
  signed sobre 128, /128 escala, redondeo HW +0x40. Alpha=255.
- K4/K5 (range-scale studio→full) NO aplicado: es etapa TF de 2-cycle; test es 1-cycle. Residual ~5%
  = redondeo FB 5-bit + bordes bilinear (SAMPLE_TYPE), no falta de K4/K5.
- Resultado: 89.50 → 94.27 (rect) / 94.61 (tri), close 98%, RMSE 46→20/15.
- Invariantes OK: systemtest 0/3721·0/2·0/6 (6.86s); lockstep==threaded md5 9dd1a4a8 en YUV rom.

### Line/Rotate/FillLine 0% = FALSA ALARMA (artefacto de referencia)
Mismo fill 0xFF01 (G5=28→231) en FillLine+Plot da ref bg (255,231,0) = coincide emu (expansión 5-bit
correcta, verificada 2/3 refs). Pero Rotate ref bg = (255,255,0), outlier de captura. 0% exact = artefacto
ref + frame de animación; close 99.41% confirma match estructural. NO es bug del emu.

### Siguiente
TLUT IA4B 89.6% (close 90%, error de decode genuino), TLUT RGBA4B 92.5%, ShadeTriangle 90.5 exact/98.45
close (subpixel, capado). Cube/Rotate = animados (frame-capped, saltar). Luego fog, AA silueta.
Después: optimizar intérprete → dynarec → (solo entonces) PD.

### Cierre iteración RDP softrender (limpieza + reencuadre IA4)
- **Cruft debug purgado**: quitados 3 `std::getenv` env-gated de rdp.cpp (KESTREL_FILTDBG en
  sampleTexFiltered, KESTREL_FILLDBG en FILL_RECTANGLE, KESTREL_RECTDBG en texRect). Rebuild limpio.
- **Batch fiable**: el batch paralelo viejo daba números BASURA (p.ej. Cycle1FillRect 0.32% cuando a mano
  da 98.7%) — `taskkill //PID` falla en MSYS → 42 procs huérfanos peleando por el MISMO out.bmp → carrera.
  Nuevo `scratchpad/batch2.sh`: SERIAL, bmp único por rom (`b_N.bmp`), `taskkill //F //IM` antes/después de
  cada rom. Correr con `bash batch2.sh < list.txt`.
- **Estado real (batch2 limpio, 47 tests 16BPP): mean exact = 92.09%, CERO regresión** vs pre-YUV. Peores no
  animados: TLUT-IA4 tri 89.56/rect 89.64, ShadeTri 90.54 (close 98.45=subpixel), TLUT-RGBA4 92.4/92.5.
  Animados (Rotate 0/56/58, Cube 71) = frame-capped, saltar.
- **REENCUADRE IA4** (antes se creía "bug decode genuino"): NO lo es. RGBA4B(92.5) e IA4B(89.6) usan el MISMO
  load/swizzle (RGBA16 Load_Tile → reinterpret CI4) y el MISMO tlutLookup (verificado correcto). El gap de ~3%
  es que el contenido IA es alto-contraste (I∈{0,128,255} + idx0 transparente) → los errores de borde
  subpixel/filtro 3-point saltan como diffs grandes (RMSE 27) mientras en RGBA el contenido suave los esconde.
  Volcado de pixels lo confirma: ref (123,115,0)=50%texel-negro+50%bg-amarillo (borde alpha filtrado), emu
  pone texel sólido → mismatch de PRECISIÓN DE BORDE, no de decodificación.
- **Corolario**: el techo estático de TODA la suite (~92 mean, residual 3-8%) = **precisión de coverage-AA /
  subpixel de borde**, un solo mecanismo, no bugs por-formato. Es el rework de mayor palanca (subiría docenas
  de tests a la vez) y el más arriesgado (toca el rasterizador que hoy da RGBA16 99%). Aplazado: no meter en
  caliente. Invariantes de esta iteración: systemtest 0/3721·0/2·0/6 (6.86s), lockstep==threaded md5 aa52d61a.

### Texture wrap/mirror/clamp — fix negativos + precedencia clamp (HW-accurate)
Gauge de categorías krom NO usadas antes reveló bugs de features (no subpixel). El primero atacado:
**wrap de coordenadas de textura**. `TexturesMaskShiftMirror` arranca S/T en **-14** (negativo) y stepea +1;
mi `sampleTexel` hacía `if(s<0)s=0; if(t<0)t=0` ANTES de enmascarar → todo coord negativo colapsaba a texel 0
en vez de wrap/mirror. Además ignoraba el bit CLAMP (cm&2) cuando había mask.
- **Fix (2 etapas como el sampler RDP real):** (1) clamp-stage: si `(cm&2) || mask==0` → pin a [0,lim]
  (único sitio que fija negativos); (2) mask-stage: si mask≠0 → mirror por `~c` en odd period (two's
  complement, maneja negativos), luego `c &= (1<<mask)-1`. Quitado el pre-clamp de negativos.
- Equivalente al viejo para c≥0 (mirror `~c`==triangular verificado), solo añade negativos correctos.
- **Impacto:** mean 47-suite 92.09→**92.16**, TODOS los deltas ≥0 (TextureTriangle* +0.3 c/u por bordes
  negativos), **CERO regresión**. MaskShiftMirror T0_1 68→71.7. Invariantes: systemtest 0/3721·0/2·0/6,
  lockstep==threaded md5 aa52d61a.

### Gauge de categorías nuevas (bugs reales pendientes, feature-level, bajo riesgo)
Corrido `batch2.sh` sobre 12 roms fuera de RDP/16BPP. Resultados (pixel-exact vs ref):
- **OK**: RDP/32BPP FillRect 98.7, FillRect(fill) 98.6, TexRect-RGBA16 93.5; AlphaCompare 95.2; LoadTLUT 95.8.
- **BUGS pendientes**: 8BPP InternalPalette **0%**, AlphaCoverage **21%** (=coverage-AA universal, rework
  grande diferido), CombinerOverflow **42%** (clamp/overflow del combiner), TextureCoordinates **65%**
  (direccionamiento S/T), MaskShiftMirror **65-72%** (parcial tras fix).
- **RSPTest/CPUTest: la métrica pixel% ENGAÑA** — esos roms pintan TABLAS DE TEXTO PASS/FAIL; la lógica
  RSP/CPU puede pasar y aun así el % baja porque los glyphs difieren 1px. LTV 69.7% ≠ fallo RSP (memory ya
  confirmó LTV/STV PASS leyendo el texto). Para RSP/CPU validar por systemtest (0/3721), no por pixel de krom.
- Orden sugerido próximas iteraciones (tratable→arriesgado): CombinerOverflow, 8BPP-InternalPalette,
  TextureCoordinates, MaskShiftMirror(resto), y por último AlphaCoverage (=el rework coverage-AA universal).

### Combiner reescrito HW-faithful (parallel-rdp exacto) + veredicto CombinerOverflow
Reescrito `combineColor` en `rdp.cpp` para replicar EXACTO el combinador de parallel-rdp (mi oráculo
autoritativo, el que mantiene systemtest verde). Modelo en punto-fijo 9-bit signed donde **0x100==1.0**:
- `special_expand(v) = bitfieldExtract(v-0x80,0,9)+0x80` para A/B/D; multiplicador C = sign-extend 9-bit.
- Ecuación por canal: `out = (((sexp(A)-sexp(B))*sex9(C) + 0x80) >> 8) + sexp(D)`  (D SUMA post-shift).
- **SIN clamp por-ciclo**: cycle0 devuelve RAW (i16, puede ser <0 o >255), alimenta cycle1 crudo; solo el
  ciclo FINAL pliega a [0,255] con `clamp_9bit_notrunc` (banda overflow: sumas que pasan +256 vuelven
  negativas→0; banda [-129,-256]→255). ONE=0x100. 1-ciclo evalúa comb[1]; 2-ciclo comb[0]→COMBINED→comb[1].
- Verificado contra `combiner.h` (combiner_equation L34, combiner_cycle0/1) y caller `shading.h` L290-320:
  el caller NO clampa el combined intermedio (`combined_inputs.combined = combiner_cycle0(...)` crudo).
- **CERO regresión** 47-suite (ShadeTri 90.5, Cube 71.5, TexTri-RGBA16 96.5, YUV 94.8), systemtest
  **0/3721·0/2·0/6** (6.86s), lockstep==threaded md5 **aa52d61a**. Win bancado (más HW-fiel que antes).

**Veredicto CombinerOverflow (queda 42%, NO se persigue):** torture-test de overflow deliberado donde los
DOS oráculos DISCREPAN. Caso 2-ciclo "2*combined" con env=$FF000000 (envR=255): cycle0 R=255+texR≈342;
parallel-rdp da cycle1 R = sex9(342)=-170, +342 = **172**; el PNG de krom (silicio real) muestra **255 plano**.
G/B casan perfecto; solo R diverge por sensibilidad numérica en la banda de flip de signo (env=255 empuja el
combined>255 al sign-extend negativo). Perseguir el 255 de krom = DESVIARSE de parallel-rdp = romper el
invariante que mantiene systemtest 0/3721. Es techo quirk-de-silicio parallel-rdp-vs-real, NO bug del emu.

**Diagnóstico 8BPP-InternalPalette (0%, diferido — no guessing):** demo pone Set_Color_Image FORMAT=COLOR_INDX
SIZE=**8B** width 320, pero VI muestra 16BPP width **160** (mismo base) → framebuffer 8bpp reinterpretado como
16bpp, escalado 2x horizontal por VI hasta el ref 320-wide. Copy-mode + EN_TLUT: CI8 indexa TLUT en TMEM $100.
Mi `putPixel` para ci_size==1 (8bpp) cae al path 16bpp (stride*2) → direcciones mal. Requiere 4 piezas
acopladas (write 8bpp byte-addressed + semántica exacta copy+TLUT en color-image-8bpp + reinterpret 160→320 +
escala VI 2x) con comportamiento HW incierto → alto esfuerzo/baja certeza, riesgo de regresión en el path VI.
NO se implementa por adivinación (violaría "HW genuino, nunca hardcode"); pendiente de leer spec RDP autoritativa.

---

## Alpha-compare RDP — dos formas HW (TextureCoordinates 65→86.5, copy-regresión curada)

**Bug raíz:** gates de dibujo (texRect + triángulo) descartaban por alpha CRUDA del texel
(`tex & 0xff`), matando TODO texel alpha-0 en CUALQUIER modo. Rompía RGBA5551 con bit-transparencia:
$F800 (rojo, alpha bit=0) desaparecía. TextureCoordinates.asm (1-ciclo, Color=Tex0) → 65%.

**Semántica HW correcta (dos ramas bajo ALPHA_COMPARE_EN, other_lo bit0):**
- **COPY mode** (cycleType==2): transparencia 1-bit clásica de sprite — descarta si `alpha == 0`.
  Verificado en CopyTextureRectangleTLUTRGBA4B.asm: `CYCLE_TYPE_COPY|EN_TLUT|ALPHA_COMPARE_EN`,
  sin Set_Blend_Color (threshold=0), TLUT index0=$0000 (alpha 0, transparente) vs 1/2/3 alpha=1.
- **1-/2-ciclo**: compara alpha COMBINADA contra threshold blend_color.a; falla si `< threshold`
  (dither aproximado por el mismo compare).
- Deshabilitado → texel escrito siempre, sin importar el bit 5551.

**Fallo del primer intento (unificado a `<threshold`):** en copy con threshold=0, `alpha<0`
nunca dispara → index0 transparente se pintaba → regresión −2.8% en Copy*TLUTRGBA4B (rect+tri),
−0.5% en varios Copy*. Split copy/non-copy lo cura: copy vuelve a baseline, se conservan las
ganancias Cycle1 (I4B/I8B/IA4B +0.5–0.7 por dejar de tirar texels alpha-0 legítimos).

**Código:** rdp.cpp gate texRect (~L568) y gate triángulo textura (~L312). `bool copy = cycleType()==2`;
combiner sólo si `combProg && !copy`; rama alpha `copy ? (a==0) : (a < blend.a)`.

**Invariantes (todos verdes tras el fix):** systemtest **0/3721·0/2·0/6** (6.86s);
lockstep==threaded md5 **aa52d61a** (Cycle1FillRectangle16BPP, KESTREL_THREADS=1);
47-suite mean **92.09→92.22** (sin regresión, Cycle1 +; copy sin cambio) + TextureCoordinates
**65→86.5** (fuera de la lista-47). Residual TextureCoordinates = subpixel/centrado-T, no alpha.

Ref extra del usuario: n64.dev (portal specs N64). Oráculo decisivo sigue siendo el .asm de krom +
parallel-rdp shaders.

## Reframe gauge: 4 tests "bajos" son ANIMACIÓN (frame-mismatch), NO bugs RDP

Rotate-Line (0%), Rotate-Tri LeftMajor (56%), RightMajor (58%), Cube (71%) — los 4 más bajos —
son demos con **loop infinito que rota +1° por frame** (`Loop:` … `Rotation += 1` … `j Loop`,
verificado en los .asm). El PNG de krom captura UN frame concreto; kestrel captura a MAXINSN, que
cae en OTRO ángulo → el % es sólo la fracción de píxeles que coinciden entre dos rotaciones. Las
variantes **Plot** (mismos primitivos, ESTÁTICOS) dan **99.75%** → el rasterizer es correcto.
NO perseguir por pixel% (mismo caso que RSPTest/CPUTest glyph-table): requeriría capturar el frame
exacto de krom, match frágil de timing sin relación con correctitud RDP.

**Accuracy real (sólo-estáticos, n=43): mean 96.47** (vs 92.22 con animados metiendo ruido).
Peores estáticos GENUINOS: IA4-TLUT 89.6 (contraste alto amplifica error borde subpixel, NO decode),
ShadeTri 90.5, RGBA4B-TLUT 92.5-92.8, YUV 94.3. Todos = mismo techo subpixel-edge universal → única
frontera RDP-correctitud real restante = rework coverage/AA subpixel (grande, arriesgado, ÚLTIMO).

## InternalPalette (8BPP color-image) — DIFERIDO, gap real VI+RDP (no perseguir por pixel%)

`RDP/8BPP/.../TLUT/InternalPalette` da exact 0%. Investigado 2026-08-11:
- Demo: `Set_Color_Image FORMAT COLOR_INDX, SIZE 8B, WIDTH 320, $00100000` → **framebuffer de 8bpp
  índices** (no 16bpp). `ScreenNTSC(160,240,BPP16,AA_MODE_2)` → VI lee 160 px 16bit (=320 bytes/fila).
- Mi FBDUMP = **160×240 uniforme = sólo el fill background**; los texrect copy-mode CI8 **no escriben
  nada** al color-image de 8bpp (mi RDP asume stride/putPixel de 16bpp). Ref de krom = 320×240 con
  contenido de textura → capturado de HW con VI x_scale 160→320 + resample (AA_MODE_2).
- Dos gaps reales: (1) **RDP write a color-image de 8bpp** (índices de 1 byte, addressing distinto);
  (2) **VI x_scale/resample** 160→320. Bajar ref 320→160 (BOX) y comparar a mi bmp = 0% igual → el
  fallo dominante es (1), el contenido de textura falta, no sólo la escala.
- **Semántica HW genuina** exigiría modelar color-image 8bpp + VI CI display. Deep, 1 solo test en la
  suite-47. DIFERIDO. No hardcodear. Breadcrumb para cuando toque barrer formatos de framebuffer.

## Coverage subsample 8× (4y×2x) — IMPLEMENTADO 2026-08-11, win limpio

Reemplazado el coverage de fracción-horizontal-pura por **multisample estilo RDP_raster.vhd**:
por pixel se evalúan las dos aristas (major xA / minor xB, lineales en y) en **4 sub-scanlines**
(y+{0.125,0.375,0.625,0.875}) × **2 sub-columnas** (x+{0.25,0.75}) = 8 subsamples; cvg = hits/8,
cuantizado a pasos de 1/8 como el HW. Da AA graduado también en aristas **casi-horizontales** (la
caja horizontal pura las perdía) y coincide con los 3-bit de coverage reales. Código: rdp.cpp lambda
`edgesAt` + doble bucle subY/subX dentro del scanline (sustituye el `cvg = min(x+1,R)-max(x,L)`).

**Riesgo bajo por diseño:** coverPixel sólo pliega si `AA_EN` (other_lo&0x08); tests AA-off toman
blendPixel/putPixel igual → invisibles al cambio. Sólo afecta el peso del fold en aristas AA-on.

**Resultado:** delta aislado **+0.165** full-47 vs baseline post-alpha (92.05→92.22). Sube copy-mode
textura: CopyTexTriangle/Rect TLUTRGBA4B **+2.8**, RGBA16B/TLUTRGBA8B **+0.5**; cero regresión en 47.
Static-only mean **96.47**. Invariantes: systemtest **0/3721·0/2·0/6** (6.86s); lockstep==threaded
md5 **70050ab2** (Cycle1TextureTriangleIA4B, KESTREL_THREADS 0 vs 1, idéntico).

## 32BPP refs = artefacto captura NTSC compuesto, NO bug mío (verificado 2026-08-11)

Usuario preguntó "¿el fallo no será tu screenshot del RDP software?". Verificado: **mi dump lee el
framebuffer FIEL**. 32BPP/SetPrimColor: fondo = `Fill_Rectangle $FFFF00FF` → mi dump da (255,255,0)
= valor literal exacto. El dump NO es el bug; mi RDP renderiza el pixel correcto.

Los refs 32bpp de krom difieren por **cross-channel**: White(255,255,255)→ref limpio;
Red(255,0,0)→ref(255,8,0); Green(0,255,0)→ref(8,255,0); Yellow-fill(255,255,0)→ref(255,231,0).
El verde de salida depende del AZUL de entrada → imposible por gamma/rango per-canal → es **sangrado
de croma NTSC compuesto** (krom capturó 32bpp por compuesto/S-video; saturados sangran ±8, blanco
sin croma queda limpio). Artefacto de captura aguas arriba del emulador. 16bpp puntúa 98% = capturado
digital limpio; 32bpp ~0% = compuesto. **NO perseguir** (falsear croma rompería los tests digitales).
Método dump/readFb 32bpp (cpu.cpp dumpFramebufferBmp type==3: R=ram[p],G=[p+1],B=[p+2]) = correcto.

**Barrido 127 roms RDP** (breadth). Bugs REALES míos a atacar (no captura, no animación):
TextureCoordinates1 45.7 / 1b 39.3, RDPModeInput 6.5, RDPTex0And1 59.0, TexturesMaskShiftMirror ~66,
CombinerLongTailConstants 30.4. = features de addressing/mask/shift/mirror y combine incompletas.

## FIX altura FBDUMP (hardcode h=240) — win AMPLIO 2026-08-11 (hipótesis usuario)

Usuario insistió "¿el fallo no será tu screenshot del RDP software?". ACERTÓ y generalizó: mi
`dumpFramebufferBmp` (cpu.cpp) **hardcodeaba h=240**. Los demos low-res de krom (`ScreenNTSC(w,120,...)`)
renderizan 160×120 pero yo dumpeaba 160×240 → mitad inferior negra → comparación desalineada aunque
el render fuera pixel-idéntico (gray count 18528==18528 verificado).

**Fix HW-genuino:** altura = `(baseH * (vi_yscale&0xfff)) >> 10`, baseH = 240 NTSC / 288 PAL (por
vi_vsync total ≥550). Medido: 160×120 test yscale=0x200→120; 320×240 yscale=0x400→240 (exactos).
vi_width ya daba el ancho nativo bien. (La variante `disp*yscale` vía vstart/vend daba 118, imprecisa;
base fija por campo es exacta contra los refs.)

**Resultado (barrido 127 roms):** TextureCoordinates1 45.7→**100.0**, 1b 39.3→95.3,
CombinerLongTailConstants 30.4→67.8, RDPTex0And1 59.0→91.9, AlphaCoverage 21.3→41.1. Media-127
85.34→**86.92** (+1.58), **cero regresiones**. 47-suite 92.22 intacta (todos 320×240). Invariantes:
systemtest **0/3721·0/2·0/6**; lockstep==threaded md5 **323773f9** (TextureCoordinates1 low-res).

**Patrón confirmado:** varios "fallos" bajos eran artefactos de mi SCREENSHOT (altura, ancho
InternalPalette, croma-compuesto 32bpp), NO del rasterizer. La intuición del usuario fue clave.
Pendientes REALES restantes: RDPModeInput 6.5 (revisar si otro dump-artifact), CombinerLongTail 67.8,
AlphaCoverage 41 (coverage), MaskShiftMirror ~70 (wrap/mirror).

## 2026-08-11 — 8bpp CI "internal palette" render target + VI X_SCALE resample (dump)

Objetivo suite: RDP/8BPP/.../TLUT/InternalPalette (único test 8bpp-CI). Framebuffer =
COLOR_INDX 8bpp; el RDP escribe bytes-índice crudos; el VI (config 16bpp) reinterpreta
pares de bytes como RGBA5551 al mostrar. Copy-mode texrect blitea índices.

### Fixes rasterizer (genuinos, generalizables — NO hardcode)
1. **Render target 8bpp CI** (rdp.cpp putPixel/readFb/fillRect + `wr8`): `ci_size==1`
   escribe/lee low-byte índice con stride 1. Antes todo caía en la rama 16bpp (stride 2)
   → framebuffer corrupto.
2. **Copy-mode DsDx /4** (texRect): CYCLE_TYPE=COPY procesa 4 px/reloj RDP, DsDx viene a
   escala 4× → `if(cycleType()==2) dsdx/=4.0`. Confirmado en 4 .asm copy-mode (todos 4<<10).
   **Mejoró 3 tests copy 16bpp**: CopyTextureRectangleRGBA16 +0.51, TLUTRGBA4 +2.83,
   TLUTRGBA8 +0.51. Media 47-suite 92.22→92.30.
3. **Copy-mode CI8 alpha-key por índice** (texRect): `sampleRawIndex()` devuelve índice
   pre-TLUT; alpha-compare keya `idx==0` (no el bit-alpha del TLUT, que aquí es
   TLUT[idx]=idx<<8 → LSB siempre 0 → dropearía todo).

### Fix presentación VI (dump — genuino, cero regresión)
4. **VI X_SCALE horizontal resample** (cpu.cpp dumpFramebufferBmp): salida = (H_VIDEO
   activo)/2 px; cada px muestrea source vía `sx=(x*xscale)>>9`. Estándar 320 (xscale $200,
   H_VIDEO $6C02EC→640) → 320 con sx==x (idéntico, cero regresión verificada). Half-width
   160 (xscale $100) → 320 con columnas source duplicadas 2×, como el VI real. Corrige la
   discrepancia de dims 160-vs-320.

### Estado / gap restante
InternalPalette ahora 320×240 estructural correcto (bg amarillo + tiles-índice) pero
exact 0% / close ~67%: el ref difumina los tiles hacia amarillo (top ref todo 255,25x,0) =
**VI AA_MODE_2 resample filter**, NO modelado. Mismo caso diferido que 32bpp-composite:
habilitar filtro global arriesga difuminar tests nítidos que ya pasan → NO tocar ahora.
El rasterizer es correcto; el gap es filtro VI de presentación.

### Invariantes (TODOS verdes, build nuevo)
- systemtest `KESTREL_JIT=1`: Base **0/3721**, Timing **0/2**, Cycle **0/6**.
- lockstep==threaded md5 idéntico (copy RGBA16 `027e7280…`, 8bpp CI `6b93b385…`).
- 47-suite 92.22→92.30, cero regresión, 3 copy tests suben.

Patrón confirmado (3ª vez): cuando ref discrepa y el render interno es plausible,
sospechar el pipeline MI/VI de presentación (dump) ANTES que el rasterizer.

## 2026-08-11 (bis) — MaskShiftMirror diagnosticado = VI-filter, NO rasterizer

Suite RDP/TexturesMaskShiftMirror (12 roms, ~71%) investigada. Textura 12×8 RGBA16,
7 columnas (mask_t 0..6) × 4 filas (clamp_t×mirror_t), shift_t 0/1/15, texrect arranca
S,T=-14.0, DsDx/Dt=1.0, TileSize TL/TH sub-rango (incl. TH<TL en _3).

### Hallazgos
- **Wrap clamp/mask NO son mutuamente exclusivos**: HW (angrylion tcclamp→tcmask) aplica
  clamp (si cs||!mask) LUEGO mask (si mask!=0), en secuencia. Con 2^mask>tMax el mask es
  idempotente (clamp visible); con 2^mask<=tMax re-wrappea. Mi código original YA lo hacía.
  Probé mutual-exclusive → score neutro y NO HW-accurate → **revertido a secuencial**.
- **Addressing PROBADO correcto**: muestreo de los 28 centros de celda coincide exacto con
  ref (wht/wht, red/red…). Point-sampling correcto (SAMPLE_TYPE off = 1x1).
- **El 20% de mismatch es filtro VI**: `ScreenNTSC(320,240, BPP16|AA_MODE_2)` = "Resample
  Only". Los pares que difieren son de BORDE de texel: blu→mag, blu→cyn (cyan NO existe en
  la textura → sólo puede venir de mezclar blue+green vecinos), wht→red, wht→blu. Colores
  INTERMEDIOS entre texels adyacentes = el filtro resample/blur de la captura de krom
  suaviza bordes; mi dump da píxeles nítidos correctos.

### Conclusión (clase entera de parciales)
InternalPalette, MaskShiftMirror (~71%) y el croma-32bpp comparten RAÍZ: filtro
VI AA_MODE_2 resample / blur de captura NO modelado. El rasterizer es correcto en los tres
(centros/estructura exactos). Modelar el filtro VI arriesga regresar los tests planos que ya
pasan a 96-100% (sus pocos bordes) → NO tocar sin gate preciso + A/B. Los parciales
restantes genuinamente rasterizer son otros (CombinerLongTail 67.8 = overflow combinador,
AlphaCoverage 41 = coverage). Rasterizer NET este sesión: 8bpp-CI + copy DsDx/4 +
index-alpha + VI xscale; wrap sin cambios (revertido).

## 2026-08-11 (quater) — CombinerOverflow caracterizado (siguiente target rasterizer)

RDP/CombinerOverflow 42% (exact) / RMSE 94. Mitad DERECHA (gradientes stripe) coincide bien;
mitad IZQUIERDA (6 bloques overflow) diverge: mine vívido/saturado (avg ~142, leve magenta),
ref gris neutro uniforme (~105, R=G=B) en LOS 6 bloques pese a combiner distinto.

Setup: 1cyc/2cyc FORCE_BLEND|IMAGE_READ_EN|B_M2A_0_1, texturas 16×16 32bpp (AlphaGradient
alpha 0..255, RedGradient red 0..255), Env/Prim variando. Cada bloque empuja el combiner a
rangos que desbordan 9-bit (Env+Tex>1.0, negativos 0..-2, rangos 2..4) para ver DÓNDE clampea
(por-ciclo vs total). Mi clampN SÍ wrappea extremos (510→0), pero el mid-range sale vívido.

El gris-uniforme del ref = wrap-overflow + **RGB dither** (cuantización 5551 con magic-square) +
VI AA_MODE_2, promediando alta-freq a gris. Mine: sin dither + posible off en el wrap
mid-range + blend. Fix = combiner 9-bit wrap bit-exacto + blender FORCE_BLEND/B_M2A + RGB
dither, los tres. Investigación propia (no quick-fix). Es genuinamente rasterizer (a diferencia
de MaskShiftMirror/InternalPalette = VI-filter). Prioridad tras esto: AlphaCoverage (coverage-AA).

### Estado neto sesión (todo validado, invariantes verdes)
rdp.cpp: 8bpp-CI render target + copy DsDx/4 (+3 tests) + copy CI8 index-alpha; wrap SIN
cambios (mutual-exclusive probado y REVERTIDO). cpu.cpp: VI X_SCALE resample en FBDUMP.
systemtest 0/3721·0/2·0/6, lockstep==threaded md5 idéntico, 47-suite 92.22→92.30.

## 2026-08-11 (quinquies) — Expansión 5→8 = bit-replicación (fuente angrylion, NO ensayo-error)

RAÍZ (nota usuario "formato RGB N64 igual es distinto"): 3 sitios en rdp.cpp expandían
5-bit→8-bit con `(v*255)/31` (escala lineal). MAL. HW N64 = **bit-replicación** `(v<<3)|(v>>2)`.
FUENTE AUTORITATIVA: angrylion-rdp-plus core/n64video/rdp/tmem.c:999
`replicated_rgba[i] = (i << 3) | (i >> 2)`, usado por RGBA16_EXTEND_{R,G,B}. Difieren en
mid-range (v=16: replicación 132 vs lineal 131; v=20: 165 vs 164).

Sitios corregidos → helper `exp5(v)=(v<<3)|(v>>2)`:
- readFb() (blender IMAGE_READ_EN framebuffer readback)
- tlutLookup RGBA5551 palette (CI+TLUT)
- sampleTexel RGBA5551 default
Ya consistente con dump (cpu.cpp exp5) y present.cpp expand5.

INVARIANTES: systemtest 0/3721·0/2·0/6 · lockstep==threaded 027e7280 · 47-suite 92.30
(static n=43 96.47→96.56, +0.09, leve subida). Genuino HW, cero regresión.

LECCIÓN (regla usuario): en punto de duda → FUENTE (angrylion/MiSTer/parallel-rdp local en
ares-64/thirdparty) ANTES que ensayo-error. angrylion checkout: <workspace>/ares-64/thirdparty/angrylion-rdp-plus/src

## 2026-08-11 (sexies) — CombinerOverflow: DIAGNÓSTICO FIRME (fuente angrylion, no VI-filter)

Fui a fuente (ares-64/thirdparty/angrylion-rdp-plus/src) en vez de ensayo-error (regla usuario).

HALLAZGOS DEFINITIVOS:
- **5→8 expansión** = bit-replicación `(v<<3)|(v>>2)` (tmem.c:999 replicated_rgba). YA arreglado
  (readFb/palette/texel). NO movió CombinerOverflow (no era readback).
- **Combiner clamp** (combiner.c:381 special_9bit_clamptable): 9-bit slice del (17bit)>>8:
  0..255 pass · 256..383 → 255 (sat) · 384..511 → 0 (WRAP negro). Mi `clampN` vía `sexp`
  YA replica esto exacto (tracé: clampN(455)=0, clampN(300)=255). Combiner CORRECTO.
- **NO es VI-filter** (a diferencia InternalPalette/MaskShiftMirror): datos blkavg.py muestran
  inversiones por-canal + promedios difieren 100+. Bloque (240,10) Env=255+tex_red overflow:
  ref R=21 (wrapeado a 0), mine R=216 (mal). Genuino rasterizer.
- **RAÍZ = BLENDER FORCE_BLEND** (blender.c:195-203). Todos los bloques usan FORCE_BLEND|
  IMAGE_READ_EN|B_M2A_0_1, pixel final = blend(combiner_out, framebuffer). HW:
    blend1a=a>>3; blend2a=b>>3; mulb=blend2a+1;
    r = ((P*blend1a + M*mulb) >> 5) & 0xff    // WRAP mod-256, coef 5-bit, SIN normalizar
  Mi blendColor usa `(P*a+M*b+127)/255` + clamp (aprox normalizada). Diverge en overflow.
  Non-force usa tabla división bldiv_hwaccurate_table (otra tabla). blshift especial cuando
  M-alpha == framebuffer alpha.
- Intento rápido force_blend (>>5&0xff): CombinerOverflow 42.24→40.70 (PEOR). El >>5 fijo
  daña pixels normales (÷32 vs ÷255) más que arregla overflow. REVERTIDO. Necesita decode
  EXACTO coeficientes B_M2A_0_1 + inv_pixel + mulb, no atajo. Reescritura blender HW-completa
  (force + non-force división-table), ALTO RIESGO a tests 96-100%, sesión propia + A/B suite.

ESTADO: solo fix 5→8 vivo. Invariantes verdes (binario = build 5→8 ya validado 92.30, static 96.56).
SIGUIENTE: o (a) blender HW-exacto con A/B cuidadoso, o (b) target sin blender-overflow
(CombinerLongTailConstants ~67%). AlphaCoverage último.

## AUDIO AUDIBLE — sink host waveOut (breadth, 2026-08-11)

REFRAME usuario: prioridad = breadth funcional (¿corre rom? ¿hay 3D? ¿hay audio?),
NO color-textura subpixel. Estado verificado: 3D SÍ (RSP LLE F3DEX→SoftRDP), runs SÍ
(systemtest 100%). GAP real = audio modelado (AI FIFO/IRQ/timing en memory.cpp) pero
SIN salida host → no sonaba. CERRADO.

NUEVO módulo `src/audio/{audio.hpp,audio.cpp}`:
- Backend Windows `waveOut` (winmm). Fuera de Windows = no-op (core portable).
- Ring buffer s16 stereo host-endian + hilo feeder con pool 4×512-frame WAVEHDR.
  waveOut relojea a la tasa abierta; feeder solo drena el ring, rellena con silencio
  en underrun (nunca stall). CALLBACK_EVENT, no callback-context (waveOut* prohibido ahí).
- `pushRdram(base,size,addr,len,rate)`: lee bytes big-endian de RDRAM, byteswap s16→host,
  cola. Bounds-checked, recorta a frames L/R enteros. Abre device lazy en 1ª llamada.
- Cap ring ~250ms: emu más rápido que realtime dropea samples viejos (latencia acotada).
- env KESTREL_AUDIO=0 desactiva; KESTREL_AUDIO_TRACE=1 traza 12 primeros push.

WIRING: memory.cpp AI_LEN handler (0x04) — al aceptar buffer en FIFO, hace
`audio::pushRdram(rdram.data(), size, ai_dram, len, rate)` con rate=48681812/(dacrate+1).
SOLO lee rdram, cero escritura estado emulado → determinismo intacto por construcción.
main.cpp: `kestrel::audio::shutdown()` tras runLoop. CMake: +src/audio/audio.cpp, +winmm
(kestrel64 y rsp_test, este último compila memory.cpp).

VERIFICADO ruta end-to-end con krom PCM/LongShot/STEREO/16BIT:
`[audio] push #1..12 addr=00108c len=32767 rate=44135 dev=1` — device host abrió (dev=1),
dacrate correcto (44135 Hz), bytes reales RDRAM, streaming continuo, sin crash.
(Headless: no "oigo" pero cadena AI_LEN→pushRdram→byteswap→ring→feeder→waveOut→DAC viva.)

INVARIANTES (audio no toca ruta RDP/CPU, solo lee rdram):
- systemtest **0/3721·0/2·0/6** (6.88s, con KESTREL_AUDIO=0).
- lockstep==threaded md5 **aa52d61a** (Cycle1FillRectangle16BPP, THREADS 0 vs 1, = valor documentado).
- 47-suite intacta por construcción (md5 byte-idéntico prueba ruta RDP sin cambio).

SIGUIENTE breadth: input (¿mapeo controller host?), luego optimización intérprete → dynarec.
Color-textura subpixel (CombinerOverflow/blender HW-exacto) = ÚLTIMO tramo, diferido.

## 2026-08-12 — Super Mario 64 ARRANCA: root-cause deadlock EEPROM + vi.capture MCP

Hito "conseguir que arranque Mario 64" = **CUMPLIDO**. SM64 (USA, cartId SM, entry
0x80246000) pasa el boot, corre >1.8B instrucciones estable (~8% realtime host), setea
framebuffers VI (double/triple buffer, origins 0x38fa80/0x3b5280/0x3daa80, 320×240 16bpp
5551) y **renderiza 3D** — el primer frame del intro sale coherente (ver `sm64_boot.png`).

### Root cause del hang de boot (device-modeling, no bug de CPU/RCP)

Cadena confirmada por trazado sobre MCP (peekPhysCoherent + disasm capstone sobre RDRAM):
`save_file_load_all` → `osEepromLongRead` (0x80324690) → `__osEepRead` (0x80329150).
`__osEepRead` toma el mutex SI vía `__osSiGetAccess`, lee el status del EEPROM por joybus,
y en 0x803291b8 hace `beq t9, 0x8000` — **exige que el status halfword sea 0x8000 = chip
EEPROM de 4-Kbit**. Nuestra emulación reportaba 0xC000 (16-Kbit). En mismatch, libultra
salta al error-exit 0x80329330 que hace `lw ra,0x14(sp); addiu sp,0x38; jr ra` — **retorna
SIN llamar `__osSiRelAccess` → el token del mutex SI se FILTRA**. El siguiente `__osEepRead`
(hilo game5) bloquea para siempre en `GetAccess` sobre el token nunca devuelto → deadlock.
Es un quirk genuino de libultra que en HW real nunca dispara porque el chip real reporta su
tipo verdadero; nuestro tamaño/tipo de EEPROM equivocado activaba la rama de error.

Traza decisiva: `EepStatusCheck t9=c000 (wants 0x8000)` seguido de `__osEepRead ENTER` (la
siguiente llamada que se cuelga con el token filtrado).

### Fix (semántica HW genuina, generalizable — NO hardcode a SM64)

El tipo de chip EEPROM es una **propiedad física del cartucho** que los emuladores resuelven
del código del juego (resolución estándar save-type por game-code / cart-ID header 0x3C-0x3D).
`Memory::resolveEepromType()` (llamado en `loadRom`): tabla de IDs 4-Kbit conocidos
(SM/MK/WR/FZ/SF/KT…) → `EepType::K4`; **default K16** para no romper Perfect Dark. El backing
se dimensiona al tipo (512 B vs 2048 B) y el status joybus reporta el byte correcto
(`eepromTypeByte()`: 0x80 para 4-Kbit, 0xC0 para 16-Kbit) en vez del 0xC0 hardcodeado previo.
SM64 ("SM") → 4-Kbit → status 0x8000 → `__osEepRead` toma la ruta normal que SÍ llama
`RelAccess` → sin fuga de mutex → boot completo.

### Nueva capacidad MCP (por directiva usuario: falta capacidad → meterla en el MCP, no hacks)

- **`mem.read coherent=1`** (RDRAM): lee a través del write-back D-cache del CPU
  (`CPU::peekPhysCoherent`). Las escrituras cacheadas del CPU a estructuras del kernel
  (thread structs, validCount de colas, scheduler) NO tocan el array backing hasta flush —
  la lectura plana las veía STALE. Coherent devuelve la vista real del CPU. Imprescindible
  para inspeccionar estado vivo de libultra de un juego corriendo.
- **`vi.capture`** (nuevo): decodifica el framebuffer VI vivo (origin/width/ctrl desde el
  register file RCP) a RGBA8888 — expande 5551 (16bpp) u 8888 (32bpp) como el DAC. El bridge
  Python `capture_framebuffer(path)` lo guarda como PNG (writer zlib propio, sin deps) +
  histograma de colores distintos (rendered vs solid-fill de un vistazo). Ruta 100% propia
  de kestrel, cero readback de GPU host — es la RDRAM que la consola mostraría.

### Estado del render y frontera siguiente

Primer frame del intro = coherente. Frames posteriores (pantalla de título / logo) muestran
**corrupción** (streaks diagonales + ruido magenta; `sm64_paused.png` — persiste en pausa →
NO es tearing de captura, es estado real). Bug de accuracy RDP/geometría-RSP separado del
hito boot; a investigar aparte. Responde a la pregunta del usuario: el core está ~completo en
teoría (systemtest 3721/2/6, lockstep==threaded, 3D vía RSP LLE, 47-suite ~92-96) pero **juegos
reales exponen huecos de device-modeling (EEPROM/PIF/SI) y de accuracy RDP que los tests
sintéticos no cubren** — exactamente este EEPROM-type y la corrupción de la pantalla de título.

### Invariantes (fix EEPROM = save-device; peekPhysCoherent/vi.capture = telemetría read-only; todo ortogonal a RDP/CPU)

- systemtest intérprete **0/3721·0/2·0/6** (6.86s).
- systemtest `KESTREL_JIT=1` **0/3721·0/2·0/6** (6.88s).
- lockstep==threaded md5 **idéntico**: FillRectangle f1bb6ea1, ShadeTriangle **e7c8471c**
  (= valor documentado) → ruta RDP/CPU sin cambio de comportamiento.
- 47-suite intacta por construcción (cambios no tocan código RDP; md5 idéntico lo prueba).

SIGUIENTE (plan usuario): SM64 arranca → **volver al CPU: optimizar intérprete → dynarec JIT**.
Corrupción pantalla-título SM64 = accuracy RDP, tramo posterior. NO tocar Perfect Dark.

---

## 2026-08-12 · Save types cartucho (EEPROM/SRAM/FlashRAM) completos

Petición usuario: "implementa los distintos savetype que existen". El backup del cartucho es
propiedad **física** de la placa, NO va en la cabecera del ROM → se resuelve por cart-ID
(bytes 0x3C-0x3D = ID 2-char, 0x3E = región) contra tablas curadas, con override
`KESTREL_SAVETYPE` (none/eep4k/eep16k/sram256/sram768/flash) para bring-up.

### Los 5 dispositivos (semántica HW genuina, no hardcode)

| Tipo | Tamaño | Bus | Detalle |
|------|--------|-----|---------|
| EEPROM 4-Kbit | 512 B | joybus canal 4 | status byte 0x80; SM64 lo exige (fix deadlock) |
| EEPROM 16-Kbit | 2048 B | joybus canal 4 | status byte 0xC0; PD |
| SRAM 256-Kbit | 32 KB | PI dom-2 @ 0x08000000 | direccionable directo, lineal |
| SRAM 768-Kbit | 96 KB | PI dom-2 @ 0x08000000 | 3 bancos plegados (off>>16 → banco*32KB) |
| FlashRAM 1-Mbit | 128 KB | PI dom-2 @ 0x08000000 | máquina de estados por comandos |

FlashRAM: lee en 0x08000000 = status/silicon-ID (modo Status, doubleword 0x11118001_00C2001E
Macronix) o array (modo Read); registro comando en 0x08010000. Comandos: 0xE1 status, 0xF0
read-array, 0x4B set-erase-page, 0x78 erase-mode, 0xA5 set-write-offset, 0xB4 write-mode,
0xD2 execute (erase sector 16 KiB → 0xFF, o commit del page-buffer 128 B). Página 128 B,
sector 16 KiB.

### Cableado
- `memory.hpp`: enum SaveType + FlashMode, backing `eeprom`/`saveRam`, helpers isEeprom/
  isSram/isFlash/eepromTypeByte/saveSize/saveOffset/saveRead/saveWrite/flashCommand.
- `memory.cpp`: read8/16/32 + write8/16/32 interceptan `isSaveDomain(0x0800_0000..0x1000_0000)`
  tras isCart; piDma() ruta save-domain byte-a-byte en ambas direcciones; resolveSaveType()
  en loadRom(); reset() dimensiona backing (flash rellena 0xFF).
- `server.cpp`: cmdStatus expone `saveType` + `saveBytes`.

### Validación
- **`test/save_test.cpp`** (target CMake `save_test`, mismo patrón que rsp_test): ejercita el
  bus real — SRAM 256k round-trip (word/byte/half + backing), SRAM 768k 3-bancos plegados,
  FlashRAM status/silicon-ID, page-write+commit+read-array, sector-erase→0xFF. **ALL PASS
  (0 failures)**. La máquina de estados FlashRAM es la parte no-trivial que ningún ROM real
  disponible cubría → test unitario la cierra.
- SM64 default → eeprom4k, sigue arrancando+renderizando.
- `KESTREL_SAVETYPE=flash` → flash1m, región SAVE 128 KB presente.

### Persistencia a disco (.eep/.sra/.fla)
El save de batería/flash sobrevive apagado en HW → se espeja a un fichero junto al ROM,
extensión estilo mupen/ares: `.eep` (EEPROM), `.sra` (SRAM), `.fla` (FlashRAM).
`Memory::attachSaveFile(romPath)` (llamado en `System::init` tras loadRom) deriva la ruta
(reemplaza extensión del ROM) y carga la imagen existente al backing activo; tolera fichero
corto/largo. `flushSaveFile()` (en `~System`) reescribe **solo si `saveDirty`** — flag que se
arma en las 3 rutas de escritura del guest (joybus EEPROM write 0x05, saveWrite SRAM, flash
execute-commit). Sin dirty NO se crea fichero → homebrew/tests que no guardan no ensucian el
directorio. Round-trip validado en save_test (write→flush→nueva Memory→attach→relee 0xCAFEF00D,
byte no tocado sigue 0x00).

### Invariantes (save = device nuevo, ortogonal a RDP/CPU/threading)
- systemtest intérprete **0/3721·0/2·0/6** (6.86s).
- systemtest `KESTREL_JIT=1` **0/3721·0/2·0/6** (6.88s).
- lockstep==threaded md5 **idéntico y = baseline**: FillRectangle **f1bb6ea1**, ShadeTriangle
  **e7c8471c** → ruta RDP sin cambio (save no toca RDP/RSP).
- save_test **ALL PASS**.

SIGUIENTE (plan usuario): **volver al CPU: optimizar intérprete → dynarec JIT**.
Persistencia save a disco HECHA (arriba). NO tocar Perfect Dark.

---

## FASE POSTERIOR (anotado 2026-08-12) · Layout de datos por-juego en subdirectorios

Idea usuario: organizar los datos de usuario/emulador en subdirectorios **por tipo**, no sueltos
junto al ROM. Estructura destino (raíz p.ej. `~/.kestrel64/<game-id>/` o carpeta config):

- **`save/`** — battery/flash saves (`.eep/.sra/.fla`). HOY viven junto al ROM (attachSaveFile);
  migrar a `save/<game-id>.<ext>`.
- **`pak/`** — Controller Pak (Memory Pak, 32 KB por pak, 4 controladores). Backing joybus +
  fichero `.mpk` por slot. HECHO 2026-08-28 para el mando 1 (ver entrada al final); vive junto
  al ROM, migrar a `pak/<game-id>.mpk` cuando se haga este layout, y falta el resto de mandos.
- **`textures/`** — **export** de las texturas de un juego a `textures/<game-id>/` (dump al vuelo
  desde loads RDP: hash de tile+TLUT+fmt → PNG). Objetivo: **custom textures / texture packs**
  (HD, cell-shading, upgrades vía IA, etc.) — cargar override desde el mismo subdir por hash.
  Requiere: (1) hook en la ruta de load-texture del RDP (TMEM) para dump, (2) tabla de override
  hash→imagen cargada al boot, (3) sustitución en el sampler soft-RDP (y eventual parallel-rdp).
- **`cover/`** — carátula/boxart por ROM para un futuro **menú de ROMs / launcher** (metadata +
  imagen; game-id desde header cart-ID).
- **`cheat/`** — cheat codes (GameShark/estilo) por game-id; motor de parcheo RAM por-frame.

TODO fase posterior — NO ahora. Prioridad vigente sigue: opt intérprete → dynarec JIT.

---

## MCP hotpath profiler (2026-08-12) · dónde se va el rendimiento

Peticion usuario: metodos MCP para detectar hotpaths CPU y RSP y ver donde se gasta el
tiempo emulado (lo mas pedido para saber que optimizar). Implementado, **opt-in** (coste cero
cuando apagado: una rama `if(profOn)` nunca tomada en runs normales).

**Sampler CPU** (`src/cpu/cpu.{hpp,cpp}`): cuenta por **PC fisico** en `step()`, justo tras
`translate(pc, AccFetch)`. Bucket = `phys>>4` (resolucion 16 B = 4 instrucciones), 512 K buckets
cubren los 8 MB de RDRAM. Clave usar fisico: KSEG0 y codigo mapeado por TLB (p.ej. PD @0x70xxxxxx)
que aliasan el mismo RDRAM **funden** en el mismo bucket. `profBuckets` se aloja al primer enable.

**Sampler RSP** (`src/rsp/rsp.{hpp,cpp}`): un contador `profPc[1024]` por **slot IMEM** (4 B),
incrementado en `step()` tras `curpc=pc`. Resolucion exacta por-instruccion → fija la rutina de
microcodigo caliente (graficos vs audio vs custom).

**Telemetria** (`src/telemetry/server.{hpp,cpp}`): comandos `prof.start` / `prof.stop` /
`prof.reset` (arman/limpian ambos samplers) y `prof.cpu` / `prof.rsp` (top-N descendente). CPU
devuelve por entrada `{phys, kseg0, count, pct, disasm}` (disasm de la 1ª instr del bucket) +
`{total, enabled, resolutionBytes}`; RSP `{imem, count, pct}` + `{total, enabled}`.

**Bridge** (`tools/mcp/kestrel_mcp.py`): `profile_start/stop/reset` + `profile_cpu(top)` /
`profile_rsp(top)`. Los dos ultimos **pausan el core, toman el snapshot y restauran** el estado
de run previo — porque el bucle free-run retiene `coreMutex` en lotes de ~un campo de video, y una
query read-only lanzada a mitad de run puede inanicionarse esperando la ventana entre lotes.
Pausar cede el lock al instante y da un snapshot sin torn. Si ya estaba pausado, se deja pausado.

### Flujo de uso
`profile_start()` → dejar correr la carga → `profile_cpu(top=N)` / `profile_rsp(top=N)`.

### Primer resultado (SM64 boot, ~300M instr)
- **CPU: 62.78 % en UN bucket** `kseg0=80246dd0` (`jal 803236f0`) → bucle spin/idle-wait domina
  el arranque (resto <1 % por bucket, cola larga). Confirma que el techo ahi NO es codigo caliente
  optimizable sino espera — el trabajo real esta en la cola.
- **RSP: cluster IMEM 0x79c–0x7b8** = inner loop del microcodigo caliente.

### Invariantes (profiler = rama muerta con `profOn=false`, ortogonal a semantica)
- systemtest intérprete **0/3721·0/2·0/6** (6.86s).
- systemtest `KESTREL_JIT=1` **0/3721·0/2·0/6** (6.88s).
- lockstep==threaded md5 **idéntico** (SM64, budget 300M): `2728103c3f0f7dcf6e38141fafa853f6`.

---

## Interpreter fetch fast-path (2026-08-12) · memoizar traducción por línea de I-cache

Peticion usuario ("si, tb, aplica eso"): cortar el coste per-instruccion del fetch cacheando la
traduccion pagina/linea para no llamar a `translate()`+`cacheable()` en cada instruccion.

**Que hace** (`CPU::step`, `src/cpu/cpu.{hpp,cpp}`): cachea la traduccion de la **linea de I-cache
de 32 B** que se esta ejecutando — `{fetchLineVBase (pc&~31, clave 64-bit COMPLETA), fetchLinePhys,
fetchLineCache, fetchLineReXor, fetchLineEpoch}`. Mientras el PC no salga de la linea y `xlatEpoch`
no cambie, se salta `translate()`+`cacheable()` (el coste dominante: en codigo mapeado por TLB es
un scan lineal de 32 entradas **por instruccion**). **NO** cachea los bytes: el fetch sigue pasando
por `icFetch(phys)`, asi que la semantica de I-cache y de codigo automodificable (snapshot stale
hasta invalidar) queda intacta.

**Por que es correcto**: una linea de 32 B nunca cruza una pagina TLB (minimo 4 KB, alineada) → las
8 instrucciones comparten mapeo; si la primera tradujo sin fallo, el resto tambien (sin fallos de
permiso perdidos). `xlatEpoch` se incrementa (`bumpXlat()`) en **todo** evento que puede alterar
una traduccion: `tlbWrite` (TLBWI/R), `writeCop0` a **Status** (modo/RE/bit64) o **EntryHi** (ASID),
entrada de excepcion (`takeException`, cambia EXL/modo) y **ERET**. Un epoch distinto fuerza miss y
re-traduce.

**BUG cazado + arreglado durante la implementacion**: la clave inicial era **low-32** de PC
(`u32`). En modo 64-bit, dos PC con igual low-32 pero distinta region alta (xkphys/xkuseg/ckseg…)
traducen distinto → **falso hit** → traduccion stale → fetch erroneo → **loop infinito** (colgaba
n64-systemtest, que ejercita direccionamiento 64-bit). Fix: clave = PC **completo u64**. El
oraculo (systemtest) cazo el fallo exactamente como debe.

**Ganancia**: SM64 free-run **~6 %** (12.4 → 13.1 Mips). Modesto **porque SM64 corre en KSEG0**
(translate = solo mascara, poco que ahorrar). El win grande es codigo **mapeado por TLB** (PD
@0x70xxxxxx: scan de 32 entradas/instr), no medible ahora (PD no se toca hasta orden). Tambien
acelera el fallback+validacion del dynarec (que reusa el intérprete). Toggle diagnostico
`KESTREL_NOFETCHFAST=1` (default OFF → fast-path ON).

### Invariantes (fast-path = memoizacion de traduccion, byte-identica al slow path)
- systemtest intérprete **0/3721·0/2·0/6** (6.86s).
- systemtest `KESTREL_JIT=1` **0/3721·0/2·0/6** (6.88s).
- lockstep==threaded md5 **idéntico y = baseline pre-cambio**: SM64 budget 300M
  `2728103c3f0f7dcf6e38141fafa853f6`.

## RSP VU — SSE 8-lane fast path (2026-08-13)

El unidad-vectorial (COP2) del RSP era **100 % escalar**: cada op un bucle `for(n=0..7)`.
El README prometia "VU = SSE4.1 reference" pero era el PLAN, no el codigo. La VU es el techo
de rendimiento (ares es *RSP-emulation-bound by design*). Ahora las ops paralelizables
corren **8 lanes = 1 registro XMM** (`src/rsp/rsp.cpp`, host i7-870 Nehalem = SSE4.2 max, sin AVX).

**Diseño**: `execVuSse(fn, vte, S, D)` intercepta antes del switch escalar en `execCop2`.
Devuelve `true` si acelera `fn` (bit-exacto), `false` = fallback escalar. Toggle A/B
`KESTREL_NORSPSSE=1` (default OFF → SSE ON). R128 (`u16 el[8]`) ↔ `__m128i` via `loadu/storeu`
(el[] no garantiza align-16).

**Ops aceleradas** (29):
- **Lote A**: logicos VAND/VNAND/VOR/VNOR/VXOR/VNXOR; VADD/VSUB (wrap→accl, `packs_epi32`=sclamp16,
  limpia VCO); VADDC/VSUBC (carry/borrow via `cvtepu16_epi32`+shift); comparaciones
  VLT/VEQ/VNE/VGE (mask logic `cmpgt/cmpeq`+`blendv`); VMRG.
- **Lote B (MAC, el premio en F3DEX2 T&L)**: VMULF/VMULU, VMACF/VMACU, VMUDL/M/N/H, VMADL/M/N/H.
  Acumulador **48-bit = 3 limbs de 16-bit** (`V48{h,m,l}`); primitiva `vadd48` con acarreo entre
  limbs via unpack-a-32-bit. Helpers: `vprodSS/SU/US` (productos 16×16 con correccion
  signed×unsigned = `mulhi_epu16 - (S<0?T:0)`), `vsatSigned`=`packs_epi32(unpack(m,h))`,
  `vsatUnsignedN`, `vsatMulU/MacU` (saturaciones custom).
- **Lote C (clip-compare, element-wise)**: VCH (0x25) y VCR (0x26). Puramente por-lane pero
  branchy → SSE via `blendv` de las dos ramas (signos opuestos = `cmpgt(0, S^T)`). VCH fija los
  5 halves de flags (VCC/VCO/VCE) fresco desde S,T; VCR fija VCC y limpia VCO/VCE. `cclA` de VCR
  (`S+T+1<=0` ⟺ suma-verdadera `<0`) se computa en 32-bit (`cvtepi16_epi32`) por overflow de s16.
  **VCL (0x24) queda escalar** — 4-vias, lee flags previos (vcol/vcoh/vce) y solo fija vccl/vcch
  condicional; su complejidad no vale la pena vs su baja frecuencia.

**Bug cazado por el fuzz** (semantica HW genuina, no hardcode): VMADL sumaba el parcial-alto
**unsigned** (`mulhi_epu16` zero-extendido, sin sign-ext). Mi primer intento sign-extendia a L1;
el fuzz mostro ~54 % mismatch en 0x0c. El C escalar `(u32)(u16*u16 >> 16)` compila a shift
**logico** (producto de dos u16 = no-negativo) = comportamiento HW real (VMADL acumula el parcial
bajo sin signo). Fix: addend `{0,0,mulhi_epu16}`.

### Verificacion (oraculo = intérprete escalar, byte-exacto)
- **Fuzz diferencial** `--rspfuzz` (nuevo): dos pasadas (escalar vs SSE) sobre estado VU random
  identico, compara estado completo (vpr[32]+acc+flags+div). Flags restringidos a 0/1 (espacio
  HW valido). **40M iters = 0 mismatches** en las 29 ops (Lote A+B+C).
- systemtest intérprete **0/3721·0/2·0/6**; `KESTREL_JIT=1` **0/3721·0/2·0/6**.
- lockstep==threaded md5 SM64 300M **idéntico y = baseline pre-cambio** (`cbf8aa76…b6ff24b`).
- **krom 47-suite A/B** `KESTREL_NORSPSSE=1` (VU escalar) vs SSE: **byte-idéntico** (ambos mean
  exact 92.30) → la VU SSE es ortogonal al SoftRDP, no mueve ni un pixel del render RDP.

### Broadcast de elemento — pshufb (2026-08-13)
`R128::operator()(e)` (construye `vte` = vt(e) segun la tabla de broadcast n64brew) era un gather
escalar `v.el[n]=el[src[e][n]]`. Ahora **un `_mm_shuffle_epi8`** (SSSE3) con 16 mascaras
precomputadas una vez (byte 2n,2n+1 del destino ← 2s,2s+1 de la fuente, preserva layout el[] →
byte-identico). Acelera **todo** uso de broadcast, incluidas las ops VU aun escalares
(VRCP/VCH/VCL/VMOV…), no solo el fast-path SSE. Re-verificado: fuzz 20M=0, systemtest 0/3721
interp+JIT, SM64 lockstep==threaded==baseline `cbf8aa76`.

### Rendimiento
`--vubench` (nuevo, mezcla ponderada F3DEX2, 100M ops): **2.10x** en el stream VU
(scalar 45.0 ns/op → sse 21.5 ns/op). El pshufb bajo ambos paths (scalar 54.5→45.0,
sse 28.5→21.5). Techo restante = dispatch de `execCop2` + ops no aceleradas
(VRCP/VRSQ/VCL/VRND/VMOV) que siguen escalares por lane. VRCP/VRSQ/VMOV son element-serial
(1 lane activo) → SIMD no ayuda; VCL/VRND poco frecuentes. VU SSE = objetivo cumplido.

## 2026-08-13 (cont.) — Dynarec: ampliación de cobertura de ops (avgK) — MULT/MULTU + HI/LO + MOVZ/MOVN

Tras BLTZAL/BGEZAL (absorción de branch de enlace REGIMM, verificada 0/3721 interp+JIT +
SM64 JIT BRDIFF sin divergencia), la palanca era **cobertura de ops**: cada opcode que
`emitSafeOp` no sabe emitir **corta el bloque** (→ avgK bajo, más overhead de entrada/salida
por op retirada). Se amplió el conjunto compilable con ops **base ISA de 32-bit, no
mode-gated**, semántica HW genuina (oráculo = intérprete):

- **MULT/MULTU** (SPECIAL 0x18/0x19): `imul64` sobre operandos extendidos a 64b (movsxd para
  MULT, zero-ext para MULTU); el producto de dos valores de 32b cabe en 64b, así que `low64`
  del imul = producto exacto. LO=`sext32(low32)`, HI=`sext32(high32)` vía `shr 32`+`movsxd`.
  Escriben los campos `hi`/`lo` del CPU (offset `offsetof(CPU,hi/lo)`, direccionados por RBX).
- **MFHI/MFLO/MTHI/MTLO** (0x10/0x12/0x11/0x13): mueven HI/LO ↔ gpr (64b completos).
- **MOVZ/MOVN** (0x0a/0x0b): `cmovz`/`cmovnz` de 64b; rd intacto si la condición no se cumple.
  No mode-gated (conditional-move ISA, disponibles en todos los modos).

**Bug cazado por el oráculo (no hardcode)**: el primer intento añadió también las ops de
**64-bit** (DADDU/DSUBU/DADDIU/DSLL*/DSRA*/DSLLV*). systemtest JIT falló
`daddiu_supervisor_32`: en el VR4300 las instrucciones de 64-bit **trapean RI** cuando el modo
64-bit está off (supervisor/user 32-bit; depende de Status.KX/SX/UX + KSU = estado runtime).
El JIT las emitía incondicionalmente. **Revertidas**: no se JITean (terminan el bloque → el
intérprete las ejecuta con la semántica de trap correcta). DIV/DIVU tampoco se JITean: `idiv`
x86 lanza `#DE` en div-por-0 y en `0x80000000/-1`, casos **definidos** (no-trap) en el VR4300;
emularlos exigiría saltos-guardia en el código generado.

Emitter nuevo: `imul64` (REX.W 0F AF), `cmovz` (REX.W 0F 44).

### Verificación (4 puertas, oráculo = intérprete)
- systemtest intérprete **0/3721·0/2·0/6**; `KESTREL_JIT=1` **0/3721·0/2·0/6** (cubre
  mult/multu/mfhi/mflo/movz/movn como base tests + `daddiu_supervisor_32` de nuevo verde).
- SM64 (matriz-math pesado = MULT/MFLO por doquier) framebuffer **JIT == intérprete** md5.
- krom 47-suite intacto (cambio CPU-only, ortogonal al SoftRDP).

## 2026-08-14 — Dynarec: block-linking Steps 1&2 + **JIT concurrente con RSP en THREADED (2.33x SM64)**

Tres cambios de dynarec, todos oráculo-verificados (systemtest interp+JIT 0/3721·0/2·0/6 +
SM64 300M framebuffer md5). Solo tocan `src/cpu/{jit.cpp,jit.hpp,cpu.hpp}` (cero RDP).

### 1. Block-linking Step 1 — prólogo re-validable (gated `KESTREL_JIT_LINK`, default OFF)
Groundwork para el linking real (Step 3). Cada bloque emite un prólogo que llama
`kestrel_jitProceedTramp(cpu, K)` → `CPU::jitReenterProceed`: re-muestrea interrupt (Cause
IP2/IP7 desde `interruptPending()`/`timerIntr`) + borde de timer (`(cmp-cnt)<=K`), **espejo
exacto del driver**. Si bail → `eax=0`, cae al epílogo con pc intacto → driver re-despacha ruta
lenta. K desconocido hasta compilar el cuerpo → placeholder `imm32` + `pokeU32` al cerrar.
Neutro por diseño (sin linking aún): con LINK off no emite nada (byte-idéntico); con LINK=1
systemtest interp+JIT pasan Timing/Cycle → prólogo correcto. Emitter nuevo: `pokeU32`.

### 2. Block-linking Step 2 — SMC por-bloque (no clear global)
SMC detectado (código bajo el bloque cambió) antes hacía `cc->clear()` **global** (destruye
todo el cache) — mortal para el linking del Step 3. Ahora marca `blk.dead=true` y `find()` lo
trata como miss → recompila **in-place** (insert sobrescribe la ranura del mismo phys). Otros
bloques intactos. Auto-reclaim: si el buf ejecutable desborda (fugas por dead-mark en SMC
pesado), `cc->clear()` antes de recompilar (sin esto el JIT quedaría muerto). `emit()` está
bounds-checked (jit.hpp:29) → overflow no corrompe. Campo nuevo `Block::dead`.

### 3. JIT concurrente con RSP en modo THREADED — **la palanca grande**
Profiling JIT (`KESTREL_JIT_STATS`) en SM64: decline dominante = **rsp=RSP corriendo** (55M de
134M calls ≈ 41%), compile-fail insignificante (2.4M, avgK=2.03 ya bueno). El driver declinaba
JIT SIEMPRE que `mem->rsp.running` (jit.cpp:639) para no romper el interleave RSP 2:3. Pero eso
**solo aplica a LOCKSTEP** (donde el hilo CPU pisa pasos RSP). En **THREADED** el RSP va en su
worker propio y el hilo CPU no lo toca → JIT es tan válido como el intérprete (mismo thunk de
memoria, misma concurrencia ya existente). Cambio: `if(mem->rsp.running && rcpMode==Lockstep)`.
Es exactamente la apuesta del proyecto (multihilo + CPU rápida).

**Matriz SM64 300M (todas byte-idénticas `cbf8aa761b92adab89ddde949b6ff24b`):**

| Config | Wall | Speedup vs oráculo |
|--------|------|--------------------|
| lockstep-interp (oráculo) | 21s | 1.00x |
| lockstep-JIT | 17s | 1.24x |
| threaded-interp | 17s | 1.24x |
| **threaded-JIT** | **9s** | **2.33x** |

threaded-JIT sobre threaded-interp = **1.9x**. Antes del cambio threaded-JIT ≈ threaded-interp
(JIT apagado durante gráficos). Framebuffer **idéntico al oráculo lockstep-interp** → el cambio
es correcto (la determinación lockstep==threaded no depende de la granularidad temporal CPU).
NOTA: baseline CLAUDE.md `2728103c` estaba driftado; nuevo `cbf8aa76` (este build, SoftRDP).

### Pendiente dynarec
- Step 3 (jmp rel32 real con back-patch): AÚN NO. Riesgo alto de corrupción silenciosa
  (bookkeeping Count/Random cross-bloque + re-traducción TLB del sucesor), validación md5 lenta;
  mejor con el usuario presente. Steps 1&2 son el fundamento seguro ya asentado.
- GOTCHA: modo threaded cuelga al salir (join de workers) tras `[fbdump] wrote` → `taskkill`
  el zombie; el framebuffer ya está escrito, no afecta al md5.

---

## 2026-08-15 — Dynarec Step 3: block-linking real (guarda + ranura indirecta)

**Estado: implementado, gated por `KESTREL_JIT_LINK=1` (default OFF). Lockstep VALIDADO.
Threaded con cadena larga: NO DETERMINISTA → ver "abierto" abajo.**

### Qué se emite

Salida de control con destino estático predecible (BEQ/BNE/Bcond ambas ramas, J/JAL; JR/JALR no,
son dinámicos) emite por candidato:

```
mov rdx, imm64 <VA destino>     ; guarda: kNoLink=1 al nacer (VA imposible, todo PC N64 es 4-align)
cmp rcx, rdx                    ; rcx = pc que el bloque acaba de escribir
jne slow                        ; no coincide → salida normal por el epílogo
add dword [rbx+jitPending], K   ; contabilidad diferida de ESTE bloque
jmp qword [rip+slot]            ; ranura de 8 bytes, DATOS tras el `ret` (nunca se ejecuta)
```

Enlazar/desenlazar = **escrituras de datos**, jamás reescritura de código ejecutable (sin
problemas de coherencia I-cache del host ni de otro hilo ejecutando el bloque).

- **Sólo ckseg0** (`0xFFFFFFFF_8000_0000..9FFF_FFFF`): ahí VA→phys es la máscara arquitectónica
  de un segmento NO mapeado, así que el enlace no depende del TLB.
- `linkEntry` = justo detrás de `sub rsp,40` del prólogo → el sucesor reusa el marco del
  predecesor y su epílogo retorna al driver que llamó al PRIMER bloque (profundidad de pila
  constante).
- Contabilidad diferida: `jitPending` lo commitea el prólogo del sucesor (retired/Count/Random/
  hits) y lo pone a 0 ⇒ en cualquier retorno al driver `pending==0` y el valor devuelto es exacto.
- Invalidación: la ÚNICA vía por la que el HW puede ejecutar código nuevo en una dirección ya
  ejecutada es invalidar la I-cache (el RCP/DMA no espían caches) ⇒ `cacheOp` I-side (fn 0/2/4)
  → `unlinkAll()` + `linkEpoch++`; re-enlace perezoso en la siguiente entrada validada por el
  driver. SMC (dead-mark) → `unlinkTo(phys)`. `clear()` tira todos los enlaces.

### Tres bugs encontrados al medir (los tres eran del banco, no del enlace)

1. **`jitTryBlock` devolvía sólo las ops del ÚLTIMO bloque de la cadena.** `stepCpu` mide la
   ventana de campo (750k ops → `viTick`) con ese valor, así que la cadena "escondía" ops: el
   VI tickeaba tardísimo, el juego se quedaba en el spin de espera de interrupción y el bench
   marcaba un falso **3.42s**. Fix: `jitChainOps` acumula lo commiteado y el driver devuelve
   `R + jitChainOps`. **Sin esto, block-linking rompe el pacing del VI de forma silenciosa.**
2. **La cadena podía pasarse de la ventana de campo.** Fix: `jitOpsBudget` (ops que quedan en
   la llamada a `stepCpu`); un eslabón enlazado no arranca si no cabe entero. El PRIMER bloque
   lo sigue despachando el driver sin tocar → comportamiento idéntico al de antes.
3. **`KESTREL_MAXINSN` sólo se comprobaba en el intérprete** (cpu.cpp, ruta debug op-a-op), así
   que con JIT el cap saltaba en otro punto del programa y el bench NO comparaba el mismo
   trabajo. Fix: el driver recorta `jitOpsBudget` al resto y declina el bloque que cruzaría el
   cap, cediendo las últimas ops al intérprete.

### Dos gotchas del banco de pruebas (documentados aquí porque cuestan horas)

- **SM64 escribe su EEPROM `.eep` junto a la ROM.** Si queda de una corrida previa, el arranque
  toma otro camino y el md5 cambia sin que el emulador haya cambiado. `scripts/bench.sh` borra
  el save antes de CADA corrida. Todo md5 comparado sin eso es basura.
- **`--run` headless no salía tras el cap de maxinsn**: `run()` veía `cpu.halted` y dormía para
  siempre. Ahora `System::exitOnHalt` (lo pone `--run`) termina el bucle; en modo MCP NO, ahí un
  halt es punto de inspección y el proceso debe seguir vivo.

### Resultados (SM64 300M ops, save limpio, SoftRDP)

| Config | Wall | md5 |
|--------|------|-----|
| lockstep-interp (oráculo) | 22s | `cbf8aa761b92adab89ddde949b6ff24b` |
| lockstep-JIT | 15s | idéntico |
| **lockstep-JIT+LINK** | **14s** | **idéntico** |
| threaded-JIT | 8s | idéntico |
| threaded-JIT+LINK (chain=1) | 12-17s | idéntico |
| threaded-JIT+LINK (chain=256) | 5s | **VARÍA entre corridas** |

- systemtest **0/3721 · 0/2 · 0/6** en interp, JIT y JIT+LINK (los tests Timing y Cycle pasan con
  el enlace activo ⇒ el commit diferido de Count/Random es correcto).
- Ganancia real del enlace en lockstep: **~7%** (15s→14s). Modesta: SM64 pasa mucho tiempo fuera
  de bloques enlazables (JR/JALR dinámicos, RSP corriendo en lockstep).
- A 20M ops interp y JIT paran en el MISMO pc/sp/ra. A 300M el pc del cap difiere (jitter de
  frontera de campo, ±ops por bloque) pero el framebuffer es idéntico.

### ABIERTO — threaded + cadena larga no es determinista

`KESTREL_THREADS=1 KESTREL_JIT=1 KESTREL_JIT_LINK=1` con `chain=256` dio 2 md5 distintos en 3
corridas (`3fe185fa` y `21ec9ed5` x2) y baja a 5s. Con `KESTREL_JIT_CHAIN=1` (toda la maquinaria
de enlace en pie, cero saltos encadenados) vuelve a ser estable e idéntico al oráculo, y
threaded-JIT sin enlace es estable 3/3. Conclusión: **no lo rompen las guardas ni la contabilidad
diferida, sino correr mucho rato sin volver al driver mientras los workers RSP/RDP avanzan en
paralelo** — hay un punto de sincronización que hoy sólo ocurre por vuelta al driver. Siguiente
paso: encontrarlo (candidato: muestreo de estado del RCP/MI entre bloques) o, si no lo hay,
limitar la cadena en modo Threaded. Hasta resolverlo, **LINK sólo con lockstep**.

Diagnóstico: `KESTREL_JIT_CHAIN=N` (default 256) acota la cadena; `scripts/bench.sh` corre la
matriz con save limpio.

### Pendiente
- Gate 4 (suite krom 47) con LINK: sin correr todavía.
- RSP HLE / recompilador RSP = la palanca grande medida (mayor que el enlace de bloques).

## 2026-08-15 — Batería de validación automatizada + bug del volcado de framebuffer

### `scripts/validate.py` (wrapper `scripts/validate.sh`)

Un solo punto de entrada para las tres puertas obligatorias. Sustituye a los batch ad-hoc
(`batch2.sh` + `cmpg.py` en scratchpad, que se perdían con la sesión):

```bash
bash scripts/validate.sh systemtest --mode interp
bash scripts/validate.sh krom       --mode link --vs interp      # 371 ROMs, ~100-140s
bash scripts/validate.sh sm64       --mode threaded-jit
bash scripts/validate.sh all        --mode jit                    # las tres, para en la 1a que falla
```

- **Salida mínima por diseño**: cada puerta imprime 2-4 líneas. El detalle por ROM va a
  `out/krom-<modo>.tsv`; la corrida se diffea contra `docs/baselines/krom-<modo>.tsv`, así que
  una corrida limpia dice `regress=0 improve=0` en vez de escupir 371 filas.
- `--mode` mapea los toggles del emulador: `interp` (oráculo) · `jit` · `link` · `threaded` ·
  `threaded-jit` · `threaded-link`. `--vs interp` compara un modo contra la baseline del
  intérprete: **la salida del RDP no puede depender de cómo se ejecutó la CPU**.
- Corre en paralelo (`--jobs`, default = núcleos/2). Ya no hace falta el baile de `taskkill`
  del batch viejo: con `System::exitOnHalt` el proceso termina solo al llegar al cap.
- `--filter RDP/16BPP` para barridos rápidos; la batería completa NO hace falta en cada cambio.
- El `.eep` de SM64 se borra antes de cada corrida (gotcha ya documentado arriba).

Dos arreglos del comparador que cambiaban la nota sin que cambiara el emulador:
- Pillow rechaza los PNG de referencia que llevan el `.asm` entero en un chunk `zTXt`
  (límite 1 MB) → `MAX_TEXT_CHUNK` subido; si no, esos ROMs desaparecían del barrido.
- Cuando volcado y referencia no miden lo mismo se reescala con **NEAREST**, nunca con filtro
  (un filtro inventa colores que el RDP nunca escribió), y se anota `SIZE WxH vs ref WxH`.

### BUG ENCONTRADO — el volcado de framebuffer sacaba el ancho equivocado

`dumpFramebufferBmp` derivaba el ancho de la ventana activa de H_VIDEO (`(hend-hstart)/2`) y
luego remuestreaba por X_SCALE. Eso es el trabajo del *presentador*, no del oráculo: clavaba
**todo volcado a 320 columnas** (H_VIDEO estándar $6C02EC = 640 activos / 2) daba igual lo que
el ROM hubiera renderizado. Un framebuffer de 640 salía a la mitad; uno de 160, al doble.

**181 de 371 referencias discrepaban en tamaño sólo por esto**, así que toda nota calculada
sobre ellas era ruido. Ahora el volcado es el framebuffer fuente tal cual: `w = VI_WIDTH`, un
píxel de salida por píxel almacenado, sin remuestreo.

| | antes | después |
|---|---|---|
| mean exact (371 ROMs) | 82.91 | **86.51** |
| ROMs perfectos (>=99.99%) | 19 | **144** |
| discrepancia de tamaño | 181 | 31 |

De las 31 que quedan, 22 son `640x240 vs ref 640x480` con **exact 100.00%**: el ROM renderiza
240 líneas fuente y la captura de referencia es la salida entrelazada de 480; decimando da
identidad exacta ⇒ no son bugs. Reales pendientes: `RDP/8BPP InternalPalette` (160x240, 0%,
ya diferido), `EMU/SNES PPU*` (272 vs 320) y `N64NICCC` (256x199 vs 320x240).

### Gate 4 (suite krom) CERRADO — block-linking validado

| Puerta | interp | jit | link |
|---|---|---|---|
| systemtest | 0/3721 · 0/2 · 0/6 (16s) | idem (25s) | idem (38s) |
| krom 371 | mean 86.51, 144 perfectos (141s) | — | **idéntico, regress=0** (98s) |
| SM64 300M md5 | `cbf8aa761b92adab89ddde949b6ff24b` | MATCH | MATCH |

SM64 también MATCH en `threaded` y `threaded-jit`. `threaded-link` sigue fuera (no
determinista, ver sección anterior).

### Bugs que destapó el primer barrido completo (pendientes)

- **Vídeo decodificado en negro**: `Video/GRB12Decode`, `GRB15Decode`, `GRB12/GRB15/YUV8/YUV16
  LZDIFFRLEVideo` dan framebuffer 100% negro (exact 0.00). No es falta de instrucciones: a 20M
  y a 200M ops el resultado es el mismo, y el ROM termina en su bucle final normal.
- `RDP/RDPModeInput` 6.49 · `HelloWorld/32BPP RDP` 4.22 · `RDP/32BPP SetPrimColor` 0.08.
- `Compress/DCT` y `RSP/DCT` (quantization multi-block) 5-11%.
- Animados con desfase de frame (NO bugs, ya sabido): `Rotate*`, `CP1/Fractal`, `VIScrollingBG`.

## 2026-08-17 — RDP: filtro 3-point en enteros, expansión 5→8 fijada, y dos PNG de referencia falsos en krom

Segunda pasada sobre los fallos que destapó el barrido completo. Tres cosas, todas
semántica de HW genuina (ninguna tocada para pasar un test).

### 1. El filtro de textura ahora es entero, como el HW

`sampleTexFiltered` interpolaba en `double` y redondeaba al final. El RDP trabaja en
10.5 fijo y hace la mezcla en enteros:

```
frac = st & 31;  st >>= 5
si frac.x+frac.y >= 32:  base = texel(s0+1,t0+1),  wx = 32-frac.y, wy = 32-frac.x
si no:                   base = texel(s0,t0),      wx = frac.x,    wy = frac.y
out = (((t10-base)*wx + (t01-base)*wy + 0x10) >> 5) + base
```

(oráculo: parallel-rdp `texture.h`, bloque `bilerp && (sample_quad || tlut)`). El `>>5`
es aritmético, así que una pendiente negativa trunca hacia -inf — con `double` +
redondeo-al-más-cercano el resultado caía un nivel arriba justo en los bordes .5, y en
un framebuffer de 16bpp eso se convierte en una banda visible.

Añadido también **MID_TEXEL** (Set_Other_Modes bit 44): con `frac == (16,16)` el filtro
degenera a la media de los 4 texels `(a+b+c+d+2)>>2` (compensación de medio píxel MPEG).
Antes se ignoraba el bit.

### 2. Expansión 5→8 bits: replicación en TODAS las rutas

Se probó truncar (`v<<3`) en TMEM/TLUT. Es **incorrecto**. Dos oráculos independientes:

- `RDP/TextureCoordinates` está construido justo para esto (textura 16x8 RGBA16 ampliada
  8x con y sin SAMPLE_TYPE). En (164,69) el combinador es un paso directo de TEXEL0, la
  muestra cae entre el texel `$0000` (R=0) y `$F800` (R=31) con `tfrac=4/32`, así que el
  nivel escrito es `((R01-R00)*4 + 0x10) >> 5`. Truncando: `(248*4+16)>>5 = 31` → nivel 3.
  Replicando: `(255*4+16)>>5 = 32` → nivel 4, que es lo que tiene la captura de HW.
- Para la TLUT, las referencias de `EMU/SNES/PPU/*Tile8x8` y `EMU/GameBoy/PPU/2BPPTile8x8`
  cumplen `v == ((v>>3)<<3)|((v>>3)>>2)` en el **100%** de 230400 muestras. Truncación
  sólo acierta 22-49%. No hay dos decodificadores: texel y paleta expanden igual.

`RDPGRB15Decode` parecía decir lo contrario (sus valores son casi todos múltiplos de 8).
No sirve como oráculo: sus canales tienen pasos de 4 (R) y de 1 (B), o sea reconstruye
color en varias pasadas — está roto por otra razón (sigue en 0.00).

### 3. El blender NO reexpande el alfa... salvo que sí

Se quitó `a0 += (a0+1)>>8` siguiendo a parallel-rdp (que expande dentro del combinador y
vuelve a clampar a 0xff, así que el blender vería 31 como máximo). Con eso `GRB15Decode`
pasó a dar exactamente ref-1 en TODO el frame: el HW no pierde ese 1/32. La línea vuelve
a estar, ahora con el testigo apuntado en el comentario.

### PNG de referencia duplicados en krom (¡no usarlos como oráculo!)

Dos capturas están copiadas de otro test — mismo md5, mismo contenido:

| test | png | md5 | de quién es en realidad |
|---|---|---|---|
| `HelloWorld/32BPP/HelloWorldRDP320x240` | `HelloWorldRDP32BPP320X240.png` | `d8b8ef4c…` | de la versión **16BPP** (su fondo es (255,231,0) = `Set_Fill_Color $FF01FF01` del test 16bpp, no el `$FFFF00FF` del 32bpp) |
| `Video/GRB24Decode/RDP` | `RDPGRB24Decode.png` | `6a701a0f…` | de **GRB15** |

Por eso `HelloWorldRDP32BPP` marca 1.00-4.22 pase lo que pase: es incomparable.

### Herramientas nuevas (baratas en tokens)

- `scripts/probe.py <trozo-de-ruta>` — corre un ROM krom headless y saca los N pares
  (nuestro, referencia) más frecuentes con conteo/%/delta. Un delta constante señala
  redondeo del combinador; un tinte, decodificación de textura. Ojo: lanzarlo **sin**
  `clang64/bin` en el PATH (ese python no tiene numpy).
- `scripts/imgstat.py` — tamaño/media/colores distintos + la terna de precisión.

### Verificación

| Puerta | resultado |
|---|---|
| systemtest interp | 0/3721 · 0/2 · 0/6 |
| systemtest JIT | 0/3721 · 0/2 · 0/6 |
| SM64 300M lockstep vs threaded | `cbf8aa761b92adab89ddde949b6ff24b` == `cbf8aa76…` |
| krom 371 | mean_exact **86.51**, 144 perfectos, regress=0 |

Mejoras contra la baseline anterior: `RDP/AlphaCoverage` 41.31 → **44.72**,
`RDP/CombinerLongTailConstants` 67.77 → **71.05**. Baseline congelada.

---

## 2026-08-18 — Contadores DPC + modelo de coste RDP + 2 bugs RSP threaded

### Contadores de rendimiento DPC (antes eran ceros fijos)
`DPC_CLOCK/BUFBUSY/PIPEBUSY/TMEM` (0x10/0x14/0x18/0x1C) implementados de verdad:
`std::atomic<u32>` en `Rcp`, lectura enmascarada a 24 bits, y los bits 6..9 de
escritura a `DPC_STATUS` limpian TMEM/PIPE/BUF/CLOCK. Expuestos por telemetría
(`dp.clock/bufbusy/pipebusy/tmem`). El RDP los acumula desde su worker mientras
rasteriza, la CPU los lee y limpia → atómicos obligatorio.

### Modelo de coste del RDP (calibrado contra HW real)
Derivado de las 100 configuraciones medidas en hardware de
[Thar0/RDP-Timing-Tests](https://github.com/Thar0/RDP-Timing-Tests) (`sample_results.txt`).

El RDP procesa el span en trozos de ~8 píxeles RGBA16 y ejecuta las transacciones de
ese trozo en orden **color read, depth read, color write, depth write**.
`coste_trozo = max(pipeline, memoria)`:

- `pipeline` = 1 GCLK/px (1-cycle) o 2 (2-cycle); FILL/COPY = 0.25 (64 bit/ciclo), más
  un overhead fijo por trozo.
- `memoria` = `XFER` por transacción + un `LAT` si el trozo lee algo (las escrituras
  son *posted*: una escritura de color sola se esconde bajo el pipeline) + `ROW` por
  cada alternancia FB↔ZB cuando comparten banco de 1 MB (la fila abierta del trozo
  anterior cuenta) + escalado del VI `×(1+VI)` y `VIROW` por transacción de FB cuando
  el VI comparte banco con el framebuffer.

Constantes ajustadas: `LAT=3.583 XFER=6.677 ROW=1.905 VI=0.088 VIROW=0.595
CHUNKOVH=1.606`. Error vs HW: **rmse 0.133, mae 0.114, peor 0.30 ciclos/px** sobre un
rango medido de 1.01–4.69 ciclos/px. El modelo aditivo plano anterior daba mae 0.167 /
peor 0.49. Script reutilizable: `scripts/rdptiming.py` (`table` / `fit` / `check` /
`compare <results.txt>`), así que revalidar no cuesta tokens de análisis.

Enganchado en `fillRect`, `drawTriangle` y `texRect` (`accountPixels`, que distingue
píxeles escritos de píxeles matados por alpha/z: en HW eso vale ~1 ciclo/px) y en
`loadTile` (`accountTmem`). **Sólo contabilidad — nunca condiciona la ejecución.**

### fillRect 1-/2-cycle: alpha-compare y prim-depth
Leyendo la display list de la ROM de timing apareció un hueco real: `fillRect` en
1-/2-cycle ignoraba el alpha-compare y el z. Ahora aplica alpha-compare (alfa
COMBINED contra el umbral de `blend_color`) y test/update de z **sólo bajo
`Z_SOURCE_SEL`** — un fill rect no lleva pendiente de z, así que su única fuente de
profundidad definida es `SET_PRIM_DEPTH`; sin ese bit el z se deja intacto. El test de
profundidad se extrajo del triángulo a `SoftRdp::depthTest` (compartido, misma
semántica). krom: `Cycle1FillZBufferRectangle` 16/32BPP y `RSPXBUSRDP` **96.15 → 98.60**,
regress 0.

### DOS bugs de concurrencia RSP (threaded), preexistentes
`validate.sh --mode threaded` se colgaba en *"RSP VRSQ (all 16 bit values)"*. Bisecado
con stash: **preexistente**, no de este trabajo. Dos violaciones de semántica RCP:

1. **Arranque de RSP descartado.** Un CLEAR_HALT solitario se condicionaba a la
   bandera de emulador `rspBusy`; si llegaba mientras el worker aún cerraba la tarea
   anterior, el arranque se tiraba en silencio → tarea nunca ejecutada → la CPU espera
   un BREAK eterno. Ahora la condición es el bit HALT real del RSP (lo que ve la CPU) y
   el lanzamiento se ordena tras el wind-down (`Memory::rspAwaitIdle`). Un poke a
   SP_STATUS a mitad de tarea (abort, signal) NO espera — sólo los lanzamientos.
2. **Writeback del PC publicado después de HALT.** `Rsp::step()` ponía `HALT|BROKE` en
   el BREAK y *después* escribía `sp_pc`. La CPU toma HALT como "tarea terminada" y
   escribe inmediatamente el SP_PC de la siguiente; ese writeback tardío lo pisaba y la
   tarea nueva arrancaba en el BREAK viejo → no escribía nada → `a=0x0` en
   `RSP VRCP (all 16 bit values)`, ~1 fallo por cada 65536 iteraciones, no determinista.
   Ahora BREAK sólo engancha `broke` y la publicación del estado va tras el writeback
   del PC. En HW, cuando la CPU observa HALT el PC ya es definitivo.

Además `Rcp::sp_status` pasa a `std::atomic<u32>`: un único registro que actualizan la
CPU (escrituras de control) y el worker RSP (BREAK) no puede ser `u32` plano sin perder
updates (RMW entrelazados).

### Invariantes (los tres modos)
| Modo | systemtest | krom 371 | SM64 300M md5 |
|------|-----------|----------|----------------|
| interp | 0/3721 · 0/2 · 0/6 | mean **86.53**, regress 0 | `cbf8aa76…b6ff24b` |
| JIT | 0/3721 · 0/2 · 0/6 | mean **86.53** | idéntico |
| threaded | 0/3721 · 0/2 · 0/6 (4/4 corridas limpias) | mean 86.50 | idéntico |

Tiempos de referencia de cada gate documentados en `docs/baselines/timings.md` —
sirven para distinguir *lento* de *colgado* sin volver a bisecar a ciegas.

## 2026-08-18 — RDP-Timing-Tests (Thar0) corriendo: rmse 0.948 → 0.133 cyc/px

Tercera batería de validación, la única que mira **tiempo** en vez de píxeles:
[Thar0/RDP-Timing-Tests](https://github.com/Thar0/RDP-Timing-Tests) barre 100
configuraciones de fill y publica contadores DPC medidos en N64 real. Detalle completo
(build, harness, modelo, huecos) en **`docs/RDP-TIMING.md`**.

### Camino para poder correrla
- **ISViewer lectura** (`Memory::isvRead`, gancho al principio de `cartRead`): libdragon
  sondea el magic en `0x13FF0000` antes de usar el canal; sin respuesta decide que no
  hay debug channel y la ROM no imprime nada. Ahora responde header + buffer.
- ROM local parcheada: `debug_init_isviewer()` y `TOTAL_RUNS` overridable
  (`make EXTRA_CFLAGS=-DTOTAL_RUNS=8`). Los 1000 repeats de upstream promedian jitter de
  refresh RDRAM/VI en HW; nuestro modelo es determinista y da el mismo número siempre.
- `scripts/rdptiming.py compare` parsea la salida cruda y casa cada config con la
  referencia HW **por tupla de features**, no por orden de línea. Barrido = 97 s.

### El bug que encontró: el dominio de profundidad es 18-bit, no 15
Todo el error estaba en las configs "ZB Read/Write, **Z Pass**": el test de profundidad
no pasaba, así que nunca se pagaba la escritura de z. Causa: `SET_PRIM_DEPTH` guardaba
el campo Z de 15 bits pelado. El HW lo mete en el mismo atributo s15.16 que produce el
interpolador de z del triángulo, y la unidad de profundidad consume **bits 31:13** — 18
bits, 3 de ellos fraccionarios (oráculo parallel-rdp: `rdp_renderer.cpp:3510` y
`shaders/interpolation.h`, neto `>> 13`).

Esos 3 bits no son adorno: el formato almacenado (exp 3 bits + mantisa 11) cerca de
`z = 0x7FFF` avanza de 1 en 1 en el dominio de 18 bits pero de **64 en 64** en el de 15.
Un test que camina prim depth de 1 en 1 cuantizaba todos los pasos al mismo valor y
fallaba cada compare menos el primero. Fix: `prim_z = ((cmd >> 16) & 0x7fff) << 3` y
coeficientes Z del triángulo `/ 8192.0` en vez de `/ 65536.0`. Semántica RDP genuina, no
parche a medida del test — sube además 5 tests de z de krom (96.15 → 98.60 ×3,
98.10 → 98.15 ×2).

`n=100/100 matched  rmse=0.1332  mae=0.1137  max=0.2992 cyc/px` — mismo residuo que
tiene el propio modelo contra HW; lo que queda es modelo, no implementación.

### Hueco aceptado: `RDPTest/CPU` y `RDPTest/RSP` 100.00 → 99.65
Esas ROMs de krom imprimen los registros DPC como texto y comparan pantalla contra PNG.
Su trabajo RDP es un fill rect FILL-cycle a pantalla completa — **sin z ni prim depth**,
así que el fix de profundidad no puede ser la causa; lo que movió el score es que el
modelo de coste ya produce contadores no-cero donde antes había ceros. Nosotros pintamos
`CLOCK = BUFBUSY = PIPEBUSY = $000144E9`; la referencia pinta `$00000000` en los cuatro.

No se toca, y no se hardcodea: (1) en HW los contadores no son cero — el dataset de Thar0
mide miles de ticks GCLK y el profiler de libultra lee `DPC_CLOCK` sin escribir nunca
`DPC_STATUS`; una referencia de cero exacto tras un fill de pantalla completa huele a
captura de emulador que los deja stub. (2) Nuestros tres contadores salen idénticos y el
coste de FILL-cycle está sin calibrar (el modelo se ajustó sólo con fills de 1/2-cycle
RGBA16; FILL escribe 64 bits por reloj). Ambas cosas son huecos de modelado reales,
apuntados en `docs/RDP-TIMING.md`, y necesitan su propio oráculo HW porque el barrido de
Thar0 nunca entra en FILL.

### Invariantes tras el cambio
| Modo | systemtest | krom 371 | SM64 300M md5 |
|------|-----------|----------|----------------|
| interp | 0/3721 · 0/2 · 0/6 | mean **86.53**, regress 0 | `cbf8aa76…b6ff24b` |
| JIT | 0/3721 · 0/2 · 0/6 | — | — |
| threaded | — | — | idéntico a interp |

## 2026-08-18 (bis) — El gate krom paraba las ROMs a medio dibujar: 86.53 → 87.36

Investigando `RDP/RDPModeInput` (6.49%, negro en pantalla) salió un fallo del **harness**,
no del emulador: el gate krom corría cada ROM con un cap fijo de **20M instrucciones**.
Las ROMs que decodifican una imagen en CPU (DCT, Huffman, I4/I8, GRB, Mandelbrot) todavía
iban por el primer tercio del cuadro cuando el cap disparaba, así que el compare puntuaba
una imagen a medio pintar — y ~33% *parece* un bug de emulación sin serlo.

Regla nueva, tres cotas en el emulador, todas semánticas y ninguna por-ROM:

- **`KESTREL_STABLE=<insns>,<checks>`** — hash del framebuffer VI cada N instrucciones;
  para cuando lleva `checks` comprobaciones idéntico *habiendo cambiado alguna vez* (si no,
  una ROM que aún no ha dibujado contaría como "estable" en negro). Es el criterio normal.
- **`KESTREL_MAXFLIPS=<n>`** — para tras N *swaps* de buffer mostrado (VI_ORIGIN cambia a
  otra dirección). Cota para lo que nunca se estabiliza: vídeo, demos. No afecta a los
  decoders, que pintan un cuadro en un solo buffer y no hacen flip nunca.
- **`KESTREL_MAXSYNCS=<n>`** — para tras N SYNC_FULL del RDP (= display lists completadas).
  Misma idea para animación que redibuja el mismo buffer en sitio.

El cap de instrucciones queda de red de seguridad (150M) y es lo único que acota a las
ROMs que animan sin flip y sin SYNC_FULL (el demo del cubo genera su lista cada cuadro y
no emite ninguno).

Con `--stable 8000000,3 --maxflips 1 --maxsyncs 1`: los PNG de referencia de krom son
capturas del **primer cuadro**, así que las cotas de cuadro además aciertan mejor que el
cap viejo. Mean 86.53 → **87.36**, broken(<50%) 42 → **38**, cero regresiones estáticas:

| test | antes | ahora |
|---|---|---|
| `Compress/HUFFMAN/HUFFMANGFX` | 39.63 | **99.41** |
| `Compress/HUFFMAN/HUFFMANROMGFX` | 29.47 | **99.33** |
| `N64NICCC` | 80.83 | **97.97** |
| `CP1/Fractal/Mandelbrot 320x240` (×2) | 30.6 | **84.3** |
| `CP1/Fractal/Mandelbrot 640x480` (×2) | 17.47 | **41.61** |
| `Compress/DCT/QuantizationMultiBlockGFX8BIT` | 14.49 | 32.17 |
| `RDP/Triangle/Rotate/*` (×4) | 64-66 | 69-72 |
| `RDP/Triangle/Cube/*` (×2) | 77.58 | 56.72 ← lotería de frame, sin cota |

Coste: barrido krom 137 s → ~235 s (los decoders ahora corren hasta terminar; Mandelbrot
solo ya son 99M instrucciones). Sigue siendo un gate de 4 min.

`RDPModeInput` pasa de negro a pintar las dos columnas de texto, pero le falta la imagen
central: el decode GRB por RDP sigue roto (mismo grupo que `Video/GRB12Decode` 0%). Ese sí
es bug de emulación y queda apuntado como siguiente frente.

## 2026-08-18 (ter) — TLUT: destino real del LOAD_TLUT, expansión sin replicar, y dither RGB

Frente abierto: `Video/GRB12Decode` **0.00** (pantalla negra) y `RDP/RDPModeInput` sin la
imagen central. Mismo grupo: decoders que meten los planos de color en TMEM y los releen
como CI4 con paleta. Cuatro hallazgos, todos de semántica HW y ninguno atado a un test.

### 1. `LOAD_TLUT` escribe en la dirección TMEM del **tile de destino**, no en el índice SL

En HW la paleta vive en los 2 KB altos de TMEM (palabras de 64 bits `0x100..0x1ff`, una
entrada por palabra con el valor de 16 bits replicado 4×), y `LOAD_TLUT` empieza a escribir
en `tiles[t].tmem`. Nuestro `tlut[]` modela esa región plana, así que la entrada *n* de la
carga cae en `(tile.tmem & 0xff) + n` — exactamente la sub-paleta que luego selecciona el
campo `PALETTE` del dibujo CI4 (paleta *p* = entradas planas `p*16 .. p*16+15`).

Antes ignorábamos el tile y escribíamos en `SL`. Los decoders GRB cargan sus tres planos en
`PALETTE_3/4/5` (tile TMEM `$130/$140/$150` → índices planos 48/64/80): las tres paletas se
apilaban en el banco 0 y **cada lookup leía ceros** → negro.

### 2. Una entrada de TLUT NO se expande como un texel: rellena con ceros (`v<<3`)

La ruta de lectura de paleta rellena los 3 bits bajos con **cero**; la de texel de TMEM los
**replica** (`v<<3 | v>>2`). angrylion mantiene dos macros distintas justo por esto
(`GET_HI_RGBA16_TLUT = (x>>8)&0xf8` vs `GET_HI_RGBA16_TMEM = replicated_rgba[...]`);
parallel-rdp replica en ambas, que es una divergencia conocida de su lado.

Los decoders GRB son el testigo: escriben a un color-image de **32bpp**, así que el valor de
8 bits se ve entero sin que la cuantización a 5 bits lo tape, y sus referencias de HW dan
exactamente `v<<3` en todos los canales (los valores de paleta son los impares 1,3,…,31, así
que replicar y rellenar con cero difieren en `v>>2` = 0..7). Ninguna etapa posterior puede
bajar un valor: el dither sólo redondea hacia arriba.

### 3. Dither RGB (`RGB_DITHER_SEL`) — feature que faltaba entera

`SET_OTHER_MODES` bits 39:38: 0 = magic square, 1 = Bayer estándar, 2 = ruido, 3 = off. No es
un offset con signo: sube el canal al **siguiente múltiplo de 8** cuando sus 3 bits bajos
superan el umbral de la matriz, y satura a 255 desde ≥248. Se aplica a la salida del blender
justo antes del writeback (parallel-rdp `memory_interfacing.h`, tras `blender()` y antes de
`write_color`), es independiente de la profundidad del color-image, y FILL/COPY lo saltan
porque no pasan por el blender. El modo ruido usa un hash determinista de (x,y,canal) para
que el invariante lockstep==threaded siga siendo comprobable.

### 4. El color de memoria del blender también rellena con ceros

`decode_memory_color` de parallel-rdp: `FB_FMT_RGBA5551 -> rgb & 0xf8`. El readback de 16bpp
entra al camino de 8 bits con los 3 bits bajos a **cero**, no replicados. Sin dither la
diferencia es invisible (el writeback vuelve a truncar a 5 bits), pero con dither un readback
replicado (bits bajos `111`) sube un nivel **cada píxel que el blender deja pasar tal cual**.
Se vio al instante: las 15 ROMs de `RDP/16BPP/.../TextureRectangle` cayeron ~3.5 puntos, con
2732 píxeles de fondo exactamente +1 nivel de verde — los texels transparentes mezclan el
fondo a través y la captura de HW conserva el nivel exacto.

### Resultado (barrido 371 ROMs, interp)

mean_exact **87.36 → 87.54**, broken(<50%) 38 → 37, 13 mejoras y 0 regresiones válidas:

| test | antes | ahora |
|---|---|---|
| `Video/GRB12Decode` | 0.00 | **19.11** |
| `Video/GRB15Decode` / `GRB24Decode` | 0.45 / 0.43 | **11.08 / 11.07** |
| `RDP/AlphaCoverage` | 44.72 | **72.28** |
| `RDP/16BPP/Triangle/ShadeTriangle` | 90.54 | **96.08** |
| `Cycle1Texture{Rectangle,Triangle}YUV16B` (16/32bpp, ×4) | 93.97-94.82 | **97.11-98.45** |
| `RDP/Triangle/Cube/FillTriangle` (×2) | 56.72 | 59.54 |
| `RDP/RDPTex0And1` | 91.93 | 92.68 |
| `RDP/CombinerOverflow` | 42.18 | 42.71 |

### Dos referencias de krom que no pueden calificar nada

El gate las puntúa y las lista, pero ya no cuenta como regresión (`BAD_ORACLE` y filas con
nota `SIZE` en `scripts/validate.py`):

- `HelloWorld/32BPP/HelloWorldRDP320x240`: su PNG es **byte a byte el mismo** que el de la ROM
  de 16BPP (mismo md5). El fondo de la referencia es el fill de 16bpp `$FF01FF01` (niveles
  31,28,0 → 255,231,0) mientras esta ROM llena 32bpp `$FFFF00FF` (255,255,0), y todos sus
  colores son niveles de 5 bits replicados. `mean_close` da 100.00: sólo difiere en la
  cuantización. No es un bug nuestro.
- Las 31 filas `SIZE`: dump y referencia no coinciden en resolución, así que la nota puntúa un
  `NEAREST` reescalado y se mueve por cualquier desplazamiento de píxel. El bug de modo VI que
  señalan es el hallazgo; el número no sirve de oráculo (las 3 `EMU/SNES/PPU/*` que "caían"
  eran esto: 272×240 vs referencia 320×240).

### Lo que queda de este frente

- `EMU/GameBoy/PPU/2BPPTile8x8` **66.93 → 63.51**, única regresión real y aceptada. Su combiner
  es `(TEXEL0 - COMBINED) * TEXEL0`, o sea depende del **latch COMBINED del modo 1-cycle**, la
  misma familia que `RDP/CombinerOverflow` (parada porque los oráculos discrepan). Medido: el
  verde pre-dither del HW es ~158 (mezcla de niveles 19/20 en proporción 6/16), y ni rellenar
  con ceros ni replicar la paleta lo produce con `COMBINED = 0`; el valor de COMBINED es la
  incógnita, no la expansión. Con paleta replicada el test vuelve a 66.93 pero los GRB caen de
  9.14 a 2.70 de media, así que la expansión se queda como la deja el oráculo de 32bpp.
- Los GRB siguen en 11-19%: la estructura ya es correcta, el residual es filtrado bilineal/
  3-point sobre texrects magnificados (con 4× de magnificación las filas que casan caen cada 4
  líneas) más el redondeo del blender.

### Invariantes tras el cambio
| Modo | systemtest | krom 371 | SM64 300M md5 |
|------|-----------|----------|----------------|
| interp | 0/3721 · 0/2 · 0/6 (20 s) | mean **87.54**, regress 0 | `cbf8aa76…b6ff24b` |
| JIT | 0/3721 · 0/2 · 0/6 (28 s) | — | — |
| threaded | — | — | idéntico a interp |

## 2026-08-18 (quater) — Los decoders GRB, resueltos a bit exacto: LOD_FRAC=0xff, TLUT replicada, blender sin fudge

Frente heredado: `Video/GRB12Decode` 19.11, `GRB15Decode` 11.08, `GRB24Decode` 11.07, y la
teoría apuntada arriba ("residual = filtrado bilineal/3-point sobre texrects magnificados").
**Esa teoría era falsa** y el .asm lo desmiente: en `RDPGRB12Decode.asm` el plano verde se
dibuja con `DSDX = DTDY = 1<<10` (1:1, sin magnificar), el rojo a 2× (`$200`) y el azul a 4×
(`$100`); un filtro no puede explicar un error que aparece también en el plano 1:1.

El error real era un **escalón constante por nivel**. Los tres decoders montan la misma
tubería: cargan cada plano de color como CI4 con paleta propia y lo mezclan sobre el
framebuffer con el blender en modo aditivo. Con 16 niveles de paleta observados en la
captura de HW, el sistema queda sobredeterminado, así que se resolvió por búsqueda
exhaustiva sobre las tres incógnitas — (expansión de la entrada de paleta) × (multiplicador
y redondeo del combinador) × (coeficiente y redondeo del blender) — contra los 16 niveles.
**Solución única: `('rep', 254, 128, 31, 0)`.** Cada componente tiene además su oráculo
independiente en parallel-rdp:

### 1. `LOD_FRACTION` sin mipmap vale `0xff`, no `0x100`

Los GRB enrutan `TEXEL0_ALPHA` por `LOD_FRAC` hacia `COMBINED_ALPHA` y luego escalan el
texel por él. Devolvíamos `0x100` (= paso directo). En HW, con `max_level == 0`, la unidad de
LOD siempre reporta "distant": en `compute_lod_2cycle` (parallel-rdp `shaders/texture.h`) la
rama de magnificación toma `distant = max_level == 0` y la de mipmap `distant = mip_base >=
max_level`, y ambas fijan `lod_frac = 0xff` cuando no hay SHARPEN ni DETAIL. El puerto del
multiplicador es de 9 bits, así que `0xff` es un valor positivo normal ahí: `x*LOD_FRAC =
(x*0xff + 0x80) >> 8`, que para `x = 0xff` da **254**, no 255. Ese es el 254/256 que se ve en
la captura.

### 2. La entrada de TLUT SÍ se replica (revierte el punto 2 de la sección anterior)

La expansión con relleno de ceros que se dedujo ayer de los GRB era una **compensación** del
escalón que en realidad metía el `0x100`: al pasar el texel entero, la única forma de bajar
el nivel era truncar la paleta. Con `LOD_FRAC = 0xff` en su sitio, el ajuste exhaustivo
descarta el relleno de ceros para *cualquier* par de escalas y deja sólo la replicación
(`v<<3 | v>>2`), que es lo que ya decían los otros dos oráculos (`EMU/*/PPU/*Tile8x8`,
100% de 230400 muestras) y lo que hace parallel-rdp en las dos rutas de lectura.

**Ojo, son rutas distintas**: el *color de memoria* del blender (punto 4 de ayer) sigue
rellenando con ceros — `decode_memory_color` hace `rgb & 0xf8` — y no se ha tocado.

### 3. El blender no redondea hacia arriba su coeficiente P (revierte el punto 3 anterior)

`a0 += (a0+1)>>8` desaparece. El blender trabaja en 5 bits: `a0 >>= 3; a1 >>= 3; blended =
rgb0*a0 + rgb1*(a1+1); rgb0 = blended >> 5` (parallel-rdp `shaders/blender.h`). El `+1` es
**sólo** del término de memoria, y es justo lo que permite que un pase aditivo con `B = ONE`
arrastre el framebuffer intacto mientras el color entrante pierde su 1/32. Un alfa de `0xff`
pesa 31/32, no 32/32.

### Resultado

Los tres decoders GRB pasan a **100.00 % exacto** (todos los canales, todos los píxeles).

### El otro hallazgo: 35 PNG de referencia de krom están estirados verticalmente

Con las tres correcciones puestas, `GRB12Decode` daba 18.16 — pero el diff era un patrón de
franjas periódico, no ruido. La referencia tiene **líneas de barrido duplicadas byte a byte**
en las filas 20/100/180: es una captura de **237 líneas activas** reescalada a 240 con vecino
más próximo. Afecta a toda una familia de assets: los decoders GRB12/15/24, I4 e I8, el par
de Mandelbrot, `RDPModeInput`, las traducciones de Kira, el par DCT multi-bloque y
`Devo-TimeOutForFun` — 35 PNG, con tres pitches distintos (`20/100/180`, `40/120/200`,
`1/101/141`, este último de capturas de 238 líneas).

`compare()` lo deshace: quita de la **referencia** las filas duplicadas y recorta el mismo
número de filas por abajo de nuestro volcado. Sólo mira el asset — las posiciones salen del
PNG, nunca de nuestra salida — así que no puede maquillar un render incorrecto. Guardas: como
mucho 4 filas duplicadas (una imagen realmente plana tiene cientos y se deja en paz) y paso
constante entre ellas (un artefacto de reescalado es periódico; el contenido repetido de
verdad, no). Se anota `REF-DEDUP n` en el TSV.

### Impacto en el barrido (371 ROMs, interp)

mean_exact **87.54 → 88.87**, perfectos 143 → **148**, broken(<50%) 37 → **32**.

| test | antes | ahora |
|---|---|---|
| `Video/GRB12Decode` | 19.11 | **100.00** |
| `Video/GRB15Decode` | 11.08 | **100.00** |
| `Video/GRB24Decode` CPU y RDP | 11.07 | **100.00** |
| `CP1/Fractal/Mandelbrot 320x240` Double / Single | 84.26 / 84.25 | **100.00 / 99.72** |
| `Compress/DCT/QuantizationMultiBlockGFX8BIT` | 32.17 | **88.02** |
| `RDP/16BPP/SetPrimColor` | 98.03 | **100.00** |
| `RDP/32BPP/.../Texture{Rectangle,Triangle}*` (×18) | 89.1-93.5 | **89.8-96.2** |
| `EMU/GameBoy/PPU/2BPPTile8x8` | 63.51 | **66.93** (vuelve al valor previo a ayer) |

### Las 6 "regresiones" son en realidad una convergencia

Los seis tests que bajan son los de textura de 4 bits en 16BPP (`I4`, `IA4`, `TLUT RGBA4`,
rect y triángulo). Bajan al **mismo número exacto** al que suben sus gemelos de 32BPP:

| par | 16BPP | 32BPP |
|---|---|---|
| `I4` | 94.91 → **93.96** | 89.11 → **93.96** |
| `IA4` | 94.97 → **94.21** | 89.15 → **94.25** |
| `TLUT RGBA4` | 92.52 → **89.73** | 89.15 → **89.77** |

Antes el resultado dependía de la profundidad del color-image, que para el camino de textura
es irrelevante; ahora no. Lo que queda es **un solo residual compartido** en el manejo de
texturas de 4 bits (~6 % de píxeles), que es el siguiente frente concreto en vez de dos
síntomas distintos.

### Invariantes tras el cambio
| Puerta | resultado |
|---|---|
| systemtest interp | 0/3721 · 0/2 · 0/6 (16 s) |
| systemtest JIT | 0/3721 · 0/2 · 0/6 (25 s) |
| SM64 300M lockstep vs threaded | `cbf8aa761b92adab89ddde949b6ff24b` MATCH |
| krom 371 (interp) | mean_exact **88.87**, mean_close 92.18, 148 perfectos |

## 2026-08-19 — Velocidad: el emulador ya iba a tiempo real, pero con los DEFAULTS apagados

Contexto: la orden era "revisar el interprete y luego el dynarec; no puede ir peor que
ares". Antes de tocar nada hacia falta **medir bien**, y la metrica que se estaba usando
(Mips) es falsa en modo threaded: si la CPU va mas rapida, gasta mas instrucciones
girando en el spin-wait del RCP, asi que el numero sube cuando el emulador empeora.

### Puerta nueva: `bench` (trabajo guest FIJO, reloj de pared)

```
python scripts/validate.py bench --mode <modo> [--bench-flips 600] [--bench-runs 3]
sh scripts/gate_all.sh     # las cinco modalidades + krom en un solo log
```

600 campos VI de SM64 = 10 s de video guest. i7-870, `build/` (SoftRDP):

| Modo | 600 campos | % tiempo real |
|---|---|---|
| interp (lockstep) | 78.2 s | 12.8 % |
| jit (lockstep) | 73.7 s | 13.6 % |
| threaded (CPU interp) | 44.7 s | 22.4 % |
| **threaded-jit** | **10.1 s** | **99.1 %** |

> **ESTA TABLA ES FALSA — no se reproduce.** Se midio antes de que `bench` exigiera la
> linea `[frames] N buffer swaps`: las corridas cortaban por el tope de instrucciones sin
> haber pintado los 600 campos, asi que lo cronometrado no era el mismo trabajo guest en
> todos los modos. Numeros honestos (mismo host, 600 campos verificados) en la entrada
> **2026-08-19 — DPC_CURRENT** de mas abajo.

O sea: el binario ya corria SM64 a tiempo real, pero `KESTREL_THREADS` y `KESTREL_JIT`
estaban en OFF por defecto. Quien lanzaba `kestrel64.exe rom.z64` a secas se llevaba el
12.8 % — 7.7x mas lento que el MISMO binario bien configurado. Esa era la comparacion
perdida contra ares, no el interprete.

**Arreglo**: los dos conmutadores van ON por defecto y pasan a leer VALOR, no presencia
(`envFlag(name, def)` en `core/types.hpp`): `KESTREL_JIT=0` / `KESTREL_THREADS=0` apagan.
`scripts/validate.py` pone el valor explicito en `MODES`, asi que el modo `interp` sigue
siendo el oraculo puro y las cinco modalidades siguen comparandose entre si.

### Coste por instruccion quitado del RSP (el nuevo palo largo)

Con la CPU al ~100 % de velocidad N64, el que manda es el RSP LLE (`occupancy rsp ~62 %`,
`rsp 33.6 Mips` emulados). Perfilando el HILO DEL RSP (`KESTREL_HOSTPROF_WHO=rsp`, nuevo):
`Rsp::step` 73.3 %, `Rsp::execCop2` 26.7 %, con los buckets muy repartidos = coste de
despacho, no una operacion cara concreta. Cuatro costes tontos, cero semantica tocada:

1. `R128::operator()(e)` (modificador de broadcast) construia su tabla de mascaras
   `pshufb` en un `static` LOCAL con constructor → comprobacion de guarda de
   inicializacion atomica **en cada op COP2**. Ahora `constexpr` a nivel de fichero.
2. `imword()` montaba la instruccion con cuatro lecturas de byte. El PC del RSP siempre
   esta alineado (avanza de 4 en 4, `take()` enmascara con `0xffc`) → carga de 32 bits +
   `bswap`, dejando el camino byte a byte para lecturas no alineadas (depuracion).
3. LQV/SQV con `e == 0` y direccion multiplo de 16 — el caso que usan los microcodigos de
   graficos para traer/soltar un vertice entero — pasan de 16 accesos de byte a una
   carga/almacen de 128 bits + `pshufb` que intercambia los bytes de cada banda de 16
   bits (DMEM es big-endian dentro de la banda; `el[]` es un u16 del host). Mismos bytes,
   mismo orden, bajo el mismo interruptor `KESTREL_NORSPSSE` para poder bisecar.
4. Los 4 KB de contadores del muestreador (`profPc[1024]`) vivian DENTRO del struct entre
   los GPR escalares y los registros vectoriales, calientes los dos. Movidos al final.

En el rasterizador, el mismo patron: `KESTREL_NOBLEND` / `KESTREL_NOAA` /
`KESTREL_NOFILTER` eran `static` locales dentro de funciones **por pixel**. Subidos a
ambito de fichero (inicializacion antes de `main`, sin guarda).

`rsp 33.6 → 36.5 Mips` emulados (+9 %).

### Ademas
- **Bug real**: `KESTREL_MAXFLIPS` no paraba nada. `cpu.maxInsn` solo se mira dentro de la
  guarda de depuracion del interprete, y esa guarda se calcula UNA vez al parsear el
  entorno; ponerlo tarde dejaba el corte inerte y el aviso `[frames] ... stopping` salia en
  cada campo para siempre. Se llama a `cpu.refreshDebugArmed()` al armarlo. Quedaba tapado
  porque el gate pasaba ademas `KESTREL_MAXINSN`.
- **Contador de ciclos del RSP** (`Rsp::cyclesRun`, publicado una vez por `step()`, no por
  instruccion): en modo threaded nadie los contaba y el heartbeat decia "RSP 0.0 %" justo
  cuando el RSP era el cuello de botella. El heartbeat ahora imprime `rsp N Mips busy`.
- **hostprof por hilo**: `KESTREL_HOSTPROF_WHO=cpu|rsp|rdp` elige a quien muestrear (antes
  solo la CPU). Aviso: muestrear a 1 ms suspende el hilo y **falsea el tiempo de pared** —
  medir velocidad con `bench`, nunca con hostprof activo.

Validado: systemtest 0/3721·0/2·0/6 y sm64 md5 en las cinco modalidades, krom 371/371 sin
regresion (mean_exact 88.87 / mean_close 92.18).

## 2026-08-19 — DPC_CURRENT era mentira: el cuelgue de modo threaded, resuelto

### Sintoma

Modo `threaded` (RCP en hilos, CPU interprete) se colgaba en SM64 pasados unos cientos de
campos. Bajo el MCP el estado del cuelgue era inconfundible:

- `emu_status`: fps 0, `rdpBusyPct` 0, `rspBusyPct` 0, `cpuWaitPct` 0, insns subiendo.
- `cpu_registers`: `Status=0xFF03` (IE=1 **y EXL=1** → interrupciones bloqueadas),
  `Cause=0x80008414` (BD=1, IP2+IP7 pendientes, **ExcCode=5 = AdES**), `pc=0x80246dbc`.
- `profile_cpu`: 66 % en el fisico `0x360`, 33 % en `0x45a0` — o sea, la CPU giraba
  DENTRO del area de vectores de excepcion.
- `read_memory rdram 0x180` (crudo **y** `coherent=1`): todo ceros. El manejador general
  de libultra no estaba. Cualquier excepcion caia por `nop`s hasta basura, tomaba AdES,
  re-vectorizaba y volvia a empezar: bucle infinito con EXL=1.

En una corrida sana `0x180` contiene `3c1a8032 275a7650 03400008 00000000`
(`lui k0,0x8032; addiu k0,k0,0x7650; jr k0`). Alguien lo borraba en marcha.

### Quien lo borraba

Sonda nueva en `SoftRdp` (se queda): si un `SET_COLOR_IMAGE` apunta por debajo de `0x400`
se avisa con el comando crudo y la posicion del FIFO, y al cambiar de imagen se dice
cuantos pixeles se llegaron a escribir ahi. Ningun juego pinta encima de los vectores.
(Ojo con el umbral: SM64 SI pone su **z-buffer en 0x80000400**, por eso el limite es
`0x400` y no "el primer mega": el borrado de z con `ci=0x400` es legitimo y son 320x224
pixeles por campo.)

En la corrida colgada aparecian comandos IMPOSIBLES en el FIFO:

```
[rdp!] SET_COLOR_IMAGE bajo: addr=000000 cmd=ffff03e000000000 fifo=0022bd00
[rdp!] SET_COLOR_IMAGE bajo: addr=0003c0 cmd=ffff1c20000003c0 fifo=0022cc20
[rdp!]   ...se escribieron 84 pixeles con el CI bajo
```

`fmt/size/width` basura y direccion 0 / 0x3c0 → 84 pixeles escritos justo encima de
`0x180`. El RDP estaba rasterizando **basura**, y esa basura mataba el kernel del juego.

Biseccion con los conmutadores de diagnostico: `KESTREL_RSPINLINE=1` (RSP en el hilo CPU)
o `KESTREL_RDPINLINE=1` (RDP en el hilo CPU) → cero comandos basura, 300 campos limpios.
Hacia falta que los DOS trabajadores corrieran a la vez.

### Raiz: CURRENT es el puntero del que LEE, no del que ESCRIBE

En `mmioWrite` de `DPC_END` estaba esto:

```cpp
u32 cur = rcp.dpc_current;
rcp.dpc_current = rcp.dpc_end;   // "CURRENT tracks END immediately (CPU view)"
```

Es decir: al dar la patada, CURRENT saltaba a END **antes de que el RDP hubiera leido
nada**. En lockstep da igual (el trabajo se ejecuta entero dentro de esa misma llamada),
pero con el RDP en su hilo es una mentira con consecuencias: en hardware **DPC_CURRENT es
el puntero de lectura del rasterizador**, y el microcodigo grafico (F3DEX2) lo consulta
—via `mfc0` del COP0 del RSP, que enruta a los registros DPC— justamente para saber que
parte del buffer de salida puede reutilizar sin pisar comandos no leidos. Con CURRENT ==
END el microcodigo creia SIEMPRE que el RDP habia drenado todo, daba la vuelta al buffer
y reescribia comandos que el hilo del RDP todavia estaba leyendo → el RDP decodificaba
mitad de un comando viejo y mitad de uno nuevo → `SET_COLOR_IMAGE` basura → pintaba sobre
los vectores. No era una carrera de memoria del emulador: era el **control de flujo
productor/consumidor del hardware** roto por un registro falseado.

### Arreglo (semantica de hardware, no parche)

- `rcp.dpc_current` pasa a `std::atomic<u32>` y lo publica **el rasterizador**: `SoftRdp`
  guarda su puntero de lectura al principio de cada comando (`curOut`), y al terminar el
  trabajo se fija en `end`. El camino paraLLEl-RDP (GPU) lo fija al terminar el FIFO.
- Nuevo `rcp.dpc_submitted` = vista del PRODUCTOR (hasta donde se ha encolado ya). La
  patada de `DPC_END` encola `[dpc_submitted, end)` en vez de `[dpc_current, end)`, que
  ahora puede ir por detras.
- `START_VALID` recarga los dos punteros desde START, como antes.

Efecto: cuando el microcodigo se acerca a la cola del FIFO, ve CURRENT real, espera, y el
RDP no vuelve a leer basura nunca. Es exactamente la contrapresion del hardware.

### Guardas que se quedan (invariantes, coste cero en camino normal)

- `[rdp!] SET_COLOR_IMAGE bajo` — imagen de color por debajo de `0x400` (+ contador de
  pixeles escritos ahi). `KESTREL_CITRACE=1` lista todos los cambios de imagen de color.
- `[dma!] SP->RDRAM / PI->RDRAM sobre vectores` — cualquier DMA con destino < `0x400`.

### Velocidad honesta despues del arreglo (600 campos VI de SM64 = 10 s de video)

Host i7-870, `build/` con SoftRDP, `[frames] 600 buffer swaps` verificado en todas:

| Modo | 600 campos | % tiempo real |
|---|---|---|
| interp (lockstep) | 126.0 s | 7.9 % |
| jit (lockstep) | 126.9 s | 7.9 % |
| threaded (CPU interp) | 58 s | 17.2 % |
| **threaded-jit** | **26.7 s** | **37.5 %** |

ares en este mismo host va al 50-65 % de tiempo real: **kestrel64 sigue por detras**. El
palo largo esta medido y no es el interprete — con la telemetria de ocupacion nueva
(`emu_status.occupancy`, tambien en la linea `[hb]`): **RDP 87 % ocupado**, RSP 67 %,
`cpuWait` ~0. Es decir, el hilo CPU casi nunca espera: manda SoftRDP en el host, y
despues el RSP LLE. Orden de ataque que sale de ahi: (1) backend paraLLEl-RDP en GPU,
(2) vectorizar el COP2 del RSP, (3) intereses menores del JIT.

## 2026-08-20 — SM64 se cuelga tras ~1 min de attract; no es el rasterizador

Sesion con el usuario delante, SM64 en ventana (`KESTREL_VIDEO=1`, threaded+JIT).

**Sintoma.** Arranca, titulo, entra en la demo de attract, y al cabo de ~1-2 minutos
de emulacion la imagen se congela: `fps 0`, `rdpBusyPct 0`, `rspBusyPct 0`, y la CPU
sigue retirando instrucciones a toda velocidad (`cpuPct` 120-385 %). Ese trio
(fps 0 + RCP 0 % + CPU alta) es la firma del cuelgue en `emu_status`.

**Dos capturas del estado, dos finales distintos:**

| backend | pc | pistas |
|---------|----|--------|
| SoftRDP | `0x835CE314` (fuera de RDRAM: 4 MB acaban en `0x803FFFFF`) | ejecutando ceros en el vacio; `EPC=0x80328578`, `ra=0x80328500` (rutina de DMA de PI: `lui t1,0xa460` … `sw t0,8(t1)`), `k0=0xA430000C` (MI_INTR_MASK) → venia del handler de interrupcion |
| paraLLEl-RDP | `0x80246ddc`, `nextPc=EPC=ra=0x80246dd8` | bucle cerrado de dos instrucciones en el arranque de SM64 |

**Lo que descarta el experimento.** La hipotesis era "sera SoftRDP en vez de
paraLLEl-RDP". Se compilo el backend GPU (`-DKESTREL_PRDP=ON`, `build-prdp/`) y se
corrio la misma sesion con `KESTREL_PRDP=1`: **se cuelga igual**. El rasterizador no
es la causa; el fallo esta aguas arriba (CPU / RSP / DMA).

**Lo que si cambia entre backends** (mismo frame, pantalla de titulo):
- paraLLEl-RDP saca el Mario con la textura correcta y filtrada; SoftRDP lo saca
  facetado y con bloques de basura → hay fallos de precision propios del SoftRDP.
- El fondo de mosaicos sale roto en LOS DOS (SoftRDP: tiles repetidos con basura;
  paraLLEl: ruido verde/rosa). Si los dos rasterizadores coinciden en romperlo, los
  comandos/texeles ya llegan corruptos: mirar RSP (F3DEX2) y el camino de textura,
  no el rasterizador.

**Ruido del backend GPU a resolver antes de usarlo en serio:** spam continuo de
`Exhausted LinkedDeviceHost memory` / `Will exceed memory budget` (heap host-visible
de 256 MB de la RX 570) — se esta pidiendo memoria por trabajo sin reciclarla.

**Gotcha de metodo (me ha mordido dos veces).** El video era opt-in silencioso
(`KESTREL_VIDEO`): sin esa variable la ventana ni se abre y parece que el emulador
"sale sin graficos". Cambiado: la ventana viene por defecto en sesion interactiva y
se calla en lote (`--run`), con `KESTREL_VIDEO` / `KESTREL_NOVIDEO` para forzar.

### 2026-08-20 - el cuelgue de SM64 es anterior a los cambios de RSP

Bisect contra un worktree limpio en e6330bc (`k64-head`), misma ROM, mismo modo
(JIT + hilos, que ya vienen por defecto), 2500 campos de tope:

| binario | resultado |
|---|---|
| HEAD e6330bc, sin fichero de save | COLGADO a los 301 s (sin `[frames]`) |
| arbol actual (RSP nuevo), sin save | cuelga igual |
| HEAD, con save presente | 2500 campos limpios, 127 s |

O sea: **el cuelgue no lo introducen los caminos rapidos del RSP**; sale tambien
en HEAD. Lo que cambia el escenario es el fichero `.eep`: sin partida guardada
SM64 recorre otra secuencia de attract y ahi aparece.

Sintomas en el momento del cuelgue (`KESTREL_HANGDOG=<segundos>` fuerza el volcado):

- CPU viva girando en `0x80246dd8`, que es el `while(1)` legitimo del hilo idle
  de `main_func` (tras `osSetThreadPri(NULL,0)`). No es un bucle parasito.
- `EXL` NO esta pegado: el rastro `[exl]` dice que se pone y se limpia cada
  ~750k instrucciones, o sea las interrupciones entran y el handler retorna.
- `mi_intr=08` (VI pendiente), `sp_status=0x203` (HALT|BROKE|SIG2 = tarea
  terminada), `dpc_status=0`, `rspRun=0`: el RCP esta parado y en reposo.
- Conclusion: no hay ningun hilo ejecutable. Alguien espera un mensaje que no
  llega. Falta ver que hilo y en que cola.
- Antes del cuelgue aparecen comandos `SET_COLOR_IMAGE addr=000000` con basura
  (`[rdp!]`), tambien en HEAD: la lista de display llega corrupta al RDP.

Herramientas anadidas para esto: `KESTREL_HANGDOG`, el rastro `[exl]` (quien
pone y quita EXL) y `KESTREL_THREADSCAN`, que localiza las OSThread por su forma
(prioridad, estado, id, punteros a RDRAM, PC guardado) en vez de por la direccion
de `__osRunningThread`, que es distinta en cada juego.

### 2026-08-20 — RESUELTO: el cuelgue de SM64 era una carrera en DPC_CURRENT

**Sintoma**: SM64 en modo threaded (por defecto) se colgaba tras ~1-2k campos. El RDP
recibia un `SET_COLOR_IMAGE` con `addr=000000`, rasterizaba sobre la fisica 0 y borraba
el vector de excepcion 0x80000180; a partir de ahi la CPU saltaba a basura
(`Cause=80000428`, Reserved Instruction en bucle) y ningun hilo del juego volvia a correr.
Reproducible en HEAD e6330bc, o sea anterior al trabajo de RSP.

**Causa raiz**: `DPC_CURRENT` es el puntero de LECTURA del command processor del RDP; en HW
su unico dueno es el propio RDP. En kestrel lo escribian DOS hilos:

- el worker del RDP, publicando su avance real mientras consume el FIFO, y
- **el hilo CPU**, en la escritura de `DPC_END` con `START_VALID`, recargando
  `dpc_current = dpc_start` (memory.cpp caso 0x04).

F3DEX2 usa el buffer de salida del RDP como **FIFO circular** y hace flow-control leyendo
DPC_CURRENT (medido: ~2.8M lecturas por run) antes de DMAear comandos nuevos encima. Con el
worker por detras, la recarga desde la CPU y el `store` posterior del worker (direcciones
altas del span viejo) se pisaban: el microcodigo leia un CURRENT **adelantado**, concluia que
el RDP ya habia consumido la cabeza del buffer y la reescribia con comandos nuevos por debajo
del rasterizador. De ahi los comandos rotos (`ffff000300000000`, mitad alta con datos, mitad
baja a cero) y el `SET_COLOR_IMAGE addr=0`.

**Fix** (semantica HW, no parche): la recarga CURRENT<-START sigue ocurriendo en el kick y la
CPU la ve al momento (systemtest la exige: "RDP STATUS: Flags during a run", "RDP START & END
REG (masking)" — y ocurre incluso congelado, sin rasterizar nada), pero **solo se publica desde
el hilo CPU si el rasterizador esta parado**. Si el worker sigue consumiendo un span anterior,
la recarga viaja con el trabajo — `rdpRunJob` publica `dpc_current = inicio del span` al abrirlo, y desde ahi
solo avanza el consumidor. Como los trabajos se ejecutan en orden FIFO, CURRENT nunca puede
indicar mas consumido de lo que realmente se consumio, que es la invariante que el ucode
necesita. En lockstep el comportamiento es identico (rdpRunJob corre en el hilo CPU).

**Verificacion**: SM64 2500 campos, 3 runs, 118-119 s, `anom=0 hangdog=0` (antes: colgado a
los 300 s con 53 anomalias). Bisect previo que apuntaba al hilo del RDP:
`KESTREL_THREADS=0` limpio, `KESTREL_THREADS=1 KESTREL_RDPINLINE=1` limpio,
`KESTREL_THREADS=1` (worker RDP) roto — consistente con la carrera.

**Herramientas nuevas** (se quedan): `KESTREL_HANGDOG=<s>` (vigilante de cuelgue con volcado),
traza `[exl]` de quien puso/quito EXL, `KESTREL_THREADSCAN` (escaneo de OSThread agnostico de
juego, no depende de simbolos de PD), aviso `[rdp!]` de SET_COLOR_IMAGE bajo con volcado del
vecindario del FIFO, contador `dpcCurReads` (lecturas de DPC_CURRENT por el ucode) y
`KESTREL_RDPINLINE=1` (rasterizar en el hilo CPU aun en modo threaded, para bisecar carreras).

## 2026-08-20 — El cuelgue de SM64 RESUELTO: contrapresion del FIFO del RDP

Cerrado el cuelgue de la seccion anterior. **No era el rasterizador ni la ruta VI: era una
interrupcion DP de mas.** Detalle completo en `docs/RDP-FIFO-BACKPRESSURE.md`; resumen:

El command processor del HW tiene **un solo puntero de lectura**. Instalar un buffer nuevo
(`DPC_START` fresco + `DPC_END`) recarga `CURRENT` desde `START`, y lo que quedara sin leer
del span anterior deja de existir. En HW eso no pierde nada porque el RDP consume el FIFO en
tiempo real. Con el RDP en su propio hilo deja de ser automatico: el productor se adelanta
frames enteros (828 trabajos encolados medidos), y tras recargar `START` el worker rasteriza
DESPUES esos spans viejos y retira sus `SYNC_FULL` -> DP de mas. El kernel del juego la
atiende sin tarea viva: `handle_dp_complete` de SM64 deref de `sCurrentDisplaySPTask == NULL`
-> TLBL con `BadVAddr=0x40` -> libultra deja el hilo de interrupciones (pri 100) en
`OS_STATE_STOPPED` con `OS_FLAG_FAULT` -> todos los demas hilos esperan para siempre en
`osRecvMesg` y la CPU cae al bucle ocioso `0x80246dd8`.

**Arreglo**: en modo threaded el escritor de `DPC_END` hace `rdpDrain()` antes de instalar un
START nuevo — el productor no puede instalar buffer nuevo con el anterior en vuelo. Dos
efectos colaterales buscados: `DPC_CURRENT` queda honesto para el control de flujo del anillo
de F3DEX2, y la cola de trabajos queda acotada a un frame.

parallel-rdp solo lo **destapo** (espera la timeline de la GPU en cada SYNC_FULL, asi que se
retrasa lo bastante como para que el productor le saque una vuelta). SoftRDP tiene el mismo
agujero pero nunca encola tan hondo.

Verificado: `gate_all` verde en los cinco modos (4 min 53 s), 300 flips en interp y 400 en JIT
bajo `KESTREL_PRDP=1` sin cuelgue, y `bench` threaded-jit 8.80 s / 200 campos frente a 9.84 s
de antes del cambio (o sea, la contrapresion **no** cuesta velocidad).

Ademas: el camino PRDP de `rdpRunJob` no hacia la contabilidad que si hace el de SoftRDP al
retirar un SYNC_FULL (limpiar `START_GCLK|PIPE_BUSY`, incrementar `dpSyncs`).

**Herramientas nuevas** (se quedan): `KESTREL_FAULTSTOP=1` (parar en un fallo del guest con el
anillo de eventos del RCP intacto — la ventana exacta del bug), `KESTREL_WATCHP=<fis>`
(watchpoint de escritura por linea de 16 B enganchado en la **D-cache**; el `KESTREL_WATCH` de
bus no ve las escrituras cacheables de la CPU), `KESTREL_EVDUMP=<n>`, `KESTREL_DPSYNCLOG=1`
(direccion de cada SYNC_FULL retirado, en SoftRDP y en PRDP) y las etiquetas de evento
`rdpst` / `rdpint`.

**Tambien cerrado**: el fondo arcoiris de SM64 bajo parallel-rdp era **orden de bytes de
RDRAM**, no la ruta VI. parallel-rdp asume el almacenamiento de ares (palabras nativas, byte
en `addr^3`) y kestrel guarda big-endian del guest. Convenio y regeneracion del banco SPIR-V
en `docs/parallel-rdp-integration.md`. Arbol vendorizado en `third_party/parallel-rdp/`.

**Pendiente conocido**: SoftRDP corrompe el titulo de SM64 a los 250 flips (80.0 % de pixeles
distintos frente a parallel-rdp, delta medio 28.69); la puerta de 60 flips no lo ve.
parallel-rdp escupe `[WARN]: Exhausted LinkedDeviceHost memory` en corridas largas.

## 2026-08-20 (bis) — Un solo reloj de video: el tick del VI contaba 263 veces menos campos de los que había

Detalle completo en `docs/VI-CLOCK.md`. Resumen de lo medido:

**El bug.** `Memory::viTick()` avanzaba `vi_current` **+2 medias-líneas por llamada** y el
bucle del sistema lo llamaba **una vez por cada lote de un campo entero**. Un campo real
(524 medias-líneas) necesitaba 263 llamadas → 263 campos de tiempo emulado por campo de
verdad. Consecuencias medidas:

- `viFields` = **2** en 421M instrucciones (deberían ser ~538).
- `vrdp::frameBegin()` cuelga del cierre de campo → el contexto por-cuadro de parallel-rdp
  casi nunca rotaba. Es el origen de los WARN `Exhausted LinkedDeviceHost memory`.
- La interrupción del VI se levantaba por NIVEL (`vi_current >= vi_intr`), o sea en casi
  todas las llamadas.
- Y había **dos** relojes de video: la lectura de `VI_V_CURRENT` usaba `93.75e6/(60*total)`
  (1.5625M instrucciones por campo) y el tick usaba otra cuenta (750k). Un juego que
  mezclara interrupción y sondeo veía dos relojes distintos.

**El arreglo.** Un solo sitio define el tiempo (`Clocks`): `fieldInsns()` = 782k
instrucciones por campo (46.875 Mops/s ÷ 59.94; CPI 2 sale de que `Count` avanza +1 por
instrucción y en el VR4300 corre a medio reloj). El bucle corre `tickInsns()` (1/16 de
campo, `KESTREL_VITICKS`) y `viTick(retired)` deriva todo del contador absoluto:
interrupción por **cruce** de `VI_INTR`, cierre de campo por cruce de múltiplo de campo.
`Rcp::viHalflines()` unifica las cuatro copias de "medias-líneas por campo" que había
(máscaras `0x3ff`/`0x3fe` y defaults 524/525 mezclados).

**Lo que se probó y NO entró: latchear `VI_ORIGIN`.** Es lo que hace el HW (una escritura
en el vblank se ve en el campo siguiente), pero mueve el punto de captura del volcado al
buffer VIEJO, que un juego de doble buffer ya está reescribiendo: en threaded eso depende
del reloj de pared y los cinco modos dejaron de coincidir en SM64 (tres md5 distintos).
Revertido entero; el intercambio se sigue contando en la escritura de `VI_ORIGIN`.

**El gate de krom capturaba escenas a medias.** `--maxsyncs` pasa de 1 a 2: un `SYNC_FULL`
es el final de UNA display list y hay ROMs que dibujan la escena con dos. `RDPTest/CPU` y
`RDPTest/RSP` marcaban 88.60 con uno y **99.65 exacto** con dos, con el mismo render.

**Resultado.** systemtest 0/3721·0/2·0/6 y SM64 `466282775dbd0ac084946558a1c30771` en los
cinco modos (lockstep == threaded). krom 371/371, `mean_exact` 88.83 → **88.71**, con tres
movimientos, los tres de fase de animación y ninguno de render: `VIScrollingBGDMA32BPP`
100.00 → 0.21 (scrollea +1 línea por campo moviendo `VI_ORIGIN`; antes el emulador no
avanzaba campos y capturaba justo el cuadro 0 de la referencia) y `CubeFillTriangle`
{16,32}BPP 59.54 → 53.10 (cubo que rota +1° por cuadro).

**Pendiente que esto destapa.** El core lleva DOS conversiones instrucción→ciclo: `Count`
y el reloj de video usan CPI 2, mientras el interleave CPU↔RSP (lockstep y el regulador
threaded) usa CPI 1. Al RSP le estamos dando la mitad del tiempo relativo que implica
nuestro propio `Count`. Los dos tienen que salir de `Clocks::cyclesPerInsn`; se trata
aparte porque mueve el orden de eventos CPU/RSP (md5, krom, tests de timing).

## 2026-08-20 (ter) — Un solo modelo de CPI: al RSP le faltaba la mitad de su tiempo

Cerrado el pendiente de la entrada anterior. El error estaba a la vista en el comentario
del interleave: *"interleave the RSP at ~2/3 the CPU rate (62.5 MHz vs 93.75 MHz)"*. Eso
compara **reloj contra reloj**, pero la unidad con la que avanza `stepCpu` son
**instrucciones retiradas**, y una retirada cuesta dos ciclos de CPU (CPI 2, que es lo que
fija COP0 `Count`). El RSP retira una instrucción por ciclo suyo, así que el reparto bueno
es `62.5 / (93.75/2) = 4/3` instrucciones de RSP por instrucción de CPU, y `3/4` para el
regulador de threaded. Los dos sitios estaban exactamente al **doble** de lo debido.

Ahora el ratio sale una sola vez de `Clocks::rspInsnsPerCpuInsn()`. De ahí se derivan el
acumulador entero del interleave de Lockstep (`rspStepNum/rspStepDen` en 16.16 — enteros
para que el reparto no dependa del redondeo de un `double`) y la fracción del regulador
(`Memory::paceCpuNum/paceCpuDen`). Tocar los relojes o el CPI en `Clocks` mueve los tres.

Lo que NO cambia: el CPI real de un VR4300 es ~1.5 y depende de la instrucción y de los
fallos de caché; `cyclesPerInsn` sigue siendo un promedio fijo. La ganancia de este cambio
no es ese modelo, es que cuando se haga habrá **un solo sitio** que tocar.

## 2026-08-23 — parallel-rdp pasa a ser la vía principal; dos divergencias entendidas

Orden del usuario: *"SoftRDP no me interesa. Vamos con parallel-rdp y en un futuro igual
creamos en nuestro propio sobre Vulkan, OpenGL o Directx11-12, lo que entregue mas
rendimiento"*. Con la barrida completa hecha, el backend GPU ya gana en el material de
krom, y a partir de aquí es la vía de trabajo. Lo que faltaba para poder decirlo con
datos, y lo que salió al medirlo:

**El volcado de framebuffer estaba corriendo una carrera contra el RDP.** `KESTREL_FBDUMP`
se atendía sin drenar el RCP. Con el dynarec la CPU quema un tope de 8M instrucciones en
~20 ms; el hilo del RDP puede no haber consumido aún la lista, y parallel-rdp encima paga
arranque de GPU. La matriz PRDP×JIT sobre `FillRectangle32BPP` lo enseñaba: tres celdas
con 3 colores y la celda PRDP+JIT con **uno solo** (todo negro). Subir el tope a 300M hacía
aparecer la imagen correcta, que es lo que identificó el problema como temporal y no de
render. `mem->rdpDrain()` antes del volcado; las cuatro celdas coinciden. Esto contaminaba
cualquier medida de PRDP hecha con JIT.

**Barrida krom con `KESTREL_PRDP=1`** (baseline congelado en `docs/baselines/krom-prdp.tsv`,
modo `prdp`): 371/371, `mean_exact=88.95`, **perfect=178** frente a 88.71 / perfect=148 de
SoftRDP. Ganancias grandes donde SoftRDP arrastraba deuda: CombinerOverflow 42.71→100,
CombinerLongTailConstants 71.13→100, AlphaCoverage 72.28→100, los 12 `TexturesMaskShiftMirror`
→100, TextureCoordinates 87.39→100, todos los `LoadTLUT_*` →100.

**Dos divergencias, ninguna arreglable sin mentir sobre el hardware** (ambas con su
análisis completo en `docs/parallel-rdp-integration.md`):

1. *GRB12/15/24 Decode 100→0.* Esos decodificadores hacen `TEXEL0 * COMBINED_ALPHA` en
   modo 1-ciclo. `COMBINED` en el RDP es un **registro de pipeline**: conserva el resultado
   del píxel anterior, que en régimen estacionario vale 1.0. SoftRDP lo modela; parallel-rdp
   mete un cero literal, porque sombrea píxeles en paralelo en la GPU y ahí "el píxel
   anterior" no existe. 3 ROMs de 371, todas sintéticas.
2. *Cuatro casos "RDP STATUS" de systemtest en `prdp-jit`.* No es que se olviden los flags:
   es que SYNC_FULL bloquea ~1.6 ms de host esperando a la GPU, y en threaded la CPU sigue
   corriendo y agota el presupuesto de ciclos de guest del test. El mismo backend en
   lockstep pasa 0/3721, que es la confirmación limpia.

**Infra nueva**: modos `prdp` / `prdp-jit` en `validate.py` (el exe se elige con
`KESTREL_EXE`), `scripts/gate_prdp.sh`, baselines krom+sm64 propias del backend GPU
(sm64 PRDP = `b5521b24d8fc280fbf102df22d7d30cb`, idéntico en lockstep y threaded = el
backend es determinista), y `KESTREL_DPSYNCLOG=1` ahora también registra cada `[dpkick]`
encolado, no solo los SYNC_FULL retirados — que es lo que permitió ver que el segundo kick
del test no llegaba a existir. `gate_all.sh` sigue siendo el oráculo determinista sobre
SoftRDP y no depende de que haya GPU.

**Siguiente en el RDP**: dejar de bloquear en SYNC_FULL (retirar la interrupción DP ya y
sincronizar sólo cuando alguien lea esos píxeles) — mejora de latencia real, y de paso se
lleva por delante la divergencia (2).

## 2026-08-27 — Lanzador grafico, overclock, ventana y mando configurable

Primera capa de producto por encima del nucleo. Detalle completo en `docs/LAUNCHER.md`.

- **Lanzador** (`tools/launcher/`): servidor HTTP de biblioteca estandar de Python + interfaz
  web servida en ventana `--app` de Edge/Chrome. Cero dependencias nuevas en el build de C++.
  `options.py` es el esquema unico: **116 opciones en 11 categorias** que cubren ~110 banderas
  `KESTREL_*`; anadir una bandera al emulador = anadir una fila.
- **Biblioteca de ROMs** con seis vistas, tres de ellas en 3D de verdad sobre WebGL propio
  (coverflow, carrusel de anillo al estilo USB Loader GX y pared de cajas; las otras tres son
  filas estilo Netflix, tabla y estante), cabecera de cartucho leida de verdad
  (z64/v64/n64 normalizados) y
  caratulas de libretro-thumbnails con cache local. (NNID resulto ser un identificador de
  cuenta de Wii U / 3DS, no tiene arte de N64.)
- **Overclock** (`src/core/system.cpp`): `KESTREL_OC` global y `KESTREL_OC_CPU/_RSP/_RDRAM`
  por dominio. `System::Clocks` ya tenia los multiplicadores; nadie los escribia. Ancla = el
  campo de video, asi que overclock = mas trabajo de guest por campo con los campos saliendo
  a 59.94 Hz.
- **Ventana** (`src/video/present.cpp`): `KESTREL_WINSCALE=N`, `KESTREL_WINSIZE=WxH`,
  `KESTREL_FULLSCREEN=1`. El framebuffer del guest sigue siendo 320x240; esto solo decide la
  resolucion de presentacion. Pantalla completa toma el modo del monitor, no lo cambia.
- **Mando configurable**: `KESTREL_PAD1=<fichero>` con una linea por control
  (`<CONTROL> <TECLA> <BOTON_GAMEPAD>`). **Sin fichero el camino es el de siempre, instruccion
  por instruccion.** Los gatillos son ejes, no botones, y se resuelven aparte. En la interfaz
  es un mando de N64 en CSS 3D con un cajon por boton y captura en vivo de tecla y de gamepad.

Trampa evitada al cablearlo: la mayoria de las banderas `KESTREL_*` se activan por
**presencia** (`getenv() != nullptr`), asi que exportar `X=0` las ENCENDERIA. Solo unas pocas
leen el valor (`KESTREL_JIT`, `THREADS`, `RSPJIT`, `AUDIO`, `FULLSCREEN`, `PRDP`, `THROTTLE`).
La primera version del traductor exportaba ~60 banderas como `"0"` y habria encendido el
trazado entero en cada arranque.

Puertas verdes en las seis modalidades + PRDP, `regress=0`.

### Depurador en la ventana de telemetria

La ventana gana pestana **Depurador** sobre las ordenes que ya tenia el servidor
(`cpu.disasm`, `cpu.step`, `cpu.run_until`, `cpu.bp.*`, `mem.read`): desensamblado con el PC
resaltado, puntos de ruptura pulsando la linea, paso de 1/10/1000, "correr hasta" con tope de
tiempo propio, y visor de memoria por region con lectura coherente por la cache de datos.

Bug real encontrado al probarlo contra SM64: `pc` y los registros de 64 bits llegaban al
navegador por `JSON.parse` como `double` y perdian los **bits bajos** (el PC
`0xffffffff80246dd8` se convertia en otra direccion, y un punto de ruptura puesto ahi habria
caido en otro sitio). Arreglado en el puente, que aun tiene el entero exacto: todo entero que
no cabe en 2^53 sale como cadena hexadecimal. Nada de esto toca el binario del emulador.

## 2026-08-28 — Savestates + lanzador congelado en un solo .exe

**Estados guardados** (`src/core/savestate.cpp`, detalle en `docs/SAVESTATES.md`). Un
unico visitante bidireccional: la lista de campos se escribe una vez y sirve para guardar
y para cargar, asi que las dos direcciones no pueden desincronizarse. Sale de la maquina
con el RCP quieto (`rdpDrain` + `rspAwaitIdle` + terminar la tarea RSP en lockstep), que
es lo que hace que un fichero guardado en modo hilos cargue en lockstep y viceversa.
Se guardan tambien las caches de la CPU — el VR4300 no tiene coherencia, una linea sucia
de la D-cache existe SOLO ahi — y el medio de guardado del cartucho.

- Teclas F5 (guardar) / F7 (cargar) / F6 (cambiar ranura, 0-9), y ordenes de telemetria
  `state.save` / `state.load`. Ni la ventana ni el hilo de telemetria guardan: dejan la
  ranura en un buzon (`System::stateSaveReq/stateLoadReq`) y el bucle de la CPU lo
  atiende bajo `coreMutex`, tambien en pausa.
- `test/state_test.py`: guarda, avanza, carga y compara CPU + RCP + RSP (con `vpr`) +
  cuatro trozos de RDRAM + el framebuffer; luego relanza en lockstep un estado guardado
  en hilos. ALL PASS con interprete y con JIT.
- De paso, `rcp.regs` publica `vi.flips`/`vi.fields`/`vi.syncs`, que antes no salian.

**`kestrel64-gui.exe`** (`scripts/gui.sh`): PyInstaller congela el lanzador con el
interprete de Python y `web/` dentro, 8.4 MB, sin exigir Python instalado. El lanzador
sabe donde vive (`FROZEN`): recursos en `sys._MEIPASS`, emulador AL LADO del `.exe` en vez
de `build*/`, y perfil/mando/caratulas en `%LOCALAPPDATA%\kestrel64` porque Archivos de
programa no es escribible. `dist.sh` lo mete en `dist/` y deja `kestrel64.build` con el
backend con el que se compilo el emulador (desde fuera del binario no se ve). El
instalador ya apunta el icono del escritorio y del menu al lanzador; la asociacion de ROM
sigue yendo a `kestrel64.exe --run "%1"`. Multi-SO queda para la ultima fase.

## 2026-08-28 — Controller Pak (Memory Pak) por joybus, `.mpk` al lado del ROM

El pak es del **mando**, no del cartucho: 32 KiB de SRAM con pila dentro de la ranura del
mando, que se leen y escriben por joybus en bloques de 32 bytes. Va aparte del save de la
cartuchera y existe aunque el juego no tenga bateria, asi que tiene su propio fichero
`.mpk` (convencion mupen/ares) y su propio marcador de sucio.

**Protocolo** (`Memory::pifProcessJoybus`, canal 0). La direccion no viaja cruda: son
`(bloque << 5) | CRC5(bloque)`, con el bloque en unidades de 32 bytes — 11 bits, o sea
64 KiB de espacio de direcciones para 32 KiB de pak. La respuesta lleva ademas un CRC de
datos de 8 bits.

| Orden | tx | rx | Contenido |
|---|---|---|---|
| `0x00` / `0xFF` estado | 1 | 3 | tipo `0x0005` + byte de estado (`CONT_CARD_ON` = 0x01 si hay pak) |
| `0x02` leer  | 3  | 33 | 32 bytes del bloque + CRC de datos |
| `0x03` escribir | 35 | 1 | CRC de datos **de lo que mando el juego** |

Los dos CRC estan portados tal cual de `__osContAddressCrc` / `__osContDataCrc` del SDK
(`libreultra/src/io/crc.c`), incluida la vuelta numero 33 del de datos, que no lee dato: mete
un byte de ceros por la derecha y es lo que deja el resto en su sitio. No es cosmetico —
`__osContRamRead` compara el CRC de CADA bloque, reintenta tres veces y luego va a preguntar
el estado del canal, asi que devolverlo mal equivale a un pak roto.

Detalles que hay que acertar o el SDK se planta:

- **`CONT_CARD_PULL` (0x02) se deja a cero.** Con `CONT_CARD_ON` y `CONT_CARD_PULL` puestos a
  la vez `__osPfsGetStatus` devuelve `PFS_ERR_NEW_PACK` ("pak recien cambiado"), que el juego
  ensena como error. Es un estado de HW real, pero solo tras un cambio en caliente.
- **Sin pak, el CRC de datos sale INVERTIDO.** Es asi como el SDK nota la ausencia antes de ir
  a mirar el estado del canal; devolver el CRC bueno con datos a cero haria que el juego se
  creyera un pak vacio y utilizable. `KESTREL_MEMPAK=0` desenchufa el pak.
- **Por encima de 32 KiB no hay nada.** El bloque 0x400 (byte 0x8000) es la ventana del Rumble
  Pak; un Controller Pak devuelve ceros ahi, que es justo lo que separa un accesorio del otro.

**El pak sale FORMATEADO de fabrica** (`mempakFormat`). Sin eso `osPfsInitPak` lo da por
inservible: la suma del bloque de ID no cuadra, `__osCheckPackId` devuelve `PFS_ERR_ID_FATAL`
y el juego pide formatear en el primer arranque. Se construye el mismo contenido que deja
`osPfsReFormat`: bloque de ID por cuadruplicado en los bloques 1/3/4/6 (con `deviceid` impar
— `__osGetId` lo exige — `banks=1` y las dos sumas de `__osIdCheckSum`), tabla de inodos en el
bloque 8 con su copia de respaldo en el 16 (cinco paginas de sistema a 0, el resto a 3 =
`PFS_PAGE_NOT_USED`, y la suma de `__osSumcalc` en la entrada 0) y directorio a cero.

**El pak entra en el savestate** (`kVersion` 1 → 2): es RAM viva, y rebobinar un estado sin
rebobinarlo dejaria el sistema de ficheros del pak adelantado respecto al juego.

**Test** (`test/save_test.cpp`, seccion nueva). Conduce el camino real — bloque de ordenes en
RDRAM, SI DMA a PIF RAM, `pifProcessJoybus`, SI DMA de vuelta — igual que `__osContRamRead`, y
**recalcula los dos CRC a partir del codigo del SDK en vez de reusar los del emulador**: si
ambos estuvieran mal a la vez el test no valdria nada. Comprueba el formato de fabrica (sumas
del ID en los cuatro bloques, `deviceid` impar, suma de inodos, copia identica), estado con
pak, escritura + relectura + los dos CRC, la ventana del Rumble a ceros, el CRC invertido sin
pak, y el viaje de ida y vuelta al `.mpk`.

De paso, `save_test` y `rsp_test` **volvian a compilar pero no a arrancar**: les faltaban
`src/cpu/cpu.cpp` y `src/telemetry/hostprof.cpp` y el `-march` del binario principal (rsp.cpp
usa SSSE3), y `Memory` ha crecido tanto que tres en la pila revientan el megabyte de Windows
— ahora van al monton. `rsp_test` sigue sin compilar por otra cosa (copia de un `std::atomic`
en su linea 71), anotado y aparte.

## 2026-08-28 — RSP JIT etapa 3: enlace de bloques, y el dynarec que no se usaba en Lockstep

Dos cosas, la segunda encontrada midiendo la primera.

**Enlace de bloques.** El epilogo de cada bloque mira el ya la tabla de 1024 ranuras
en el PC de salida y, si hay bloque vivo que cabe en lo que queda de tanda, salta a
el con una cola (`jmp` tras desmontar el marco, no `call`). La pila queda como a la
entrada, asi que el ultimo de la cadena vuelve al bucle en C con su propio `ret` y la
pila no crece. SM64, 200 intercambios: **7 369 631 -> 1 245 702 entradas al
despachador, -83 %**. Con el RSP como cuello (`--rspbench`): **230,8 vs 225,5 Mips,
+2,4 %**, y eso con bloques de 64 instrucciones, que es el caso peor. Detalle de
diseno —enlace indirecto por tabla (no `jmp rel32`, la IMEM se reescribe con
overlays), PC escrito siempre por el bloque, destino estatico en caida y en J/JAL,
saldo debitado por quien salta— en `docs/RSP-JIT.md`.

**El dynarec del RSP no se ejecutaba en Lockstep, pero se compilaba.** `bench --mode
jit` iba mas rapido con `KESTREL_RSPJIT=0` (22,3 s) que con el dynarec (24,1 s). En
Lockstep el bucle del sistema llama a `memory.rsp.step(1)`: la tanda vale 1 y un
bloque necesita `kMinOps` = 2, asi que ningun bloque llega a ejecutarse — pero cada
PC nuevo si se compilaba entero antes de caer al interprete. Guarda `c >= kMinOps` en
el despachador (no se mira la tabla ni se compila lo que no cabe en la tanda):
**`bench --mode jit` 24,10 -> 22,60 s, -6,2 %**. `threaded-jit` sin cambio.

Interruptores y validacion: `KESTREL_RSPJIT_LINK=0` para bisecar, modo `rspnolink`
anadido a `validate.py` y a `gate_all.sh` (ahora 14 pasos). gate_all 14/14 y
gate_prdp 3/3 con `regress=0` en las dos suites krom y los md5 de sm64 sin cambio
(`466282775dbd0ac084946558a1c30771` SoftRDP, `b5521b24d8fc280fbf102df22d7d30cb` PRDP).

## 2026-09-01 — El presentador recortaba el cuadro: media imagen con parallel-rdp

Bug de VISUALIZACION, no de emulacion: las puertas nunca lo vieron porque el volcado de
framebuffer (`dumpFramebufferBmp`, `KESTREL_FBDUMP`) sale del RDRAM y no pasa por el
presentador. Solo se ve en la ventana.

**Sintoma.** Con `KESTREL_PRDP=1` la ventana ensenaba la mitad izquierda del cuadro.

**Raiz.** `src/video/present.cpp` tenia la imagen fuente de Vulkan creada UNA vez a
320x240 (`kSrcW`/`kSrcH`) y todo lo demas recortado contra ella:

- `width = sw > kSrcW ? kSrcW : sw` en el camino de GPU. parallel-rdp entrega el scanout
  del VI ya a la resolucion de salida — en SM64 son **640x240** — asi que se copiaban las
  320 primeras columnas y se tiraba la mitad derecha.
- El mismo recorte en el camino de RDRAM (SoftRDP): un juego de alta resolucion con
  `VI_WIDTH` 640 perdia igual la mitad derecha.
- La altura estaba clavada a `kSrcH` = 240 en el camino de RDRAM, ignorando `Y_SCALE`.
- `presentFrame` volvia a recortar al subir los pixeles (`y < v.srcH`, `min(w, v.srcW)`).

**Arreglo.** La imagen fuente pasa a ser del tamano EXACTO del cuadro y se rehace cuando ese
tamano cambia (`createSrcImage`/`destroySrcImage`, con `vkQueueWaitIdle` bajo `QueueGuard`
porque puede haber un blit en vuelo). Los tres sitios que recortaban usan ahora una cota de
cordura (`kMaxSrcW/H` = 1024, para que un registro VI a medio escribir no reserve una imagen
absurda) en vez de la resolucion nominal. La altura del camino de RDRAM sale de `Y_SCALE`
sobre las lineas activas del campo (NTSC 240 / PAL 288 segun `V_SYNC`), que es la misma
derivacion que ya usaba el volcado.

Dos cosas que se caen de ahi:

- **El aspecto de presentacion es 4:3 SIEMPRE**, no el del framebuffer. El VI escala su
  ventana activa a la salida de television pase lo que pase la resolucion de origen; sacarlo
  de `srcW/srcH` aplastaba las resoluciones no-4:3 (un framebuffer 320x120 con `Y_SCALE` a la
  mitad salia al doble de ancho).
- **El HUD se escala con el framebuffer**, y con un factor por eje (`sx = w/320`,
  `sy = h/240`): a 640x240 el texto necesita ir al doble de ancho en pixeles de origen para
  salir del mismo tamano en pantalla.

Verificado con `KESTREL_VIDEO_DUMP` (vuelca lo que compone el presentador, no el RDRAM):
antes 320x240 con PRDP, ahora **640x240 con contenido en las dos mitades** (85.9 % / 86.2 %
de pixeles no negros). SoftRDP sigue en 320x240. Puertas verdes en las dos suites.

## 2026-09-01 — La cache de imagenes del RSP JIT estaba mal calibrada (27x menos compilacion)

Empezando la fase de optimizacion se midio primero, con `KESTREL_RSPJIT_STATS=1` sobre SM64
(500 intercambios de buffer): **241162 bloques de RSP compilados** en la corrida y 15862
fallos de imagen contra 1155 aciertos. La cache de imagenes de microcodigo (una tabla de
bloques por imagen de IMEM, con su sombra de 4 KB) existia desde la etapa 2, pero con dos
constantes puestas a ojo: 4 ranuras y umbral 64 trozos de 8 B para estrenar ranura.

Barrido de las dos perillas (detalle y tabla completa en `docs/RSP-JIT.md`):

- 4 ranuras -> el juego se queda sin sitio y parchea la ranura mas parecida (media
  recompilacion por cambio de tarea).
- umbral 64 -> casi toda diferencia se considera "parecida", asi que aunque sobren ranuras
  no se estrenan: SM64 usa solo 6 de 16.
- **16 ranuras + umbral 8 -> 3948 bloques** (repetible +-1 %), 9403 aciertos / 8265 fallos.
- Umbral 4 es PEOR (50389): se estrenan ranuras por diferencias de 32 B y los casi-duplicados
  echan a las plantillas grandes. Mas de 16 ranuras no aporta (con 32, SM64 usa 17 y compila
  los mismos bloques); `kJitWaysMax` sube a 32 solo para poder medir otros microcodigos.

Semantica intacta: la correctitud la da `syncImem` (invalidacion exacta por palabra de 64
bits), no el umbral; la cache solo decide QUE tabla se parchea.

Medida limpia con el heartbeat (SM64, 1200 intercambios, SoftRDP threaded-jit):

| | rsp Mips ocupado | ocupacion rsp | ocupacion rdp | pace |
|---|---|---|---|---|
| antes (4/64) | 144,9 | 69 % | 94 % | 18 % |
| ahora (16/8) | **186,9 (+29 %)** | 69 % | 95 % | **9 %** |

El reloj de `bench` se mueve poco (5,4 s, ~575 % -> ~620 % de tiempo real) porque en SM64 con
SoftRDP **el palo largo es el RDP** (94-95 % de ocupacion) y el hilo del RSP va holgado: lo
que se gana es CPU del anfitrion, que es lo que hace falta en microcodigos pesados (PD) y en
maquinas flojas.

Perillas nuevas: `KESTREL_RSPJIT_WAYS` (por defecto 16) y `KESTREL_RSPJIT_NEWWAY` (8).
Gates: gate_all 14/14 (334 s), gate_prdp 3/3 (297 s), krom regress=0 en los dos, md5 sin
cambio.

De paso queda corregida una nota falsa de `docs/RSP-JIT.md`: decia que los subcodigos
barajados de LWC2/SWC2 "en SM64 no aparecen". El censo `KESTREL_VUSTAT` (166,4 M
instrucciones de microcodigo) los ve: LRV 0,60 %, LUV 0,55 %, LPV 0,40 %, ~1,65 % con las
tiendas. Nunca se habia corrido el censo.

## 2026-09-01 — MUL.S sin MXCSR y los tres barajados del RSP en linea

Dos cosas, las dos con oraculo propio antes de tocar los gates.

**MUL.S sin MXCSR.** El perfilador de host del hilo de CPU con parallel-rdp ponia
`jitADDS` 14,7 % y `jitMULS` 11,6 % de las muestras dentro de la imagen, y el coste
era `mx::prep`: la bandera PE del MXCSR es pegajosa, asi que despues de la primera
operacion inexacta TODAS escriben el registro para limpiarla, y `ldmxcsr` serializa
el pipe. El producto de dos `float` normales o cero es exacto en `double`, asi que se
hace en doble, se redondea una sola vez a simple con el modo del guest puesto y el
Inexact sale de comparar. Suma, resta y division NO entran, y lo dijo el fuzz, no la
intuicion: en add/sub el doble tambien redondea (la suma exacta necesita ~277 bits de
rango) y la comparacion mentiria en ~1 de cada 3 pares al azar. Del producto se ceden
al interprete los que se salen de `[2^-126, maxfloat]`, porque con redondeo hacia cero
un desbordamiento da el maximo finito — que parece un numero normal — y lleva Overflow
ademas de Inexact. Fuzz diferencial con exponentes sesgados a los extremos, los cuatro
modos de redondeo: 0 discrepancias. Detalle en `docs/PERF-CPU.md` §14.

**LPV/LUV/LRV en linea** (`emitVecPack`, `emitVecRight` en `src/rsp/rspjit.cpp`). Eran
los tres barajados que pesan en SM64 (0,60 / 0,55 / 0,40 % de las instrucciones de
microcodigo) y salian por CALL a `lwc2Thunk<N>`, con ocho o dieciseis lecturas de byte.
Los tres son la misma figura — una ventana de 16 bytes alineada y un reparto que depende
de la DIRECCION — o sea un `pshufb` con la mascara armada en tiempo de ejecucion, a
partir de dos tablas nuevas dentro de `Rsp` (`byteHalf`, `laneIdx`). LRV ademas no
necesita salida al helper: la direccion se alinea a 16 y la ventana nunca cruza el final
de DMEM. `--rspjitfuzz 300000` y `--rspldfuzz 300000`: 0 diferencias. En SM64 no se nota
(`rsp Mips busy` 188,0 -> 187,7, ruido) porque el hilo del RSP va al 58 % y el palo largo
es el RDP; se queda porque es correcto y gratis en el camino caliente, y en un microcodigo
que use estas cargas de verdad el CALL si se paga. A/B `KESTREL_RSPJIT_NOVECPACK=1`.
Detalle en `docs/RSP-JIT.md`.

Gates de las dos: 14/14 + prdp 3/3, regress=0, md5 sin cambio (335 s / 310 s).

## 2026-09-01 — El regulador de ritmo estaba mal calibrado: +16 % de fotogramas con parallel-rdp

`kPaceSlack` (`KESTREL_PACESLACK`, `src/core/memory.cpp`) llevaba en 256 K desde el
2026-08-26, y su propio comentario avisa de que «el óptimo se MUEVE con la velocidad del
hilo de CPU». Este ciclo lo aceleró tres veces (fetch fast-path, MUL.S sin MXCSR, los
barajados del RSP en línea), así que tocaba rebarrer.

**Trampa de medida encontrada de paso** (y documentada en `PERF-CPU.md`): el «% de tiempo
real» NO sirve para calibrar esto. Su numerador son campos VI emitidos, y aflojar el freno
los infla sin hacer más trabajo — el guest quema ciclos emulados girando a la espera del
RCP. Con SoftRDP, 256 K → 1 M sube el «%» de 537 % a 647 % mientras la pared por 300
intercambios se queda en 8,06 → 7,93 s, o sea nada. El primer barrido de esta sesión se
tragó ese +20 % fantasma antes de cazarlo.

Con la métrica sana (pared por 300 intercambios de buffer = fotogramas de juego, min de 3
pasadas):

| holgura | prdp-jit | int/s | campos/int | threaded-jit |
|---------|----------|-------|------------|--------------|
| 256 K   | 4,40 s   | 68,2  | 2,73 | 8,06 s |
| 384 K   | 4,09 s   | 73,3  | 2,80 | — |
| 512 K   | 3,89 s   | 77,1  | 3,12 | 8,03 s |
| 768 K   | 3,85 s   | 77,9  | 3,20 | — |
| 1 M     | 3,80 s   | 78,9  | 3,24 | 7,93 s |

Codo en 512 K, y la ganancia real es **de parallel-rdp: +16 % de fotogramas de juego por
segundo**; SoftRDP sale plano dentro del ruido. El despeñadero de 512 K que motivó el
default viejo ha desaparecido, porque entonces el hilo de CPU competía por el núcleo del
worker y desde el arreglo de `rdpSubmit` (38 K despertares/s) ya no.

Y la fidelidad va en la misma dirección, no en contra: campos VI por intercambio con
**lockstep de oráculo (4,09)**, prdp-jit da 2,73 → 3,24 al aflojar, o sea todos por debajo
del oráculo y la holgura larga es la que más se le acerca. Sin canje. Default nuevo **1 M**,
con meseta ancha a ambos lados.

Gates: 14/14 + prdp 3/3, `regress=0`, md5 sin cambio (el regulador solo decide *cuándo*
duerme el hilo de CPU; el estado del guest no lo toca).


## 2026-09-01 — JIT de CPU: fin del «líder no compilable» (614 k → 25 k entradas/ventana)

Un bloque JIT corta en la primera op que no sabe emitir. Si esa op es la PRIMERA, el bloque
sale con `nOps == 0`, el fallo se memoiza y **ese PC cae al intérprete para siempre**. Con
`KESTREL_JIT_STATS=1` se cuenta por opcode: en SM64 (300 intercambios, ventana de 4,19 M de
entradas al conductor) eran ~614 k — BEQ 322 k, COP0 179 k, SPECIAL 82 k, BNE 31 k.

Cinco arreglos, todos semántica de HW genuina (detalle en `PERF-CPU.md` §15):

1. **Ranura de retardo con ALU-que-atrapa o MFC0.** `compileDelay` no probaba `emitTrapAlu`
   ni `emitCop0`. Ambas emiten su bail ANTES de escribir el destino, así que el bail puede
   apuntar al SALTO y el intérprete re-ejecuta salto + ranura con la semántica de excepción
   en ranura (EPC = el salto, `Cause.BD` = 1). El enlace de JAL/JALR es idempotente.
2. **Cruzar la página 4K, solo desde ckseg0**, donde VA→PA es un desplazamiento fijo y la
   contigüidad está garantizada. El bloque se marca `crossPage` y el despacho lo **rechaza si
   el mismo phys llega por TLB**; la caché negativa guarda también la ruta. Esto era la causa
   real de los 353 k de BEQ/BNE: salto en la última palabra de la página. `KESTREL_JIT_NOXPAGE`.
3. **MTC0/ERET/TLBR/TLBWI/TLBP como op TERMINAL** (cierran el bloque, el conductor re-muestrea
   interrupciones). Fuera **Count, Compare, Random, Wired y TLBWR**: el bloque adelanta Count y
   Random de golpe al salir, y ese sumando machacaría el valor recién escrito. n64-systemtest
   cazó el desfase exacto al no excluir Wired: *«Random, 1 instruction after setting Wired = 0»*,
   esperaba `0x1f`, salía `0x1e`.
4. **MFC0 Count dentro del bloque**: el atraso es exacto y conocido — durante la op `idx` el
   valor visible es `entrada + idx`, así que se emite `cop0[Count] + idx`, bit a bit lo del
   intérprete. La frontera `Count == Compare` no cabe dentro del bloque (guarda `DR_TIMER`).
   **Cause sigue fuera**: sus IP2/IP7 solo se refrescan al entrar, leerlo dentro expondría el
   sesgo de muestreo del JIT al guest.
5. **ALU de 64 bits (`emitAlu64`)** — DADDU/DSUBU/DADDIU y los desplazamientos dobles — bajo
   guardia de modo kernel en runtime (`KSU == 0`), que reproduce `CPU::reserved64` exacto:
   fuera de kernel sale por el bail sin tocar nada y el intérprete levanta la RI. El idioma de
   SGI para la mitad alta de un doble (`dsll32` + `dsra32`) valía él solo 54 k entradas.
   `KESTREL_JIT_NOALU64`.

Resultado en la misma ventana: **`[compfail] OP10=25301`** y nada más — solo MFC0 Cause, dejado
a propósito. `ops/entrada` 333 → **445**, `avgK` 10,25, `cover` 1000,8 %.

En pared **SM64 no se mueve** (threaded-jit 7,96 → 7,89 s; prdp-jit 3,84 → 3,81 s por 300
intercambios): con SoftRDP o parallel-rdp el palo largo es el RCP, no el hilo de CPU. En carga
CPU-pura sí: n64-systemtest a 1500 M de instrucciones, 8,95–9,04 → 8,83–8,94 s (≈ 2 %) sumando
los dos bisectores. Lo que importa no es ese 2 %, es que el intérprete deje de comerse 590 k
entradas por ventana — que es justo lo que estrangula a un juego CPU-bound como PD.

Gates: 14/14 + prdp 3/3, `regress=0`, md5 sin cambio (sm64 `466282775dbd0ac084946558a1c30771`,
prdp `b5521b24d8fc280fbf102df22d7d30cb`). `gate_all` 339 s, `gate_prdp` 289 s.

## 2026-09-01 — SoftRDP: el palo largo del build por defecto, −28 % de pared

`KESTREL_HEARTBEAT=1` deja claro quién manda sin parallel-rdp: **rdp 89 % de ocupación, rsp 58 %,
cpuWait 0 %**. Cinco pasos sobre el rasterizador software, medidos con pared para 300 intercambios de
buffer (SM64, `threaded-jit`, mínimo de 3 pasadas — el "% de tiempo real" no sirve, sube cuando el
emulador va peor):

1. **`getenv` y `lround` fuera del camino caliente (17,3 % del hilo).** `if(std::getenv("KESTREL_TRIDBG"))`
   se evaluaba **por triángulo** (8,2 %); `std::lround` no se puede alinear porque devuelve `long` y
   arrastra errno/dominio de la CRT (6,7 %) — sustituida por `ceil/floor` (que sí bajan a `roundsd`),
   bit a bit idéntica en el rango del rasterizador. **7,89 → 6,50 s.**
2. **Pliegue del tile una vez, no por toma.** `foldOf(tile) -> TexFold` + `texelAt(fold, s, t)`:
   shift/máscara/clamp/mirror/base/paleta dejan de recalcularse en cada una de las 3-4 tomas del
   filtro. **6,50 → 6,40 s.**
3. **Formato especializado.** `template<u32 K> texelK/filterK` con lista-macro `KEST_TEXKINDS`; el
   `switch` de formato sale del bucle de tomas. Trampa medida: clang **no alineaba** `texelK<5>`
   (RGBA16, 35 % del perfil) hasta ponerle `[[gnu::always_inline]]`. **6,40 → 6,30 s.**
4. **Invariantes de primitiva fuera del bucle de píxeles**: tile, tipo de ciclo y bit de
   alpha-compare no cambian dentro de un triángulo. **6,30 → 6,20 s.**
5. **Plan del combinador.** Los ocho selectores son constantes hasta el siguiente `SET_COMBINE`:
   `buildCombPlan()` los traduce una vez a filas de tabla y el camino por píxel materializa sólo las
   filas que hacen falta. El 13 % del hilo era `switch` de despacho puro. **6,20 → 5,68 s.**

Dos decisiones de corrección dentro del punto 5, no de velocidad: la llave del plan es
`(combine_hi, combine_lo, cycleType())` —no una bandera de suciedad, que un savestate o una escritura
por MCP dejarían rancia—, y si un ciclo **que se ejecuta** selecciona NOISE se cae a
`combineColorSlow`, porque NOISE consume `std::rand()` y el orden de consumo es observable.

**Gates:** 14/14 + prdp 3/3, `regress=0 improve=0 new=0`, krom `mean_exact` 88,71 / 89,26 idénticos al
baseline, md5 de SM64 sin cambio. Detalle completo en `docs/PERF-CPU.md` § 16.

Perfil resultante (ya sin desperdicio puro): `run` 25,6 % · `sampleTexFold` 23,1 % ·
`combineColor` 23,8 % · `putPixel` 9,3 % · `blendPixel` 7,0 % · `loadTile` 7,0 %.

## 2026-09-01 — SoftRDP tanda 2: combinador en SSE4.1, −37,5 % acumulado

Sigue al apunte anterior, mismo método de medida (pared para 300 intercambios de buffer, SM64,
`threaded-jit`, mínimo de 3):

- **Plan del blender.** Los muxes P/A/M/B, IM_RD, FORCE_BLEND, AA_EN y el modo de dither se
  redescodificaban por píxel desde `other_lo`/`other_hi`, y `blendPixel` llamaba a `cycleType()` tres
  veces. Plan con llave `(other_hi, other_lo)`, como el del combinador.
- **El test de scissor iba tres veces por píxel** (`coverPixel → blendPixel → putPixel`). `storePixel`
  (escritura sola, `always_inline`) para los que ya entraron por el test; de paso se alinea dentro de
  `blendPixel`.
- **`loadTile` copiaba byte a byte con dos comprobaciones de límite por byte** (7 % del hilo). Las filas
  son contiguas en origen y destino → `memcpy`, recortando la cuenta una vez: mismo prefijo exacto,
  porque los dos límites son monótonos.
- **Combinador en SSE4.1.** Era el 38 % del hilo. Los cuatro canales corren la misma ecuación entera →
  un vector de 4×int32; el carril de alpha se trae de su propia fila con `_mm_blend_epi16(...,0xC0)`.
  Aritmética entera pura, valores idénticos; el escalar queda como referencia y como camino de NOISE.
  **−9,9 %**, y el combinador baja al 19 %.
- **La división del blender a multiplicador mágico.** `sum` ∈ 1..15 y numerador de 11 bits por
  construcción, así que `n/d == (n * ceil(2^16/d)) >> 16` exacto (comprobado exhaustivamente).
  Neutro en SM64 —sus píxeles se van por los atajos— pero paga en las roms que usan el divisor.
- **Lectura de framebuffer elidida.** El blender llegaba a sus dos atajos *después* de leer el
  framebuffer, y esos atajos no usan el color de memoria salvo que P sea CLR_MEM. **−2,5 %**.

Pared 7,89 → **4,93 s** entre las dos tandas (**−37,5 %**), md5 de SM64 sin cambio en cada paso.
Detalle en `docs/PERF-CPU.md` § 17.

### SoftRDP tanda 3: interpolación en SSE y el pliegue de coordenadas compartido (−43,5 % acumulado)

- **Sombra y S/T por escanlínea en SSE.** Ocho interpolaciones `double` escalares por píxel (RGBA +
  S/T) pasan a tres multiplicaciones vectoriales `__m128d`. Anfitrión sin FMA → mismo bit. El primer
  intento perdió tiempo por rebotar el vector en memoria; empaquetando con `_mm_shuffle_epi8`,
  **−1,4 %**.
- **Filtro de 3 tomas en SSE.** Los cuatro canales comparten pesos, `>>5` y clamp → un `__m128i`.
  **−1,7 %**.
- **Pliegue/lectura separados.** `texelK` se parte en `foldCoord` (SHIFT + clamp/mirror/mask) y
  `fetchK<K>` (lectura + decodificación). El filtro de 3 tomas sólo toca cuatro coordenadas
  distintas (`s0`, `s0+1`, `t0`, `t0+1`), así que pliega cuatro veces en vez de seis. El pliegue es
  puro → compartirlo no puede cambiar un texel. **−6,5 %**, el mayor salto de la tanda.

Pared 7,89 → **4,46 s** en tres tandas (**−43,5 %**), md5 de SM64 idéntico en cada paso.
`sampleTexFold` vuelve a ser el líder (39 %) por trabajo real, no por desperdicio.
Detalle en `docs/PERF-CPU.md` § 18.

### SoftRDP tanda 4: el techo del hilo del RDP (pared sin cambio, y por qué)

Primera tanda que **no mueve la pared**, y el resultado negativo es el hallazgo. Matriz de
sensibilidad (SM64 / 300 intercambios, hilos + JIT, mínimo de tres):

| configuración | pared |
|---|---|
| línea base | **4,46 s** |
| `KESTREL_NORASTER=1` | 3,11 s |
| `KESTREL_JIT=0` | 24,34 s |
| `KESTREL_NOVIDEO=1` | sin cambio |

Ocupación: `rdp 82 % · rsp 57 % · cpuWait 0 % · pace 0 %`. O sea: el rasterizado son ~1,35 s de
los 4,46 y el hilo del RDP es **el único en el camino crítico**; CPU y RSP tienen holgura, así que
el trabajo que se les quite no se ve. Con un suelo de ruido de ±1,5 %, cualquier mejora que valga
el 1-2 % del hilo del RDP es inmedible de una en una.

Se quedan cuatro cambios exactos y estrictamente menos trabajo, todos dentro del ruido:
`stFixed` (las dos coordenadas a punto fijo en un `cvttpd2dq`), filtro de textura a carriles de
16 bits (`pmullw` = 1 µop vs 6 de `pmulld`, mismo entero por rango acotado), pliegue rápido por
tile (sin SHIFT + con mask + sin clamp/mirror → un AND) y `MFC0` del RSP directo al decodificador
de MMIO (`Memory::rcpReg32`, saltando el recorrido completo de regiones de `resolve` — era el 32 %
del hilo del RSP).

Se revierte uno: la granularidad de `rcpPace`. Neutro con y sin rasterizado, y cambiaba la
heurística de un regulador a cambio de nada.

Siguientes palancas reales, por tamaño: `parallel-rdp` por defecto (se lleva los 1,35 s enteros,
pero es política de build), enlace directo de bloques del JIT (14,4 % del hilo de CPU) y FPU del
JIT en línea (13 %). Detalle en `docs/PERF-CPU.md` § 19.

## 2026-09-02 — el audio entrecortado era el DAC del AI, no el sumidero del host

Sintoma del usuario: "noto el audio entrecortado". Lo primero fue medirlo, porque "se oye mal"
no distingue entre el emulador que produce de menos (hueco = silencio) y el que produce de mas
(descarte = latencia). `KESTREL_AUDIOSTAT=1` imprime al cerrar cuantas muestras se empujaron,
cuantas se sirvieron, cuantas salieron de relleno y cuantas se tiraron, mas el minimo y el
maximo del anillo.

SM64, 600 intercambios de buffer con el limitador puesto (`KESTREL_THROTTLE=1`, que es como lo
oye el usuario), antes:

```
[audio] rate=32006 empujadas=1072864 servidas=1072704 silencio=350656 (24.63%) descartadas=0
[audio] recargas=1390 cortas=394 anillo min=0 max=4864 de 22050 muestras
```

Una de cada cuatro muestras que sonaban era relleno. Y el anillo nunca pasaba de 4864 de 22050:
no es que el sumidero fuera lento, es que **no le llegaba audio**. Las cuentas lo cierran: 22.4 s
de tiempo de guest (1340 campos a 59.94 Hz) produjeron 16.76 s de audio, o sea el 75%.

Raiz: `Memory::aiTick` drenaba la FIFO del AI **por campos de video**, un bufer como mucho por
campo, y tiraba el credito sobrante. El AI real no funciona asi: es un DAC que consume 4 bytes
(16 bits estereo) cada 1/rate segundos, continuamente, con rate = vid_clock/(dacrate+1). Si el
juego encola bufers mas cortos que un campo caben VARIOS por campo; si los encola largos, uno
tarda varios campos. SM64 los encola a ~0.75 campos, asi que el limite de "uno por campo" le
drenaba la FIFO al 75% del ritmo real, el driver de audio se quedaba bloqueado en FIFO_FULL y
generaba justo ese 75% del audio. El emulador iba al 100%; el que iba al 75% era el reloj del
audio del guest.

Arreglo (semantica de HW, no ajuste): el credito se acumula en el mismo reloj que todo lo demas
del emulador -- instrucciones retiradas -- y se drenan tantos bufers como quepan en el tiempo
transcurrido:

```cpp
u64 delta = retiredNow - rcp.aiLastRetired;          // tiempo de guest desde la ultima vez
if(delta > viFieldInsns * 4) delta = viFieldInsns * 4;   // arranque/savestate no vacian la FIFO
u32 rate = rcp.ai_dacrate ? (48'681'812u / (rcp.ai_dacrate + 1)) : 32'000u;
u64 den  = viFieldInsns * (u64)viFieldHzMilli;       // instrucciones por segundo x1000
rcp.aiAcc += delta * ((u64)rate * 4ull * 1000ull);
u64 bytes = rcp.aiAcc / den;  rcp.aiAcc -= bytes * den;   // el resto NO se tira
while(bytes && rcp.ai_fifo_count) { ... pop, raiseIntr(MI_AI), siguiente ... }
```

`aiTick` sale ademas de dentro del `if(fieldClose)`: se llama en cada subtramo, que es donde
`viTick` ya recibe el contador de instrucciones. El acumulador es entero (unidades de
byte*instruccion) para que el resultado sea bit-identico entre lockstep y threaded, y entra en
el savestate (version 2 -> 3).

Con eso, la misma medida:

```
[audio] rate=32006 empujadas=1416192 servidas=1414880 silencio=5408 (0.38%) descartadas=0
[audio] recargas=1387 cortas=6 anillo min=0 max=4192 de 22050 muestras
```

24.63% de relleno -> 0.38%, y las 1416192 muestras empujadas son 22.1 s de audio para 22.4 s de
guest, o sea el reloj del audio ya va a la par del de video.

Dos remates en el sumidero (`src/audio/audio.cpp`), que valen para cualquier juego:
- **Cebado**: el hilo alimentador no manda el primer bufer hasta que el anillo tiene dos bufers
  de dispositivo. Arrancar con el anillo vacio regala el arranque en silencio y esa desventaja
  no se recupera nunca, porque el hueco se rellena con ceros en vez de esperar. Tras un hueco se
  vuelve a cebar, para reconstruir el colchon en lugar de encadenar hipidos.
- **Histeresis de tasa**: `init()` reabria el dispositivo con CUALQUIER cambio de dacrate, y
  reabrir corta el sonido. Por debajo del 1% de diferencia el tono no se distingue y el corte si,
  asi que se sigue tocando con el dispositivo ya abierto.

## 2026-09-02 — parallel-rdp pasa a ser el build por defecto, y el paquete deja de ir por detras

### El rasterizador ya no es una opcion de compilacion escondida

La tanda 4 del SoftRDP cerro con el hilo del RDP como unico palo largo (ocupacion 82 %, ~1,35 s
de los 4,46 s de pared) y con la unica palanca capaz de llevarse esos 1,35 s enteros anotada como
«politica de build»: `parallel-rdp`. Se ejecuta esa politica.

- `CMakeLists.txt`: `KESTREL_PRDP` pasa a **ON** por defecto. `build/` sigue existiendo como
  oraculo determinista compilandolo con `-DKESTREL_PRDP=OFF`, que es lo que hace `gate_all.sh`.
- `src/vrdp/vrdp.cpp`: el valor por defecto en tiempo de ejecucion se invierte. `KESTREL_PRDP=0`
  fuerza el rasterizador en CPU; si Vulkan no se puede usar (sin driver, sin cola, sin dispositivo)
  se cae solo al SoftRDP en vez de morir. Un emulador que no arranca en una maquina sin Vulkan no
  es un emulador mas rapido, es uno roto.
- `scripts/validate.py`: los modos software pasan `KESTREL_PRDP=0` explicito en vez de confiar en
  el valor por defecto, que ya no es el suyo. Con el arreglo del `== "1"` en la comparacion de
  linea base, el oraculo sigue siendo bit a bit el mismo: md5 de SM64 `466282775dbd0ac084946558a1c30771`
  en los siete modos software, `b5521b24d8fc280fbf102df22d7d30cb` con parallel-rdp.

### El MMIO del RSP, por el decodificador y no por el mapa de regiones

La tanda 4 metio `MFC0` del RSP directo a `Memory::rcpReg32`. Faltaba la mitad simetrica:
`Rsp::mtc0` hacia el recorrido completo de `resolve` para cada escritura. Ahora va por
`Memory::rcpRegWrite32`, el mismo decodificador. Era el 32 % del hilo del RSP entre las dos.

### El freno y el permiso, de dos lecturas cruzadas a una

`rcpPace` (frena la CPU si adelanta al RSP) y `paceAllowance` (cuantas ops de CPU quedan antes de
volver a preguntar) salian de los **mismos dos valores**: `rspBusy` y `rsp.cyclesRun`. Los dos
viven en lineas que el worker del RSP reescribe sin parar, asi que leerlos es un fallo de cache
compartida, no una lectura local — y se pagaba **dos veces por vuelta al trampolin**. `rcpPace`
devuelve ahora el permiso calculado con lo que ya tenia cargado; `paceAllowance` desaparece y en
su sitio queda `paceGrant(ahead, allow)`, que no relee nada. Estrictamente menos trabajo cruzado,
misma heuristica.

### ADD.S / SUB.S sin MXCSR, cuando los exponentes estan cerca

Mismo truco que MUL.S (§ 17), pero **condicionado**: `a+b` en `double` es exacto cuando los dos
exponentes estan cerca — el resultado exacto ocupa `|ea-eb|+25` bits de mantisa, luego con
`|ea-eb| <= 28` cabe en los 53 del doble — y entonces un unico redondeo a simple da el bit del
guest y el Inexact sale de comparar. Un cero cuenta como «cerca» de cualquier cosa: sumar cero es
exacto siempre. Cuando los exponentes se separan mas, el doble **tambien** redondea, la comparacion
mentiria, y se vuelve al MXCSR. Es el caso raro: el codigo de juego suma magnitudes parecidas.

Para poder afirmarlo se anade `jitCop1AluChk`, oraculo diferencial hermano de los de CVT y CMP:
con `KESTREL_FPORACLE` puesto ejecuta el camino rapido, rebobina `fpr[fd]`/`fcr31` y repite por el
interprete, comparando resultado, registro y banderas. **6,3 M comparaciones, cero discrepancias.**
Pared SM64/300 intercambios con parallel-rdp: A/B en la misma sesion **3,852 s sin -> 3,820 s con**.

### El paquete iba por detras del codigo (esto es lo que se rompio de verdad)

Las dos baterias recompilan `build/` y `build-prdp/`. El arbol **estatico** — el unico `.exe` que
arranca fuera de MSYS2, porque lleva libc++ y GLFW dentro — no lo recompila nadie. Resultado: el
`dist/` y el instalador se quedaron en el 2026-08-28 mientras el codigo seguia, y lo que se probaba
desde el lanzador no era el emulador actual.

Se cierra con `scripts/pack.sh`, un solo comando: mata cualquier `kestrel64.exe` vivo (Windows no
deja reenlazar un fichero abierto), configura `build-prdp-static` si falta, compila, llama a
`scripts/dist.sh` (que ademas congela el lanzador con PyInstaller y hace el zip portable) y compila
el instalador con Inno Setup. La version sale de `kVersion` en `src/core/system.hpp` y se le pasa a
`ISCC` con `/DAppVer=`, para que no haya una segunda copia en el `.iss` que se quede vieja; el `.iss`
la deja como respaldo para quien lo invoque a mano. Dos detalles de entorno que costaron un intento
cada uno: Inno Setup esta instalado como **7**, no como 6 (por eso `pack.sh` busca en vez de fijar la
ruta), y MSYS2 traduce a ruta de Windows cualquier argumento que empiece por `/`, asi que `/DAppVer=`
llegaba a ISCC como un segundo nombre de script — se excluye con `MSYS2_ARG_CONV_EXCL="/D"`.

## 2026-09-02 — ITC: los saltos indirectos ya no salen del código generado

El enlace de bloques del JIT sólo sabe atar destinos **estáticos**. `JR`/`JALR` — o sea, el
retorno de toda función del guest — salían siempre por el despachador, y el trampolín se llevaba
el 14,4 % del hilo de CPU.

Ahora hay una **caché de destinos indirectos** (ITC): tabla de correspondencia directa VA →
`linkEntry`, 4096 entradas de 16 B (64 KB), índice `(va >> 2) & 4095`. La sonda va emitida dentro
del bloque, justo antes de la salida lenta: índice, comparar el VA guardado, y si acierta
`jmp qword [rdx+8]` sin desmontar el marco. Fallo = cuatro instrucciones y un salto no tomado.

Sólo se arma con las mismas condiciones que el enlace (`g_jitLink && !g_jitDiffAny && ck0Entry`),
es decir sólo ckseg0: sin TLB la traducción es fija, así que ninguna entrada puede quedar
apuntando a otro código. Se limpia entera en `clear()`, en `unlinkTo(phys)` (SMC) y en
`unlinkAll()` (invalidación de I-caché), esta última **antes** del corto-circuito por `anyLinked`.

**Medido** (SM64, 200 intercambios, threaded-jit, mínimo de 3, tres tandas): **3,11–3,13 s** con
ITC vs **3,19–3,20 s** con `KESTREL_JIT_NOITC=1` → **≈2,5 % de pared**, distribuciones sin
solaparse. md5 de SM64 idéntico en jit y threaded-jit, `systemtest[jit]` 0/3721, los dos portones
verdes. Detalle en `docs/PERF-CPU.md` §20.

### Afinado de la ITC (2026-09-02, mismo día)

Tres ajustes medidos encima de la ITC: índice mezclado `((va ^ (va>>12))>>2) & mask` contra los
fallos por conflicto de una tabla directa (+2,5 % en despachos), bandera `itcAny` para no barrer
la tabla en los 1549 barridos de I-caché por tanda, y tamaño ajustable `KESTREL_JIT_ITCBITS` con
nuevo defecto **14 bits** (16384 entradas, 256 KB), elegido por A/B de pared: 12 → 2,439 s,
13 → 2,451 s, **14 → 2,418 s**, 16 → 2,515 s. Retirado el atajo inseguro `KESTREL_JIT_NOINVAL`.

Diagnóstico que queda anotado: el permiso de cadena concedido es **siempre** el tope de 4096 ops
(`[permiso] tope=3,1 M`) pero sólo se ejecutan ~605 ops (12-13 bloques) por entrada al driver.
Ni el desenlace por barrido de I-caché ni el aliasing de la tabla lo explican (los dos medidos,
+2 % cada uno). Candidato vivo: la ITC sólo la rellena el driver, así que un bloque al que sólo
se llega por cadena nunca recibe entrada — es cobertura, no conflicto. Detalle en
`docs/PERF-CPU.md` §20.4-20.5.

Portones: gate_all 355 s, gate_prdp 298 s, ambos verdes, `nodump=0` en los dos krom.

## 2026-09-02 — Perfect Dark: donde se para exactamente, y por que no es una regresion

> **SUPERADA por la seccion "RAIZ del cuelgue de Perfect Dark" mas abajo.** El diagnostico
> de aqui (un solo SYNC_FULL, no se vuelve a mandar trabajo al RDP) era correcto como
> observacion pero no llegaba a la causa: el trabajo SI se mandaba, kestrel lo tiraba por
> llegar con el RDP congelado. Se deja por el metodo, no por la conclusion.

El usuario pidio arrancar Perfect Dark y ver si ya funciona. **No funciona todavia**: arranca,
abre ventana, pinta la pantalla de copyright de Rare (capturada, 576x240, 47 colores distintos)
y ahi se queda. Esto es lo que se ha medido, para no volver a empezar de cero.

### No es una regresion de este trabajo

Se construyo un binario de referencia en un worktree del commit `0f6634f` (anterior a toda la
tanda de optimizaciones de esta sesion) y se corrio el mismo ROM con el mismo entorno:

```
actual  : 400 swaps, 2784 campos VI, 1 RDP syncs, 2177M insns, [statehash] 71b8f8a731083f52
0f6634f : 400 swaps, 2784 campos VI, 1 RDP syncs, 2177M insns, [statehash] 71b8f8a731083f52
```

Hash de estado y cuenta de instrucciones **identicos al bit**. El paron es anterior, y ninguna
de las optimizaciones de esta sesion lo ha causado ni lo ha empeorado.

El dynarec tampoco diverge: interprete y JIT dan el mismo `[statehash]` y la misma cuenta de
instrucciones retiradas con `KESTREL_THREADS=0`.

### El 54,8 % de CPU en `0x70001930` **no** es un panico

El perfilador colocaba mas de la mitad de las muestras en un bucket de 16 bytes en el fisico
`0x1930`, que desensamblado es `sw a0,0(sp)` seguido de `beq zero,zero,.` (`1000ffff`). Leyendo
la RDRAM viva (no el ROM: de `0x1050` en adelante el ROM lleva `libzip` comprimido y el
desensamblado del ROM ahi es basura) y cruzandolo con `src/lib/boot.c` del decomp, esa funcion
es `idleproc`:

```c
static void idleproc(void *data)
{
	while (true);
}
```

O sea, el **hilo idle**. Que se lleve la mitad de la CPU solo significa que el juego no tiene
nada que hacer. El sintoma real es otro.

### El estado real: todo el mundo esperando

El escaner de hilos (`KESTREL_THREADSCAN=1`) ya reconoce hilos de juegos con TLB y lee las
OSThread de forma **coherente** con la D-cache; antes no veia ninguno en PD. Con eso:

```
thr id=1  pri=0   RUNNING  pc=70001938                      <- idle
thr id=3  pri=10  WAITING  mq=8008db30 (0 de 32)            <- MAIN,  g_SchedMesgQueue
thr id=2  pri=30  WAITING  mq=8008dc10 (0 de 8)             <- SCHED, cola de interrupciones
thr id=4  pri=20  WAITING  mq=80091810 (0 de 8)             <- AUDIO
thr id=6  pri=11  WAITING  mq=8008faa8 (0 de 10)            <- RESET
thr id=5  pri=40  WAITING  mq=80094ab0 (0 de 1)             <- FAULT
thr id=0  pri=254 WAITING  mq=80090230 (0 de 5)             <- vimgr (libultra)
thr id=0  pri=150 WAITING  mq=80099a00 (0 de 64)            <- pimgr (libultra)
```

(prioridades segun `THREADPRI_*` de `include/constants.h` del decomp).

La cadena de despertar es: interrupcion VI -> `send_mesg(OS_EVENT_VI)` -> vimgr -> retrace a los
clientes -> `osSched` -> `g_SchedMesgQueue` -> hilo MAIN. Las interrupciones VI **si** llegan y
**si** se reconocen: `KESTREL_VILOG=1` cuenta 449 escrituras de `VI_CURRENT` (el ACK que hace
`exceptasm.s` justo antes de `send_mesg 0x38`) en 520 campos. Y `mi_intr=00` al final confirma
que nada queda pendiente sin atender.

Con las colas vacias no se puede distinguir «nunca se envio» de «se envio y se consumio», asi
que el siguiente paso es instrumentar `send_mesg`/`osRecvMesg` por direccion, no seguir mirando
el estado final.

### Lo demas que se sabe

- RCP parado y limpio: `sp_status=00000203` (HALT|BROKE|SIG2 = tarea terminada), `rspRun=0`,
  `dpc_status=00000000`. Solo **1 RDP sync** en 400 swaps: despues del primer cuadro no se
  vuelve a mandar trabajo al RDP.
- `[exchist] Int(0)=11071 CpU(11)=4`. Los dos **AdEL** que salian antes eran **falsa alarma
  auto-infligida**: los provocaba el propio volcado de hilos del emulador. Su lambda `rd`
  llamaba a `read32()`, que lanza la excepcion de verdad -- `takeException` ya ha escrito
  EPC/Cause/BadVAddr para cuando el volcado vuelve a poner `memAbort=false` --, y el bucle
  que sondea las dos bases (`0x80000000` y `0x70000000`) fallaba a proposito en una de ellas.
  `badv` coincidia bit a bit con `base+0x463e4` y `base+0x463f0`, las dos direcciones del
  walker. Arreglado: la lectura va por `probing=true` (translate sin efectos secundarios,
  `~0` si no traduce) + `peekPhysCoherent`. `[exchist]` queda limpio y el `[statehash]` no
  cambia. Ademas era un bug de verdad: el volcado corrompia EPC/Cause/BadVAddr del guest.
- La Expansion Pak esta puesta (`RDRAM_SIZE_EXPANDED`, 8 MB) y `osMemSize` en `0x318` lleva el
  tamano real, asi que no es el chequeo de memoria de PD.
- El apano del CIC-6105 (`*(0xA00002E8) = 0xC86E2000`) sigue haciendo falta mientras el IPL3 LLE
  no este; sin el PD no pasa del cargador.

### Herramientas arregladas por el camino

- `KESTREL_THREADSCAN` leia la RDRAM cruda: el estado de las OSThread salia de hace varios
  cambios de contexto (aparecian dos hilos en RUNNING a la vez). Ahora lee por
  `peekPhysCoherent`, o sea a traves de la D-cache write-back de la CPU.
- El mismo escaner exigia punteros y PC guardados en KSEG0, asi que era ciego justo en los
  juegos con TLB, y descartaba `id == 0`, que es como se registran los hilos que crea la propia
  libultra (vimgr, pimgr) — los dos primeros eslabones de la cadena de retrace.
- El servidor de telemetria escuchaba con `listen(sock, 1)`. Atiende a un cliente cada vez, asi
  que una orden larga (`cpu.run_until` con timeout grande) bloquea el unico hilo y **rechaza**
  las conexiones siguientes: parece que el emulador se ha caido cuando solo esta ocupado.
  Backlog a 8: el que llega espera turno.

## 2026-09-02 — RAÍZ del cuelgue de Perfect Dark: el RDP congelado perdía el FIFO

Perfect Dark llevaba desde el principio pintando la pantalla de copyright de Rare y no pasando
de ahí. El síntoma que se veía por fuera era desconcertante: la máquina **no** estaba
bloqueada. Audio sonando, VI generando campos, SI/PI/AI/SP con sus interrupciones subiendo y
el guest reconociéndolas todas… y **una sola interrupción DP en 68 segundos de tiempo de
guest**. Sólo el camino gráfico estaba muerto.

### Cómo se llegó

El dato que rompió el caso salió de `KESTREL_RSPTRACE`, ampliado con un volcado al **final** de
cada tarea del RSP (PC de BREAK, ciclos, cabecera OSTask, ventana DPC). Con él la traza queda
así:

```
KICK #1 type=1 (gfx) dl=0005d968  → END pc=0x7bc ciclos=1863 → 17 spans RDP → DP intr #1
KICK #2 type=1 (gfx) dl=0005d968  → END pc=0x7bc ciclos=1867 → CERO spans RDP → sin DP
KICK #3..∞  type=2 (audio) para siempre
```

Las dos tareas gráficas son **idénticas**: mismo microcódigo, misma display list, mismo PC
final, prácticamente los mismos ciclos. La primera rasteriza; la segunda no produce ni un
píxel. Y al acabar la segunda quedaban 128 bytes de comandos RDP colgados entre
`DPC_CURRENT` y `DPC_END`.

Instrumentando **cada escritura a los registros DPC** (`KESTREL_DPSYNCLOG`, ahora también
imprime `[dpwr]`) aparece la secuencia exacta:

```
END #1
[dpwr] reg=0c v=00000008 st=00000000   <- SET_FREEZE  (DPC_STATUS bit 3) -> st=0x02
KICK #2
[dpwr] reg=04 v=0075e1a8 st=00000402   <- DPC_END ... con FREEZE puesto
[dpwr] reg=04 ... x15    st=00000002      128 bytes de comandos, incluido el SYNC_FULL
END #2
[dpwr] reg=0c v=00000004 st=00000002   <- CLEAR_FREEZE, DESPUÉS de todo
```

### El bug

En hardware, congelar el RDP **para** el procesador de comandos pero no descarta nada: los
comandos siguen en el FIFO y, al limpiar FREEZE, el RDP **reanuda desde `DPC_CURRENT` hasta
`DPC_END`**. kestrel implementaba la mitad buena (`if(!frozen)` alrededor del arranque en la
escritura de `DPC_END`) y se dejaba la otra: **nadie volvía a arrancar el FIFO al descongelar**.
Todo `DPC_END` que llegase congelado se perdía para siempre.

El efecto en cascada explica cada síntoma observado:

- sin `SYNC_FULL` retirado no hay interrupción DP;
- sin DP, `__scHandleRDP` de libultra no corre y el planificador da el RDP por ocupado
  eternamente: no despacha otra tarea gráfica ni manda `OS_SC_DONE_MSG`;
- MAIN se queda clavado en el bucle de 6 retrazas del copyright;
- el audio sigue porque va por su propia lista de tareas del RSP;
- y **SI se congela** (569 transacciones joybus y ni una más) porque `joysTick()` cuelga del
  mismo camino — de ahí también que el mando "no respondiera".

### El arreglo

`Memory::dpcAdvance()` (nuevo, `src/core/memory.cpp`) concentra el arranque del procesador de
comandos: consume de `dpc_submitted` a `dpc_end`, marca `START_GCLK|PIPE_BUSY` y encola el
trabajo (worker en threaded, síncrono en lockstep). Se llama desde dos sitios:

1. la escritura de `DPC_END`, como siempre;
2. **al limpiar FREEZE** en `DPC_STATUS`, si quedaba algo pendiente (`dpc_submitted != dpc_end`).

Es semántica genuina del hardware, no un apaño para PD: cualquier juego que congele el RDP
mientras reprograma tenía exactamente el mismo agujero. La contabilidad de `dpc_submitted`
(vista del productor) ya era la correcta — sólo faltaba la reanudación.

Resultado: PD encadena tareas gráficas sin parar, una interrupción DP por cuadro, completa las
6 retrazas del copyright, intercambia búferes (origin alternando) y sigue cargando desde el
cartucho. El cuelgue de años era esto.

### Dos hipótesis descartadas por el camino (con evidencia)

- **Expansion Pak**: kestrel siempre da 8 MB (`RDRAM_SIZE_EXPANDED`, `reset(expansionPak=true)`)
  y escribe `osMemSize = 0x800000`. PD ni siquiera lee `0x80000318`: su `osGetMemSize()`
  **sondea** RDRAM en `0xA0000000 + size` de 4 a 8 MB, y el sondeo pasa. Con arranque HLE PD
  toma **cero** excepciones TLBL, o sea el camino de mapeo estático (8 MB), y `mainInit`
  hardcodea `K0BASE + 8 MB`. El framebuffer enseñaba la pantalla de copyright, no un aviso.
  **Hueco real que queda**: kestrel no tiene modo 4 MB ni interruptor. `Memory::reset(false)` ya
  lo soporta; falta el toggle + la opción del lanzador, que es lo que otros emuladores exponen.
- **CIC / IPL3**: `KESTREL_LLE_IPL3` ya ejecuta el IPL3 **propio del cartucho**, sea cual sea el
  CIC — no hay que implementar chip por chip, el CIC sólo cambia semilla y hand-off. Con el
  arreglo del hand-off de CIC-6105 (abajo) PD arranca por su IPL3 real y acaba en el **mismo**
  estado colgado que con boot HLE, así que el CIC no tenía nada que ver.

## 2026-09-02 (bis) — hand-off de CIC-6105 en el arranque LLE

`KESTREL_LLE_IPL3` moría en un TLBL con los cartuchos CIC-6105 (Perfect Dark, Zelda, Banjo).
Su IPL3 arranca con un descifrador que lee su tabla con `lw t2, 0x44(t3)`, o sea DMEM+0x84,
justo detrás del stub: sin `t3` cargado la primera lectura va a la dirección `0x44` y el IPL3
muere. El hand-off real de IPL2 deja `t3 = 0xA4000040` (base del propio IPL3 ya copiado en
DMEM) y `ra = 0xA4001550`. Añadidos en `CPU::fastBoot`.

Queda pendiente antes de que el camino LLE pueda ser el de por defecto: arranca el RSP con
IMEM vacía (el volcado `KESTREL_RSPHANG` enseña IMEM a ceros y los 32 GPR del RSP a cero, y el
mismo ROM con boot HLE no emite ni un `[rsp] WARNING`). Y hay que validarlo contra la suite
krom, que trae IPL3 no estándar.

## 2026-09-02 (ter) — COP1 simple en línea en el dynarec: MEDIDO Y REVERTIDO

Se implementó el camino rápido en línea de `ADD.S`/`SUB.S`/`MUL.S` en el dynarec de la CPU
(mismas guardas y misma aritmética que `jitCop1Alu<>`, con el trampolín de siempre como
oráculo para todo lo que no las cumpla). Correcto: systemtest 0/3721·0/2·0/6 y los statehash
de lockstep de SM64 y PD idénticos con y sin él a 600 M de instrucciones.

Pero **no acelera**: SM64 tardaba 29,6 s con el camino en línea contra 29,31 s sin él, un 0,8 %
*peor*. Las ALU de COP1 son ~0,7 % de las instrucciones retiradas (≥4,19 M de 600 M), así que
el techo teórico de la optimización era ~0,24 % — por debajo del ruido, y el código extra
emitido por bloque lo comía. Revertido. El diseño completo queda escrito aquí por si el reparto
de instrucciones cambia con otro juego.

## 2026-09-02 (quater) — hasta donde llega Perfect Dark ahora, y mando inyectable por MCP

Con el FIFO del RDP arreglado, PD deja de estar clavado en el copyright. Medido sin tocar
nada mas (`KESTREL_MAXFLIPS`, arranque HLE, ROM NTSC final):

| tope | resultado |
|------|-----------|
| 200 intercambios | logo de Rare, resolucion alta (576x480) |
| 700 | **logo de Nintendo 64 en 3D**, girando |
| 1500 | **cinematica de intro en 3D** (interior de dataDyne), 1423 sincronizaciones de RDP en 1500 intercambios |
| ~4000+ | **logo PERFECT DARK** y despues el **menu "Select Location"** (Game Pak 4 / Controller Pak 4) navegable |

O sea: el juego arranca entero. Los `[frames]` cuadran (1500 intercambios / 2176 campos VI /
1423 sincronizaciones), la SI sigue sondeando el joybus hasta el ultimo cuadro (antes se
congelaba en 569 transacciones) y el mando responde.

### Mando inyectable desde la telemetria (`pad.set` / `pad.get`)

Para comprobar lo anterior sin nadie delante hacia falta poder pulsar botones. `KESTREL_BUTTONS`
no sirve: es una variable fija, deja el boton pisado para siempre y un menu espera un FLANCO DE
BAJADA. Y escribir `padButtons` por `mem.write` tampoco, porque el bucle de la ventana lo
reescribe cada cuadro.

Nuevo par de ordenes del servidor (`pad.set`, `pad.get`) y sus herramientas MCP
(`controller_set`, `controller_state`). El mando remoto pisa al del anfitrion mientras le
queden sondeos, y **la duracion se cuenta en sondeos del joybus del mando 1, no en
milisegundos**: es el unico reloj que el juego percibe, asi que una pulsacion dura los mismos
cuadros de juego con el emulador al 30 % o al 200 % de tiempo real, en lockstep o en threaded.
`polls=-1` mantiene pulsado hasta nueva orden, `polls=0` suelta. Los botones se pueden dar como
palabra de 16 bits o por nombre (`"start"`, `"z+cup"`, `"a,b"`).

Con esto se llego al menu solo: cinco pulsaciones de START espaciadas, capturando el
framebuffer en cada una.

### Lo que se ve de diferente entre backends

Mismo punto del juego, mismos cuadros:

- **parallel-rdp**: limpio. Logo PERFECT DARK y menu correctos.
- **SoftRDP**: llega al mismo sitio y el menu es legible, pero la cinematica de intro sale
  cubierta de **lineas blancas por las aristas de los triangulos** y el fondo del menu sale
  lavado/borroso. El logo de Nintendo 64 sale con **grietas negras** en las caras.

No es una regresion de este cambio (krom regress=0, sm64 md5 sin cambio en los seis modos): es
la frontera de accuracy que ya estaba documentada como la ultima —- cobertura/AA subpixel —-
vista por primera vez en un juego real en vez de en una ROM de krom. parallel-rdp es el backend
por defecto y ahi PD se ve bien, asi que esto no bloquea nada; queda apuntado como el caso de
prueba mas util que tenemos para el rasterizador propio.

### Lo que si conviene mirar despues

El latido en PD dice `audio: silencio 14-17% descartadas=53550`. En SM64 el silencio esta en
0,15-0,54 % y los descartes en 0, o sea que esto es de PD: produce audio a rafagas mas grandes
que el colchon. No es el mismo fallo que se arreglo en el DAC del AI; es el sumidero del
anfitrion quedandose corto con este juego.

## 2026-09-03 — el cuelgue intermitente de Perfect Dark: dos fallos, ninguno de PD

Desde que el enlace de bloques del dynarec alcanza al codigo mapeado por TLB (PD ejecuta desde
`0x70000000`), Perfect Dark se descarrilaba en **~1 de cada 8 arranques**. Bisectado por
configuraciones, con 1200 intercambios de buffer y clasificando por CODIGO DE SALIDA (0 = bien,
124 = colgado, 139 = fallo del anfitrion), nunca por reloj de pared:

| Configuracion | Resultado | Pared |
|---|---|---|
| por defecto (con enlace TLB) | 8 de 12 bien, 4 colgadas | 9-10 s |
| `KESTREL_THROTTLE=1` | 8/8 | 26 s |
| `KESTREL_THREADS=0` (lockstep) | 8/8 | 54 s |
| `KESTREL_JIT_NOTLBLINK=1` | 15/15 | 38 s |
| `KESTREL_JIT_NOTLBSTATIC=1` (solo ITC) | 10/10 | 40 s |
| `KESTREL_JIT_NOFAST=1` | 6/6 | 15 s |
| `KESTREL_JIT_CHAIN=8` | 2 de 6 bien | 10 s |

O sea: **todo lo que estabiliza, frena al hilo de CPU o aprieta el acoplamiento CPU<->RSP.**
Ningun diagnostico que cambie la planificacion de hilos lo reproduce (con el servidor de
telemetria + `KESTREL_HEARTBEAT` salieron 12/12 limpias), asi que hubo que ir por canarios que
no tocan el reparto de tiempo.

### Fallo 1 — la ranura vacia de la ITC era una VA que el guest puede pedir

`struct ItcEnt { u64 va = 0; ... }`. Pero 0 es un destino legitimo: un `jr` con el registro a
cero. Y `itcIndex(0) == 0`, asi que la sonda emitida —- que solo compara `va` -— casaba con la
ranura 0 vacia y ejecutaba `jmp [rdx+8]` con `code == 0`. Reproducido tal cual:

```
==== HOST EXCEPTION 0xc0000005 at host RIP 0000000000000000 ====
  access violation: EXEC at host addr 0x0
  guest pc=0x0000000000000000 nextPc=0x0000000000000004 halted=0
```

La ranura vacia lleva ahora la misma VA imposible que ya usaban las guardas de enlace estatico
(`kNoLink = 1`: impar, y por tanto nunca igual a un pc alineado a instruccion). Semantica de HW:
un `jr` a 0 tiene que buscar instruccion en la VA 0 y tomar la excepcion que toque, jamas saltar
al host 0. Arreglado, pero **no era el cuelgue**: seguia colgandose.

### El cuelgue no tenia corrupcion de memoria

Con `KESTREL_CODEWATCH=20 KESTREL_DMAGUARD=0x1000:0x100000` armados, la corrida 6 de 20 se colgo
y el canario de codigo **no salto ni una vez**: el codigo de PD estaba byte a byte igual todo el
rato, y el guardian de DMA solo vio DMAs legitimos de salida de audio. Ni excepcion previa, ni
presupuesto de RSP agotado. Livelock puro.

El volcado del watchdog (`KESTREL_WATCHDOG=15`, elegido para que apenas dispare en una corrida
sana de ~13 s pero vuelque dos veces dentro de un cuelgue) lo describio entero:

```
[wdog] retired=1366752580 (+1366752580) pc=70003590 sp_status=00000203 sp_pc=144
       rspRun=0 rspBusy=0 rspKick=0 rdpBusy=0 rdpQ=0 mi_intr=2d mi_mask=3f
[wdog] status=02008080 cause=1000042c epc=0000000070003678 count=51776788 compare=00000000
[mi]   VI      1748       144   1603          0        <- raise / fundidas / clear
...
[wdog] retired=1605598303 (+238845723) pc=700035f0 ...
[mi]   VI      2054       450   1603          0
```

Es decir: `retired` sube (la CPU **no** esta bloqueada), todo el RCP parado, las VI se levantan y
se funden pero el contador de `clear` **congelado en 1603** -— nadie las atiende -— porque
`status` trae **IE=0** y **CU1=0**, y `cause` dice excepcion 11 (Coprocessor Unusable) con
`epc` DENTRO del bucle en el que gira la pc. Un hilo del invitado con el contexto mal, girando
con las interrupciones cerradas: nada puede desalojarlo.

### Fallo 2 — `kPaceSlack` llevaba calibrado contra un hilo de CPU cuatro veces mas lento

La holgura del regulador CPU<->RSP estaba en **1 M instrucciones**. El propio codigo ya lo
denunciaba: con esa holgura `rcpPace` no frena hasta que la CPU adelanta 1 M instrucciones al
RSP, o sea el hilo de CPU corre al ~1200 % de la velocidad del N64 y deja a la CPU emulada
~11 ms —- dos tercios de campo -— por delante de una tarea de RSP en vuelo. Con ese adelanto el
juego puede reescribir la display list que el RSP todavia esta leyendo. **El hardware no da esa
holgura**: en el N64 los dos relojes van acoplados por el bus.

La unica holgura que justifica el EMULADOR es la granularidad del dynarec: una cadena de bloques
enlazados retira hasta `jit::kGuardMaxOps` instrucciones sin volver al bucle del sistema, asi que
por debajo de eso el freno no puede mandar. El 1 M se habia calibrado por rendimiento en
2026-09-01, y el comentario que lo acompanaba avisaba: *"el optimo se MUEVE con la velocidad del
hilo de CPU"*. El enlace de bloques sobre codigo TLB acelero ese hilo ~4x y nadie recalibro.

Bajado a **4096 = `jit::kGuardMaxOps`**:

- Perfect Dark: **40 arranques limpios de 40** (16 + 24). Antes fallaba ~1 de cada 8; la
  probabilidad de 40 limpias por azar es ~0,5 %.
- Coste (SM64, 300 intercambios, minimo de 3), 4096 vs 1 M:
  `prdp-jit` 5,08 s vs 5,06 s -— ruido, y misma fidelidad (3,32 vs 3,31 campos VI por
  intercambio); `threaded-jit` 5,18 s vs 5,06 s (-2,4 %).
- El despenadero de las calibraciones anteriores **ha desaparecido**: la curva es plana de 4 K a
  1 M. Lo que antes castigaba la holgura corta era el hilo de CPU comiendose el nucleo del
  worker, y eso ya se arreglo por otro lado.

### La guarda `rsp.running` del camino rapido SIGUE haciendo falta

Con el regulador ya apretado se volvio a medir `KESTREL_JIT_NORSPGUARD=1`. Sin la guarda PD se
cuelga **1 de cada 16** arranques, y SM64 emite **1804 campos VI por 300 intercambios** en vez de
1024 (el oraculo lockstep da ~4,09 campos por intercambio; 3,41 con guarda, 6,01 sin). La pared
"mejora" de 5,50 s a 4,51 s justo por eso: son campos girados, no trabajo hecho. Se queda.

### Herramienta arreglada de paso

El volcado `[wdog] code @` traducia la pc con `& 0x1fffffff`. Para una VA mapeada por TLB
(`0x70003590`) eso da `0x10003590`, fuera de la RDRAM, y salian cinco ceros —- que se leen como
un colchon de NOPs que no existe. Ahora traduce por `cpu.tlbProbePhys`, igual que la CPU.

Puertas: `gate_all` 375 s, `gate_prdp` 307 s, 15/15 + prdp 3/3, `regress=0` y `nodump=0` en los
dos krom (mean_exact interp 88,71 / prdp 89,26), md5 de sm64 sin cambio en los siete modos.

## 2026-09-04 — los cuatro mandos, con accesorio de verdad y dialogo nuevo

Hasta ahora el emulador tenia UN mando. El joybus servia el canal 0 y contestaba
`NO_DEVICE` (0x80) en 1..3, el Controller Pak era una variable global y el Rumble Pak no
existia. Cerrado entero:

**Nucleo (joybus, `src/core/memory.cpp`).** `padPort[4]`, cada uno con `connected`,
`accessory`, `mempak`/`mempakPath`, `rumble`. `pifProcessJoybus` sirve cualquier puerto
conectado (`if(channel < 4)`), no solo el 0; un puerto desconectado contesta ausente y el
resto del paquete sigue. El estado (cmd 0x00/0xFF) devuelve `0x05,0x00, accessory?1:0` —
CONT_CARD_PULL (0x02) queda a cero a proposito: los dos bits juntos son «el pak acaba de
cambiar» y la libultra lo traduce en `PFS_ERR_NEW_PACK`.

**Accesorio por puerto.** Cable de direcciones `(bloque << 5) | CRC5(bloque)`, bloques de
32 B, 64 KiB de espacio. Controller Pak = 32 KiB de RAM en las direcciones bajas, con su
`.mpk` propio por puerto (`rom.mpk`, `rom.mpk2`..`rom.mpk4`), formateado y resuelto en
`attachSaveFile` para los cuatro aunque ahora mismo no lleven pak — el accesorio se puede
cambiar en marcha desde el dialogo, y sin la ruta resuelta ese puerto volcaria un pak
recien formateado encima del fichero que ya existia. **Rumble Pak** = sin RAM: la ventana
0x8000-0x8FFF se lee como 0x80 (identificacion) y una escritura a 0xC000 enciende o apaga
el motor. Ranura vacia = CRC de datos **invertido**, que es como el SDK detecta la
ausencia.

**Entrada (`src/video/present.cpp`).** Bucle de los cuatro puertos. Cada uno elige su
aparato: teclado, un mando concreto de Windows, o el mixto de siempre (teclado + primer
mando) que sigue siendo el defecto del puerto 1. Mando via `glfwGetGamepadState`
(stick izquierdo → analogico con zona muerta 0,2 y tope ±80, stick derecho → botones C,
gatillos como ejes). **La identidad del aparato se guarda por NOMBRE, no por indice**:
Windows renumera los joysticks al enchufar y desenchufar, y un indice guardado apuntaria
al mando de otro jugador. Un nombre sin resolver se reintenta en cada barrido (0,5 s), asi
que enchufar el mando a medio juego reclama su puerto solo. Las consultas de GLFW solo son
seguras desde el hilo del presentador, por eso hay instantanea publicada
(`rt::joyName`/`rt::joyGen` bajo `rt::joyMx`) para la UI.

**Vibracion real.** GLFW no tiene API de rumble: en Windows se carga XInput a mano
(`xinput1_4` → `1_3` → `9_1_0`) y se llama `XInputSetState` solo en el flanco. GLFW no da
la ranura de XInput, asi que se asume que el n-esimo gamepad es la ranura n — aproximacion
documentada que como mucho pierde vibracion, nunca entrada.

**Perfil y lanzador.** Un mapeo por conector (`pad` para el 1, `pad2`..`pad4`, que el
lanzador conserva sin tocar), mas `padN_on` / `padN_acc` / `padN_dev`. `toEnv` emite
`KESTREL_PAD1..4` (ficheros de mapeo), `KESTREL_PADDEV1..4` (`auto` / `kb` / nombre),
`KESTREL_PADS` (4 digitos de conectado) y `KESTREL_PADACC` (4 digitos de accesorio).
`tools/launcher/kestrel_launcher.py` escribe exactamente lo mismo.

**Dialogo nuevo** (`src/ui/menu_win32.cpp`). Fuera el bloque de texto explicativo. Arriba:
selector **Mando 1-4**, casilla Conectado, combo Accesorio (nada / Controller Pak / Rumble
Pak) y combo Aparato, que lista los mandos que Windows tiene enchufados AHORA (por nombre,
refrescado con un timer de 0,5 s; un mando guardado y desenchufado se queda como «(no
conectado)»). A la izquierda, el mando de N64 **dibujado con GDI** (tres asas, cruceta,
START rojo, B verde, A azul, diamante C amarillo, stick, L/R/Z) y **clicable**: pinchar un
boton selecciona su fila y arranca la captura de tecla o despliega el combo de boton segun
que columna este activa. La columna TECLA se apaga si el aparato no es teclado, y la
columna MANDO si es teclado.

Puertas: `gate_all` 356 s, `gate_prdp` 370 s, 15/15 + prdp 3/3, `regress=0` y `nodump=0` en los dos
krom (mean_exact interp 88,71 / prdp 89,26), md5 de sm64 sin cambio en los siete modos.

---

## 2026-09-04 — Pantallas en negro: region del cartucho + CIC-NUS-6105

Dos arranques rotos, dos causas distintas, ninguna parcheada por juego.

### 1. osTvType por region del cartucho (Perfect Dark en negro)

libultra publica el estandar de TV en RDRAM `0x300` y en `s4` al entregar el control al
juego (`OS_TV_PAL=0`, `OS_TV_NTSC=1`, `OS_TV_MPAL=2`). El arranque HLE lo dejaba fijo, asi
que a Perfect Dark (Europa, pais `'P'`) se le decia NTSC y `mainInit()` se quedaba en su
`while(1)`. Ahora sale del byte de pais de la cabecera, y con el la tasa de campos
(PAL 50 Hz, NTSC/MPAL 59,94 Hz) y el reloj de video del RCP que fija la tasa del DAC del AI
(NTSC 48 681 812, PAL 49 656 530, MPAL 48 628 316 Hz; `dac = vidClock / (dacrate + 1)`).
El arranque lo dice en claro: `[system] region 'P' -> PAL (50.00 campos/s)`.

### 2. Las dos cosas que el IPL3 de CIC-NUS-6105 hace y ningun otro (DK64 en negro)

Los cartuchos firmados con 6105 (Perfect Dark, Donkey Kong 64, Majora's Mask,
Banjo-Tooie...) comparten IPL3, y ese IPL3 deja dos rastros en RDRAM que los juegos
comprueban. Si faltan, el juego gira para siempre — no es un cuelgue del emulador:

- **Etapa 1 — imagen del propio IPL3 en RDRAM baja.** El bucle `lw`/`sw` de DMEM
  `0x524..0x538` copia DMEM `0x554..0x888` a RDRAM `0x004..0x338` (sesgo fijo `-0x550`) y
  sigue ejecutando desde la copia. Son los mismos bytes que el cartucho lleva en ROM
  `0x554..0x888`. **Perfect Dark** gira salvo que `*(0xA00002E8) == 0xC86E2000`, que no es
  mas que la palabra de codigo ROM `0x838` cayendo en RDRAM `0x2E8`.
- **Etapa 2 — microcodigo de arranque del RSP.** El IPL3 arranca el RSP (`SP_STATUS = 0xAD`,
  DMEM `0x550`) con un microcodigo que **descifra por XOR dentro de IMEM a partir del codigo
  de IPL2 que la PIF ROM dejo ahi** (tabla de claves en DMEM `0x84`). Ese microcodigo hace
  DMA de RDRAM `0x1E8` (`0x1F0` bytes) a IMEM `0x120` y emite UN solo DMA de escritura con
  paso: `SP_DRAM_ADDR = 0x2FB1F0`, `SP_WR_LEN = 0xFE817000` (largo 8, cuenta 24, salto
  `0xFE8`) — 24 filas de 8 bytes separadas `0xFF0`. **Donkey Kong 64** comprueba la fila 3:
  `*(0xA02FE1C0) == 0xAD170014`, o sea RDRAM `0x200` (el `sw s7,0x14(t0)` del IPL3) en
  `0x2FB1F0 + 3*0xFF0`.

El microcodigo no se puede ejecutar de verdad sin la PIF ROM (su texto sale del residuo de
IPL2 en IMEM, que un arranque HLE nunca deja), pero su efecto en memoria es **fijo**, asi
que se reproduce el efecto. Se aplica a **cualquier cartucho 6105**, y tambien en la ruta
`KESTREL_LLE_IPL3` (donde el IPL3 real rehace la etapa 1 con los mismos bytes). Con esto
desaparece el unico hardcode a un juego que quedaba en el arranque (la palabra `0x2E8` de
Perfect Dark, que se escribia si la ROM contenia la magia en `0x838`).

Ademas se escribe RDRAM `0x3F0` con el tamano de RDRAM: es donde la autoprueba de RDRAM de
la PIF deja el resultado, y el IPL3 de 6105 lo lee (`lw t1,0xf0(t0)` con `t0 = 0xA0000300`)
para rellenar `osMemSize` en `0x318` — sin el, la ruta LLE calcula `osMemSize = 0`.

### Estado

- **Donkey Kong 64 arranca y renderiza 3D** (intro de las lianas, «DONKEY KONG IS HERE!»).
- **Perfect Dark arranca y renderiza** la intro sin ningun hardcode.
- Retirado tambien el volcado de depuracion especifico de PD del manejador de `KESTREL_BP`
  (escaneo de `0x70000000..0x70002000` buscando `c86e`); en su sitio queda un volcado
  generico del bloque de arranque `0x2E0..0x320`.

### Herramienta que lo resolvio

Ejecutar el IPL3 real (`KESTREL_LLE_IPL3=1`) con `KESTREL_MEMDUMP` y comparar con el
arranque HLE: bajo LLE aparecian `0x200 = AD170014` y `0x2E8 = C86E2000` pero `0x2FE1C0`
seguia a cero — eso separo la etapa 1 (que el IPL3 sabe hacer solo) de la etapa 2 (que
necesita la PIF ROM). El disassembly de DMEM `0x7D4..0x86C` en el punto del arranque del RSP
da los tres inmediatos del DMA (`0x2FB1F0`, `0xFE817000`, `0x1E8`) sin ambiguedad.

### Medida de timing en la intro de las lianas (DK64)

Es la prueba que mejor separa un timing bueno de uno malo, porque la camara sube por la
liana a ritmo fijo y cualquier desajuste CPU/RSP/RDP se ve como campos de video de mas.
200 intercambios de buffer, mismo `origin` final (`0x0ca500`) en los dos modos, o sea que
paran en el mismo punto de la intro:

| Modo | Campos VI | Campos/intercambio | Sincronizaciones RDP | Pared |
|---|---|---|---|---|
| threaded-jit (uso real) | 610 | 3,05 | 156 | 3 s |
| interp lockstep (oraculo) | 597 | 2,99 | 169 | 22 s |

2,2 % de separacion frente al oraculo determinista, en la linea de Perfect Dark
(4,08 vs 4,09). El arranque anuncia `[boot] CIC detected: 6105 (seed 0x91)` y
`[system] region 'E' -> NTSC (59.94 campos/s)` — la ROM USA de DK64 lleva pais `'E'`,
que es NTSC-America, no Europa.

## 2026-09-04 — Particularidades de cada CIC-NUS

El arranque rapido (`CPU::fastBoot`, `src/cpu/cpu.cpp`) ya no trata a todos los cartuchos
igual. La tabla `kCicTable` identifica el chip por el **CRC32 de la imagen IPL3** del propio
cartucho (ROM `0x40..0xFFF`) y de ahi salen cuatro cosas que el juego puede ver.

Fuente: tabla CIC-NUS y PIF-NUS de n64brew (wikitexto crudo), `cic/cic.cpp` de ares para
las semillas y `CRegisters::Reset` de Project64 para el estado de registros posterior al
IPL3. La eleccion NTSC/PAL **no** sale del CRC: 6102/7101, 6103/7103, 6105/7105 y 6106/7106
comparten imagen IPL3 byte a byte, asi que quien decide es el byte de pais del cartucho.
6101 (solo NTSC) y 7102 (solo PAL) si son imagenes distintas.

| CIC (NTSC/PAL) | CRC32 IPL3 | Semilla | Direccion de arranque |
|---|---|---|---|
| 6101 / — | `6170A4A1` | `0x3F` | cabecera (`u32@0x08`) |
| 6102 / 7101 | `90BB6CB5` | `0x3F` | cabecera |
| — / 7102 | `009E9EA3` | `0x3F` | **fija `0x80000480`** (ignora la cabecera) |
| 6103 / 7103 | `0B050EE0` | `0x78` | cabecera **− 1 MB** |
| 6105 / 7105 | `98BC2C86` | `0x91` | cabecera |
| 6106 / 7106 | `ACC8580A` | `0x85` | cabecera **− 2 MB** |
| 5101 (Aleck 64) | `0E018159` | `0xAC` | cabecera **− 1 MB** |

La resta se aplica **tanto al destino del DMA del primer megabyte como al salto**: el IPL3
lleva una sola direccion de arranque en un solo registro, y cargar el juego en otro sitio
lo dejaria sin cargar donde fue enlazado. Es ofuscacion anticopia, no una funcion.

### Estado de registros con el que el IPL3 entrega el control

La mayoria de esos valores no son «inicializacion»: son los restos del checksum que el IPL3
hace sobre el primer megabyte del cartucho, asi que dependen del **chip** (semilla y magia
distintas) y de la **region** (la PIF ROM contra la que corre el checksum no es la misma).
Para 6102 el checksum del IPL2 es `0xA536C0F1D859` y el arranque deja literalmente
`a0 = 0xA536` y, en PAL, `a1 = 0xC0F1D859` — o sea que la tabla es estado real, no invento.
Se dan v0/v1/a0/a1/at/t4/t5/t6/t7/t9 por CIC y region, mas los comunes: `s4 = osTvType`,
`s6 = semilla del CIC`, `s7 = osVersion` (6 en PAL, 0 en NTSC), `t3 = 0xA4000040` (el propio
IPL3 aun en DMEM), `ra = 0xA4001550` NTSC / `0xA4001554` PAL (la cola del IPL3 PAL cae una
instruccion mas alla). En RDRAM `0x310` se escribe el `osCicId` ya en la variante correcta
de region (6102 o 7101, etc.).

De 6101, 7102 y 5101 solo se conoce la semilla con certeza, asi que ahi no se toca el resto
de registros en vez de inventarlos.

### Residuo del 6105 en IMEM

El arranque en dos etapas del 6105 (ver seccion anterior) deja la primera palabra del
microcodigo en IMEM `0x004`, y los juegos de ese chip la leen: `0x8DA807FC` en NTSC y
`0xBDA807FC` en PAL. Depende de la region porque el microcodigo es el XOR de la tabla de
claves del IPL3 con el residuo del IPL2 en la PIF ROM, y la PIF ROM PAL es otra imagen.

### Lo que se decidio NO emular

La PIF escribe region y semillas en la palabra de arranque de PIF RAM `0xBFC007E4`, pero
`memSwapSecrets()` de la PIF de ares muestra que el hardware **las vuelve a esconder** antes
de que corra el IPL3. Emular esa escritura seria dar al juego algo que en consola no ve.

## 2026-09-04 -- Trucos (GameShark)

`src/core/cheats.{hpp,cpp}` mete el motor de codigos que faltaba (GAPS P1 #4). Detalle
completo, formato de fichero y tabla de familias en `docs/CHEATS.md`; aqui las dos
decisiones que son semantica de hardware y no gusto:

- **El ritmo es el campo de video.** El cartucho de verdad sustituia el arranque y
  enganchaba la interrupcion del VI: su motor recorria la lista una vez por campo. Por eso
  el enganche esta en `System::run`, pegado al `memory.viTick()` que cierra el campo y
  dentro de `coreMutex`, y no en el intercambio de buffer del juego. Un juego a 20 fps
  recibe el parche tres veces por fotograma suyo, que es lo que hace que "vidas infinitas"
  gane la carrera contra el codigo que las resta.
- **El nibble alto de la direccion es el segmento MIPS.** `0x80xxxxxx` = KSEG0 = escritura
  cacheada (por `CPU::pokePhysCoherent` -> `dcWrite`): el juego la ve al momento aunque la
  linea tarde en bajar a la RDRAM. `0xA0xxxxxx` = KSEG1 = escritura sin cache, directa a la
  RDRAM, que **no** invalida la linea de D-cache -- igual que un store KSEG1 del VR4300. Esa
  asimetria es justo por lo que las familias A0/A1 se publican como parche unico de
  arranque, y esta fijada como invariante en `test/cheat_test.cpp`.

Familias: 80/81 (byte/media palabra por campo), A0/A1 (una vez al arrancar), D0-D3
(condiciones sobre la linea siguiente) y el repetidor `50 00CCII 0000VV`. Las lecturas de
las condiciones usan una vista coherente que **no toca la cache** (ni rellena ni desaloja):
armar un truco no debe mover el estado del juego mas alla de las escrituras que pide.

No se aplican, y se avisa al cargar: 88/89 (solo mientras se pulsa el boton fisico del
propio cartucho, que esta maquina no tiene) y CC/DE/EE/FF (control interno del aparato).

Fuente: `.cht` con el nombre de la ROM al lado de la ROM, o `KESTREL_CHEATS`; opcion nueva
en `tools/launcher/options.py` (Cartucho -> Fichero de trucos), o sea tambien en el menu de
la ventana. Sin fichero no hay motor ni coste.

Verificado: `cheat_test` ALL PASS (parser, las cuatro familias, condiciones, repetidor,
truco apagado, asimetria cache/sin cache) y end-to-end sobre SM64 -- con `80700000 0064` +
`A0700010 0077` la RDRAM queda con `64` en `0x700000` reescrito en cada campo y `77` en
`0x700010` una sola vez.


## 2026-09-04 -- ROMs comprimidas (.zip, .gz) y tests unitarios rescatados

Hueco P1 #5. `src/core/archive.{hpp,cpp}`: el emulador abre una ROM metida en un zip o en un
gzip tal como se descargo. Detalle completo en `docs/ROMS-COMPRIMIDAS.md`.

Dos decisiones que no son de gusto:

- **DEFLATE propio en vez de zlib.** El `.exe` que se publica se enlaza con
  `-DKESTREL_STATIC=ON` para ser autocontenido (`docs/distribucion.md`). Anadir zlib al
  enlace por un descompresor que corre UNA vez al abrir la ROM no sale a cuenta: son ~200
  lineas, el formato lleva treinta anos congelado (RFC 1951) y el decodificador usa la forma
  compacta de la propia norma (cuentas por longitud + simbolos ordenados), sin tablas.
- **El desempaquetado va antes de normalizar el orden de bytes.** Lo que hay que reconocer
  como z64/n64/v64 es la ROM de DENTRO, no la cabecera del contenedor; asi un `.v64` metido
  en un zip se reordena igual que si estuviera suelto.

Ademas: dentro del zip se elige la entrada con extension de ROM (o la mas grande, porque el
reparto tipico es ROM + `.txt`), se comprueba el CRC-32 que traen los dos formatos, y 7z y
rar se rechazan **con su nombre** en vez de con "unrecognized ROM magic", que hacia pensar
que la ROM estaba rota. Los ficheros que viven al lado de la ROM (`.eep/.sra/.fla/.mpk`,
`.st0`-`.st9`, `.cht`) ignoran la extension del contenedor, asi que `mario.z64.gz` y
`mario.z64` comparten partida guardada. El lanzador lee la cabecera dentro del contenedor y
el dialogo de abrir ROM ya ofrece `*.zip;*.gz`.

Verificado: `archive_test` ALL PASS (tres clases de bloque DEFLATE, copia solapada de
distancia 1, flujo truncado, CRC-32, gzip con FEXTRA/FNAME/FCOMMENT, eleccion de entrada,
zip guardado, CRC roto en ambos formatos, metodo 12, firmas 7z/rar, ROM cruda intacta) y SM64
arrancado 60 campos desde **siete** envoltorios distintos, los siete con el md5 del oraculo
`466282775dbd0ac084946558a1c30771`.

**Tests unitarios rescatados.** Al tocar `memory.cpp` salieron a la luz dos tests podridos que
ningun gate compilaba: `rsp_test` (`sp_status` paso a `std::atomic` cuando el RSP se fue a su
hilo -> copia implicita borrada; y el test daba por hecho que escribir CLEAR_HALT ejecuta el
microcodigo, cuando en Lockstep esa escritura solo ARMA el nucleo y quien lo avanza es
`System::run`) y `save_test` (el Controller Pak se mudo a `padPort[i]` al implementar los
cuatro mandos). Los dos arreglados, y **`gate_all.sh` compila y ejecuta ahora los cuatro**
(`rsp_test`, `save_test`, `cheat_test`, `archive_test`) antes de systemtest: cuestan segundos
y era justo la falta de mirarlos lo que los pudrio.


## Direcciones salvajes: el invitado puede pedir cualquier cosa (2026-09-04)

Hueco de robustez de `docs/GAPS.md`: **el camino `fastmem` del JIT**. Cuando el codigo de
invitado se descarrila -- un puntero corrupto, un indice negativo, una estructura leida con el
desplazamiento equivocado -- la direccion que llega a la memoria no se parece a nada legal, y
el emulador tiene dos obligaciones: levantar la excepcion que levantaria el VR4300, y no
tocar ni un byte fuera de su propio bloque de RDRAM.

Auditados los caminos, las guardas YA estaban: el camino rapido del JIT (`src/cpu/jit.cpp`)
solo se dispara tras comprobar forma canonica de ckseg0 (`rax = a + 0x80000000` y
`cmp < 0x20000000`), alineacion, modo kernel (KSU/EXL/ERL), tope `jitRdramSz`, la guardia de
escritura `CPU::stGuard` y la etiqueta+valido de la linea de D-cache en una sola comparacion;
`dcFill`/`dcFlush`/`dcMiss` caen a un bucle byte a byte si `base + 16 > rdram.size()`, y
`Memory::spDma` corta cuando el destino se sale. Lo que faltaba no era codigo sino **prueba**:
nadie ejercitaba esas guardas, y menos aun comprobaba que el dynarec y el interprete se
comportan igual al dispararlas.

**`test/wildmem_test.cpp`** (objetivo `wildmem_test`, ya dentro de `gate_all.sh` con los otros
cuatro). Monta un `Memory` real, escribe un programa MIPS diminuto en la RDRAM en ckseg0 y lo
corre DOS veces sobre CPUs recien reseteadas: una a pasos de `CPU::step()` y otra despachada
por `CPU::jitTryBlock()`. De cada corrida saca ExcCode, EPC, BadVAddr y el registro destino, y
exige que las dos coincidan. Ademas fija el valor absoluto alli donde la semantica del VR4300
no admite discusion (AdEL=4 / AdES=5 con la VA salvaje **entera** en BadVAddr, TLBL=2 /
TLBS=3 en los segmentos mapeados); los casos cuyo resultado es de bus abierto -- una lectura
pasada del final de la RDRAM -- solo se cruzan entre motores, que es lo unico honesto: ahi lo
que se afirma es "no revienta el anfitrion y los dos motores dicen lo mismo", no un numero
inventado.

Los 27 casos: desalineacion en `lw`/`lh`/`sw`/`ld`/`sd` y tambien en `lwc1`/`swc1` (el camino
`fastmem` tiene entradas propias para COP1); accesos justo pasados el final de la RDRAM, en la
ultima palabra valida, a caballo del limite, en la cima de ckseg0 y con `ldc1`; kuseg y ksseg
sin ninguna entrada de TLB; huecos de MMIO en kseg1 (RI, hueco del RCP, pasado el PIF, DMEM);
punteros de 64 bits NO canonicos (`0x12345678_80000000` y un ckseg0 sin extender el signo,
que es lo que deja un registro medio pisado); y los mismos limites con una RDRAM de 4 MB, que
de paso comprueba que `jitRdramSz` sigue al tamano real y no a un 8 MB fijo.

Resultado: **el dynarec compilo y corrio los 27** (ninguno declinado) y coincide con el
interprete en todos. Un detalle que salio del propio test y que conviene recordar: el
programa se carga en `0xFFFFFFFF_80001000`, no en `0x80001000` -- en modo kernel de 32 bits
toda VA valida es la extension de signo de sus 32 bits bajos, asi que un `pc` de 64 bits sin
extender falla en el PROPIO FETCH con AdEL antes de ejecutar nada. El emulador lo hacia bien;
el test estaba mal, y esa es exactamente la clase de detalle por la que el oraculo es el
interprete y no lo que uno espera.


## Una consola de serie tambien es una consola: 4 MB de verdad (2026-09-04)

La N64 de fabrica trae 4 MB de RDRAM. El Expansion Pak sube a 8. Kestrel llevaba desde el
principio el codigo para las dos -- `Memory::reset(bool expansionPak)` reserva
`RDRAM_SIZE_EXPANDED` (0x0080'0000) o los 0x0040'0000 de serie, y `CPU::fastBoot` copia
`rdram.size()` a las dos ventanas por las que el invitado pregunta el tamano (`osMemSize` en
RDRAM 0x318 y la copia de 0x3F0) -- pero `System::init` la llamaba siempre con `true`. O sea:
la mitad baja del parque de juegos nunca se habia visto tal y como se ve en una consola sin
el cacharro.

Ahora se elige: `KESTREL_RDRAM=4|8` (por defecto 8; el lanzador lo saca como "Memoria RDRAM"
en el grupo Cartucho, con relanzado obligatorio porque el tamano se fija al arrancar y hay
punteros del invitado colgando de el) y `System::init` lo anuncia en el log:
`[system] RDRAM 4 MB (consola de serie)`. Lo unico que hace falta subrayar es POR QUE no
puede ser en caliente: cambiar el tamano a medio juego no es "reasignar un vector", es mover
el suelo debajo del mapa de memoria del invitado -- su heap, sus framebuffers y sus tablas
estan colocados a partir de lo que le dijimos al arrancar.

La prueba no es del emulador sino del invitado, que es la unica que vale:

| ROM | RDRAM | md5 del framebuffer |
|-----|-------|---------------------|
| Super Mario 64 | 8 MB | `466282775dbd0ac084946558a1c30771` |
| Super Mario 64 | 4 MB | `466282775dbd0ac084946558a1c30771` |
| Donkey Kong 64 | 8 MB | `5683d22e66c393d50602b648b1ec660d` |
| Donkey Kong 64 | 4 MB | `0d05190dc6efd189dcee266cc108827a` |

SM64 no nota nada porque nunca pidio el Expansion Pak: mismo fotograma bit a bit con la
mitad de memoria, que es exactamente lo que tiene que pasar. DK64 si: a 4 MB su fotograma es
OTRO, y al volcarlo se lee "N64 EXPANSION PAK NOT INSTALLED / THE N64 EXPANSION PAK ACCESSORY
MUST BE INSTALLED IN THE N64 FOR THIS GAME". Es decir, el numero que escribe `fastBoot`
llega hasta el codigo del juego y le cambia el comportamiento -- no es una bandera decorativa
en la configuracion. Las lecturas fisicas por encima del final de la RDRAM ya devolvian 0 y
el `jitRdramSz` del dynarec ya se toma del tamano real por compilacion, ambas cosas cubiertas
con casos propios de 4 MB en `wildmem_test`; y la cabecera del savestate lleva `rdramSize` y
rechaza cargar en una maquina de otro tamano, asi que no hay forma de cruzar partidas.


## El TLB vacio no falla: delata (2026-09-04)

`KESTREL_EXCODD` existe para pillar el primer sintoma cuando el invitado se descarrila: filtra
las excepciones que un juego sano toma a millones y vuelca contexto entero (EPC, BadVAddr, ra,
sp, las 8 palabras que hay REALMENTE en la direccion que fallo y los 32 GPR) en las que no
deberia ver nunca. El filtro era por numero: `excCode > 3 && != 8`, o sea fuera Int, TLBMod,
TLBL, TLBS y Syscall.

Meter TLBL/TLBS en la lista a secas seria falso -- un juego que use el TLB los toma a punta
pala y son trabajo normal. Pero eso depende del ESTADO, no del codigo de excepcion: si el TLB
no tiene ni una entrada con el bit V puesto, ninguna traduccion mapeada puede acertar jamas, y
entonces un TLBL no es paginacion bajo demanda sino un puntero que se fue a kuseg por
accidente -- exactamente igual de interesante que una instruccion reservada. Asi que el filtro
pregunta por el TLB (`tlbAnyValid()`, un barrido de 32 entradas que sale al primer V y que solo
corre en excepciones de TLB) en vez de por el nombre del juego.

Comprobado en los DOS sentidos, que es lo unico que distingue un filtro de un ruido nuevo:
`wildmem_test` con `KESTREL_EXCODD=4` pasa de cero volcados de TLB a cuatro de code=2 y dos de
code=3 (sus casos de kuseg/ksseg sin mapear, con el TLB virgen); Super Mario 64 y Donkey Kong
64 a 120 campos no ganan ni un aviso: siguen con los mismos code=11 de siempre.


## IPL3 real contra IPL3 fingido: que dicen los cuatro cartuchos que hay (2026-09-04)

Kestrel sabe arrancar de dos maneras: fingiendo el RESULTADO del IPL3 (`fastBoot`, el defecto)
o ejecutando el IPL3 firmado que trae el propio cartucho (`KESTREL_LLE_IPL3=1`). La pregunta
pendiente era si lo segundo debia pasar a ser el defecto.

Primero hubo que arreglar el metodo. El A/B en el modo normal (con hilos) no vale para Perfect
Dark: cuatro arranques identicos dan cuatro md5 distintos. No es un fallo del emulador ni un
dato que se pueda leer -- PD anima el logo mientras arranca y el trabajo del RDP corre en un
hilo del anfitrion, asi que el campo 150 cae en un punto distinto del fundido cada vez. La
diferencia se ve exactamente donde se espera: un rectangulo dentro del logo, cero pixeles fuera.
En lockstep (`KESTREL_THREADS=0`) el mismo arranque repetido da el mismo md5 dos de dos, asi
que el A/B se hace ahi. SM64 y DK64 salen deterministas en los dos modos.

| ROM (CIC) | HLE | LLE |
|-----------|-----|-----|
| n64-systemtest | 0/3721 · 0/2 · 0/6 | 0/3721 · 0/2 · 0/6 |
| Super Mario 64 (6102) | `466282775dbd0ac084946558a1c30771` | igual |
| Donkey Kong 64 (6105) | `5683d22e66c393d50602b648b1ec660d` | igual |
| Perfect Dark (7105) | `2e385d1857e7388572b4bfc8677db154` | 1123 px de 331776, todos en el logo |

O sea: el IPL3 real deja la maquina donde la deja el HLE. Aun asi el defecto NO cambia, y el
motivo es lo que NO se ha medido: aqui hay cuatro ROMs que cubren tres CICs (6102, 6105, 7105)
y ninguna firmada 6101, 6103, 6106 o 5101. Sus IPL3 reales no los ha ejecutado nadie en este
emulador, y son justo los que se salen del guion (direcciones de arranque desplazadas, tablas
propias). Cambiar como arranca TODO el parque apoyandose en tres CICs es lo contrario de
verificar. `KESTREL_LLE_IPL3` se queda como opcion y la decision se revisa cuando haya ROMs de
esos CICs con que probarlo.

De paso queda cerrado el otro medio punto del hueco: el parche `0xC86E2000` ya no existe. Era
el ultimo hardcode a un juego del arranque y murio cuando el 6105 paso a reproducirse entero
(la copia de ROM 0x554..0x888 a RDRAM 0x004..0x338 y el DMA con paso del microcodigo) para
cualquier cartucho de ese CIC. Lo unico que queda en `cpu.cpp` es una tabla indexada por el CRC
de la imagen del IPL3, que identifica una FIRMA, no un titulo.

## La cinta no graba al jugador: graba lo que el juego lee

El hueco P2 #12 de `docs/GAPS.md` pedia dos cosas: grabar y reproducir entradas, y avanzar por
fotogramas. Lo primero tiene una decision de diseno delante que lo decide todo, y es *que* se
graba.

Lo facil es apuntar el mando del anfitrion una vez por cuadro. Es mentira. Hay juegos que
sondean el mando dos veces en un campo, otros que se saltan campos enteros, y el orden en que
se leen los cuatro conectores no lo decide el emulador sino el bloque de comandos que el juego
escribe en la PIF RAM. Una cinta hecha "por cuadro" reproduce bien mientras el emulador corra
igual y se desmonta en cuanto cambie el ritmo.

Lo que se graba aqui es la **respuesta al comando 0x01 del joybus**: leer botones, por
conector, con el mando del anfitrion y el inyectado por telemetria ya resueltos. Es la unica
frontera que el invitado percibe. El enganche es una linea en `Memory::pifProcessJoybus` justo
antes de escribir la respuesta, y por eso una pelicula vale igual al 30% que al 200% de
velocidad, y vale igual en interprete que en JIT: cuenta sondeos, no milisegundos.

El formato (`.k64m`, cabecera de 64 bytes y muestras de 5) esta en `docs/TAS.md`. Lo unico que
merece contarse aqui es que reproducir una pelicula de **otro cartucho** no se avisa: no se
reproduce. Inyectar los botones de otra partida produce basura que parece un fallo del
emulador, y perseguir ese fantasma cuesta mas que el mensaje: *"esta pelicula es de otro
cartucho: grabada con crc 635a2bff/8b022326, cargado ec58eabf/ad7c7169"*.

La prueba tenia que ser discriminante, y el primer intento no lo era. Grabar 60 campos de SM64
con START pisado da el mismo md5 que sin tocar nada -- START no hace nada tan pronto -- asi
que "graba y reproduce igual" no demostraba nada: una pelicula que no inyectase nada habria
dado el mismo resultado. Con 600 campos si se separa: sin botones `109c2277…`, grabando con
START `0ce65ed4…`, y la reproduccion (sin botones, solo la cinta) devuelve `0ce65ed4…` byte a
byte con las mismas 471 muestras.

La otra mitad, el avance por fotogramas, es `System::stepFields`: campos que el bucle corre
**aunque la pausa este puesta**, descontados al cerrar cada campo. El cuanto es el campo de
video y no la instruccion ni el volteo de buffer, porque el campo es donde el juego lee el
mando: un avance = una muestra de la pelicula, que es lo que hace falta para colocar una
pulsacion en el fotograma exacto. Teclas `P` (pausa) y `F` / `Shift+F` (uno / ocho campos) en
la ventana, `frame.advance` por telemetria, y `emu.status` publica por donde va la cinta.

Lo tercero salio de mirar el conjunto: guardar el estado y cargarlo rebobinaba el juego pero
no la cinta. Con eso, el uso que junta las dos herramientas -- rehacer un tramo -- se desviaba
siempre. El numero de sondeos consumidos es estado de la partida igual que la RDRAM, asi que
va en el estado guardado (seccion `MOVI`) y al cargar la pelicula se rebobina con el. Medido
por el contador que ahora publica `emu.status`: guardar en el sondeo 54, avanzar 40 campos
(74), cargar, y vuelve a 54. El precio es la version del formato de estado, que pasa de 4 a 5.


## El rebobinado no guarda fotos: guarda lo que cambio

Rebobinar es tener estados guardados hechos de antemano. Lo obvio -- una foto entera cada
pocos campos -- no vale: la RDRAM son 8 MB, treinta fotos por segundo es un gigabyte cada
cuatro segundos. Y lo obvio-pero-listo, comprimir cada foto, tampoco: comprimir 8 MB por
campo cuesta mas tiempo que el campo entero.

Lo que se guarda es **una sola foto viva** (la mas reciente, entera) y detras una pila de
**diferencias hacia atras**: cada entrada dice lo que hay que reescribir sobre la foto de
ahora para recuperar la de antes. Es la direccion en la que se rebobina -- del final de la
pila al principio -- y es la barata, porque entre dos campos seguidos el juego toca el
framebuffer que dibuja y sus estructuras vivas, no los 8 MB. En la pantalla de titulo de SM64
salen ~79 KB por paso de dos campos.

Lo que **si** cuesta, y por eso viene apagado: parar el RCP en cada foto (drenar el RDP,
terminar la tarea del RSP; el mismo serializado que en su dia costo 13-15 % en Perfect Dark),
recorrer el estado entero y compararlo. Medido en SM64/200 intercambios: +45 % de pared con
foto cada 2 campos y +24 % cada 6, contra una comparacion contra cero cuando esta apagado.
El camino para bajarlo esta claro y es otra tarea: seguimiento de paginas sucias, que exige
cazar todas las vias de escritura (CPU, DMA de RSP/PI/SI y el propio RDP).

La prueba que vale no es "el fotograma se ve igual" sino que el FUTURO sea el mismo: rebobinar
20 pasos desde el campo 240 devuelve el framebuffer del campo 200 exacto, y volver a correr
esos 40 campos da otra vez el framebuffer del 240 byte a byte. Si algo del estado hubiera
quedado viejo, el futuro que sale de el seria distinto aunque la foto pareciera igual.


## Cuantas instrucciones caben en un cuadro (el CPI)

Hay un numero del que cuelga todo lo demas y hasta ahora no se podia tocar: **cuantas
instrucciones retira la CPU en un campo de video**. No salia de ninguna medida, salia de un
atajo. El unico anclaje duro entre "instruccion retirada" y "ciclo de CPU" es el registro
Count de COP0: en el VR4300 avanza a medio reloj, y aqui avanzaba exactamente un paso por
instruccion. Eso equivale a decir que cada instruccion cuesta dos ciclos -- CPI 2 -- y de ahi
sale, sin que nadie lo decidiera, que un campo NTSC son 782 032 instrucciones (937 488 en PAL).

El VR4300 real no gasta dos ciclos por instruccion: gasta entre 1,2 y 1,4 en codigo de juego.
Con CPI 2 el emulador le da al juego **la mitad del presupuesto** que tenia en la consola. En
las escenas tranquilas da igual, porque el juego termina su cuadro y se queda girando en el
hilo ocioso; en las pesadas no da igual en absoluto: es la diferencia entre llegar al cuadro
y no llegar.

Ahora el ratio es un numero explicito (`KESTREL_CPI`). Nacio valiendo 2 -- lo de siempre bit a
bit -- y el 2026-09-08 el defecto se movio a **1,4** (ver el cierre de esta seccion); `KESTREL_CPI=2`
devuelve el modelo historico. Por dentro no es un decimal sino un entero en 1/256 de tick con el resto
acumulado, para que la division no se pierda por el camino y la secuencia de ticks sea la
misma en cualquier maquina y en los dos motores (interprete y JIT). Se lee una sola vez y de
ese unico numero cuelgan las dos cosas que dependen de el: el ritmo del reloj Count y el
presupuesto de instrucciones por campo del bucle principal. Derivar la segunda de la primera
no es elegancia: ya hubo una vez dos relojes distintos conviviendo en el emulador -- el tic
del VI contaba 750 k instrucciones por campo y la lectura de VI_V_CURRENT contaba 1,56 M -- y
un juego que mezclara interrupcion y sondeo veia dos campos por cada uno.

Que pasa al moverlo, medido en DK64: en el arranque, que iba **ahogado** a 5,5 campos por
cuadro mostrado (un cuadro cada 92 ms), pasa a 2,9. En regimen estable no cambia nada: los
campos por cuadro se quedan clavados en 2,00 con CPI 2, 1,4 y 1,25, y el trabajo por campo
converge al mismo numero en los tres; lo unico que sube es el ocio, del 62 % al 76 %. Eso es
justo lo que tiene que pasar y es la prueba de que no es un truco de velocidad: el juego ya
iba a sus 30 fps de diseno y el presupuesto extra se lo come el giro ocioso, igual que en la
consola. Solo se nota donde el presupuesto era de verdad el limitante.

El defecto NO se movio con una corazonada: se pusieron tres condiciones y se movio cuando las
tres se cumplieron (2026-09-08). Los tests de temporizacion de n64-systemtest pasan igual con
2, con 1,5, con 1,4 y con 1,25, o sea que no bloquean el cambio -- pero tampoco lo deciden.
(1) Mas juegos: SM64 en arranque da campos por intercambio 3,41 / 2,84 / **2,76** / 2,69 con
CPI 2 / 1,5 / 1,4 / 1,25 = rendimiento decreciente por debajo de 1,4, el mismo patron que
DK64. (2) Audio: con 1,4, `KESTREL_AUDIOSTAT` da `silencio=0 (0.00%)` y `cortas=0` igual que
con 2; el colchon minimo del anillo baja de 9504 a 3232 muestras de 22050, o sea se estrecha
pero no pasa hambre. (3) El numero elegido es 1,4, la parte ALTA del rango real del VR4300,
porque las dos medidas propias (DK64 1,19, PD 1,45) son cotas superiores de agresividad y lo
honesto con evidencia asi es quedarse arriba. Sigue siendo una aproximacion de un solo numero
a un CPI que en el silicio depende de fallos de cache y del mix de instrucciones: no es un
modelo de ciclos, es un presupuesto menos falso que el 2. `KESTREL_CPI=2` restaura el
comportamiento historico bit a bit y sigue siendo la herramienta de medida.


## El mando de DK64 no lee mal: lee pocas veces (2026-09-08)

El usuario apunto a la lectura del mando como causa de que la intro de DK64 falle la liana.
Se comprobo antes que nada, y la medida deja el sitio exacto. Para poder medirlo, el corte de
`[frames]` dice ahora tambien **cuantas veces ha leido el juego el mando** (comandos 0x01 del
joybus en el conector 1): es la unica cuenta de tiempo del mando que el invitado percibe, y
sin ella no hay forma de comparar su cadencia con los campos de video.

Barrida la intro entera, las lecturas del mando **coinciden con los SYNC_FULL del RDP**: 1060
lecturas frente a 1074 cuadros en la tanda de 1400 intercambios de buffer. O sea que DK64 lee
el mando una vez por cuadro dibujado, que es lo que hace en la consola: el camino de lectura
esta bien. Lo que no esta bien es cuantos cuadros hay. En hardware, a 30 fps, una lectura por
cuadro son 0,5 lecturas por campo de video; aqui salen entre 0,11 y 0,42 segun el tramo.

El A/B lo ata: con CPI 2 la intro da 0,201 lecturas por campo, con CPI 1,4 da 0,241, un 20 %
mas por darle mas CPU al invitado y nada mas. La cadencia del mando es una funcion del
presupuesto de instrucciones por campo, no un canal aparte. La intro avanza por cuadro, asi
que si solo completa la mitad de los cuadros, todo lo que programa "dentro de N cuadros" cae
en otro instante: eso es la liana. La intuicion era correcta en el sintoma -- el ritmo con el
que la intro consume entradas -- y la causa es el mismo CPI de la seccion anterior.

Queda ademas apuntado, como fallo real de otro orden, que nuestras DMA de SI se completan en
la misma instruccion que las lanza: eso adelanta la FASE de cada lectura unos cientos de
microsegundos frente al hardware, pero no cambia su RITMO. Ver `docs/GAPS.md`.
**Hecho el mismo dia**: ver la seccion siguiente.

## La lectura del mando cuesta tiempo (el SI ya no es instantaneo, 2026-09-08)

Pregunta del usuario: como lee el mando el hardware, y si libultra hace algo que aqui no se
tiene en cuenta. Se miro la fuente antes de tocar nada.

En la consola el juego no habla con el mando: habla con la PIF. Escribe un bloque de 64 bytes
de ordenes joybus en la PIF RAM (`0x1FC007C0`) y pide la DMA de lectura (`SI_PIF_ADDR_RD64B`).
La PIF **corre el protocolo joybus antes de contestar**. Ese protocolo es un solo cable serie a
**4 us por bit** -- 32 us por byte --, con una parada de la consola de 3 us al acabar de
transmitir y una parada del mando de 4 us al acabar de responder. Una lectura de botones (1
byte de orden, 4 de respuesta) sale sobre 167 us; los cuatro conectores, sobre 670 us; una
transaccion de 64 bytes medida en hardware anda entre 170 y 340 us. Por eso `SI_STATUS` tiene
bit de ocupado (bit 0 `DMA_BUSY`, bit 1 `IO_BUSY`) y por eso libultra hace lo que hace:
`osContStartReadData` lanza la DMA y **duerme el hilo** en la cola de mensajes del SI;
`osContGetReadData` recoge cuando el `MI_SI` despierta al hilo. Es decir, la lectura del mando
es un punto de cesion del planificador del juego, y en la consola cede de verdad.

Aqui no cedia: `siDma()` corria el bloque joybus entero, copiaba los 64 bytes y levantaba
`MI_SI` en la misma instruccion, con `si_status` de vuelta a 0 sin haber estado ocupado ni un
ciclo. El `osRecvMesg` volvia con el mensaje ya puesto y el hilo no soltaba la CPU. Cambiado:

- `siDma()` factura el tiempo de linea **leyendo el bloque de ordenes de verdad** -- cuenta los
  bytes de transmision y de respuesta de cada orden del bloque, a 4 us por bit, mas 3 us de
  parada de consola por orden transmitida y 4 us de parada del mando por cada una que responde,
  mas ~5 us por el traslado de los 64 bytes entre RDRAM y PIF RAM. Una orden a un conector
  vacio no cobra respuesta, que es lo que pasa en el aparato.
- Deja `SI_STATUS = DMA_BUSY` y arma un plazo `siDoneAt` en el reloj de invitado
  (microsegundos convertidos a instrucciones con el presupuesto por campo, el mismo que fija
  `KESTREL_CPI`). `siFinish()` copia la respuesta a la RDRAM y levanta `MI_SI` al vencer.

Lo delicado no es el retardo: es que venza en **el mismo instante en los siete modos**, porque
de eso vive el md5 de lockstep. Vence contra `cpu.retired`, que es la misma cuenta en todos:
el interprete lo comprueba por instruccion en `System::stepCpu()`, y el JIT tiene prohibido
compilar un bloque que se tragaria el vencimiento -- `jitTryBlock` consulta `siDueIn()` igual
que ya hacia con el borde de `Count`==`Compare`, y recorta ademas el permiso de encadenado.
El estado en vuelo (`siBusy`, `siToPif`, `siDram`, `siDoneAt`) va en la foto de estado, que
sube a version 7. `KESTREL_SIINSTANT=1` recupera el final instantaneo para comparar.

El A/B en la intro de DK64, 400 intercambios de buffer: con final instantaneo, 1719 campos y
255 lecturas de mando; con el retardo puesto, 1760 campos y 243 lecturas. El coste aparece,
que es justo lo que hace la consola. No es una mejora de exactitud medible en las suites --
`systemtest`, el md5 de SM64 en los siete modos y las 371 de krom salen igual -- sino la
mitad que faltaba del modelo de reloj: `KESTREL_CPI` arreglo cuantas instrucciones caben en un
cuadro, esto arregla que las transferencias ocupen su parte de ese cuadro.

Queda por hacer lo mismo con el PI (`PI_BSD_DOM*`), y cuando haya un tercer plazo, unificar los
tres en una agenda de eventos en vez de seguir sumando guardas en `jitTryBlock`. Ver
`docs/GAPS.md`.

## Fiel a consola: un solo interruptor para la velocidad del N64 real (2026-09-09)

El menu `Velocidad` de la ventana solo ofrecia tres formas de LIMITAR (automatico, siempre
59,94, sin limite), y el overclock vivia en otro sitio. El usuario pidio lo que faltaba: un
modo que signifique «la velocidad que tiene la maquina de verdad», sin tener que saber que
tres o cuatro variables hay que dejar quietas para conseguirlo.

`KESTREL_SPEEDMODE=hw` -- en la interfaz, **Fiel a consola (velocidad del N64 real)**, primer
elemento del menu `Velocidad` y opcion nueva en la categoria de relojes del lanzador. Lo que
hace, y por que cada cosa:

- **Ignora `KESTREL_OC`, `KESTREL_OC_CPU`, `KESTREL_OC_RSP` y `KESTREL_OC_RDRAM`.** No avisa
  del conflicto ni los respeta: un multiplicador heredado del entorno o de un perfil viejo
  falsearia la velocidad sin que se note, que es justo lo que el modo existe para impedir.
- **Ignora `KESTREL_CPI`** y vuelve al calibrado de fabrica (1,3984). Es la otra mitad del
  presupuesto de tiempo del invitado: de nada sirve el reloj nativo si las instrucciones que
  caben en un campo salen de un numero puesto a mano.
- **Deja el limitador en automatico**, que ya significa «limitar solo si hay ventana»: con
  ventana clava los 59,94 campos/s, sin ventana corre a ciegas a tope. **Corregido 2026-09-09**
  (antes lo clavaba tambien headless). Lo que el JUEGO ve es el reparto de trabajo por campo, y
  eso sale de los relojes y del CPI, no del ritmo al que corra el anfitrion: sin pantalla no hay
  nada que respetar, y clavar un gate o un bench a 59,94 Hz solo los hace tardar en tiempo real
  lo que dura la partida sin cambiar ni un bit del resultado. Una peticion EXPLICITA
  (`KESTREL_THROTTLE=0/1`) sigue mandando sobre el modo: quien la escribe lo hace a proposito.

Los gates y el banco NO lo ponen, y por eso siguen corriendo headless a toda velocidad: el
modo es del usuario, no del arnes. El valor de fabrica del perfil sigue siendo `libre`.

El limitador se aplica en caliente; los relojes y el CPI se montan al arrancar, asi que el
menu solo ofrece relanzar cuando el perfil traia overclock de verdad (algun multiplicador
distinto de 1,00). Sin overclock guardado no hay nada que anular y el cambio es instantaneo:
no se molesta al usuario con un dialogo que no cambia nada.

Para que sirve, ademas de por gusto: es el modo con el que hay que medir contra hardware. La
prueba de la liana de DK64 -- la intro reproduce entradas contando campos -- no significa nada
si el emulador va con la CPU dopada o con el limitador suelto.

## El RDP no costaba tiempo de invitado: `Memory::rdpPace` (2026-09-09)

El freno entre dominios del RCP solo existia para el RSP. `Memory::rcpPace` acoplaba la CPU
emulada al RSP (`Rsp::cyclesRun`) y **al RDP no le acoplaba nada**: el worker del RDP tardaba
lo que tardase el rasterizador del anfitrion, y mientras tanto la CPU emulada seguia retirando
instrucciones en su bucle de espera del `DP_DONE`. Como el reloj de video del invitado se
deriva de las instrucciones retiradas (`Memory::viTick(cpu.retired)`), esas vueltas de espera
**se cobraban como tiempo del juego**: pasaban campos de video sin que saliera un cuadro.

Medido en Donkey Kong 64, escena del rap, 3000 intercambios de buffer:

| modo | campos VI | instrucciones |
|---|---|---|
| lockstep + jit | 6153 | 6881 M |
| `KESTREL_SYNCRDP=1` (RDP en linea) | 6153 | — |
| enhebrado + jit + **SoftRDP** | **10830** | 12112 M |
| enhebrado + jit + parallel-RDP | 6161 | — |
| enhebrado + jit + SoftRDP, **con `rdpPace`** | **6174** | — |

El `SYNCRDP` identico al lockstep exculpa al RSP: el desvio era del RDP y solo del RDP. 10830
campos para 3000 cuadros son 18,0 fps de invitado contra los 30 de la consola — el juego
perdia la mitad de los cuadros, y **cuanto mas lento el anfitrion, mas perdia**. Tres
consecuencias, todas malas: las demos que cuentan campos (la liana de DK64) se desincronizan,
la velocidad del invitado depende de la maquina del usuario, y `bench` sobre enhebrado+SoftRDP
*infra-mide* porque el juego hace menos trabajo real del que dice.

El arreglo: el RDP tiene el MISMO reloj que el RSP (GCLK = reloj del RCP = 62,5 MHz), asi que
el ratio `paceCpuNum/paceCpuDen` ya calculado para el RSP vale tal cual. La medida de trabajo
sale del modelo de coste que ya existia (`SoftRdp::accountPixels` / `accountTmem`, calibrado
contra hardware por `scripts/rdptiming.py`), publicada en un espejo **monotono**
`rcp.rdpGclk` — `dpc_clock` no sirve porque el invitado lo puede borrar (DPC_STATUS bits 6..9).
`Memory::rcpPace` pasa a ser el combinador de los dos frenos y devuelve el permiso mas corto:
la CPU no puede adelantar ni al RSP ni al RDP mas de lo que permite el hardware.

Queda abierto (etapa 2): `DP_DONE` todavia no se entrega sobre un plazo de tiempo de invitado,
y parallel-RDP no tiene estimador de coste porque la GPU no alimenta `accountPixels` — con
PRDP el freno no actua, que es por lo que sus 6161 campos ya salian bien por otro camino (la
GPU va tan sobrada que el bucle de espera casi no da vueltas). Un estimador sobre el flujo de
ordenes le daria la misma temporizacion de invitado.

## El stick del mando no tenia puerta octogonal (2026-09-09)

El usuario pregunto si la lectura del mando estaba bien hecha. El joybus si: orden `0x01` con
respuesta de 4 bytes (dos de botones, uno por eje), bits en su sitio (A `0x8000` ... C-derecha
`0x0001`), coste de linea facturado a 4 us por bit y plazo del SI en tiempo de invitado. La
cadencia tambien: DK64 lee el mando **una vez por cuadro** (15000 intercambios de buffer ->
14802 lecturas), que es lo correcto para un juego de 30 fps.

El fallo estaba en el **stick**. El tope del stick de la N64 es fisico: el anillo tiene ocho
lados, ~85 en los cuatro ejes y solo ~69 en las cuatro diagonales. Kestrel recortaba **por
ejes a +-80**, o sea una puerta CUADRADA:

| entrada | Kestrel (antes) | consola |
|---|---|---|
| teclado en diagonal | (80, 80), modulo 113 | (69, 69), modulo 97 |
| mando moderno de recorrido cuadrado | (80, 80) | imposible pasar de ~85 |

Los juegos que sacan la velocidad de andar del **modulo** del stick (Mario, DK64, Zelda)
corrian en diagonal un 33% mas rapido de lo que jamas corrieron en hardware.

`padOctagon` (`src/video/present.cpp`) recorta **a lo largo del rayo**, que es lo que hace el
anillo de plastico: se respeta la DIRECCION que pide el jugador y solo se acorta el alcance.
Borde del octante `u + v*(C-D)/D = C`, con `C=85`, `D=69`, `u=max(|x|,|y|)`, `v=min(|x|,|y|)`.
Es lo ultimo que toca la senal, igual que en la consola. Calibracion contrastada con ares
(`controller/gamepad/gamepad.cpp:372`), que usa los mismos 85/69.

De paso la zona muerta del mando del anfitrion pasa de ser por ejes a ser **radial y con
reescalado desde su borde**: la de ejes recortaba un cuadrado y dejaba colar la esquina (un
stick con deriva en las dos direcciones entregaba un diagonal fantasma), y sin reescalar el
valor saltaba de 0 a 17 al cruzar el umbral en vez de arrancar desde cero.

## Con la GPU el RDP no costaba tiempo de invitado ni movia DPC_CLOCK (2026-09-09)

`Memory::rdpPace` (del cambio anterior) frena a la CPU del invitado contra el reloj de coste
del RDP, `rcp.rdpGclk`. Ese reloj -- y `DPC_CLOCK`, que es el registro que los juegos LEEN
para medirse -- solo los alimenta `SoftRdp::accountPixels`. Y `Memory::rdpRunJob`, cuando
parallel-RDP esta vivo, entrega el tramo de FIFO a `vrdp::runFifo` y **vuelve antes de pasar
por ahi**. Resultado: con la GPU activa el rasterizado le salia GRATIS al juego. `DPC_CLOCK`
clavado a cero y el freno del dominio RDP sin frenar jamas.

Es un hueco de semantica de hardware por si solo, y ademas el emulador corria mas suelto de
lo que corrio la consola justo en el modo que es la direccion del proyecto.

**Arreglo: un paseo de solo-coste sobre el mismo FIFO.** `SoftRdp::costOnly` (nuevo) hace que
el decodificador recorra los comandos y mantenga todo el estado (scissor, modos, imagenes,
tiles) pero **no escriba un solo byte de RDRAM** -- los pixeles buenos son los de la GPU. El
bucle por pixel no se ejecuta: cada tramo de scanline aporta su anchura de una vez, con los
mismos `xs`/`xe` que usa el rasterizado, asi que la cuenta de pixeles es IDENTICA y el paseo
cuesta O(altura) por primitiva en vez de O(area). Triangulos, `FILL_RECTANGLE` y
`TEXTURE_RECTANGLE` tienen los tres su atajo; las cargas de TMEM ya eran internas y siguen
cobrando por `accountTmem`.

Los pixeles se cobran como **escritos**. Sin z-buffer fiable en RDRAM (lo tiene la GPU) no se
puede saber cuales moririan en el test de profundidad, y el modelo de coste calibrado paga casi
lo mismo por un pixel muerto que por uno escrito (la diferencia es un trozo de escritura).
`Memory::rdpCostPass` lo engancha en la rama de la GPU, justo tras `vrdp::runFifo` y con el
MISMO punto de parada que devolvio la GPU, para que un comando partido por el borde del tramo
se cobre una sola vez. `KESTREL_RDPCOST=0` lo apaga para el A/B.

Medido en DK64 bajo parallel-RDP, durante la intro y la demo de atraccion:

| | antes | ahora |
|---|---|---|
| `DPC_CLOCK` por campo | 0 | 192.586 GCLK |
| ocupacion del RDP por campo | no medible | 18,5 % (de 1.042.709 GCLK a 62,5 MHz / 59,94 Hz) |

Ese 18,5 % contesta de paso una pregunta de la prueba de la liana: en esa escena el RDP **no**
es el palo largo, asi que cobrarlo no hace que DK64 pierda fotogramas ahi.

## Estado de la prueba de la liana de DK64 (2026-09-09)

Secuencia correcta, corregida por el usuario: los logos, el rap de DK, **UNA sola pulsacion de
START salta el rap**, y al poco arranca la demo de atraccion; la primera es la de las lianas.
Una segunda pulsacion en el titulo entra en el menu de partida, y ahi no salen demos nunca.
`scripts/dk_demo_hunt.py` lleva esa nota y el guion de caza reproduce el arranque completo.

Reproducido bajo parallel-RDP: tras el titulo, Donkey Kong aparece **nadando**, o sea que ha
caido al agua en vez de cruzar por las lianas. Se reproduce igual con SoftRDP.

Lo que este barrido DESCARTA, con medida:

| sospecha | medida | veredicto |
|---|---|---|
| el juego pierde fotogramas y la demo se desplaza | campos/flip = **2,00** sostenido (231 campos / 115 flips en la ventana de la demo, PRDP; 617/308 con SoftRDP) | descartada: 30 fps clavados, el arreglo de CPI de 2026-09-08 ya hizo su trabajo |
| el RDP no cuesta y por eso va suelto | ocupacion del RDP 18,5 % del campo (arriba) | no es el limite en esa escena |
| la lectura del mando | joybus 0x01 correcto y una lectura por cuadro (2026-09-08); puerta octogonal del stick arreglada (2026-09-09) | correcta |

Queda abierto. Lo siguiente a medir es si hay fotogramas perdidos **sueltos** que la media de
2,00 tapa: un solo cuadro de 3 campos ya desplaza el resto de la demo. `<scratchpad>/lag.py`
cuenta las transiciones de flip una a una en vez de promediarlas.

## La demo de DK64 NO pierde fotogramas: medido uno a uno (2026-09-09)

La media de campos por intercambio ya salia 2,00, pero una media tapa justo lo que importa:
a la demo de la liana le basta **un** cuadro de tres campos para que el resto de la
reproduccion se desplace. Asi que se ha contado cada intercambio por separado con
`KESTREL_FLIPLOG=1`, que imprime el campo de video exacto de cada escritura de `VI_ORIGIN`
desde DENTRO del emulador (sondear el contador por telemetria tiene jitter de +-1 campo y
falsearia precisamente los deltas de 1 y 3 que se buscaban).

Corrida de 330 s con parallel-RDP, un solo START en el campo 1523 para saltarse el rap:

| tramo | intercambios | 2 campos/cuadro | anomalias |
|---|---|---|---|
| logos + rap (campos 39..1522) | 685 | 88,91 % | 76 (66 de ellas de **1** campo) |
| titulo + demos DK TV (campos 1524..2695) | 547 | **99,45 %** | 3 |

Las tres anomalias de la demo son la entrada al titulo (delta=60, pantalla fija, y el delta=4
siguiente) y el ultimo intercambio al matar el proceso. Dentro de la demo la cadencia es
**exactamente 2 campos por cuadro, 30 fps clavados, cero fotogramas perdidos**.

Conclusion: el desfase de la demo de la liana **no** es perdida de fotogramas. Junto con lo
ya medido (ocupacion del RDP 18,5 %, lectura del mando correcta), la causa tiene que ser una
divergencia de LOGICA del juego, no de ritmo: la demo de atraccion es una grabacion de mandos
y algo que el juego lee vale distinto que en la consola.

Suelto, para mirar aparte: los 66 intercambios de **1 campo** durante el rap salen en parejas
cada ~10 campos. Huele a que ahi el juego mueve `VI_ORIGIN` por el desplazamiento de linea del
entrelazado (mismo buffer, direccion distinta), con lo que `viFlips` cuenta un intercambio que
no lo es. No afecta al invitado, pero si a la metrica.

## El RSP tenia un tope de instrucciones por tarea: era una suposicion de libultra (2026-09-10)

`junkrunner64` (SpellCraft, hecho con **libdragon**) se congelaba al empezar partida. En el
log salia esto en bucle:

```
[rsp] WARNING: budget exhausted at pc=0x244 (microcode hang?)
[dma!] SP->RDRAM sobre vectores: dram=0x000000/0x000040 len=64
```

Lo segundo es consecuencia de lo primero, y lo primero era **nuestro**.

`Rsp::start()` ponia `budget = 40'000'000` y `step()` corria
`while(!halt && maxInsns && budget)`. Al agotarse el saldo el nucleo metia un **BREAK
forzado** (HALT|BROKE + MI_SP). Eso da por bueno el modelo de libultra: *una tarea = un
BREAK*, el microcodigo arranca, hace su trabajo y para. Con ese modelo, 40 M instrucciones
sin parar solo puede ser un microcodigo colgado.

libdragon no funciona asi. `rspq` es una **cola persistente**: el planificador del RSP vive
en IMEM y su `RSPQCmd_WaitNewInput` (`include/rsp_queue.inc:417`) solo hace `break` cuando
la cola se **vacia**. Un juego que la mantiene alimentada encadena decenas de campos de
video sin que el RSP pare ni una vez, y se come el tope. Ahi le metiamos el BREAK: la CPU
veia una tarea terminada que no lo estaba, `rspq` perdia su estado, y los DMA siguientes
salian con la cabecera de tarea ya basura -- de ahi los `SP->RDRAM` a `dram=0x000000`.

En hardware real **no existe ningun tope de instrucciones**. El RSP corre hasta que su
microcodigo hace BREAK o hasta que la CPU le escribe HALT en `SP_STATUS`. Y quien devuelve
el control al llamante ya era `maxInsns`, no `budget`: Lockstep llama `step(1)` por
instruccion de CPU, el worker en modo hilos llama `step(~0)` con la tarea entera.

Asi que el saldo pasa a ser un **vigilante que solo avisa**. `Rsp::watchdog()` (rsp.cpp) se
llama cuando el saldo llega a cero, imprime una linea, vuelca la escena si
`KESTREL_RSPHANG=1` y **re-arma** otros 40 M. El tope duro sigue disponible a mano con
`KESTREL_RSPBUDGET=<instrucciones>` para bisecar un microcodigo de verdad colgado; por
defecto esta apagado. El aviso va limitado (los 4 primeros y luego 1 de cada 64) porque un
`rspq` vivo lo dispara cada ~0,6 s de tiempo invitado.

Medido en `junkrunner64` a 600 flips, las cuatro combinaciones de RCP x RDP:

| KESTREL_THREADS | parallel-RDP | antes | ahora |
|---|---|---|---|
| 1 | si | 27 s limpio | 23 s limpio |
| 1 | no | 37 s limpio | 34 s limpio |
| 0 | si | **rc=124, colgado** | 135 s, 4 avisos, **rc=0** |
| 0 | no | (colgaba a ratos) | 146 s, 4 avisos, **rc=0** |

Los avisos solo salen en Lockstep, y tiene sentido: ahi el RDP tambien lo mueve el hilo de
la CPU, asi que el `mfc0 DP_STATUS` / `bnez` de libdragon gira muchas mas instrucciones
esperando al RDP que en modo hilos, donde el RDP va en paralelo y contesta enseguida.

### De propina: `[dma!] ... sobre vectores` era un falso positivo

"Los vectores de excepcion (0x0-0x400) no son destino legitimo de ningun DMA" tambien es un
invariante de **libultra**, no del hardware: ahi el kernel del juego pone sus manejadores y
pisarlos es un fallo real. El N64 no protege esa zona de ninguna manera, y libdragon mete
estructuras suyas en RDRAM baja (`dram=0x0001a0` / `0x0001a8` en junkrunner64), disparando
el aviso decenas de veces por campo. Pasa a ser opt-in con `KESTREL_DMAWARN=1` y cortado a
16 lineas: es diagnostico para depurar un kernel libultra, no una condicion de error.

## `PI_STATUS` IO_BUSY se apaga solo: snapper64 no arrancaba (2026-09-10)

`snapper64` (bateria de tests RDP de HailToDodongo, hecha con **libdragon**) no llegaba ni a
configurar el VI: tras 1151 campos seguia con `origin=0, width=0, ctrl=0, flips=0`. La CPU
estaba clavada en `pc=0x8005b6c8`, que es el `dma_wait()` de libdragon:

```mips
    lw   v0, 16(v1)        # v1 = 0xA4600000, +0x10 = PI_STATUS
    andi v0, v0, 0x3       # DMA_BUSY | IO_BUSY
    bnez v0, -8
```

El bit que no bajaba era **IO_BUSY** (`PI_STATUS` bit 1). Lo ponia `Memory::cartWrite` cuando
una escritura de la CPU se engancha al bus del PI, y lo bajaba **solo** `Memory::cartRead`.
Es otra suposicion de libultra: alli el patron es escribir y despues leer del cartucho, asi
que el latch siempre encontraba quien lo caducase. libdragon escribe y despues espera en
`PI_STATUS` sin tocar el cartucho: el bit se quedaba puesto para siempre.

En hardware la escritura pendiente dura lo que dura el ciclo del bus del PI y despues el bit
cae; **nadie tiene que leer el cartucho para que baje**. El plazo ya existia en el nucleo
(`CART_LATCH_TTL`, medido en reloj de invitado), solo faltaba dejarlo vencer tambien por el
camino de lectura del registro. `Memory::piIoDecay()` (memory.cpp) hace exactamente eso y se
llama desde `mmioRead32` case 0x10 y desde `cartRead`, que antes repetia el codigo inline.
Una lectura de `PI_STATUS` inmediatamente despues de la escritura sigue viendo IO_BUSY
puesto, igual que en HW: el plazo no cambia, solo deja de depender de que alguien lea el
cartucho.

Con el arreglo, snapper64 arranca y renderiza: `fields=4440, flips=4025, origin=6651904,
width=320` en menos de 15 s. `gate_all` 430 s y `gate_prdp` 323 s, ambos rc=0: systemtest
0/3721 en los siete modos, md5 sm64 `d35bd8aa9b13d459ce9332c07a79a53a` (soft) y
`b5521b24d8fc280fbf102df22d7d30cb` (prdp) sin cambio, krom 371/371 con regress=0 y nodump=0
en los dos (mean_exact 88,73 interp / 89,27 prdp).

## Por que las ROMs de libdragon iban lentas: dos causas, ninguna era el RDP (2026-09-10)

Medido a 600 intercambios en `junkrunner64` (libdragon) contra `Super Mario 64` (libultra),
modo por defecto (hilos + parallel-RDP):

| | antes | tras LDL/LDR | tras `wasHalted` |
|---|---|---|---|
| pared (junkrunner64, 600 flips) | 21 s | 21 s | **17 s** |
| Mips emulados | 64,7 | 66,4 | **82,6** |
| velocidad N64 (CPU) | 89,3% | 90,7% | **115,9%** |
| `cpuWait` | 37% | 36% | **5%** |

SM64 tambien sube de paso: 151 -> 161 Mips, 172% -> 186%, `cpuWait` 17% -> 10%.

Antes de encontrarlas se descarto el sospechoso obvio: el **regulador del RDP**
(`Memory::rdpPace`). Con `KESTREL_PACESLACK` gigante (freno desactivado de hecho) el tiempo de
pared no se movia -- 21 s las dos veces, `cpuWait` seguia en 36%. No era el freno.

### 1. El JIT de CPU no absorbia LDL/LDR/SDL/SDR

`emitInterpOp` (`jit.cpp`) admitia LWL/LWR/SWL/SWR pero no sus versiones de 64 bits, asi que
el bloque se declinaba entero en la primera. No es un caso raro: **GCC (libdragon) resuelve
una copia desalineada de 64 bits con `ldl`/`ldr` + `sdl`/`sdr`, mientras que IDO (libultra)
usa las de 32.** El perfil de junkrunner64 daba el 52% de las muestras en un bucle de
`0x8001b184` que las lleva cada cuatro instrucciones:

```mips
    ldl v1,0(v0)
    ldr v1,7(v0)
    sdl v1,8(s2)
    sdr v1,15(s2)
```

Van por el mismo trampolin de interprete que las de 32 (memoria, sin control de flujo); el
volcado dirigido ya nombraba `rs` y `rt`, solo faltaba anadir LDL/LDR a las que escriben
`gpr[rt]`. **+4,8%** en junkrunner64, sin cambio en SM64 (no emite ninguna).

### 2. `rspAwaitIdle()` bloqueaba en CLEAR_HALT aunque el RSP ya estuviese corriendo

La escritura de `SP_STATUS` (`memory.cpp`) llamaba a `rspAwaitIdle()` ante **cualquier**
CLEAR_HALT suelto, en modo hilos. El motivo era real pero solo aplica a un LANZAMIENTO: la
tarea anterior tiene que publicar su estado antes de que la CPU vea "terminada". Con el nucleo
**ya corriendo**, un CLEAR_HALT es un no-op en hardware -- limpia un bit que ya esta limpio, no
lanza nada, no hay nada que ordenar.

Y libdragon lo escribe constantemente. `rspq_flush_internal()` (`src/rspq/rspq.c:1165`), en
CADA vaciado de cola y **dos veces seguidas a proposito**:

```c
*SP_STATUS = SP_WSTATUS_SET_SIG_MORE | SP_WSTATUS_CLEAR_HALT | SP_WSTATUS_CLEAR_BROKE;
__asm("nop; nop; nop; b 1f; 1:nop; nop; nop; nop; nop; nop;");
*SP_STATUS = SP_WSTATUS_SET_SIG_MORE | SP_WSTATUS_CLEAR_HALT | SP_WSTATUS_CLEAR_BROKE;
```

Como `rspq` es cola persistente y solo hace break cuando se **vacia** (ver la seccion del
vigilante del RSP), cada uno de esos avisos clavaba a la CPU emulada hasta que el worker se
comiese la cola entera: **37% del tiempo de pared**, con el worker del RSP ocupado solo un 30%.
El comentario del propio libdragon lo dice ahi mismo: un emulador deberia *resincronizar* CPU
y RSP en `SP_STATUS`, no bloquear hasta el BREAK.

El arreglo ata la espera a `wasHalted`, la MISMA condicion que ya usaba el lanzamiento tres
lineas mas abajo. Lockstep no se toca (133 s a 600 flips, igual que antes).

Los dos cambios pasan `gate_all` y `gate_prdp` con systemtest 0/3721 en los siete modos, md5
de SM64 sin cambio en las dos ramas y krom 371/371 con regress=0 y nodump=0.

## La captura de telemetria metia la cobertura en el canal alfa (2026-09-10)

`capture_framebuffer` sobre snapper64 devolvia una pantalla **en blanco**: el menu no salia
por ningun lado. En RDRAM estaba dibujado perfectamente -- se leia letra por letra con
`mem.read` -- y aun asi el PNG salia vacio. La sospecha inicial (que el modo repeat del MI,
que snapper64 usa via `__mi_memset64` de libdragon, no estuviera emulado y las escrituras de
64 bits de la CPU se perdieran) era **falsa**: `Memory::miRepeatStore` + el armado en
`MI_MODE` coinciden instruccion a instruccion con `libdragon/src/mi_memset.S`, y snapper64 no
imprime su aviso "MI-Rep. not emulated, using fallback".

El fallo estaba en el **visor**, no en el emulador. `cmdViCapture` (`src/telemetry/server.cpp`)
copiaba el ultimo byte del pixel de 32bpp al canal alfa del PNG. Ese byte **no es alfa**: es
la **cobertura** (`coverage`) que el VI usa para el antialias de bordes, y el DAC del N64 saca
siempre imagen opaca. Todo lo que dibuja la CPU deja cobertura 0, asi que salia con alfa 0 --
transparente -- y el visor lo componia sobre blanco. Solo se veia lo que habia pintado el RDP,
que si deja cobertura. En 16bpp era todavia peor: ahi la cobertura es el bit 0 del pixel, asi
que desaparecia cualquier pixel cuyo bit menos significativo fuera 0.

La captura pasa a salir **opaca** siempre. La cobertura, si algun dia hace falta, es un plano
aparte, no el alfa. La rama de GPU (`vrdp::scanout()`) no se toca: parallel-RDP ya entrega
RGBA opaco.

Tras el arreglo el menu de snapper64 se captura tal cual:

```
             < Failed [ALL] Options >
  Run All                          Results
  RAM 9th Bit - CPU->CPU           ----/0004
  RDP Fill Mode Tri (Sweep)        ----/2048
  ...
  C: Select / A: Run Test / B: Dump Test / S: Stop Test
```

Es un arreglo de **clase**: explica todas las "capturas en blanco" anteriores, que se venian
achacando al nucleo. Cambio de telemetria puro, sin efecto en emulacion (systemtest 0/3721 en
los siete modos, md5 de sm64 identico en interp y prdp, krom regress=0).

## Los registros DPS (0x0420_0000) no existian: el puerto de test del RDP (2026-09-10)

`snapper64` trae un grupo entero, `RDP Test-Mode - Span R/W`, que daba **0 de 32**. No era
precision: era que el bloque de registros **DPS** (Display Processor Span) sencillamente no
estaba mapeado. Lo comprobado antes de tocar nada: no lo implementan ni kestrel64, ni ares, ni
libdragon, ni parallel-rdp (barrido local exhaustivo, cero resultados).

Que es. El RDP guarda internamente un **buffer de tramos** (spans) y `0x0420_0000` es el puerto
por el que la CPU puede leerlo y escribirlo:

| Registro | Desplazamiento | Que hace |
|---|---|---|
| `DPS_TBIST` | +0x00 | autotest de la TMEM (11 bits) |
| `DPS_TEST_MODE` | +0x04 | abre el puerto (1 bit) |
| `DPS_BUFTEST_ADDR` | +0x08 | elige la palabra, **7 bits** |
| `DPS_BUFTEST_DATA` | +0x0C | mueve el dato de/hacia esa palabra |

La forma del RAM interno es lo interesante, y es lo que mide el test: el registro de direccion
es de **7 bits**, asi que la ventana da la vuelta cada **128 palabras**. Esas 128 palabras son
**32 entradas de tramo de 4 ranuras**, y de las cuatro ranuras solo tres tienen registro fisico
detras:

- ranura 0 y 1: palabra completa de 32 bits,
- ranura 2: **solo 8 bits** -- es la cobertura del tramo, el resto se pierde,
- ranura 3: **no existe** -- se lee como cero y las escrituras se van a la nada.

snapper64 escribe 1024 palabras seguidas con cuatro patrones distintos y comprueba las 4096
lecturas contra exactamente ese enmascarado (`maskValue()` en `RDPTestModeRW.cpp`: `i%4==2` ->
`& 0xFF`, `i%4==3` -> `0`). Cualquier programa que barra la ventana ve ese patron, no solo un
test: es la forma real de la memoria interna del RDP.

Implementado en `src/core/memory.{hpp,cpp}` como almacenamiento mas los dos ayudantes
`dpsSpanRead()` / `dpsSpanWrite()` que aplican el enmascarado, y anadido a la foto de estado
(`savestate.cpp`, version 8 -> **9**). Lo que **no** se modela es que el rasterizador alimente
ese buffer al dibujar: eso es estado interno del RDP que parallel-RDP no expone, y es
justamente el otro grupo (`Test-Mode Span Tri`, 216 tests) -- queda anotado en `docs/GAPS.md`.

Resultado: `RDP Test-Mode - Span R/W` pasa de **0000/0032** a **0032/0032**.

### El marcador completo de snapper64, y que dice

Aprovechando la bateria entera en `build-prdp`: **4182 / 6632**. Dos conclusiones que valen mas
que el numero:

1. **parallel-RDP puntua exactamente igual que nuestro SoftRDP, grupo a grupo.** Los mismos
   2450 fallos en los mismos sitios. Eso descarta de golpe "precision del rasterizador": son
   **funciones que faltan** en los dos.
2. **Casi nada de esto es un problema de tiempos.** El unico bloque que mide latencia del cauce
   del RDP es `Rect No-Sync` (60 tests de 6632), y ahi parallel-RDP no puede ganar por
   construccion: aplica cada orden de forma atomica.

El bloque gordo que **si** es arreglable es el triangulo en ciclo FILL (2055 tests): comparando
pixel a pixel con la referencia de consola (los modos `Ref` de snapper64 copian la captura de
hardware dentro de la superficie) sale que la consola escribe **bytes parciales** en los bordes
del tramo -- pixeles con solo el byte R puesto. El tramo en FILL se calcula en bytes/palabras de
64 bits, no en pixeles. Ese es el siguiente objetivo.

## La cache estaba emulada pero no costaba nada (2026-09-10)

Pregunta del usuario: *"y no tendras que meter eso igual de cache i?? como el otro emulador
para corregir las lianas??"*. La respuesta corta es **la cache ya esta, lo que falta es su
coste**, y ahora ya se puede cobrar.

Lo que habia desde hace mucho, y sigue estando:

| pieza | donde |
|---|---|
| `ICacheLine icache[512]` (16 KB, linea de 32 B) | `src/cpu/cpu.hpp` |
| `DCacheLine dcache[512]` (8 KB, linea de 16 B, bit sucio) | `src/cpu/cpu.hpp` |
| `dcRead`/`dcWrite` en linea con comparacion de tag | `src/cpu/cpu.hpp` |
| `dcMiss` (write-back + relleno), `dcFlush`, `dcFill` | `src/cpu/cpu.cpp` |
| `icFetch`/`icFill` -- ejecuta codigo *stale* si un DMA pisa RDRAM sin invalidar, como el HW | `src/cpu/cpu.cpp` |
| la instruccion `CACHE` completa (`cacheOp`) | `src/cpu/cpu.cpp` |
| integracion en el dynarec (`kestrel_jitCACHE`, `dcOff`) | `src/cpu/jit.cpp` |
| las dos caches en el savestate | `src/core/savestate.cpp` |

Lo que NO habia: **ni un ciclo de coste**. `dcMiss()` empezaba con `dcMisses++;` y ahi se
acababa. El reloj era plano -- `cpi256 = 179` (CPI 1,4) para toda instruccion, pasee por RDRAM
o no. Es justo el agujero que m64p cerro para las lianas de DK64: la fase del juego respecto al
VI depende de donde caen los fallos, y con un CPI constante no cae en ningun sitio.

### Los dos obstaculos, que no eran la cache

**1. El latch del timer era una igualdad.** `if(Count == Compare) timerIntr = true` solo funciona
mientras Count avanza 0 o 1 por instruccion. Un fallo cuesta ~60 ciclos de CPU = ~30 ticks de
Count *de golpe*: Count pasaria POR ENCIMA de Compare y la interrupcion del temporizador se
perderia entera. Ahora lo hace `CPU::countAdd()`, que comprueba si Compare cae DENTRO del tramo
`(old, old+ct]`; con `ct == 1` es exactamente la igualdad de antes, bit a bit.

**2. Las guardas de borde del dynarec comparaban ops contra ticks.** En `jitTryBlock`:

```cpp
u32 d = cmp - cnt;                 // ticks hasta Count==Compare
if(d <= K) { JDECL(DR_TIMER); return 0; }   // K = OPS del bloque
```

Eso solo es conservador mientras `ticks(ops) <= ops` -- y por eso `cpiFromEnv()` acota
`cpi256 <= 256` con un comentario que lo dice. Ahora se compara contra `countTicksMax(K)`, la
cota superior de ticks que puede costar el bloque (peor racha: 2 fallos por op). Con el coste
apagado `countTicksMax(K) == K` y las guardas quedan **byte a byte** como estaban. El permiso
de la cadena, que se descuenta en ops pero lo acota un margen en ticks, se convierte con
`opsForTicks()`, la inversa conservadora.

### Y el reloj no se parte en dos

El campo de video (`Memory::viTick` / `viFieldInsns`), la lectura de `VI_V_CURRENT`, el plazo
del SI y el decaimiento del pestillo del PI (`Memory::cartNow`) miden el tiempo en
**instrucciones retiradas**. Si las paradas solo movieran Count, el reloj del invitado y el del
video correrian a ritmos distintos -- que es el bug de "dos relojes" que documenta
`Clocks::cyclesPerInsn` y que ya paso una vez (750 k instrucciones por campo en el tick contra
1,56 M en la lectura). Por eso las paradas se traducen tambien a **ops equivalentes**
(`stallOps`, con `1 op = cpi256/128 ciclos`) y las suman `viTick` y `cartNow`. Un campo con
muchos fallos hace MENOS trabajo de CPU, que es lo que pasa en la consola.

### Lo que mide

`KESTREL_CACHECOST=<ciclos>` (`1`/`on` = 60 ciclos = ~640 ns de latencia de RDRAM a 93,75 MHz;
`0` = apagado = **defecto**). Al cortar, el emulador imprime `[cpi] base X real Y`. Con 400
intercambios por juego:

| juego | fallos D$ | fallos I$ | CPI que anaden | total con base 1,0 | CPI medido aparte |
|---|---|---|---|---|---|
| SM64 | 0,745 % | 0,006 % | +0,451 | 1,451 | -- |
| DK64 | 0,399 % | 0,006 % | +0,243 | 1,243 | **1,19** |
| Perfect Dark | 0,250 % | 0,013 % | +0,158 | 1,158 | **1,45** |

Esto es lo que hacia falta para poder *justificar* el numero en vez de elegirlo: el CPI deja de
ser un gusto y pasa a ser "1,0 de canalizacion mas lo que la cache le cueste a ESE juego". DK64
cuadra con su medida independiente (1,243 contra 1,19). Perfect Dark no: sale demasiado barato.

### Por que sigue apagado de fabrica

El `kCpiDefault256 = 179` de hoy **no es** el CPI de canalizacion del VR4300, es un CPI
*efectivo* medido sobre juegos: ya lleva dentro el coste medio de los fallos, promediado.
Encender el coste sin bajar antes la base a la canalizacion pura contaria la penalizacion dos
veces. Y bajarla a 1,0 hoy dejaria a Perfect Dark por debajo de su propia cota inferior.

Lo que falta esta en `docs/GAPS.md`, por orden: (1) cobrar los accesos **no cacheados** -- un
load a KSEG1 paga la latencia entera de RDRAM y aqui no cuesta nada, y Perfect Dark corre
mapeado por TLB usando KSEG1 a manos llenas; (2) la asociatividad (aqui las dos caches son de
mapeo directo, en la VR4300 son de 2 vias, o sea aqui se falla de MAS); (3) recalibrar la base
y rehacer entero el barrido de "que falta para mover el defecto".

Con el defecto (`KESTREL_CACHECOST=0`) el emulador se comporta exactamente como antes.
`systemtest` da `0/3721 · 0/2 · 0/6` en interprete y dynarec **con el coste apagado y tambien
encendido a 60**. El savestate sube a version 10 (`stallCycles`, `stallOps`, `stallOpsRem`: son
reloj de invitado a medio consumir, igual que `countFrac`).

## Los accesos no cacheados SI cuestan, pero NO son la explicacion (2026-09-10)

Con la cache ya cobrando ciclos ([[seccion anterior]]) el CPI de Perfect Dark se quedaba en
1,158 contra un suelo medido de 1,45. El sospechoso obvio: **KSEG1**. Un load a memoria no
cacheada no mira la cache, va al bus y paga la latencia entera de RDRAM (~640 ns = ~60
ciclos a 93,75 MHz). PD toca registros del RCP constantemente. Parecia cerrado.

Se implemento con su propia perilla, `KESTREL_UNCACHEDCOST` (`0`/`off` por defecto,
`1`/`on` = 60 ciclos, o un numero), separada de `KESTREL_CACHECOST` a proposito: aunque la
cifra coincida son dos costes DISTINTOS, y solo con perillas separadas se puede medir uno
sin el otro.

**Solo se cobran las LECTURAS.** En la VR4300 los stores no cacheados son *posted*: el bufer
de escritura se los queda y la CPU sigue; solo para si llega otro store antes de que el
anterior drene. Cobrar cada store como si fuera sincrono seria inventarse una parada que el
hardware no tiene, y falsearia al alza justo los juegos que mas escriben en registros del
RCP -- es decir, justo el caso que se queria medir.

Puntos de cobro (`chargeUncached()`): las cuatro entradas `CPU::read8/16/32/64` cuando el
destino no es cacheable, `LL` y `LLD`, y los dos ayudantes de memoria del dynarec. El camino
rapido que emite el JIT no hace falta tocarlo: solo cubre ckseg0 dentro de RDRAM
(`cmp eax, jitRdramSz` / `jae`), asi que todo lo no cacheado cae ya en los ayudantes en C.

### El resultado mata la hipotesis

| Juego | lecturas no cacheadas / retiradas | +CPI que aportan | CPI final | suelo medido |
|---|---|---|---|---|
| SM64 | 0,021 % | +0,013 | 1,463 | ~1,45 |
| DK64 | 0,005 % | +0,003 | 1,244 | ~1,19 |
| Perfect Dark | 0,032 % | +0,019 | 1,199 | **~1,45** |

Dos por diez mil. El "nunca en bucles calientes" de la guia de optimizacion funciona: los
juegos comerciales ya evitan KSEG1 en lo que se ejecuta mucho. Perfect Dark sigue a 1,199
contra 1,45. **KSEG1 no explica nada.** Queda implementado igual porque es semantica real
del hardware y suma cuando se enciende, pero como hipotesis esta refutada, y asi consta en
`docs/GAPS.md` -- refutada, no callada.

### Sesgo conocido que queda

`SWL`/`SWR`/`SDL`/`SDR` se emulan como lectura-modificacion-escritura. Sobre memoria
cacheada eso es correcto (un store parcial que falla en D-cache rellena la linea de verdad),
pero sobre memoria NO cacheada se cobra una lectura que el hardware no hace. Con tasas de
0,03 % es ruido; anotado por si algun dia deja de serlo.


## Dos relojes, un plazo: el cuelgue del SI con el coste de cache (2026-09-10)

Al intentar medir el CPI de la FPU con `KESTREL_CACHECOST=60` salio una regresion que las
puertas no cogian, porque `gate_all` nunca enciende esa perilla: **SM64 arrancaba y no
dibujaba nada**. 300 campos de video, 0 intercambios de buffer, 0 syncs del RDP, **0 lecturas
de mando**, `vi_origin=0x27f`. El perfilador decia que el 99,04 % de las muestras estaban en
`0x80246DD8 beq zero,zero,80246dd8`, justo detras de un `jal 803236f0` (`osSetThreadPri(NULL,0)`):
el hilo ocioso de SM64. Los campos del VI SI avanzaban y la interrupcion del VI SI llegaba;
lo que no corria nunca era el hilo principal.

Era dependiente de la magnitud (`=2` -> 87 intercambios, `=8` -> 1, `=30`/`=60` -> 0) y no era
cosa del dynarec (el interprete se colgaba igual). Para partirlo en dos hicieron falta dos
herramientas nuevas:

* **`KESTREL_MAXFIELDS=<n>`** (`src/core/system.cpp`): tope de parada por CAMPOS de video. Los
  otros dos topes (`MAXFLIPS`, `MAXSYNCS`) cuentan trabajo del RCP, o sea que no sirven justo
  cuando mas falta hacen -- un juego que arranca y nunca dibuja no se para solo y hay que
  matarlo por timeout a ciegas, sin la telemetria de cierre.
* **`KESTREL_STALLCLOCK`** (`src/cpu/cpu.{hpp,cpp}`): perilla de biseccion del ACOPLE de las
  paradas al reloj de invitado. `1` (defecto) los dos acoples; `vi` solo `guestOps()` ->
  `viTick`; `cart` solo `cartNow()` -> PI/SI; `0` ninguno. No apaga el cobro de ciclos ni la
  telemetria: separa "cobrar mal" de "acoplar mal".

La biseccion dio el culpable en un paso: `vi` funcionaba (95 intercambios), `cart` no (0).

### La raiz

`Memory::siDma()` arma el plazo de la transaccion del joybus en el reloj de invitado:

```cpp
siDoneAt = cartNow() + usToInsns(us);   // cartNow() = retired + jitPending + stallOps
```

y el bucle principal lo vencia en OTRO reloj:

```cpp
if(memory.siBusy && cpu.retired >= memory.siDoneAt) memory.siFinish();   // <- solo retired
```

Con el coste de cache apagado los dos relojes son el mismo y no se nota. Encendido, `siDoneAt`
nace desplazado por **todas las paradas acumuladas desde el arranque**, no por lo que dura la
transaccion: cuanto mas lleva corriendo el juego, mas lejos queda el plazo. `retired` acaba
alcanzandolo, pero cientos de miles de instrucciones tarde, asi que `SI_STATUS.DMA_BUSY` se
queda pegado, la interrupcion del SI no llega, `osContStartReadData` no vuelve nunca y el
kernel de libultra no despierta al hilo del juego. De ahi las 0 lecturas de mando y el hilo
ocioso al 99 %.

**Arreglo**: vencer el plazo en el reloj en que se arma (`memory.cartNow() >= memory.siDoneAt`).
Una linea, y es la semantica correcta con o sin la perilla: un plazo tiene que nacer y morir en
el mismo reloj. La guarda del JIT (`jit.cpp`, `mem->siDueIn(mem->cartNow())`) ya usaba
`cartNow()`, o sea que ademas los siete modos vuelven a estar de acuerdo en el instante exacto
de `MI_SI`.

Verificado: SM64 con `KESTREL_CACHECOST=60` pasa de 0 a **95 intercambios / 96 syncs / 96
lecturas de mando** en 300 campos, identico a la corrida sin coste, y `STALLCLOCK=1` y
`STALLCLOCK=cart` dan ya el mismo resultado.

### Leccion para las puertas

Ningun gate enciende `KESTREL_CACHECOST`, asi que este fallo podia vivir indefinidamente. El
patron -- "plazo armado en un reloj, vencido en otro" -- hay que buscarlo tambien en el PI
(`cartLatchExpiry`, que si usa `cartNow()` en los dos lados) y en cualquier plazo futuro del
planificador de eventos.


## El audio de DK64: el ritmo era exacto, el hipo era del cebado (2026-09-10)

Reporte del usuario: "el audio se entrecorta, se hace mas grave" y, en DK64, "va acelerado".
Medido en vez de supuesto, con `KESTREL_AUDIOSTAT=1` y el limitador puesto:

**1. El ritmo de produccion es exacto.** DK64 es PAL (`region 'P' -> PAL (50.00 campos/s)`,
bien detectado) y el AI abre el sumidero a 22 049 Hz. Restando tandas para quitar el silencio
del arranque:

| tramo | campos | segundos de invitado | fotogramas empujados | Hz efectivos |
|---|---|---|---|---|
| 250 -> 500 | 250 | 5,0 | 110 216 | 22 043 |
| 500 -> 1000 | 500 | 10,0 | 220 432 | 22 043 |

22 043 contra 22 049 = **0,03 % de desviacion**. No hay deriva de tono ni de velocidad en el
audio; el juego produce exactamente lo que le toca.

**2. "Acelerado" es correr sin limitador.** 500 campos PAL = 10,0 s de invitado; medido:
`KESTREL_THROTTLE=1` -> 10,48 s de pared (los 0,48 son el arranque), `KESTREL_THROTTLE=0` ->
**5,70 s = 1,76x tiempo real**. El automatico (`rt::throttle == -1`) limita solo si hay ventana,
asi que una sesion con ventana ya va bien; una corrida sin ventana va a 1,76x y suena rapida.

**3. El hipo SI era nuestro, y estaba en el cebado del sumidero.** `feederLoop` esperaba un
colchon de `kPrimeSamples = kBufSamples * 2` (dos bufers) y, en cuanto lo tenia, encolaba los
**cuatro** bufers del dispositivo de golpe. Los dos ultimos salian a medias: `ringPull` rellena
de ceros lo que no hay. Y la comprobacion de "se acabo el colchon" estaba DESPUES de servir el
hueco, o sea que el silencio ya iba encolado. Medido en DK64: **9 616 muestras de silencio por
arranque, la misma cifra corriera 250, 500 o 1000 campos** -- un hipo fijo al empezar a sonar,
no hambre continua.

Arreglo, dos piezas:
* `kPrimeSamples = kBufSamples * kNumBufs`: el colchon minimo es lo que el alimentador va a
  encolar de golpe, no la mitad.
* Antes de cada `ringPull`, si no hay bufer ENTERO se descebra y se sale del bucle. Lo ya
  encolado sigue sonando mientras se rehace el colchon, y nunca se encola un bufer medio mudo.

Resultado, con el limitador puesto:

| ROM | antes | despues |
|---|---|---|
| DK64 250/500/1000 campos | silencio 5,69 % / 2,61 % / 1,17 %, cortas 17 | **0,00 % / 0,00 % / 0,00 %, cortas 0** |
| SM64 600 campos (32 006 Hz) | -- | **0,00 %, cortas 0** |

Es cambio del anfitrion: no toca ni un bit de estado de invitado.

## El RSP tambien corre mientras la CPU esta parada en la cache (2026-09-10)

Segunda entrega de "un plazo nace y muere en el mismo reloj", esta vez sin cuelgue: el
acoplamiento CPU:RSP media la CPU en **instrucciones retiradas** y no en tiempo de invitado.

**Donde.** Dos sitios, el mismo error:

- Lockstep, `src/core/system.cpp`: `rspPhase += rspStepNum` una vez por instruccion retirada.
- Threaded, `Memory::rcpPace` / `rspPace` / `rdpPace` (y la llamada del prologo del dynarec en
  `jit.cpp`): la base del episodio y el adelanto se tomaban de `cpu.retired`.

**Por que esta mal.** El ratio que sale de `Clocks` es pasos de RSP por instruccion-equivalente
de CPU. Una instruccion que falla en la D$ cuesta ~60 ciclos de latencia de RDRAM, y durante
esos 60 ciclos el RSP **sigue corriendo a 62,5 MHz**. Contando solo retiradas, al RSP le tocan
menos pasos de los que le tocan de verdad, y el sesgo aprieta justo en las escenas con mas
fallos de cache. En Threaded era ademas coherente consigo mismo pero con un reloj distinto del
de Lockstep, y que los dos modos den el MISMO md5 es una invariante de las puertas.

**Arreglo.** Los dos lados miden ya en `cpu.guestOps()` = retiradas + paradas convertidas a
instrucciones-equivalentes (`stallOps`), que es el mismo reloj en que nacen y vencen el campo
de video, el plazo del SI y el latch del PI:

```cpp
u64 nowGuestOps = cpu.guestOps();
u64 dGuestOps   = nowGuestOps - lastGuestOps;
lastGuestOps    = nowGuestOps;
if(memory.rcpMode == Memory::RcpMode::Lockstep && memory.rsp.running && dGuestOps) {
  rspPhase += rspStepNum * dGuestOps;
```

La referencia se reengancha al salir de un bloque del dynarec: ese camino solo se toma con el
RSP parado, asi que lo que avance el reloj ahi dentro no le toca al RSP y no debe acumular
fase. Con `KESTREL_CACHECOST` apagado `dGuestOps` vale 1 por instruccion y el binario se
comporta byte a byte como antes.

**Medido** (DK64 PAL, 300 campos de video, `KESTREL_MAXFIELDS=300`):

| coste | modo | intercambios | syncs RDP | retiradas |
|---|---|---|---|---|
| 0  | Lockstep | 74 | 56 | 402M |
| 0  | Threaded | 74 | 56 | 402M |
| 60 | Lockstep (antes) | 74 | 31 | 316M |
| 60 | Lockstep (ahora) | **76** | 31 | 320M |

Sin coste los dos modos coinciden EXACTO. Con coste, Lockstep sigue siendo determinista (3 de 3
corridas identicas antes y despues) y el RSP recibe ahora los pasos que le tocan durante las
paradas.

**De paso, y esto es lo gordo del dia: el modo Threaded NO es determinista.** No lo trae este
cambio y no tiene que ver con el coste de cache -- la primera version de esta nota decia lo
contrario porque se escribio con UNA corrida por configuracion. Con cuatro, DK64 PAL a 300
campos y `CACHECOST=0` da **72 / 70 / 73 / 73** intercambios y 56 / 53 / 55 / 56 syncs, con
`origin` alternando entre `0283c0` y `0be3c0`, mientras Lockstep clava 74 / 56 las tres veces.
SM64 igual: 71 / 95 / 95 en Threaded contra 95 fijo en Lockstep. Tampoco es el acople de las
paradas: con `CACHECOST=60 STALLCLOCK=0` sigue bailando.

Las retiradas SI son estables (402M) porque el bucle pide exactamente `viFieldInsns` por campo;
lo que baila es donde caen las cosas dentro del campo. La causa es que los workers levantan
`MI_SP` (`src/rsp/rsp.cpp`, al llegar al BREAK) y `MI_DP` cuando terminan en tiempo de **pared**:
el invitado ve la interrupcion en una instruccion distinta cada corrida y el hilo que esperaba
despierta antes o despues. Las puertas no lo cazan porque validan "Lockstep == Threaded" con
SM64 a 60 campos, que aun no ha divergido.

**Threaded determinista (2026-09-10, docs/GAPS.md 3b -- RESUELTO).** En Threaded los workers
levantaban `MI_SP`/`MI_DP` en tiempo de PARED: dos corridas del mismo binario daban partidas
distintas (DK64 a 300 campos: 72/70/73/73 intercambios contra 74 fijo de Lockstep; SM64
71/95/95 contra 95). Arreglado con dos piezas que aplican la regla de siempre -- *un plazo nace
y muere en el mismo reloj*: (1) el **paseo de coste del RDP va delante del dibujado**, asi que
`rcp.rdpGclk` lleva el coste del tramo desde el principio en vez de saltar al final; (2)
**barreras de invitado** para los dos dominios (`dpBarrierOps`, `spBarrierAt`, bits 2 y 3 de
`rcpPend`, metidas en `rcpDueIn` y con salvavidas de 20 ms): la CPU no puede pasar del instante
de invitado en que la tarea en vuelo termina. Resultado: `spLate`/`dpLate` = **0** -- ningun
plazo nace vencido --, DK64 clava la traza por campo 13 corridas de 13 y SM64 4 de 4, y las dos
coinciden con Lockstep linea a linea a 300 campos. Cuesta ~10 % de pared en DK64 (barrera del
RDP; la del RSP es gratis) y sigue por encima de tiempo real. Perillas `KESTREL_DPBARRIER=0` /
`KESTREL_SPBARRIER=0` / `KESTREL_FIELDTRACE=1` (traza por campo, para bisecar).

**Verificacion.** `gate_all` rc=0 en 460 s y `gate_prdp` rc=0 en 368 s: siete modos
`Base 0/3721 Timing 0/2 Cycle 0/6`, md5 de sm64 `d35bd8aa9b13d459ce9332c07a79a53a` (interp) y
`b5521b24d8fc280fbf102df22d7d30cb` (parallel-RDP) sin cambio, krom interp 371/371
`88,73`/`92,08` con regress=0 improve=0 new=0, krom prdp 371/371 `89,27`/`92,56` con regress=0
improve=2 (los dos Cube animados de siempre, desfase de cuadro), nodump=0.


## 2026-09-11 — Threaded determinista de verdad: horario del RDP en tiempo de envio + aparcamiento del RSP

Lo de arriba (2026-09-10) dejaba clavadas todas las columnas que el invitado puede ver, pero
quedaba una que no: `rsp=` (los ciclos del RSP). Derivaba sobre 104-115 M y las columnas de
invitado de DK64 solo cuadraban hasta el campo 206. Cerrado hoy. Detalle completo en
`docs/history/SUBSCHED-2026-09.md`; resumen:

- **Horario del RDP en tiempo de envio.** `rdpSubmit` corre el modelo de coste bajo `rdpMx` y
  archiva el tramo entero (`dpScheduleSpan`) con instante de arranque y de cierre en un anillo
  de 256; el worker solo pinta. Ocupado/libre, `DPC_CURRENT` y `END_VALID` salen de ese anillo
  y del reloj de QUIEN pregunta, nunca del estado del anfitrion.
- **Reloj exacto del RSP** (`exactCycles`/`publishExact`, `Memory::rspGuestNowAt`): el lado del
  RSP pregunta con su propio instante de invitado.
- **La fuga que quedaba no era desorden de envio** (`ooo=0` en todas las corridas: la barrera de
  invitado del SP ya ata la CPU por detras del RSP) sino **lecturas de horario rancias**: el
  microcodigo sondea `DPC_CURRENT` desde un instante POSTERIOR al de la CPU, y la CPU archiva
  despues el siguiente buffer con `kick = cartNow()`, o sea ANTES de instantes ya contestados.
  42-47 por cada 300 campos, todos del hilo de la CPU.
- **Aparcamiento del RSP** (`Rsp::idleSkip` + `Memory::rspParkWait`). El bucle de espera del
  FIFO de F3DEX2 (IMEM 0x2a0, cinco instrucciones) no tiene efecto lateral y con el motor
  drenado `DPC_CURRENT` es constante. Se reconoce por su firma leida del flujo -- mismo PC,
  mismo FNV-1a de `r[1..31]`, mismo valor devuelto, misma distancia en ciclos, cuerpo de 2 a 64
  ciclos, `dpDrainedAt(now)` -- sin hardcodear nada. Aparcado, el RSP no puede levantar
  interrupcion ni escribir `DPC_END` ni tocar memoria, asi que la barrera del SP se levanta y la
  CPU corre libre; lo despierta el `kick` del tramo siguiente (instante de invitado) y se le
  cobran las iteraciones enteras que caben. **Solo en Threaded**: en Lockstep los dos chips
  comparten hilo y aparcar al RSP para la maquina entera (DK64 se quedaba muerto en f=67).
  `KESTREL_RSPIDLE=0` lo apaga sin mover el md5 del framebuffer.
- **La cita de lectura del FIFO** (`dpReadSync`, `KESTREL_DPRDV`) resolvia lo mismo por la via
  cara y pasa a nacer APAGADA: su ventana `kRdvLead` era la unica causa de que 10-13 fechas de
  fin de SP nacieran tarde. Se deja a mano porque cubre un caso que el aparcamiento no toca
  (sondear `DPC_CURRENT` con un tramo ABIERTO y por delante de la CPU).
- **Dos carreras mas**, que a 3 corridas no se veian y a 6 divergian 1 de cada 3-4: el aviso de
  despertar se perdia si el tramo se archivaba entre que `idleSkip` veia el motor drenado y que
  `rspParkWait` publicaba el aparcamiento (ahora se comprueba a mano con `dpSubSeq`/`seq0`), y
  la barrera del SP se quedaba abierta durante toda la latencia de despertar del anfitrion
  (ahora se cierra en cuanto hay fecha de despertar publicada, que la pone el propio hilo de
  CPU). Y el `[ft]` se escribia con `fprintf` y salia partido entre hilos: ahora es un solo
  `fwrite`.
- **Savestates**: el horario no se serializa (es derivado, y el estado se toma con el RCP en
  reposo) sino que se REINICIA al cargar con `Memory::rcpSchedReset` desde `afterLoad`.
  `System::quiesceRcp` despierta antes al RSP aparcado (`rspParkNudge`).

**Medida** (DK64 PAL, 300 campos, traza por campo entera, columna `rsp=` incluida):

| build | corridas | md5 de la traza |
|---|---|---|
| `build-prdp/` Threaded | 6/6 | `d3bee5263f26e4dca3519e277220e090` |
| `build/` (SoftRDP) Threaded | 4/4 | `b43236f9c027f4a0cbaf19df040e0ffc` |
| `build-prdp/` Lockstep | 2/2 | `ce4ec2bc2d6298cb69d270607db199ee`, identico con `KESTREL_RSPIDLE=0` |

`[det]` clavado: `rspCycles=60771479`, `spArm=173/0 tarde`, `dpArm=56/0 tarde`, `stale=0`,
`ooo=0`, `park=48/0`, `idle=48/6621806`, `dpcRd=5658`.

**Coste**: 13,9 M sondeos emulados pasan a 5,7 k, pero el aparcamiento serializa los dos hilos a
grano de tarea: la corrida de 300 campos va de 6 s (no determinista) a 9 s SoftRDP / 8 s
Parallel-RDP. Recuperar ese solape es el siguiente punto de rendimiento y es independiente de la
correccion.

**Verificacion.** `gate_all` rc=0 en 468 s y `gate_prdp` rc=0 en 334 s (linea base 481 / 376):
ocho modos `Base 0/3721 Timing 0/2 Cycle 0/6`, `rsp_test`/`save_test`/`cheat_test`/
`archive_test`/`wildmem_test`/`rewind_test` ALL PASS, md5 de sm64
`d35bd8aa9b13d459ce9332c07a79a53a` (interp) y `b5521b24d8fc280fbf102df22d7d30cb` (parallel-RDP)
sin cambio -- tambien con `KESTREL_RSPIDLE=0` --, krom interp 371/371 `88,73`/`92,08` regress=0,
krom prdp 371/371 `89,27`/`92,56` regress=0 improve=2 (los dos Cube animados de siempre).

## 2026-09-11 — Medidor de ocupacion del bus de RDRAM (se acabo el `RAM0%`)

El pie de velocidad de la ventana enseña `CPU% RSP% RAM%` y el tercero salia SIEMPRE 0:
`System::rdramSpeedPct` nacia `{0.0}` y no lo escribia nadie ("RDRAM has no per-transaction
cycle model yet"). Ya lo hay, y no como estimacion: se cuentan bytes donde el trafico ocurre.

**Que se cuenta y donde.**

| maestro | contador | de donde salen los bytes |
|---|---|---|
| CPU | `CPU::ramCpuBytes` | relleno de linea de D$ 16 B (`dcMiss`/`dcFill`), volcado de linea sucia 16 B (`dcFlush` y la rama sucia de `dcMiss`), relleno de I$ 32 B (`icFill`), y accesos NO cacheados -- KSEG1 o pagina de TLB con C=2 -- que caen dentro de la RDRAM (`CPU::ramUncached`, en el interprete y en los dos ayudantes de memoria del dynarec) |
| RSP | `Memory::ramBytesRsp` | `spDma`: `length * count`; el salto entre filas no se transfiere |
| RDP | `Memory::ramBytesRdp` | derivado de la MISMA lista de transacciones que ya usa el modelo de coste calibrado (`SoftRdp::accountPixels`): por chunk, `ciBpp` si hay IM_RD mas 2 B si hay Z_CMP, y encima la escritura de color mas la de z para los pixeles que no mueren en alfa/profundidad. Mas `accountTmem` en bytes directos. **Ninguna constante nueva que calibrar** |
| VI | `Memory::ramBytesVi` | el VI no tiene memoria propia: relee la imagen de RDRAM cada campo, una linea por linea de salida. `vi_width * lines * bpp`, con `lines` sacado de `VI_V_START` (va en medias lineas) y `bpp` del tipo de `VI_CONTROL` |
| PI | `Memory::ramBytesPi` | las tres ramas de `piDma`, incluida RDRAM -> ROM (en la consola el motor LEE la RDRAM aunque no aterrice nada: el bus se ocupa igual) |
| AI | `Memory::ramBytesAi` | el buffer al aceptarlo en `AI_LEN`; el DAC acaba leyendolo entero |
| SI | `Memory::ramBytesSi` | los 64 B del bloque del PIF por DMA |

**El divisor es tiempo de INVITADO, no de pared.** `retiradas / Clocks::insnTarget()`. El bus de
la consola es de 562,5 MB/s (2 chips de 9 bits a 250 MHz DDR = 4,5 Gbit/s) pase lo que pase, asi
que el porcentaje tiene que salir igual corra el emulador al 20 % o al 300 %: es una propiedad
del juego. Con la ventana parada (cero instrucciones) se conserva el valor anterior en vez de
dividir por cero.

**Es un SUELO declarado, no una cota** (`Memory::kRdramPeakBps` lo dice en el codigo): no entran
el refresco de RDRAM, el noveno bit (paridad / cobertura oculta) ni las lecturas del latch del
cartucho, que no tocan RDRAM.

**Salida nueva.** Linea `[rdram]` al terminar la corrida y otra igual en el `[hb]` cada 5 s, con
el reparto por maestro en MB/s de invitado:

```
[rdram] 7.8% del bus (43.8 MB/s de invitado en 6.67 s): cpu 8.3 rdp 20.3 vi 9.1 rsp 5.7 pi 0.3 ai 0.1 si 0.0   <- SM64, titulo, 400 campos
[rdram] 11.4% del bus (64.3 MB/s de invitado en 8.00 s): cpu 7.5 rdp 30.2 vi 21.8 rsp 4.2 pi 0.2 ai 0.0 si 0.0  <- DK64 PAL, 400 campos
```

La comprobacion de que el numero no esta inventado es el VI: 320x237x2 a 60 Hz son ~9 MB/s con
la pantalla quieta, y eso es exactamente lo que mide en SM64. En DK64 sube a 21,8 porque el
scanout es de 640 de ancho.

Tambien: `rspParkMiss` (las carreras de publicacion del aparcamiento cazadas a mano) ya sale en
`[det]`, que pasa a `park=aparcadas/salvavidas/carreras`.

**Verificacion.** Nada de esto es entrada de control -- atomicos `relaxed` y, en la CPU, un
contador liso que solo escribe su propio hilo --, y se comprueba en vez de suponerse: DK64 PAL
Threaded en `build-prdp`, 300 campos, 3/3 `d3bee5263f26e4dca3519e277220e090`, el MISMO md5 que
antes del cambio. `gate_all` rc=0 en 484 s y `gate_prdp` rc=0 en 343 s: ocho modos
`Base 0/3721 Timing 0/2 Cycle 0/6`, sm64 `d35bd8aa9b13d459ce9332c07a79a53a` (interp) y
`b5521b24d8fc280fbf102df22d7d30cb` (parallel-RDP), krom interp 371/371 `88,73` regress=0, krom
prdp 371/371 `89,27` regress=0 improve=2.

## 2026-09-11 — El plazo de la barrera del SP se media con el reloj equivocado (DK64 7,4 s → 2,83 s)

La fila de arriba dejaba el aparcamiento del RSP correcto pero **caro**: DK64 PAL a 300 campos
pasaba de 6 s (no determinista, sin aparcamiento) a 8-9 s. Se atribuyo a "el aparcamiento
serializa los dos hilos a grano de tarea". Era falso: el aparcamiento no serializaba nada, lo
que se caia era el **dynarec**, y por un error de una linea.

`Memory::rcpDueIn(now)` devuelve el plazo del RCP mas cercano en unidades de reloj de invitado,
y `CPU::jitTryBlock` lo usa para recortar el bloque para que ninguno se trague un evento. Para
el bit 8 (`rcpPend`, fin de barrera del SP) usaba `spBarrierAt()`:

```cpp
spBarrierAt() = spKickOps + rcpCyclesToOps(rsp.cyclesRun - spKickCycles);
```

Con el RSP **aparcado** su `cyclesRun` esta congelado por definicion, asi que `spBarrierAt()` se
queda clavado detras del invitado y `rcpDueIn` devolvia **0** durante todo el aparcamiento. En
`jitTryBlock`, `if(siDue <= kTicks) return 0;` declinaba entonces *cada* bloque, la concesion
encadenada (`jitGuard`) se venia abajo y la CPU bajaba a interpretar de una en una --
exactamente en la ventana en la que es el unico hilo que puede desatascar la escena, porque el
RSP esta esperando el buffer que ella tiene que instalar.

Pero quien decide de verdad donde se para la CPU no es `spBarrierAt()` sino `spBarrierWait`, y
`spBarrierWait` mira `spBarrierEff()`, que con el RSP aparcado y sin fecha de despertar
publicada vale `rspPark + kParkLead`. Un plazo tiene que ser el instante en que la CPU se va a
PARAR de verdad. Arreglo, una linea:

```cpp
if(pend & 8u) {
  u64 b = spBarrierEff();          // antes: spBarrierAt()
  u64 e = b > now ? b - now : 0;
  if(e < d) d = e;
}
```

**Cadena de diagnostico** (las tres piezas de telemetria que la cerraron se quedan):

1. Linea `[block]` nueva al terminar: reparto del tiempo de PARED entre espera de CPU (freno /
   barrera SP / barrera DP), ocupacion del RSP, **aparcamiento** del RSP y ocupacion del RDP,
   mas el tiempo de CPU REAL de los tres hilos (`GetThreadTimes`). Decia que con el
   aparcamiento puesto no habia nada ocupado y aun asi sobraba un 63 % de pared.
2. `rspParkNs`: el sueno del aparcamiento cae DENTRO de `rsp.step()`, asi que sin descontarlo
   `rspBusyNs` contaba como trabajo un hilo dormido -- DK64 marcaba "rsp 92 % ocupado" con un
   2 % de CPU real. Se descuenta en `rspWorkerLoop`.
3. `cpuCpuNs` (mismo muestreo para el hilo de CPU) daba `cpu 99,8 %`: el hilo de CPU estaba
   QUEMANDO ciclos de anfitrion, no durmiendo. Y `KESTREL_JIT_STATS` remataba: **43 M** entradas
   al driver del JIT con `cover=3,9 % avgK=0,08` contra **menos de 1 M** sin aparcamiento, con
   las dos corridas retirando las MISMAS 402 M instrucciones.
4. `KESTREL_PARKLOG` (opt-in, clase `KESTREL_DPSYNCLOG`) imprime `[pk]` por aparcamiento: via de
   salida, salto, `cartNow()` y vueltas. Los 48 salian `via=wake` con `spins=3..10`, o sea la
   CPU tardaba 60-300 ms de pared en avanzar 520 k-1,2 M ops de invitado.

**Medida** (DK64 PAL, 300 campos, `build-prdp`, Threaded):

| | antes del arreglo | despues |
|---|---|---|
| aparcamiento ON | 7,33-7,71 s | **2,83 s** |
| aparcamiento OFF (`KESTREL_RSPIDLE=0`) | 4,0-4,5 s | 4,01 s |
| `[block]` con ON | `cpuWait 2,7 % / rsp ocupado 2,2 % aparcado 76,5 % / rdp 3,9 % / CPU real cpu 99,8 %` | `cpuWait 7,3 % (freno 0,0 barSP 0,3 barDP 2,2) / rsp ocupado 5,6 % aparcado 47,0 % / rdp 10,0 % / CPU real cpu 100,3 %` |

El aparcamiento ya no cuesta: sale **mas rapido que apagarlo** (2,83 s vs 4,01 s) y mas rapido
que la linea base de 6 s de antes de todo esto. El solape perdido no se recupera, se invierte.

**Determinismo**. 3/3 trazas byte-identicas, md5 `ccf3fd5bf216c429db341ddc5164df31`, `[det]`
clavado (`rspCycles=60771443`, `spArm=173/0 tarde`, `dpArm=56/0 tarde`, `ooo=0`, `stale=0`,
`idle=48/6621800`, `park=48/0/0`). Contra un binario de antes del arreglo reconstruido a
proposito (`d3bee5263f26e4dca3519e277220e090`, `rspCycles=60771479`, `idle=48/6621806`):
difieren **44 lineas de 300, desde f=257, y SOLO en la columna `rsp=`**; quitando esa columna
las dos corridas dan el mismo md5 `417ae0aa5c60abf6dae491c9cd4af994`. Todas las columnas que el
invitado puede ver (`ret`, `ops`, `gclk`, `sp`, `dp`, `flips`, `syncs`, `org`, `mi`) son
identicas byte a byte. El desplazamiento de 36 ciclos viene de que el largo del bloque del JIT
cambia la cuantizacion del instante `kick` que la CPU estampa en los tramos que archiva, y ese
`kick` entra en `k = rcpOpsToCycles(tgt - now) / len` dentro de `idleSkip`.

**Verificacion.** `gate_all` rc=0 en 466 s y `gate_prdp` rc=0 en 344 s (linea base 481 / 376 y
468 / 334): ocho modos `Base 0/3721 Timing 0/2 Cycle 0/6`, sm64
`d35bd8aa9b13d459ce9332c07a79a53a` (interp, los seis modos) y
`b5521b24d8fc280fbf102df22d7d30cb` (parallel-RDP), krom interp 371/371 `mean_exact` 88,73 /
`mean_close` 92,08 regress=0 improve=0 new=0, krom prdp 371/371 89,27 / 92,56 regress=0
improve=2 (los dos Cube animados de siempre), nodump=0 en ambos.

## 2026-09-11 — El freno del dynarec frenaba tambien al RSP aparcado (DK64 2,98 s → 1,71 s)

El camino rapido del prologo del dynarec (`src/cpu/jit.cpp`, ~1181-1245) comprueba cuatro cosas
antes de saltar al cuerpo del bloque y encadenar con el siguiente: el permiso restante
(`jitGuard`), `MI_INTR & MI_MASK`, el pestillo de `timerIntr` y un byte del RSP. Si alguna falla
devuelve el control al trampolin, que es una llamada Win64 por bloque. El byte del RSP era
`Rsp::running`.

`[tramp] guard/MI/timer/rsp/otro` lo delato: **22 M** rebotes por el RSP en una corrida de 300
campos de DK64, y el `[block]` de la misma corrida decia que el RSP estaba **aparcado el 47,1 %
del tiempo de pared**. `Rsp::running` sigue puesto durante todo el aparcamiento
(`Memory::rspParkWait`), asi que la cadena se rompia en cada eslabon justo en la ventana en la
que la CPU es el unico hilo que puede desatascar la escena: es ella quien archiva el tramo cuyo
`kick` despierta al RSP.

Y ahi el freno no regula NADA. Un RSP aparcado no ejecuta microcodigo, no escribe MMIO y no
puede levantar interrupcion; a la CPU la siguen acotando la barrera de invitado del SP
(`spBarrierEff()` → `rspPark + kParkLead`) y `rcpPace`, las dos en reloj de invitado. El freno
del prologo hace falta cuando el RSP **si** corre — ver la nota larga del prologo en `jit.cpp` —
y solo entonces.

**El cambio.** Bandera nueva `Rsp::brake` = `running` MENOS el aparcamiento. Vive en la misma
linea fria de 64 bytes que `running` (que esta `alignas(64)` y aislada a proposito: el hilo de
CPU la lee sin parar y la invalidacion entre nucleos costo una vez el 18 % del emulador entero).
Se pone y se quita en los cinco sitios donde `running` cambia de verdad — `Rsp::start`, el
camino de BREAK, el de presupuesto agotado, el `mtc0` de SP_STATUS y la lambda del banco de
pruebas — y ademas `rspParkWait` la SUELTA antes de publicar el aparcamiento y la vuelve a poner
antes de retirarlo. El prologo y la clasificacion del trampolin miran `brake`. La comprobacion
de Lockstep en `jitReenterProceed` sigue mirando `running`, que es lo que quiere saber ahi.

**Medida** (DK64 PAL, 300 campos, `build-prdp/`, Threaded + JIT):

| | antes | despues |
|---|---|---|
| pared | 2,98 s | **1,71 s** (−43 %) |
| `[tramp] rsp=` | 22 M | 0 |
| rastro de campos | `ccf3fd5bf216c429db341ddc5164df31` | **el mismo**, 3/3 byte a byte |
| Lockstep | `ce4ec2bc2d6298cb69d270607db199ee` | **el mismo**, 2/2 |

`[block]` despues: `pared 1.71 s | cpuWait 14.4% (freno 0.0% barSP 0.6% barDP 4.3%) | rsp
ocupado 9.6% aparcado 10.8% | rdp ocupado 16.8% | CPU real: cpu 99.5% rsp 6.3% rdp 14.6%`. El
`[det]` no se mueve en ninguna columna salvo `await=`, que es un contador de telemetria.

Esto cierra el apunte "recuperar el solape CPU/RSP que se perdio con el aparcamiento" que dejo
la entrada del 2026-09-10: el aparcamiento ya no cuesta nada, es la mas rapida de las tres
configuraciones.

## 2026-09-11 — El rastro por campo llevaba cuatro columnas medidas en tiempo de anfitrion

`KESTREL_FIELDTRACE=1` existe para una cosa: comparar por md5 dos corridas del mismo binario y
encontrar el primer campo que difiere. Cuatro de sus once columnas no podian usarse para eso.

**`sp=` y `dp=` eran ARMADOS, no retiros.** Salian de `spArms`/`dpArms`, que suben en
`Memory::spEndArm` y `Memory::dpEndArmAt` — y en Threaded a esas dos las llama el hilo del
RSP/RDP cuando *termina el trabajo en tiempo de pared*. El plazo que arman si esta en reloj de
invitado y lo publica el hilo de CPU en el instante exacto que le toca, asi que el invitado
nunca ve nada distinto; pero el contador sube en un campo o en el siguiente segun como se
crucen los hilos. Contadores nuevos `spRets`/`dpRets`, que suben SIEMPRE donde la interrupcion
se hace visible al invitado: `Memory::rcpFlushPending` (el camino normal, hilo de CPU) y los
cuatro sitios de publicacion directa (`rsp.cpp` para el camino sin plazo, los dos caminos de
SYNC_FULL sin diferir). `[ft]` mira los retiros; `[det]` sigue enseñando `spArm=`/`dpArm=`,
que es donde ese dato tiene sentido.

**`rsp=` y `gclk=` son avance real de los workers y no se pueden arreglar**, porque son
justamente eso: `Rsp::cyclesRun` y `rcp.rdpGclk` muestreados en el limite de campo valen lo que
valgan segun donde estuviera cada hilo en ese instante. Pasan a `KESTREL_FIELDTRACE=2`. El
nivel 1, que es el que se difunde y se compara, solo lleva columnas que el invitado puede ver.

**Resultado.** Con el nivel 1, DK64 PAL 300 campos da `4fc7dc59e262d5a8a0cd2c89712b8ae3`
**3/3 en Parallel-RDP y 2/2 en SoftRDP — el mismo md5 en los dos motores**, y SM64 NTSC
`a022f09184a1fa61917565cc7909630f` **6/6**.

De paso, una falsa alarma que conviene dejar escrita: SM64 parecia no determinista con 2 trazas
distintas en 6 corridas, y no lo era. La primera corrida no encontraba
`Super Mario 64 (USA).eep` (lo crea al salir) y la segunda si, o sea que arrancaban con estado
inicial distinto: sin partida guardada el juego tarda 72 campos mas en llegar a la primera tarea
grafica (71 intercambios contra 95 en 300 campos). **Borrar el fichero de guardado antes de cada
corrida forma parte del experimento.** Y `ret`/`ops` NO sirven para ver si el invitado progresa:
son `viFields * instrucciones-por-campo`, o sea el reloj, y salen identicos aunque el juego se
quede parado.

**Abierto.** DK64 en Lockstep y en Threaded no dan el mismo rastro: divergen desde f=191 y la
columna que se mueve primero es `syncs=` (`rcp.dpSyncs`), que este cambio no toca. Es anterior a
el. Apuntado en `docs/GAPS.md`.

## 2026-09-11 — El hilo ocioso del invitado se cobra de golpe (SM64 threaded-jit -14 %)

`beq $0,$0,-1` con `nop` en la ranura de retardo es el hilo ocioso de libultra. Ese bucle no
escribe ningun registro, no toca memoria y lo unico que produce es Count: el VR4300 no sale de
ahi mas que por una excepcion. Medido con `KESTREL_PCSAMPLE=0x80000000` (que ahora, cuando el
valor es una direccion de KSEG0, anade un histograma por instruccion de 1024 ranuras de esa
pagina ademas del de paginas): en DK64 son **251,5 M de las 402,3 M** instrucciones de invitado
de los primeros 300 campos, el **62,5 %**, todas en `0x80000a08`.

Emular esas vueltas una a una no produce NADA observable. `CPU::jitIdleSkip(u32 phys)` las cobra
de golpe: reconoce la firma en el flujo (BEQ rX,rX,-1 o REGIMM BGEZ $0,-1, mas ranura de retardo
= NOP exacto) y suma `retired`, Count y Random igual que hace el commit del trampolin.

**Lo que hace que esto NO sea un atajo que cambie el emulador es el limite.** El salto es
EXACTAMENTE el permiso que `jitReenterProceed` le concede a una cadena enlazada, calculado con
la misma aritmetica: borde de Compare, plazo del SI (`siDueIn`), plazo del RCP (`rcpDueIn`),
`jitOpsBudget` (la ventana de campo del bucle del sistema), el regulador `rcpPace` en Threaded y
el tope `kGuardMaxOps` = 4096. O sea que **no se cambia CUANDO se vuelve a mirar cada evento**,
solo se deja de emular lo que hay entre dos miradas. Y se redondea a iteraciones ENTERAS
(`k & ~1`) para que el pc no se quede a medias del par salto+ranura.

Dos negativas que son parte de la semantica, no prudencia:

- **`Status[2:0] != 1` (IE=0, o EXL/ERL puestos): no se salta.** Ahi ninguna interrupcion puede
  sacar al invitado del bucle, o sea que el juego esta colgado DE VERDAD; saltarle el reloj
  esconderia el cuelgue en vez de ensenarlo. Que lo ejecute el camino normal, que es donde
  estan el watchdog y los volcados.
- **Threaded SIN plazos (`KESTREL_RCPDEADLINE=0`): no se salta.** Es el unico modo en el que un
  worker publica `MI_SP`/`MI_DP` por su cuenta en tiempo de PARED, sin plazo de invitado que
  acote el salto; la interrupcion se veria hasta 4096 ops tarde.

`KESTREL_CPUIDLE=0` lo apaga, y con el apagado tiene que salir todo identico: es atajo de
anfitrion, no de semantica. `KESTREL_JIT_STATS` saca ademas la linea `[ocioso] saltos=N ops=NM
(x% de las retiradas)`.

**Medido** (SM64, `bench` de 200 intercambios = 597 campos VI = 9,96 s de video, minimo de tres
corridas, `threaded-jit`): **5,13 s con el salto contra 5,98 s sin el**, o sea **-14,2 % de
pared**, 194,2 % de tiempo real contra 166,6 %. En DK64 el techo teorico es mayor (62,5 % de las
instrucciones contra ~20 % en SM64) pero ahi manda el RCP.

**Certificacion.** `gate_all` rc=0 en **458 s** (linea base 473-488) y `gate_prdp` rc=0 en
**350 s** (linea base 347). Seis `*_test` ALL PASS; ocho modos `systemtest Base 0/3721 Timing
0/2 Cycle 0/6`; sm64 `d35bd8aa9b13d459ce9332c07a79a53a` en interp / jit / jit-nolink / threaded
/ threaded-jit / rspinterp / rspnolink y `b5521b24d8fc280fbf102df22d7d30cb` en prdp y prdp-jit;
krom interp 371/371 `mean_exact` 88,73 / `mean_close` 92,08 regress=0; krom prdp 371/371 89,27 /
92,56 regress=0 improve=2 (los dos `CubeFillTriangle` animados, 53,09 -> 55,27, fase de
animacion); nodump=0 en ambas.

## 2026-09-11 — La biblioteca del lanzador web pasa a 3D de verdad (carrusel, coverflow, pared)

Las caratulas del lanzador eran laminas con `transform: perspective()` de CSS. Ahora son
**cajas de carton con volumen** en el motor WebGL propio (`web/gl.js` + `MODELS.buildBox`), y el
selector de vista ofrece las tres colocaciones al estilo de USB Loader GX: anillo giratorio,
coverflow y pared de rejilla. Detalle de diseno en `docs/LAUNCHER.md`; lo que importa aqui es
que lo hace posible:

- **Matriz por tramo de malla** (`part.mat`, `part.dim`, `part.hidden` y `Scene.order` en
  `gl.js`). Las K cajas se suben a la GPU UNA vez; moverse por la biblioteca o cambiar de
  colocacion no reconstruye geometria ni buffers, solo cambia K uniformes por cuadro. 25 cajas =
  2900 vertices, 2500 triangulos. `Scene.order` permite reordenar el dibujo de atras hacia
  delante cada cuadro, que es lo que hace que la caja elegida tape a las vecinas.
- **Casillas recicladas por modulo** (`SCENE3D.slotItem`, funcion pura). Solo hay K = 25 cajas y
  el juego `i` vive siempre en la casilla `i % K`: al desplazarse la unica casilla que cambia de
  juego -- y por tanto de textura -- es la que acaba de salir de la ventana. Mil cartuchos
  cuestan por cuadro lo mismo que veinticinco.

Pruebas: `node tools/launcher/carousel_test.js` (sin navegador) comprueba, para listas de 0 a
397 juegos, que ninguna casilla repite juego, que el juego elegido SIEMPRE tiene casilla (si no,
el centro del carrusel saldria vacio), que la ventana no tiene huecos, que un centro fraccionario
reparte como el entero, y que la malla de 25 cajas cabe en `Uint16` con una portada por casilla
con su id de seleccion. `web/smoke_car.html` monta las tres colocaciones con caratulas pintadas
al vuelo, sin servidor ni ROMs; verificado sin ventana con Edge headless + SwiftShader
(`--virtual-time-budget=4000`, que hace falta porque el dibujo va por `requestAnimationFrame`).

Sin WebGL las tres vistas caen a las de CSS de antes, que se quedan justo para eso.

## 2026-09-11 — El orden de las optimizaciones vuelve a salir de una medida, no de la memoria

La lista de "Rendimiento" de `docs/GAPS.md` estaba ordenada por una medida vieja que ya no era
cierta: encabezaba `dcFill`/`dcFlush`, que en un perfil de anfitrion de hoy **no aparecen**. Se
ha vuelto a medir y se ha reescrito el orden entero.

**Como se midio.** `KESTREL_HOSTPROF=1` sobre SM64, `build-prdp`, `threaded-jit`, PRDP, 400
intercambios: 906 muestras del hilo de CPU, 769 dentro de la imagen, simbolizadas contra
`llvm-nm --numeric-sort` con `ImageBase 0x140000000`. Reparto:

| % | funcion |
|---|---------|
| 43,43 | `Memory::spBarrierWait` |
| 34,46 | `Memory::dpBarrierWait` |
| 6,63 | `kestrel_jitProceedTramp` |
| 5,72 | `Memory::rspPace` |
| 5,07 | `CPU::jitIdleSkip` |
| 1,30 | `Memory::rdpPace` |
| 0,65 | `Memory::rcpPace` |
| 0,65 | `CPU::jitTryBlock` |

Cruzado con `[block]` (`cpuWait 20,2 % — freno 0,0 % barSP 1,2 % barDP 31,5 %`, `rsp ocupado
65,7 %`, `rdp ocupado 16,8 %`), la lectura es que **ese 43 % NO es tiempo bloqueado**: `barSP`
bloquea el 1,2 % del `cpuWait`. Es la espera ACTIVA de 2048 vueltas girando sobre lineas de
cache que escribe el hilo del RSP. El palo largo de verdad es el RSP.

**Pista `PAUSE` en las tres esperas activas** (`Memory::spBarrierWait` y las dos fases de
`dpReadSync`). `_mm_pause` le dice al nucleo que la vuelta es una espera: no le roba la linea en
exclusiva al que la va a soltar ni le quita ranuras de emision al hermano SMT. Va a **una de cada
16 vueltas** a proposito, porque PAUSE no cuesta lo mismo en todos los anfitriones (~9 ciclos en
Nehalem, ~140 de Skylake en adelante) y una por vuelta estiraria un giro de 2048 dos ordenes de
magnitud en una maquina moderna. Apagable con `KESTREL_SPINPAUSE=0` y largo del giro con
`KESTREL_BARSPIN=<n>` (0 = el defecto, 2048); las dos salen en el lanzador (avanzadas).

**Medida honesta: en ESTE anfitrion es NEUTRA.** Un primer A/B de 3 corridas daba -2,3 %, pero
al repetirlo intercalado (dos rondas de 5 corridas, `bench --mode threaded-jit`) el minimo sale
OFF 4,93 s / 5,04 s contra ON 4,98 s / 4,98 s: ruido. Se queda puesta igual porque es la
semantica correcta de una espera activa y porque el i7-870 es justo el caso donde menos da (SMT
viejo, PAUSE barato); lo que NO se hace es apuntarse una ganancia que no existe.

**`[det] idle=` ya dice POR QUE no se aparca el RSP.** El desglose nuevo es
`idle=saltos/vueltas(sigN/drnN/roomN)`: firma distinta, motor del RDP sin drenar, o sin hueco
donde aparcar. Con el queda **contestado y cerrado** el `idle=0/0` de SM64: los 1 041 389 sondeos
de `DPC_CURRENT` se van ENTEROS por `sig`. Desglosada la firma, el PC si se repite (1 038 015) y
la longitud del cuerpo cae en [2,64] en 665 177, pero la huella de `r[1..31]` **no coincide ni
una vez** y el valor leido solo 1 356. Es decir: el RSP sondea mientras el RDP esta MASTICANDO
(`rdp ocupado 54,5 %`, `open=317 k`), asi que el valor se mueve en cada vuelta y no hay bucle de
espera con valor fijo que aparcar — que es exactamente la condicion del aparcamiento. En DK64 si
se cumple porque alli el microcodigo espera con el motor drenado. **No es un fallo.** Y el sondeo
tampoco es el gasto: ~5 M de instrucciones de RSP sobre 291 M de ciclos, un 1,7 %. Lo que cuesta
es el trabajo vectorial, y eso lo ataca el JIT del RSP.

Los contadores nuevos (`idleNoSig`, `idleNoDrain`, `idleNoRoom`) los toca solo el hilo del RSP,
por eso no son atomicos, y los lee el volcado final con el RCP ya parado. `rcpSchedReset` los
pone a cero con el resto del aparcamiento.

**Certificacion.** `gate_all` rc=0 en **473 s** (linea base 458-488) y `gate_prdp` rc=0 en
**381 s** (linea base 347-350; el krom de GPU sube a 315 s). Seis `*_test` ALL PASS; ocho modos
`systemtest Base 0/3721 Timing 0/2 Cycle 0/6`; sm64 `d35bd8aa9b13d459ce9332c07a79a53a` en
interp / jit / jit-nolink / threaded / threaded-jit / rspinterp / rspnolink y
`b5521b24d8fc280fbf102df22d7d30cb` en prdp y prdp-jit; krom interp 371/371 `mean_exact` 88,73 /
`mean_close` 92,08 regress=0 improve=0; krom prdp 371/371 89,27 / 92,56 regress=0 improve=2 (los
dos `CubeFillTriangle` animados, 53,09 -> 55,27, fase de animacion); nodump=0 en ambas.

## 2026-09-11 — `PaceDiv`: el freno del RCP deja de dividir (exacto, no aproximado)

`Memory::rspPace` y `Memory::rdpPace` calculan el permiso de la CPU con
`(trabajo_del_RCP * paceCpuNum) / paceCpuDen`, y eso es una **division entera de 64 bits por
llamada** al trampolin. El divisor no cambia nunca en toda la ejecucion: `System` fija el modelo
de reloj una vez (`setPaceRatio(rspStepDen, rspStepNum)`, o sea 65536/43691 — y **no** es 3/4,
como decia el valor inicial de la cabecera). Con divisor fijo se puede precalcular el reciproco.

**Lo que hace exacto el reciproco** (`struct PaceDiv` en `memory.hpp`): con `m = ceil(2^79/d)` y
`e = m*d - 2^79` (que cumple `0 <= e <= d`), `floor(x*m >> 79) == floor(x/d)` **exactamente** para
todo `x <= floor(2^79/e)`. Ese `maxX` se guarda con el multiplicador. Si `m` no cabe en 64 bits, o
si el `x` que llega se pasa de `maxX`, se divide de verdad. No es una aproximacion con error
acotado: o da el MISMO numero que la division, o no se usa. Comprobado a mano en una prueba
aparte, 32 000 070 casos y 0 fallos, con los bordes metidos a proposito (`maxX-1`, `maxX`,
`maxX+1`, `2^63`, `~0ull`) y barriendo todos los divisores que el modelo de reloj puede producir.
`d` potencia de dos da `e == 0` y vale para todo `x`.

Lo tocan `rspPace`, `rdpPace`, `rcpCyclesToOps` y `rcpOpsToCycles`; `setPaceRatio` es ahora el
UNICO sitio que fija el ratio, para que el multiplicador no pueda quedarse viejo.

**Medida honesta: NEUTRA en este anfitrion.** A/B intercalado de dos rondas de 5 corridas
(`bench --mode threaded-jit`, minimo de cada ronda): con reciproco 4,95 s / 4,96 s, con division
4,93 s / 4,98 s. Ruido. El perfil daba `rspPace` 5,72 % + `rdpPace` 1,30 % del hilo de CPU, pero
ese tiempo **no era la division**: es la lectura de `rspBusy` y `rsp.cyclesRun`, dos lineas de
cache que el worker del RSP reescribe sin parar. `paceGrant` ya esta escrito para pagarlas una
sola vez por vuelta y `kPaceGrain` ya evita la cola de permisos que encogen; lo que queda es el
fallo de cache compartida, que es inherente al acoplamiento CPU-RCP. Se queda el reciproco porque
es estrictamente menos trabajo y esta probado exacto, pero **no se le apunta ninguna ganancia**.

## 2026-09-11 — El lanzador tiene temas, y el primero replica WonderMenu

Peticion del usuario: *"este proyecto que es un menu/lanzador de flashcart N64 que quiero
replicar la estetica para el lanzador del emulador: https://github.com/lmcd/WonderMenu"*.

**Lo que se ha hecho no es una piel pegada encima sino una capa de tokens.** Todo el aspecto
de `tools/launcher/web/style.css` ya salia de variables de `:root`; faltaban las que hacian
falta para que un tema pueda cambiar algo mas que colores planos, y siete sitios que todavia
tenian un color a pelo. Ahora hay `--font-display` (con `--disp-track`/`--disp-weight`),
`--bgimg`, `--glass`/`--glass2`, `--onacc` y `--selbg`/`--seltxt`/`--selr`. Un tema es un
bloque `:root[data-theme="..."]` y nada mas; `applyTheme()` en `app.js` solo pone el atributo
en `<html>` y el navegador reevalua los tokens solo --- no repinta nada a mano, no vuelve a
montar las escenas 3D. Tema desconocido cae al de fabrica. Se guarda en el perfil como
`theme`, con el mismo camino que `viewmode`.

**Tema WonderMenu** (`docs/LAUNCHER.md` lleva el detalle). Sale de leer la fuente del
original, no de mirar capturas: su `util/Color.h` solo define `CLEAR`/`BLACK`/`WHITE`/`RED`/
`GREEN`/`BLUE` (de ahi el monocromo), el subtitulo es el MISMO blanco del titulo con el alfa a
la mitad (`a *= 0.5`), lo elegido es una pastilla MACIZA de radio 17 expandida y 8 normal que
sobresale por los dos lados y crece 5 px de alto, la etiqueta de una fila arranca a 112 px
del borde con el subtitulo 20 px por debajo, los accesorios van a 12 px de separacion con 15
de margen y el contador ocupa 50 px, y los titulares van en Unbounded 900. **No se copia ni
un recurso**: el proyecto es AGPLv3. La fuente va en pila con caida (`Unbounded`, `Archivo
Black`, `Segoe UI Variable Display`, ...) porque el lanzador tiene que funcionar sin red.

Un desvio a proposito: **el fondo no es negro**. La pastilla del original es negra maciza con
letra blanca y sobre negro no se ve; medido en la captura sin cabeza, con `--bg:#08080b` la
pastilla salia `(0,0,0)` sobre `(8,8,11)`. Se subio a gris carbon `#2b2b32`, que la deja
resaltar sin salirse del monocromo.

**Vista nueva "Lista Wonder"** (`wmrows`, septimo modo de biblioteca): una fila alta por
cartucho con la caratula pequena a la izquierda, titulo en la letra de titular, subtitulo a
media tinta y los datos del cartucho a la derecha, con la pastilla de lo elegido. Sale entera
de tokens, asi que **funciona igual con los dos temas** (con el de fabrica la pastilla es el
ambar al 10 % y el radio 0, con el de WonderMenu negra y de radio 17) sin una sola regla
duplicada.

**Verificacion** (`web/smoke_theme.html`, Edge sin cabeza): selector presente con dos
opciones, `applyTheme()` cambia el atributo, `--selr` 0px contra 17px, `--bg` `#0b0d12` ->
`#2b2b32`, `--acc` `#ffab2e` -> `#ffffff`, `--font-display` con Unbounded, el selector se
sincroniza, un tema inventado cae a `kestrel`, `body` pinta fondo propio `rgb(43,43,50)` (si
fuera transparente tomaria el del anfitrion) y el evento `change` aplica el tema: **TODO
BIEN**. La persistencia se mira desde fuera, porque `CFG` es un `let` de guion clasico y no
cuelga de `window`: tras la pasada, `tools/launcher/profile.json` tiene `theme: "wonder"` (el
fichero se salva y se restaura alrededor de la prueba). Capturas de los dos temas en las dos
vistas. `node --check web/app.js` limpio y `node tools/launcher/carousel_test.js` TODO BIEN.

**GOTCHA que costo un rato**: `--use-gl=swiftshader --disable-gpu` revienta el render sin
cabeza de Edge en cuanto la pagina lleva un iframe que hace `fetch` (`Abnormal renderer
termination`, volcado vacio). Sin esas dos banderas va bien. Y `--dump-dom` vuelca en el
evento `load`, asi que sin `--virtual-time-budget` no se ve nada de lo que escriben los
`setTimeout`.

Cero cambios en el emulador: no toca gates.

## 2026-09-16 — Ficha de juego en el lanzador (info, manual, trucos, partidas)

Elegir un juego ya no lo arranca: abre una ficha con cuatro pestanas. Detalle y API en
`docs/LAUNCHER.md` "Ficha de juego". Doble clic sigue lanzando; `select_action: "play"`
devuelve el comportamiento viejo.

- `tools/launcher/gamecard.py`: nombres de fichero iguales a los del emulador, lector de
  `.cht` igual al de `cheats.cpp`, reescritura que solo toca el `-` de las cabeceras
  (conserva comentarios y CRLF), manuales por nombre de fichero o nombre interno, subida de
  manual a `manuals/`, metadatos por CRC con estadisticas de juego.
- Rutas nuevas en `kestrel_launcher.py`, todas con validacion de ROM previa; manuales
  servidos solo por indice. `scripts/gui.sh` congela el modulo nuevo.
- `web/card.js` + modal `#m-game` + bloque CSS solo de tokens (vale para los dos temas).

**Verificacion.** `gamecard_test.py` ALL PASS. Prueba de API contra el servidor real
(copias de SM64 y DK64): cabecera y CRC `635A2BFF8B022326`, `.st3` detectado, anadir y
apagar truco, codigo invalido rechazado, manual subido y servido `text/plain`, `.exe`
rechazado, rutas fuera de la ficha 404, meta guardada. **El exe real carga el `.cht` que
escribio la ficha**: `2 trucos (1 encendidos, 1 lineas sin efecto, 0 ilegibles)`, lo mismo
que muestra la ficha. `web/smoke_card.html` en Edge sin cabeza: TODO BIEN (ficha abierta,
titulo, cuatro pestanas pintan), capturas de info/trucos/manual/partidas revisadas.

Cero cambios en el emulador: no toca gates.

## 2026-09-16 — Hilos del RCP: menos viajes por el kernel (giro del RDP, avisos al RSP)

Perfil de anfitrion de los tres hilos (SM64, Parallel-RDP, threaded-jit, 400 intercambios)
y tres cambios, todos solo de anfitrion: el invitado sale identico en todos los modos.

- **Giro del worker del RDP ocioso** (`KESTREL_RDPSPIN`, defecto 32768). Antes de dormir en
  `rdpCv` gira sobre `dpPending`. Bench SM64 200 intercambios: prdp-jit 3,98 -> 3,45 s
  (**-13 %**), threaded-jit (SoftRDP) 4,93 -> 4,63 s (-6 %).
- **Avisos al RSP solo si alguien duerme**: `rspSubmitKick` mira `rspIdleWaiting` (con
  `rspMx`) y el fin de tarea mira `rspWaiters`. 3,55 -> 3,51 s. Giro del worker del RSP
  (`KESTREL_RSPSPIN`) medido neutro, defecto 0.
- **Giro previo en las esperas del RDP** (`KESTREL_DPSPIN`, defecto 2048): `dpBarrierWait`
  (CPU) y `rdpAwaitGuest` (RSP) miran `rcpPend&4`/`dpSchedEnd`/`dpCompSeq` antes de dormir.
  ~-1,5 % (3/3 rondas).
- Descartado por medida: memorizar la division del giro de `spBarrierWait` (12 % del perfil
  de CPU). Neutro: el giro gasta el mismo tiempo de pared, solo da mas vueltas.

Las tres variables salen en el lanzador (avanzadas). Gates: gate_all 445 s / gate_prdp
339 s, todos los modos PASS y md5 iguales, krom interp regress=0, prdp regress=0 improve=2.
Lo siguiente del perfil: contencion de `rdpMx` (el `rdpSubmit` fecha el tramo con el mutex
cogido y el worker se bloquea al publicar DPC_CURRENT), `jitIdleSkip`, COP0 del RSP en el JIT.

- Giro de quien espera al RDP (`KESTREL_DPSPIN`) sube a 262144 vueltas por defecto: -1 % mas en los dos RDP (meseta medida). `KESTREL_BARSPIN` medido plano, sin cambio.
- Perfil tras esto: en el hilo de CPU `jitIdleSkip` pesa 0,4 % (no es palanca); la CPU gira esperando al RSP (`spBarrierWait` ~35 %), y en el hilo del RSP el codigo emitido es el 43 %. La palanca que queda es el coste del microcodigo compilado.
- Dynarec del RSP: MFC0/MTC0 ya no cortan el bloque (puente `Rsp::jitCop0`, reloj exacto, corte si SET_HALT o DMA a IMEM). Interprete 8,26 M -> 0,70 M instrucciones en SM64; pared neutra. Gates verdes.
- DESCARTADO por medida: envio adelantado a la GPU con Parallel-RDP (`CommandProcessor::flush()` cada N primitivas, sin esperar). SM64 prdp-jit min de 5, 2 rondas: N=0 3,43/3,44 s, 32 4,18/4,17, 128 3,48/3,48, 512 3,48/3,48. Partir el cuadro en mas envios cuesta mas de lo que gana la GPU pintando antes. Perfil tras MTC0-en-JIT: el hilo del RSP gasta ~16 % girando en `dpSpinUntil` (espera al RDP en el sondeo de DPC), la CPU ~35 % en `spBarrierWait` y ~16 % en `dpSpinUntil`: la cadena acaba en el fence de la GPU.
- Parallel-RDP con procesado de comandos DIRECTO en el worker del RDP (`PARALLEL_RDP_SINGLE_THREADED_COMMAND=1` por defecto desde `vrdp::init`): se quita el hilo `CommandRing` y un salto entre hilos por comando. El aviso de ocio del anillo (`Op::MetaIdle`) lo da `vrdp::idle()`: el worker al irse a dormir tras el giro, o el cierre de campo en lockstep / `KESTREL_RDPINLINE`. Sin el, `HelloWorldRDP16BPP` (lista sin SYNC_FULL) quedaba negra (100 -> 1). SM64 prdp-jit min de 5, 4 rondas: 3,41-3,45 s -> 3,38-3,39 (-1,6 %). gate_prdp regress=0, md5 iguales. `PARALLEL_RDP_SINGLE_THREADED_COMMAND=0` vuelve al anillo.
- Medido y NO adoptado: saltarse el fence de SYNC_FULL (no esperar a la GPU) da techo 3,43 -> 3,14 s (-9 %), pero deja la CPU leer RDRAM (framebuffer, texturas escritas por el RDP) antes de que la GPU acabe = infiel al HW. Un fence perezoso por proteccion de paginas lo haria fiel, pero es cirugia grande; queda anotado como palanca.
- Contadores de diagnostico del sondeo de DPC por hilo lector y sin prefijo LOCK (`bumpOwned` en `types.hpp`). ~-0,3 % prdp-jit, cuentas exactas. `cyclesRun` se deja con `fetch_add` a proposito (Dekker de `rspWaiters`).
- El RSP lee DPC_CURRENT/STATUS sin esperar al worker del RDP (salen del horario de invitado de `dpScheduleSpan`; `KESTREL_RSPDPAWAIT=1` la devuelve). La espera por pixeles pasa a los DMA del RSP (`rspDmaRdpWait`), y solo si el DMA solapa la zona color/z que el pase de coste marca al encolar (`KESTREL_DMASPAN=0` = siempre). SM64 prdp-jit 3,40 -> 3,34 s (-2 %), md5 igual. Fence de SYNC_FULL diferido: probado, neutro, descartado.
- Zona que puede estar pintando el RDP en 4 intervalos separados (antes uno de color y otro de z): SM64 borra el z-buffer (0x400) como color image y el intervalo unico cubria casi toda la RDRAM, asi que cada DMA del RSP esperaba al motor. Esperas 401 -> 0, SM64 prdp-jit 3,34 -> 3,26 s. Publicacion con seqlock. Siguiente palanca anotada: fence perezoso para la CPU (proteger las paginas de la zona hasta que el motor drene, en vez de `dpBarrierWait`), techo medido -9 %.

## 2026-09-16 — Fidelidad de tiempos: Threaded y JIT = Lockstep, evento a evento (DK64 1.500 M)

Objetivo: que Lockstep (`KESTREL_THREADS=0`) sea el oraculo determinista y que Threaded y
el JIT den EXACTAMENTE lo mismo, no solo el mismo md5 de cuadro. Metodo:
`KESTREL_INTLOG=2` imprime cada entrega de interrupcion (`[deliver] cnt cmp fr ret pc cause mi`)
y se comparan las lineas `cnt/cmp/fr/ret` entre modos. DK64 USA, 1.500 M instrucciones,
10.845 entregas: **identicas en lockstep/threaded x interprete/JIT, y repetible**.

Convenio de visibilidad (lo que lo sostiene todo): una tienda de la CPU en la op n
(`cartNow()` = n) surte efecto en el flanco n+1; una escritura del RSP sellada con el
instante de SU ciclo la ve la CPU en cuanto lee en `now >= sello`.

Cambios, por orden:

1. **Reloj del RCP absoluto** (`spMarkKick`, `spKickEdge`, `spCycleAt`): el ciclo j de una
   tarea cae en el flanco `spKickEdge + j` del reloj libre de 62,5 MHz, no j ciclos despues
   del CLEAR_HALT redondeado.
2. **Reloj de MMIO dentro de bloques JIT** (`emitMemOp` pasa las ops previas del bloque;
   `jitInterpOp` suma `off>>2` a `jitPending`): un evento de MMIO se fecha en su
   instruccion, no al principio del bloque.
3. `siFinish` y `rcpRetire` tras cada bloque JIT (como tras cada instruccion interpretada).
4. `jitGuardPtr`: quien arma un plazo nuevo desde el hilo de CPU pone a 0 el permiso de la
   cadena del JIT, que se calculo sin el.
5. MFC0 Count en el JIT incluye `jitPending + idx` con `countFrac`/`stallCycles`.
6. `rspInterleave` en Lockstep tras pasos del interprete y tras bloques JIT.
7. **Lockstep usa el horario de invitado del RDP** (`dpScheduleSpan` + plazo MI_DP), igual
   que Threaded; `lockRspExec` hace que durante el RSP intercalado el reloj sea el del RSP.
8. **Visibilidad del FIFO del RDP** (`dpJobKickG`, `dpVisibleAt`): un tramo lanzado despues
   del instante del lector no existe para DPC_CURRENT/STATUS. La CPU sella `kick+1`, el RSP
   `kick`. Sin esto Threaded acababa una tarea de DK64 6 ciclos antes.
9. `idleSkip` cuenta vueltas en ciclos absolutos (`rcpOpsToCycles(tgt-1)`).
10. **SP_STATUS en tiempo de invitado para el RSP** (`Memory::spReadSync`,
    `spStatusForRsp`, anillo `spSigRing`): F3DEX sondea SIG0 (osSpTaskYield) en bucle y la
    CPU lo escribe en tiempo de pared. La tarea lanzada en 870.553.865 duraba 55.876 ciclos en
    Lockstep y 66.060 / 201.692 en Threaded (segun RSPJIT). Ahora el RSP espera a que la CPU
    llegue a su instante (sin adelanto kRdvLead: con la CPU por delante el fin de tarea naceria
    tarde) y deshace las escrituras de senales de la CPU con sello posterior. 55.876 en todos.

Descartado: fence perezoso (ver arriba), y la cita `KESTREL_DPRDV` sigue apagada (el
aparcamiento cubre DPC; SP_STATUS tiene su propia cita sin adelanto).

Pendiente anotado: carrera esporadica en Threaded vista antes de estos cambios (un MI_SP de
mas/menos en 605 M, dos corridas distintas a 877 M) -- no reaparece en 3 corridas a 1.500 M
tras el cambio 10; `KESTREL_RSPIDLE=0` en Threaded diverge (tareas de 7,5 M ciclos), sin
investigar; el savestate no guarda el anillo del horario del RDP ni `dpDoneAt`.
**Cerrado 2026-09-17:** `KESTREL_RSPIDLE=0` ya no diverge (statehash iguales en T0/T1: jr
`be723abf`, pd `92f83ab8`, sm `79895dc7`, dk `e7098ab4`), y el savestate (v11) guarda los fines
de tarea armados `spDoneAt`/`dpDoneAt`; el anillo del horario no hace falta porque la foto se
toma en reposo natural (ver la seccion del rebobinado al final y `docs/REWIND.md`).

**Gates.** gate_all 477 s / gate_prdp 313 s. systemtest PASS en todos los modos, sm64 md5
iguales. krom: `RDPTest/CPU` y `RDPTest/RSP` bajan 99,65 -> 99,07 en interp y 100 -> 99,07 en
prdp, y se acepta con baseline nueva. Motivo: Lockstep antes pintaba el buffer del RDP en el
instante del lanzamiento; ahora sigue el horario de invitado igual que Threaded, y la CPU lee
DPC_CURRENT/STATUS con el relleno de 320x240 (83.177 GCLK) aun en curso. Con
`KESTREL_CACHECOST=60` (fallos de cache cobrados, la CPU de arranque va a su velocidad real)
vuelve a 99,65 con los valores de la consola (CURRENT=END, STATUS=0x80). El fallo esta en el
reloj de CPU plano por defecto (CPI medio 1,4), no en el horario del RDP; la recalibracion
del CPI base sigue pendiente.

**Hueco nuevo anotado (Threaded, preexistente, sin baseline krom threaded):** los pixeles que
el RDP escribe en RDRAM no tienen instante de invitado para la CPU. En RDPTestCPU la CPU pinta
la "R" del titulo mientras el worker aun no ha hecho el relleno negro; Threaded la borra,
Lockstep no (98,98 vs 99,07). El arreglo fiel es el fence perezoso por paginas (la CPU no
toca la zona de pintado pendiente hasta que el motor drene).

## 2026-09-17 -- DK64 Threaded determinista con grano SIG (Q=14)

Oraculo: DK64, 1.500 M instrucciones, traza `[deliver]` (KESTREL_INTLOG=2). Antes 1 de cada
4-6 corridas Threaded salia distinta (md5 3683d83f/30953df9, luego un baile de MI_DP de una op).
Ahora **6/6 Threaded identicas y == Lockstep** (e0006a16), 14 s de pared.

Cuatro fugas de tiempo de anfitrion, cerradas en orden:

1. **Carrera Dekker del aparcamiento del RSP** (`dpScheduleSpan` vs `rspParkWait`): los dos
   miraban antes de publicar. Ahora el tramo se publica (`dpSubSeq`) y DESPUES se mira
   `rspPark`, con el aviso bajo `parkMx`. 3 de cada 10 corridas perdian una tarea de SP.
2. **Grano de visibilidad de SIG0..7** (`KESTREL_SPSIGQ`, log2, defecto 14, 0 = exacto): la
   escritura de CPU sella `roundup(cartNow()+1, Q)` y el RSP solo espera a la CPU hasta
   `floor(now, Q)`. Se apunta en los dos modos. `spSigAtKick` (el lanzamiento ve todo lo
   escrito antes) y `spLateClearHalt` (CLEAR_HALT con SIG aplazado relanza tras el BREAK,
   la carrera de rspq de libdragon). Con Q=0 Threaded ya era == Lockstep; con Q=14 quedaban
   las tres de abajo.
3. **Lecturas DPC del RSP con tramo abierto por delante de la CPU**: con `KESTREL_DPRDV`
   apagado el RSP leia DPC_CURRENT/STATUS sin esperar a la CPU (contador `stale` 21-23 y el
   resultado cambiaba con el). Ahora pasa por `spReadSync` (cita exacta, sin adelanto).
   `dpMaxQuery` se actualiza tambien en `dpcStatusFor`, que antes dejaba ciego el contador.
4. **Salvavidas de 20 ms de las citas del RSP con la CPU en la barrera del RDP**: la CPU
   parada en `dpBarrierWait` esperando a la GPU hacia saltar la renuncia del RSP. Nuevo
   `cpuDpBarWait`: mientras esta puesto, el reloj de pared del salvavidas no corre (el RDP no
   depende del RSP, no hay bloqueo mutuo; la barrera tiene su propio kBarrierMaxWait).
5. **Escrituras DPC del RSP** (`Rsp::mtc0`, rd&8): con el motor congelado el RSP escribia
   DPC_END en un instante de invitado futuro y la CPU, al descongelar antes en invitado pero
   despues en pared, encolaba el tramo con ese END. Ahora la misma cita que las lecturas.
   Con la tarea en marcha la CPU nunca va por delante del RSP (barrera del SP).

Nota: el dynarec del RSP no actualiza `exactLeft` antes de llamar a helpers, asi que el reloj
de MFC0 dentro de un bloque no es exacto; no ha hecho falta para este oraculo (RSPJIT=0 tambien
divergia por las causas de arriba).
**Cerrado 2026-09-17:** MFC0/MTC0 ya salen del bloque por `Rsp::jitCop0`, que pone `exactLeft =
jitBudget + rem` (el saldo exacto de esa instruccion); `jitExec` solo lo usan helpers que no
leen el reloj. Comprobado: statehash con `KESTREL_RSPJIT=0` identico al del dynarec (jr
`be723abf`, pd `92f83ab8`, sm `79895dc7`, dk `e7098ab4`).

**krom prdp preexistente:** `gate_prdp` marca regress=6 improve=45 (GRB12/15/24Decode 100->0,
I8Decode, PPU2BPPTile8x8, Cycle1ShadeTriangle16BPP). El exe de d75ca9b da exactamente las
mismas cifras, asi que no es de este cambio; baseline prdp desfasada o dependiente del
anfitrion GPU.

**Resuelto:** la `krom-prdp.tsv` que escribio d75ca9b llevaba cifras de SoftRDP (las filas
de GRB12Decode 100,00, I8Decode 78,73, PPU2BPPTile8x8 66,93 y Cycle1ShadeTriangle16BPP 96,08
coinciden al centesimo con `krom-interp.tsv`): se genero con el exe equivocado. La salida
actual de parallel-rdp (mean 89,27 / 92,56, la misma de todas las entradas anteriores de esta
bitacora) es la buena; baseline regenerada con `build-prdp`, `gate_prdp` 319 s regress=0.
Queda abierto como hueco de accuracy real: GRB12/15/24Decode salen NEGROS en parallel-rdp.

## Salto del bucle de espera del RSP tambien con el RDP OCUPADO: junkrunner64 2x (2026-09-17)

Tras hacer Threaded == Lockstep (d75ca9b, 3dcc2c2) `junkrunner64` (libdragon) se habia vuelto
muy lento: 200 intercambios de buffer en 37 s, con el hilo del RSP ocupado un 95 % pero
retirando solo ~9 Mips. El `[det]` lo decia: **8.062.518 lecturas de DPC del RSP** en 300 M
instrucciones de CPU, `idle=0/0(... drn8043252 ...)`. Es la hipotesis del usuario: `rdpq`
sondea DP_STATUS en bucle mientras el RDP acaba el tramo, y cada vuelta pedia cita a la CPU
(`spReadSync`). El salto de `Rsp::idleSkip` solo existia con el motor DRENADO, que es el caso
de F3DEX (DK64 espera al siguiente buffer); libdragon espera con el motor OCUPADO.

Con el motor ocupado DPC_STATUS tampoco cambia hasta el siguiente instante YA FECHADO del
horario: el cierre del primer tramo abierto o el lanzamiento del primero aun no visible
(`Memory::dpNextChangeAt`). Un tramo nuevo de la CPU nace con kick >= cartNow y lo caza el
aparcamiento igual que antes. Asi que `idleSkip` aparca tambien en ese caso, con el tope
`rspParkCap = min(cambio, now + kParkLead)`: la barrera efectiva del SP deja a la CPU llegar
justo hasta ahi y no mas, y el RSP aterriza en ese instante de invitado. `missed()` devuelve
el menor entre arranque y lanzamiento del tramo colado (con el motor drenado son iguales;
ocupado, END_VALID cambia ya en el lanzamiento).

Dos detalles de coste: con tope corto la CPU llega enseguida y se queda en la barrera sin
avisar, y el RSP dormia el plazo entero del condvar (~32 ms de pared por aparcamiento, peor
que antes). Ahora `rspParkWait` gira 65536 vueltas antes de dormir y `spBarrierWait` notifica
`parkCv` antes de dormir si el RSP esta aparcado.

Medido, parallel-RDP, threaded-jit:

| | antes | ahora |
|---|---|---|
| junkrunner64 200 flips | 37,2 / 36,4 s | **17,9 / 18,0 s** |
| lecturas DPC del RSP (300 M insns) | 8.062.519 | 27.645 |
| md5 framebuffer 200 flips | `75e331cb` | `75e331cb` (== Lockstep, 3/3) |
| DK64 1.500 M insns | `eca336ea` 13 s | `eca336ea` 13 s (4/4, == Lockstep) |

gate_all 485 s y gate_prdp 327 s, rc=0, regress=0 en los dos. Sigue por debajo de lo de
2026-09-10 (17 s por 600 flips, entonces sin ninguna cita): el RSP va a ~22 Mips ocupado y
queda por perfilar.

Correccion a lo de arriba: la comparacion con 2026-09-10 no vale. Los commits de entonces
(b91848b, bd89130, 6f92c93, 52c197a) compilados hoy NO llegan a 200 intercambios en 60-120 s:
el RSP se va apagando (jobs/s 10 -> 2) y el juego se queda parado. No habia regresion que
bisecar; el perfil de hoy es el punto de partida.

## Guarda `rsp.brake` del prologo del JIT fuera en Threaded con plazos: junkrunner64 -33 % (2026-09-17)

Perfil de anfitrion con simbolos (`build-prof-prdp`) sobre junkrunner64: el hilo del RSP pasa
~80 % girando en `spReadSync` esperando a la CPU, y el hilo de CPU va al 99 % pero a solo
26 Mips. `KESTREL_JIT_STATS` lo explica: `[tramp] rsp=55M` -- el prologo de cada bloque
enlazado caia al trampolin por la guarda "hay tarea de RSP en vuelo", una vez cada ~8
instrucciones. libdragon deja `rspq` corriendo siempre, asi que la guarda saltaba siempre.

La guarda era un freno de PARED (sin ella la CPU corria por delante del RCP y giraba). Desde
la barrera del SP ese adelanto no existe en tiempo de invitado: `spBarrierEff` entra en el
permiso por `rcpDueIn`. Asi que en Threaded con plazos y barrera ya no se emite. Lo unico que
cubria de verdad era el LANZAMIENTO de tarea en mitad de una cadena (plazo nuevo que el
permiso no conocia): ahora `rspKick` anula `jitGuard`, igual que `siDma` y `dpScheduleSpan`.
En Lockstep sigue. `KESTREL_JIT_RSPGUARD=1` la vuelve a poner para bisecar.

Citas del RSP por sitio (antes del cambio, 200 flips): DPC_END escrito 351.250 (el 15 % de
pared si se quitan, medido como cota -- NO es correcto quitarlas), SP_STATUS por grano 16.121,
lectura DPC 43.925, BREAK 297.

Medido, parallel-RDP, threaded-jit, md5 y retiradas identicos con y sin guarda:

| | con guarda | sin guarda |
|---|---|---|
| junkrunner64 200 flips | 17,9 s | **11,9 s** (`75e331cb`, 470 M) |
| DK64 1.500 M insns | 13,0 s | **11,7 s** (`eca336ea`) |
| SM64 300 flips | 7,0 s | 6,7 s (`29a0e995`, 725 campos) |
| Perfect Dark 600 flips | - | 16/16 arranques limpios, `31784f9d` las 16 |

Los motivos historicos para no quitarla (PD 1/16 colgado, SM64 1804 campos por 300 flips) no
se reproducen: eran de antes de la barrera. gate_all 479 s, gate_prdp 318 s, regress=0.

Pendiente visto al medir: SM64 300 flips da 797 campos VI en Lockstep y 725 en Threaded, con
el MISMO md5 de framebuffer; igual con y sin guarda, asi que no es de este cambio.

## Traduccion directa ckseg0/ckseg1 tambien con KX=1: junkrunner64 -30 % (2026-09-17)

Perfil de CPU de junkrunner64 tras quitar la guarda `rsp.brake`: `translate()` 9,3 % + `xlatDirect`
1,4 %. libdragon deja Status = `...e3` (KX|SX|UX), y tanto `CPU::xlatDirect` como el camino en
linea de `emitMemOp` en el JIT exigian KX=0, asi que TODOS los accesos a memoria caian en
`translate()` completo. Semantica HW: en kernel con KX=1 las direcciones extendidas en signo
`0xFFFFFFFF_80000000..BFFFFFFF` son ckseg0/ckseg1, mapeo directo identico a kseg0/kseg1 (el mismo
`& 0x1FFFFFFF` que ya hacia `translate()`). El chequeo de kernel (EXL/ERL o KSU==0) se mantiene.

| Prueba (prdp threaded-jit) | Antes | Despues | md5 |
|---|---|---|---|
| junkrunner64 200 flips | 13,6 / 12,0 s | 8,2 / 8,4 s | `75e331cb` ambos |
| DK64 1.500 M | 11,7 s | 11,8 s | `eca336ea` |
| SM64 300 flips | 6,7 s | 6,7 s | `29a0e995` |
| PD 600 flips | - | 9,0 s x4 | `31784f9d` x4 |

Juegos de libultra corren con KX=0: neutros, como se espera.

## Diario de escrituras DPC del RSP: fuera la cita en cada DPC_END (2026-09-17)

La pregunta del usuario (rdpq/rspq de libdragon como colas que nunca se vacian y se comen la
CPU) apuntaba bien: el coste no era de las colas sino de la CITA entre RSP y CPU en cada
escritura del microcodigo a DPC. rdpq escribe DPC_END por cada tanda de comandos: 351.250
citas en 200 flips de junkrunner64, cada una parando el hilo del RSP hasta que la CPU llegase
a su instante de invitado. Cota medida quitandolas (incorrecto): -31 % de pared.

Arreglo correcto: el RSP apunta `{instante, registro, valor}` en un anillo SPSC
(`Memory::dpLogPush`, bit 16 de `rcpPend`) y sigue. La CPU lo aplica en su hilo exactamente al
llegar a ese instante: `rcpRetire` tras cada bloque/instruccion, con el plazo metido en
`rcpDueIn` para que ningun bloque del JIT se lo salte, y tambien antes de que la propia CPU
lea o escriba un registro DPC. Mientras se aplica (`tlDpLogApply`) los sellos de
`rdpSubmit`/`dpScheduleSpan` salen con el instante del RSP y la escritura cuenta como del RSP.
Por que el orden de invitado es el mismo que con la cita: el RSP publica su reloj exacto antes
de apuntar y la barrera del SP no deja a la CPU pasar de ese reloj, asi que el instante
apuntado nunca queda detras de la CPU; empate = la del RSP primero, igual que antes.

Lo que el RSP podria observar de una escritura aun no aplicada espera a que el diario se vacie
(`dpLogWait`): lecturas DPC (CURRENT/STATUS y el resto) y lanzamientos de DMA (SP_RD/WR_LEN),
porque la instantanea de comandos se toma al aplicar y las zonas de pintado se calculan ahi.
Cota de afinar los DMA por solape: ~2 % en junkrunner64, no hecho. XBUS puesto o una escritura
de STATUS que lo toca van por el camino viejo (espera + escritura directa).
`KESTREL_DPLOG=0` vuelve a la cita.

Salvavidas de las citas (`rdvWaiveDue`, compartido con `spReadSync` y `dpReadSync`): antes
soltaba a los 20 ms de pared sin mirar que hacia la CPU. Con el diario salian 4 renuncias en
cada arranque de junkrunner64: el hilo de CPU estaba en `audio::init` (abrir waveOut, ~80 ms,
visto suspendiendo el hilo y simbolizando la pila), no bloqueado. Soltar ahi aplica escrituras
por delante de la CPU. Ahora los 20 ms solo cuentan desde que la CPU esta DENTRO de una espera
sobre un worker del RCP (`cpuRcpWait`, marcado con `RcpWaitMark` en rspPace, rdpPace,
rdpDrain, rspAwaitIdle, spBarrierWait); fuera de eso el tope es 2 s. Resultado: 0 renuncias.
`System::quiesceRcp` vacia el diario (`dpLogFlush`).

Medido parallel-RDP threaded-jit, A/B intercalado `KESTREL_DPLOG=0/1`, md5 identicos:

| Prueba | cita | diario | md5 |
|---|---|---|---|
| junkrunner64 200 flips | 8,1-8,5 s | **6,8 s** | `75e331cb` |
| Perfect Dark 600 flips | 10,8-11,3 s | **9,5-10,3 s** | `31784f9d` |
| SM64 300 flips | 7,1-7,2 s | **6,7 s** | `29a0e995` |
| DK64 1.500 M | 11,9-12,0 s | **11,4-11,5 s** | `eca336ea` |

`[sprdv]` en junkrunner64: 410.633 citas -> 15.600. gate_all 490 s, gate_prdp 320 s, regress=0.

Visto de paso, ya existia con la cita: `[statehash]` al parar por flips en junkrunner64 varia
entre corridas (EPC dentro del bucle ocioso a 3 instrucciones), con framebuffer identico.
Resuelto en la seccion siguiente: no era el punto de parada.

## Escrituras del RSP a SP_STATUS en el diario (2026-09-17)

La variacion de `[statehash]` en junkrunner64 era una divergencia real del invitado. Con
`KESTREL_INTLOG=2` los avisos caian en la misma instruccion retirada pero con otro PC: la CPU
recorria caminos distintos entre avisos. Traza de lecturas MMIO de la CPU (temporal) en 4
corridas: 1,7 M lecturas, el 99 % `SP_STATUS` en bucle de sondeo, y la primera diferencia en la
lectura 163.377: `0x5800 -> 0x5400` (SIG4 -> SIG3) una vuelta antes o despues segun la corrida.

Causa: el microcodigo (rspq) escribe las senales de SP_STATUS por MTC0 y eso iba directo al
registro en tiempo de pared. El RSP va por DELANTE de la CPU en tiempo de invitado (la barrera
solo impide lo contrario), asi que la CPU veia cambios de su futuro en cuanto el anfitrion los
hacia. El camino inverso (CPU -> RSP) ya estaba fechado (`spSigRing`/`spStatusForRsp`); este no.

Arreglo: la escritura del RSP a SP_STATUS va al mismo diario que DPC (`reg = 8|4`), con su
instante exacto, y la CPU la aplica al llegar ahi (tambien antes de leer o escribir cualquier
registro SP). Aplicada desde el diario cuenta como del RSP (`fromRsp` incluye `tlDpLogApply`), y
un SET_INTR levanta MI_SP en ese instante y no antes. Excepciones que siguen en el acto:
SET_HALT/CLEAR_HALT (paran o lanzan el nucleo). El RSP no lee SP_STATUS con escrituras suyas
aun en el diario (`spLogPend` -> `dpLogWait`), y su BREAK espera si alguna toca INTR_ON_BREAK
(`spLogCrit`). `KESTREL_SPLOG=0` vuelve a la escritura directa.

A/B intercalado prdp threaded-jit, audio off, 2 rondas:

| Prueba | directo | diario | statehash | md5 |
|---|---|---|---|---|
| junkrunner64 200 flips | 7,08-7,15 s | 6,92-7,04 s | varia -> `51c2098c` 8/8 | `75e331cb` |
| Perfect Dark 600 flips | 10,6-10,7 s | 9,9-10,6 s | `92f83ab8` | `0f0adee7` |
| SM64 300 flips | 6,83-6,84 s | 6,70 s | `79895dc7` | `29a0e995` |
| DK64 1.500 M | 11,24-11,25 s | 11,29-11,33 s | `e7098ab4` | `eca336ea` |


## Threaded == Lockstep en statehash: cita DMA, MI_DP del diario y aparcamiento (2026-09-17)

Objetivo: el `[statehash]` de Threaded igual al de Lockstep (el oraculo), no solo el md5 del
fotograma. Antes junkrunner64 daba `51c2098c` en Threaded contra `be723abf` en Lockstep.
Cuatro arreglos, todos de semantica de tiempo de invitado:

1. **Cita en los DMA del SP** (`Rsp::mtc0`, SP_RD_LEN/SP_WR_LEN). El DMA lee o escribe RDRAM en
   el instante del RSP, que en Threaded va por delante de la CPU: rspq de libdragon bajaba un
   buffer que la CPU aun no habia escrito. Ahora el RSP publica su reloj y espera en
   `spReadSync` a que la CPU llegue. MI_DP de junkrunner64 iba 66 ops tarde; con la cita, igual.
   `KESTREL_DMARDV` (mascara: bit0 RD, bit1 WR; de fabrica 3, `=0` la quita para bisecar).
   `rspSyncWait` hace que el regulador (`rspPace`) suelte a la CPU mientras dura la cita: si no,
   los dos hilos quedaban mirandose hasta el timeout del condvar.
2. **MI_DP armado por el diario no vence en el mismo retiro** (`tlRetireArmed`). En Lockstep el
   RSP en linea corre DESPUES de `rcpRetire`, asi que un SYNC_FULL escrito en `t` vence en el
   retiro de `t+1`. El diario aplicado dentro del retiro de `t` lo vencia ahi: MI_DP una op
   antes (junkrunner64). Solo cuenta si la entrada es del instante actual y el plazo no estaba
   ya vencido.
3. **Aparcamiento del RSP con tramo archivado pero aun no visible** (`Rsp::idleSkip`). Un tramo
   que la CPU lanza en la misma op que el RSP sondea se ve en el flanco siguiente
   (`dpJobKickG = kick+1`), y con coste 0 cierra antes de verse: `dpSchedEnd <= now` decia
   "drenado", el RSP aparcaba esperando un lanzamiento que YA estaba archivado y solo salia por
   el tope de la CPU (`kParkLead`, 16 M ops) o el salvavidas. Perfect Dark threaded perdia un
   MI_DP entero (152.932.562) al activar el punto 2. Ahora `dpNextChangeAt` acota tambien con
   el motor drenado: ese lanzamiento es un cambio ya fechado.
4. **JIT: no compilar con un plazo encima** (`jitTryBlock`). Con Count/Compare, SI o RCP a menos
   de un bloque maximo (65 ops) el bloque nuevo no se iba a poder ejecutar y cada op
   interpretada compilaba otro. Solo coste de anfitrion: DK64 threaded con la cita DMA
   23,6 -> 12,2 s.

prdp threaded-jit, audio off (`ab.sh`), Threaded == Lockstep en las cuatro:

| Prueba | statehash | md5 | Threaded |
|---|---|---|---|
| junkrunner64 200 flips | `be723abf` | `75e331cb` | ~10,5 s |
| Perfect Dark 600 flips | `92f83ab8` | `0f0adee7` | ~13,2 s |
| SM64 300 flips | `79895dc7` | `29a0e995` | ~8,2 s |
| DK64 1.500 M | `e7098ab4` | `eca336ea` | ~12,2 s |

Coste: la cita DMA sube la pared frente a la seccion anterior (junkrunner64 7,0 -> 10,5 s,
PD 10 -> 13 s): la mayor parte es la CPU esperando al RDP en la GPU (barrera DP) mientras el RSP
espera a la CPU. `KESTREL_DMARDV=0` recupera la velocidad a cambio del statehash de Lockstep.
Sin el punto 2 (`tlRetireArmed`) junkrunner64 vuelve a `014e5f41`.

## Dos pendientes cerrados sin cambio de codigo (2026-09-17)

- **SM64 300 flips, 797 campos VI en Lockstep y 725 en Threaded**: falso. Las corridas se
  hicieron seguidas y la primera dejaba `Super Mario 64 (USA).eep` escrito; la segunda arrancaba
  con partida guardada (otro camino de menus: 811 M ops, statehash `5527b2d8`). Borrando el
  `.eep` antes de cada corrida los dos modos dan 797 campos, 891 M ops y `79895dc7`. Al medir a
  mano hay que borrar el `.eep` como hace `ab.sh`.
- **DK64 1.500 M en Lockstep ~83 s "frente a ~60 s"**: no es regresion. Medido compilando
  `0d782d9`, `53de02e`, `27f4ccc` y `ab038e5`: 83-85 s los cuatro, statehash `e7098ab4`. En
  Lockstep el JIT cede casi todo por la guarda de tarea de RSP en vuelo (cobertura 3-5 %,
  `jitdecl rsp=` domina; la guarda nueva de plazo solo declina ~400 veces).

## Caches de la VR4300: mapeo directo, confirmado en el manual NEC (2026-09-17)

`docs/GAPS.md` tenia como sesgo pendiente "las caches de aqui son de mapeo directo y las de la
VR4300 de 2 vias". El manual de usuario de NEC (U10504EJ7V0UM) lo desmiente: I-cache de 16 KB y
D-cache de 8 KB, ambas **direct-mapped, virtually-indexed, physically-tagged**, lineas de 32 y
16 bytes. El modelo del emulador ya era ese. Cerrado sin cambio de codigo. Del hueco de CPI de
Perfect Dark queda solo lo apuntado: medir dentro de un nivel, no en el titulo.

## CPI de Perfect Dark DENTRO de un nivel: la muestra de titulo era la que salia barata (2026-09-17)

`docs/GAPS.md` dejaba el hueco de PD asi: con base 1,0 y los costes de cache PD salia a 1,158-1,199
contra una cota de 1,45, y la sospecha final era que la muestra (pantalla de titulo) no valia.
Confirmado. Warp autonomo a Defeccion sin mando ni menu con un fichero de trucos
(`tools/cheats/pd-ntsc-decomp-warp-defection.cht`: rellena `g_MissionConfig` y pide el cambio de
nivel mientras `g_StageNum` sea el titulo; direcciones del `pd.map` de la build NTSC del decomp,
ROM copiada fuera del arbol del decomp para que el `.eep` no caiga alli).

`KESTREL_CPI=1.0 KESTREL_CACHECOST=60 KESTREL_UNCACHEDCOST=60 KESTREL_FPUCOST=stat
KESTREL_MULDIVCOST=stat`, prdp threaded-jit, cortes a 900 y 2700 intercambios (el primero ya
dentro del nivel, intro de Defeccion; el segundo ya jugando, HUD del Falcon 2). Tramo = diferencia:

| | titulo (medida vieja) | tramo en nivel 900 -> 2700 |
|---|---|---|
| retiradas | -- | 1.768 M |
| fallos D$ | 0,250 % | **2,29 %** |
| fallos I$ | 0,013 % | **0,38 %** |
| ciclos parados / retirada | +0,158 | **+1,73** |
| ops FP / retiradas | -- | 5,7 % |
| CPI con base 1,0 | 1,158 | **2,73** |

Dentro del nivel PD falla nueve veces mas de D-cache que en el titulo. Con eso el modelo fisico
(canalizacion 1,0 + fallos a 60 ciclos) queda muy por ENCIMA de la cota de 1,45, que es cota de
agresividad (el CPI de verdad puede ser mayor), asi que ya no hay contradiccion: DK64 1,25 frente a
1,19, SM64 ~1,4-1,5, PD en nivel 2,7.

**El defecto NO se mueve.** Con el defecto actual (CPI plano 1,4, sin costes) el mismo tramo hace
2.712 M retiradas y 1,35 campos por intercambio; con el modelo fisico 1,71. Son juegos visiblemente
distintos en velocidad (la intro acaba antes en campos con el modelo fisico porque va por tiempo), y
elegir entre los dos exige una referencia de consola real (campos por intercambio de una escena
fija medida en HW) que no tenemos. Sin ella, cambiarlo seria elegir a ojo. Lo que falta, en orden:
(1) una captura de HW de una escena determinista (intro de Defeccion, contador de campos), (2)
confirmar la latencia de 60 ciclos por fallo contra la documentacion de la RCP, (3) entonces si,
mover el defecto y meter la perilla en un modo de gate (punto 4 de GAPS).

## Estados y rebobinado solo en reposo natural del RCP; ida y vuelta en cada foto (2026-09-17)

`KESTREL_REWIND=1` en Threaded se colgaba: la foto de cada campo forzaba `quiesceRcp` a mitad de
tarea del RSP, el RSP esperaba a la CPU en una cita y la CPU al RSP (150 s, avisos `[rcp] llevo N
x 2000 ms esperando a que termine la tarea del RSP`). En Lockstep no se colgaba pero terminaba la
tarea a destiempo, asi que la foto no era un instante del invitado.

- `System::rcpAtRest()`: RSP sin tarea, `rcpPend` sin diario DPC ni barrera (bits 2-4), RDP
  drenado y su ultimo tramo visible. La foto de rebobinado queda *debida* al cerrar el campo y se
  toma en el primer subtramo en reposo; `state.save`/`state.load` por MCP esperan igual (tambien
  con la emulacion en pausa: el bucle sigue corriendo subtramos mientras haya peticion). Tope
  16x600 subtramos, despues parada forzada con aviso `[state]`/`[rewind]`.
- Savestate **v11**: `rcpPend & 3` + `spDoneAt`/`dpDoneAt` (fines de tarea armados sin vencer).
  `rcpSchedReset` conserva esos dos bits. En reposo natural salen 0 (0/1300 fotos SM64, 0/1000
  DK), pero la via forzada si los ve (pend=2/3 medido con el codigo viejo).
- `afterLoad` enlaza `rsp.mem` antes de `bindMem`: un estado cargado antes del primer kick del RSP
  reventaba (segfault en `afterLoad+136`, visto con `lldb --batch`).
- `KESTREL_REWIND_RTT=1`: cada foto se recarga en el acto. Modo de gate `rewind-rtt` (threaded+jit,
  foto cada campo) en `gate_all.sh`, systemtest + sm64 md5.

Statehash con/sin rebobinado y con/sin RTT, Threaded y Lockstep: SM64 300 intercambios
`79895dc77397e307`, PD 600 `92f83ab859532dd0`, junkrunner64 `be723abf` md5 `75e331cb`, DK
`e7098ab4` md5 `eca336ea`, todos iguales. Pared T1: sin 9/13 s, rew 11/15 s, RTT 19/18 s.

## Modo de puerta con el modelo fisico de ciclos; el latch del bus del PI decae en tiempo (2026-09-17)

`gate_all.sh` gana `phys` (Lockstep+JIT) y `phys-threaded`: `KESTREL_CPI=1.0 CACHECOST=60
UNCACHEDCOST=60 FPUCOST=stat MULDIVCOST=stat`, systemtest + sm64 (GAPS punto 4). Primer fruto:
`cart-writing: Temp value decay` (variante SH) fallaba 1/3721 porque el valor escrito al bus del
PI vivia 200 ops fijas y las paradas de cache de la propia prueba se comian el plazo. Es descarga
de las lineas, tiempo: `Memory::CART_LATCH_TTL_CYCLES = 330` pasado a ops con el CPI vigente
(`cartLatchTtl`, 235 ops de fabrica). systemtest 0/3721 en todos los modos y con CPI=2; sm64 md5
igual en los dos modos nuevos; statehash de jr/pd/sm/dk sin cambio en T1 y T0.


## Calibrar el CPI: enclavamientos, costes por fuente, reloj de cartucho con paradas y I-cache exacta en el JIT (2026-09-17)

Peticion: calibrar el CPI con lo que digan ares, libdragon y n64brew. **No hay verdad de
consola** en ninguna de las fuentes; lo que dan es la semantica de la tuberia y latencias
documentadas. El defecto (CPI plano 1,4 sin costes) NO se toca: sin captura de HW (campos por
intercambio de una escena fija) moverlo seria elegir a ojo. Lo que se hace es que el modelo
fisico sea completo, con numeros de fuente, y que lockstep/threaded/interprete den lo mismo.

Fuentes y numeros:

| pieza | valor | fuente |
|---|---|---|
| canalizacion | 1 ciclo/op | SGI R4300 spec rev 2.2; libdragon `TICKS_PER_SECOND = CPU_FREQUENCY/2` (Count a medio ciclo) |
| fallo I-cache | 48 ciclos | cen64 `vr4300/fault.h`; ares cobra 48 igual |
| fallo D-cache | 44 ciclos | cen64 (ares 40+40 con volcado) |
| lectura sin cache | 38 ciclos | cen64 |
| MULT/DIV enteros | 5/8/37/69, parada de tuberia | NEC tabla 3-12, SGI spec |
| FPU | tabla 7-14 en bloque (cota superior) | NEC |
| enclavamientos | LDI (load seguido de uso), DCB (fallo de dato en rama), sin puente FP | n64brew VR4300, SGI spec |

- **Perillas separadas**: `KESTREL_ICACHECOST` / `KESTREL_DCACHECOST` (antes una sola
  `CACHECOST`), `KESTREL_INTERLOCK=stat|on`. Savestate **v12** (estado de enclavamiento).
- **Enclavamientos** en interprete y dynarec (`ilkPre` en la frontera de op, deshecho en bail
  con `bailUndo`). Frecuencia medida: junkrunner64 LDI 16,8 % / DCB 4,4 % (0,212 de CPI),
  Perfect Dark 1,0 % / 1,0 % (0,020), SM64 1,4 % / 1,96 % (0,034).
- **Raiz de un descuadre lockstep/interprete con costes encendidos**: `guestOps`/`cartNow`
  (reloj de SI, PI, VI y RCP) no incluia los `stallCycles` aun no volcados a `stallOps`. El
  reloj de cartucho iba por detras segun cuando cayera el volcado. Ahora suma lo pendiente
  (`cartStallRem`/`cartStallCyc`/`cartCpi256` en `Memory`).
- **Guardas del JIT en unidades de guestOps**: los plazos del SI y del RCP estan en guestOps
  (op = 1, ciclo parado = 128/cpi256); Compare en ticks de Count. `CPU::guestOpsMax(K)` acota
  cuanto reloj de cartucho puede mover un bloque de K ops con el peor coste por op, y
  `opsForGuest(g)` es su inversa. Sin costes son la identidad, y el defecto no cambia ni un bit.
- **I-cache exacta en el dynarec** (`CPU::jitIcExact`, solo con `ICACHECOST > 0`): el interprete
  rellena y cobra una linea en el fetch de la primera op que la toca; el JIT rellenaba todas las
  lineas del bloque en el driver y los saltos enlazados/ITC no rellenaban nada (576k fallos en el
  interprete contra 259k en el JIT en jr). Ahora cada bloque emite, en la primera op y en cada
  frontera de linea, el `valid && ptag == base` de `icFetch`; el fallo va a un stub que llama a
  `jitIcRefill` (rellena, cobra, y comprueba que las palabras siguen siendo las compiladas; si no,
  bloque muerto y bail). El compilador lee con `jitPeekWord`, que no rellena.

Resultado, jr 40 intercambios lockstep, JIT=0 contra JIT=1, cada perilla sola: statehash igual en
las seis (DCACHE 594cb750, INTERLOCK 8589a116, UNCACHED 1fc6545b, FPU block 19c7a4fa, ICACHE
8957b819, PHYS completo a445ad5c6e8ceee9). Con PHYS el `[cpi]` real de jr sale **1,943**.

Mas arreglos que salieron al cruzar lockstep/threaded con cada perilla:

- **Count leido por MFC0** incluye tambien las paradas aun no volcadas (igual que `cartNow`).
- **`rcpRetire(opStart)`**: los plazos del RCP que vencen DENTRO de una op con parada larga se
  publican con el instante de arranque de la op (`retireOpStart`), no al final de la parada; y
  `dpEndArmAt` compara contra ese mismo instante.
- **`uncachedRead` cobra DESPUES de leer**: el registro se muestrea al principio del acceso por el
  bus; cobrar antes lo leia 38 ciclos en el futuro.
- **Salto del bucle de espera del RSP con DPC_CURRENT interpolado** (`dpNextChangeAt(now, cur)`):
  `idleSkip` aparcaba el RSP hasta el cierre del tramo, pero DPC_CURRENT avanza por interpolacion
  lineal en pasos de 8 bytes dentro del tramo. Si el bucle sondea CURRENT el despertar es el
  siguiente paso, no el cierre. PD con CPI 1,0 + enclavamientos divergia T0/T1 por aqui.
- **Recarga START->CURRENT con el RDP congelado** (`Memory::dpScheduleReload`). DK64 congela el
  RDP despues de MI_DP (DPC_STATUS set freeze), el microcodigo instala START/END con el RDP
  congelado y sondea CURRENT hasta verlo recargado. El horario de invitado (`dpcCurrentFor`) solo
  mira el anillo de tramos, y congelado no se lanzaba ninguno: devolvia el cierre del ultimo tramo
  para siempre. El RSP no terminaba la tarea y el juego se quedaba en el hilo ocioso
  (`pc=0x8000094c`) en T0 Y T1 con CPI 1,0 (con CPI 1,4 la CPU descongelaba antes de que el RSP
  llegara al sondeo). Ahora la recarga se fecha como un tramo vacio de coste cero. Cambia el
  statehash final de PD por defecto (`92f83ab8` -> `6caa8f2b`, mismo framebuffer `0f0adee7`, T0 == T1).

Matriz de perillas (PD 600 intercambios / DK64 1.500 M, JIT, T0 contra T1): con los dos ultimos
arreglos todos los campos (`KESTREL_FIELDHASH`) son identicos; el unico statehash distinto es el
del punto de parada de MAXFLIPS, con el framebuffer igual.

PHYS completo en T0 JIT / T1 JIT / T0 interprete:

| ROM | T1 JIT | T0 JIT | T0 interprete | framebuffer |
|---|---|---|---|---|
| junkrunner64 (40 int.) | d0fcb456 41,1 s | d0fcb456 44,4 s | d0fcb456 48,3 s | 75e331cb |
| Perfect Dark (600 int.) | eb0e7a76 52,2 s | 28c17850 44,1 s | 28c17850 107,1 s | 07e7ff48 |
| SM64 | 6ea2db66 63,9 s | 6ea2db66 41,0 s | 6ea2db66 73,4 s | 29a0e995 |
| DK64 (1.500 M ops) | 30516c91 48,7 s | 30516c91 45,6 s | ead6e1cb 128,0 s | d05cd603 |

Las dos celdas distintas son punto de parada, no estado: PD T1 para en MAXFLIPS en otra
instruccion del spin (campos identicos), y DK64 interprete para exactamente en 1.500 M mientras
el JIT termina el bloque. Comprobado con `KESTREL_FIELDHASH` en DK64 PHYS interprete contra JIT:
1393 de 1393 campos iguales. Para eso el hash de campo mezcla `dcbR & 3`: solo bit0 (store en
curso) y bit1 (store anterior sin primer acceso) tienen semantica; los bits altos son historia
desplazada que nunca vuelve a bit1, y el JIT la limpia (`=1`) donde el interprete la conserva
(`|=1`), lo que daba 27 campos "distintos" sin diferencia de comportamiento.

## 2026-09-17 — DMA SP->RDRAM del RSP en el diario (`KESTREL_DMALOG`)

Pedido: "ataca al JIT del RSP". Medido antes de tocar nada (hostprof sobre el hilo del RSP,
junkrunner64 200 intercambios prdp threaded-jit): el codigo que emite el dynarec del RSP es ~9 %
del hilo. El resto es espera: el RSP va por delante de la CPU y se para en citas
(`spReadSync`) cada vez que tiene que tocar algo que la CPU ve. Censo por sitio: 564k citas antes
de un DMA del SP (277k SP_RD_LEN, 287k SP_WR_LEN) y 266k esperas al diario vacio antes de ese
mismo DMA. libdragon (rspq/rdpq) lanza un DMA por tramo de comandos del RDP.

- **SP_WR_LEN (DMEM/IMEM -> RDRAM) va al diario** (`Memory::spDmaLogPush`, reg 16). Los bytes se
  copian YA de la memoria del SP a un anillo de 1 MB (`dmaPay`), los registros SP_MEM_ADDR /
  SP_DRAM_ADDR / *_LEN cambian en el instante del RSP, y la CPU deja los bytes en RDRAM al llegar
  al instante (`spDmaLogApply` desde `dpLogApply`), en orden con las escrituras DPC/SP_STATUS del
  mismo diario. Cae al camino de siempre (cita + copia) con `watchAddr`, `KESTREL_DMAGUARD`,
  traza del SP, transferencias de mas de 256 KB o si el rango pisa una imagen de color/z que el
  RDP tiene en vuelo.
- SP_RD_LEN (RDRAM -> SP) sigue con cita: el microcodigo necesita los bytes que la CPU haya
  escrito HASTA su instante, y eso solo se sabe con la CPU alli.
- junkrunner64 200 intercambios, A/B x3 con `KESTREL_DMALOG=0/1`: 11,45 s -> 10,93 s (-4,5 %),
  statehash `be723abf`, framebuffer `75e331cb`. Techo sin ninguna cita (`KESTREL_DMARDV=0`,
  incorrecto): 7,0 s. El diario no sale gratis: cada entrada es un plazo que corta los bloques
  del JIT de la CPU (`rcpDueIn`). PD 600 / SM64 300 / DK64 1.500 M: T0 == T1 (`6caa8f2b`,
  `79895dc7`, `e7098ab4`).

## 2026-09-17 — Tanda del RSP 8192 -> 512: el RSP esperaba a una CPU parada en su barrera (`KESTREL_RSPTANDA`)

Histograma de las citas `spReadSync` en junkrunner64 (instrumentacion temporal, ya retirada):
**6,6 s de 10,7 s** de pared eran el hilo del RSP esperando a la CPU, con huecos tipicos de 256 a
16K ops. La CPU no iba lenta: estaba parada en la barrera del SP, que solo se mueve cuando el RSP
publica su reloj, y `Rsp::step` lo publicaba una vez por tanda de 8192 instrucciones. El RSP
llegaba a un `DMAIn` de rspq (trae el buffer de comandos desde RDRAM, cita obligada por HW),
pedia a la CPU llegar a su instante, y la CPU llevaba parada hasta 8K instrucciones atras.

Barrido de la tanda en junkrunner64 200 flips (pared): 8192 10,9 s · 2048 10,0 · 1024 10,07 ·
**512 9,6** · 384 9,58 · 256 9,7 · 128 10,15. Meseta en 384-512; por debajo gana el coste de
publicar. PD/SM64/DK64 neutros. De fabrica 512 (`kRspTanda` en rsp.cpp). Solo cambia el grano de
publicacion y de sondeo de `hostStop`; el reloj de invitado es el mismo y los statehash no se
mueven (jr `be723abf`, PD `6caa8f2b`, SM64 `79895dc7`, DK64 `e7098ab4`, T0 == T1).

Lo que queda en el hilo CPU de jr (hostprof, tanda 512): JIT ~23 %, giro en la barrera del **RDP**
(`dpSpinUntil`) ~14 %, giro en la barrera del SP ~8 %, dormido en ntdll ~9 %. Cadena: RSP espera
a CPU, CPU espera al RDP.

## 2026-09-17 — La barrera del RDP, con Parallel-RDP, solo en SYNC_FULL (`KESTREL_DPBARSYNC`)

La barrera del RDP paraba a la CPU en el instante de invitado en que cierra **todo** lo mandado
al motor. Con SoftRDP eso es lo correcto: el rasterizador lee texturas y escribe pixeles en RDRAM
mientras pinta, asi que la CPU no puede dejar atras un tramo sin pintar. Con Parallel-RDP no
protege nada: el worker solo ENCOLA los comandos (que ademas ya van copiados, `rdpSnapshot`), y la
GPU lee texturas y escribe el color image de RDRAM cuando le toca, que es mas tarde. La unica
garantia de RDRAM es el fence de `SYNC_FULL` (`vrdp::runFifo`), y ese instante es justo el que la
CPU no puede pasar: es donde cae MI_DP y donde el juego queda autorizado a reescribir sus buffers.

Con libdragon eso se nota porque rdpq manda el FIFO a trocitos: junkrunner64 hace **325.551
tramos** en 200 cuadros (~1.600 por cuadro) y solo **203** traen SYNC_FULL. La CPU se paraba en
cada tramo a esperar el relevo del worker: 44.347 paradas, ~19 us cada una, **11,3 % de pared**.

Ahora `dpBarrierAt()` devuelve, con el worker de Parallel-RDP vivo, el fin del tramo con SYNC_FULL
**mas antiguo pendiente** (`dpSyncEnds`, cola con `rdpMx`; `~0` = ninguno). Detalle que importa:
un tramo VACIO (`DPC_END == DPC_CURRENT`, 82.940 de los 325.551 en junkrunner) no pasa por el pase
de coste, y darlo por "puede traer SYNC_FULL" dejaba la mitad de la ganancia sin coger.

**Medido** (200 flips jr / 600 PD / 300 SM64 / 1.500 M DK64, Parallel-RDP, threaded+JIT):

| | antes | ahora |
|---|---|---|
| junkrunner64 | 9,76 s | **9,0-9,4 s** |
| SM64 | 8,76 s | **8,48 s** |
| Perfect Dark | 14,79 s | 14,64 s |
| DK64 | 13,82 s | 13,73 s |

Paradas de la barrera en jr: 44.347 (0,85 s) -> **174 (0,40 s)**, y esas 174 son el fence de verdad
(~2,4 ms cada una). `cpuWait` 13,0 % -> 8,4 %. Statehash sin mover en los cuatro (jr `be723abf`,
PD `6caa8f2b`, SM64 `79895dc7`, DK64 `e7098ab4`), dos corridas iguales cada uno. `KESTREL_DPBARSYNC=0`
vuelve al comportamiento de SoftRDP. Con SoftRDP en su hilo no cambia nada: la barrera sigue entera.

## 2026-09-17 — Tres callejones sin salida en el reparto CPU->RDP (medidos y descartados)

Perfil del hilo de CPU (junkrunner64, 200 cuadros, Parallel-RDP, 1.832 muestras): **14,36 %** cae
fuera de imagen (ntdll) y **8,73 %** de ese total entra desde `dpcAdvance`. Desensamblando las dos
direcciones de retorno calientes: estan justo detras de `std::mutex::unlock` y de
`condition_variable::notify_all` dentro de `rdpSubmit` en linea. O sea, la CPU paga dos llamadas al
kernel por DPC_END para despertar a un worker dormido, ~308.000 veces en 200 cuadros (rdpq de
libdragon manda ~1.600 tramos diminutos por cuadro). Tres intentos de quitarlo, los tres fallidos:

1. **Sacar varios trabajos de golpe en el worker.** Instrumentada la profundidad de la cola justo
   despues de cada `pop`: `0:304290 1:3578 2:369 3:13`. La cola esta VACIA el 98,7 % de las veces;
   no hay nada que agrupar. Instrumentacion retirada.

2. **Girar mas antes de dormir** (`KESTREL_RDPSPIN`). A/B de cuatro juegos: 32768 -> jr 9061 /
   PD 14631 / SM64 8449 / DK64 13860 ms; 131072 -> jr 9045 / PD 14419 / SM64 8408 /
   DK64 **14661** ms (+5,8 %). El anfitrion (i7-870, 4c/8t) va con CPU ~100 %, RSP ~86 % y RDP
   63-86 %: esta sin nucleos, y el worker girando se los roba a los otros dos. Se queda 32768.

3. **Aplazar el reparto**: juntar hasta 32 tramos contiguos antes de pasarselos al worker. Es
   invisible para el invitado (el horario lo fecha `dpScheduleSpan` y las lecturas de DPC salen de
   el, no de la cola), asi que la idea era legitima; pero **pierde por goleada**: PD 15,0 -> 18,8 s,
   SM64 8,4 -> 16,3 s, y junkrunner64 **se cuelga**. Dos razones: (a) con la cola vacia el 98,7 %
   del tiempo, retener trabajo no esconde nada, solo quita solape CPU<->RDP y amontona el pintado
   en la barrera de SYNC_FULL; (b) `rspDmaRdpWait` espera a `rcpPend & 4`, que el tramo aplazado no
   arma nunca, asi que el RSP gira para siempre. Revertido.

**Conclusion**: el coste de despertar al worker no se quita ni agrupando, ni girando, ni
aplazando. Mientras el RDP viva en otro hilo y el juego mande tramos diminutos, esas dos llamadas
al kernel por tramo son el precio del solape, y el solape vale mas que ellas.

## 2026-09-17 — El RSP le robaba la linea de cache al hilo de CPU mirando su reloj

Perfil del hilo del RSP (junkrunner64, 200 cuadros, Parallel-RDP, 1.733 muestras): **57 %** de su
pared esta dentro de `Memory::spReadSync` (36 % en imagen + 21 % de salidas a ntdll desde el
`yield` de su bucle). Son las 290.421 citas del sondeo de SP_STATUS: el microcodigo lee
SP_STATUS, el RSP va por delante de la CPU en tiempo de invitado y tiene que esperar a que la
CPU retire hasta ese instante para no perderse una escritura suya de SIG.

Esa espera es semantica y no se puede quitar. Lo que SI se podia quitar es lo que la espera le
cuesta **al otro hilo**: el bucle miraba `cartNow()` en cada vuelta, y `cartNow()` lee
`cartClock`, el contador de instrucciones retiradas que el hilo de CPU esta escribiendo sin
parar. Cada lectura del RSP le pasa esa linea a compartida y obliga a la CPU a volver a pedirla
en exclusiva en su siguiente op. Con el RSP dentro de la cita el 57 % del tiempo, eso es
martillear al hilo que ES el cuello de botella.

Ahora los bucles de espera del hilo del RSP miran el reloj de la CPU **una de cada 64 vueltas**
(`KESTREL_RDVPOLL`, potencia de dos; `KESTREL_RDVTIGHT=<n>` vuelve a mirarlo a pelo las primeras
n vueltas, por si otro anfitrion prefiere latencia). Afecta a `spReadSync`, a `dpLogWait` y al
giro previo a dormir de `rspParkWait`. La pausa `PAUSE` sigue a una de cada 16.

**Medido** (Parallel-RDP, threaded+JIT, 200 flips jr / 600 PD / 300 SM64 / 1.500 M DK64):

| | antes | ahora | |
|---|---|---|---|
| junkrunner64 | 9.239 ms | **8.059 ms** | -12,8 % |
| Perfect Dark | 14.809 ms | **13.439 ms** | -9,2 % |
| SM64 | 8.365 ms | **8.283 ms** | -1,0 % |
| DK64 | 13.688 ms | **13.186 ms** | -3,7 % |

Framebuffer md5 identico en los cuatro (jr `75e331cb`, PD `0f0adee7`, SM64 `29a0e995`,
DK64 `eca336ea`). Muestras del hilo del RSP en jr: 1.733 -> **1.454** (-16 % de tiempo de hilo),
que es justo el nucleo que se le devuelve a la CPU y al worker del RDP.

Barrido del espaciado (jr/PD/SM64/DK64, ms): cada vuelta 9.239/14.809/8.365/13.688 ·
16 -> 8.620/14.335/8.260/13.527 · **64 -> 8.342/14.100/8.254/13.134** · 256 ->
8.226/14.108/8.470/13.179. Desde 256 SM64 empeora: se queda 64.

**Lo que NO vale**: el mismo espaciado en el lado de la CPU (`spBarrierWait`, `dpSpinUntil`)
es una REGRESION clara -- jr 7.892 -> 9.936 ms, SM64 8.299 -> 8.727. Alli la latencia manda,
porque quien espera es el palo largo y cada microsegundo que tarda en ver la barrera levantada
lo paga la corrida entera. Revertido; el espaciado es solo del hilo del RSP.

## 2026-09-17 -- Cuatro intentos mas de recortar coste de anfitrion (los cuatro, negativos)

Tras el espaciado del sondeo del reloj (seccion anterior) el perfil del hilo del RSP seguia
diciendo 31,8 % fuera de la imagen. Cuatro hipotesis, las cuatro medidas y las cuatro
descartadas. Bench: minimo de 2-3 corridas intercaladas A/B por juego, ruido de pared ~2 %.

**1. Periodo del `yield` del hilo del RSP.** `spReadSync` y `dpLogWait` ceden el nucleo una de
cada 256 vueltas; con el sondeo espaciado cada vuelta cuesta una fraccion de lo que costaba, o
sea que el mismo periodo cede muchas mas veces por segundo. Barrido (ms, minimo de la tanda):

| periodo | jr | PD | SM64 | DK64 |
|---------|----|----|------|------|
| 16 | 7.968 | 13.609 | **8.746** | **13.642** |
| 256 (actual) | 7.995 | 13.349 | 8.224 | 13.233 |
| 1024 | 7.855 | 13.569 | 8.185 | 13.304 |
| 4096 | 7.914 | 13.663 | 8.283 | 13.075 |
| 65536 | 8.047 | 13.624 | 8.158 | 13.160 |

Meseta plana de 256 en adelante; solo ceder MUCHO (16) hace dano (SM64 +6 %, DK64 +3 %). O sea
que el `yield` no es el coste: el 27 % que el perfil apunta a `rspCv.notify_all()` es tiempo de
un hilo que YA esta esperando, no camino critico. Knob revertido (no se anade un knob que no
mueve nada).

**2. Memo de la barrera del SP en el hilo de CPU.** El giro de `spBarrierWait` convierte el
reloj publicado del RSP a ops en cada vuelta (multiplicacion de 128 bits + ancla del
lanzamiento) sobre un valor que el worker solo publica cada pocos miles de instrucciones de
microcodigo. Memoizado de dos formas:

- con `thread_local` en `spBarrierAt()`: **peor en los cuatro** (+1,4 % jr, +1,0 % PD, +1,4 %
  SM64, +0,2 % DK64). En Windows la indireccion de TLS cuesta mas que la propia multiplicacion.
- con variables locales del propio bucle (sin TLS, sin estado compartido): empate en PD y
  ligeramente peor en los otros tres.

`PaceDiv` ya es multiplicacion-desplazamiento: el `div` que el perfil marca al 5,3 % es codigo
inlineado de toda la ruta de retiro atribuido a esa linea, no una division lenta. Revertido.

**3. Reorden del despacho del dynarec.** `jitTryBlock` (7,9 % del hilo de CPU) mira la cache
negativa -- con su `icFetch` de validacion -- ANTES de buscar el bloque. Mirarla solo cuando no
hay bloque (con bloque compilado no puede haber fallo de compilacion pendiente) quita ese
`icFetch` del camino comun. Medido: empate en jr/SM64/DK64 y **PD 1,5 % peor de forma
consistente** -- PD acierta mucho en la cache negativa, y esos aciertos ahora pagan primero una
busqueda en la tabla. El intercambio no sale a cuenta. Revertido (el `cartNow()` duplicado de la
comprobacion de plazo tambien iba en el mismo parche y tampoco se aprecia).

**4. Giro adaptativo del worker del RDP.** Ver la seccion siguiente: el giro constante no se
puede mejorar leyendo la profundidad del acierto.

## 2026-09-17 -- El worker del RDP quema 65 % de un nucleo estando 10 % ocupado

Dato del latido (`KESTREL_HEARTBEAT=1`), junkrunner64 200 intercambios:

```
[hb] occupancy: rdp 10%(cpu 65%) rsp 77%(cpu 81%) cpuWait 11% | jobs/s: rsp=33 rdp=37697
```

El worker del RDP pinta el 10 % del tiempo de pared y sin embargo gasta el 65 % de un nucleo:
la diferencia es el giro de `rdpSpinLen()` (32768 vueltas) entre trabajo y trabajo. Con 37.700
tramos por segundo en jr y 44.250 en PD, el giro casi nunca llega a agotarse.

Ese giro NO esta ahi por latencia -- 131072 vueltas son ~200 us, mucho mas que cualquier
despertar del planificador --: esta ahi porque mientras el worker gira, `rdpWaiting` es falso y
el PRODUCTOR (el hilo de CPU o el del RSP) se ahorra el `notify_all`, que a 44.000 tramos/s es
una llamada al kernel constante. Es un trueque directo: nucleo del worker a cambio de llamadas
al kernel del productor. Y el lado bueno del trueque depende del juego:

| giro | jr | PD | SM64 | DK64 |
|------|----|----|------|------|
| 2048 | 8.365 | 13.841 | 8.915 | 13.584 |
| 8192 | 8.122 | 13.635 | 8.545 | 13.521 |
| 32768 (actual) | 7.886 | 13.442 | 8.217 | **13.037** |
| 131072 | 7.864 | **12.989** | 8.304 | 14.107 |

PD gana un 3,4 % subiendo a 131072; DK64 pierde un 8 % con ese mismo valor, repetido en dos
rondas. Bajar de 32768 es peor en todos. 32768 se queda como el compromiso.

**Lo que no funciona para resolver la tension**:

- *Giro adaptativo por profundidad del acierto* (media movil de la vuelta en la que llega el
  tramo, girar el cuadruple de esa media, acotado): con tope 131072 DK64 sigue en 14.044 ms. Los
  aciertos de DK64 tambien son profundos, asi que la regla no distingue "acierto que valia la
  pena esperar" de "aqui habria que haber dormido". Adaptativo == constante.
- *Mas `pause` en el giro* (una por vuelta o una de cada 4, en vez de una de cada 16), por si el
  dano fuera de hermano logico SMT: DK64 sigue en 14.050-14.146 ms con tope 131072. No es SMT,
  es nucleo fisico entero.

La salida real no es tunear el giro, es que haya menos tramos: 44.000 `DPC_END` por segundo es
lo que hace cara cualquiera de las dos opciones. La union de tramos contiguos en el productor ya
esta (`rdpSubmit`), y la union en el consumidor esta medida y descartada (seccion del 2026-09-17
sobre los tres callejones del reparto CPU->RDP).

## 2026-09-18 -- Quien mueve de verdad el bus por el motor de DMA del SP (`[spdma]`)

Pregunta del usuario: en el telemetro `[rdram]` de junkrunner64 el RSP salia a 55-80 MB/s, y
eso choca con lo que hace `rspq` de libdragon, cuyo bufer de comandos en DMEM es
`RSPQ_DMEM_BUFFER_SIZE = 0x100` -- **256 bytes**, no KB -- y que en cada recarga refetch-ea el
bufer ENTERO (`jal DMAIn` con `li t0, DMA_SIZE(RSPQ_DMEM_BUFFER_SIZE, 1)`, `rsp_queue.inc:454`).
Con eso no salen 80 MB/s ni de lejos.

**La contabilidad estaba bien.** Los dos unicos sitios que suman bytes del SP
(`Memory::spDma` y `Memory::spDmaLogPush`) decodifican SP_RD_LEN/SP_WR_LEN igual y correcto:
`length = ((len & 0xfff) + 8) & ~7` es el campo `len-1` mas uno, redondeado a multiplo de 8, y
`count = ((len >> 12) & 0xff) + 1`. El `skip` NO se suma, que es lo que toca: saltar direcciones
entre filas no ocupa el bus. No hay off-by-one por ningun lado.

**Lo que faltaba era el desglose.** Un agregado de bytes mezcla cosas que no se parecen en nada:
la recarga de una cola de comandos (256 B), un lote de `rdpq`, y un cambio de sobrecapa de
microcodigo (IMEM entero = 4 KB). Ahora `[spdma]` saca, por direccion, cuenta + MB + **tamano
medio por transferencia**, mas un histograma en cuatro cestas y cuantas transferencias tocan
IMEM (= cambio de microcodigo).

Medido con Parallel-RDP, tope por intercambios de bufer:

| ROM | rsp MB/s | lee B/transf | escribe B/transf | DMA a IMEM |
|---|---|---|---|---|
| junkrunner64 (600 campos) | 80,2 | **1465** | 459 | **106296 (347,6 MB)** |
| SM64 (300 flips) | 9,2 | 187 | 80 | 4604 (5,7 MB) |
| DK64 (300 flips) | 5,2 | 232 | 291 | 1973 (2,8 MB) |
| Perfect Dark (600 flips) | 7,0 | 229 | 71 | 3416 (4,1 MB) |

Conclusiones:

1. **En juegos reales el RSP no es el maestro gordo**: 5-9 MB/s, 1-2 % del pico del bus, con
   tamanos medios de 70-290 B que encajan con recargas de cola y listas cortas. Quien manda es
   el RDP (24-37 MB/s: textura + z + color por pixel) y detras el VI (9-30 MB/s: el framebuffer
   entero por campo). Esto es justo lo que dice el hardware.
2. **junkrunner64 es patologico y no vale de referencia de ancho de banda.** De sus 601,6 MB
   leidos, **347,6 MB (58 %) son cargas de IMEM**: 106296 cambios de microcodigo a ~3270 B cada
   uno, o sea IMEM casi entero cada vez. Un juego normal hace 2000-4600 cambios en la misma
   ventana; junkrunner hace cien mil, a proposito. Ese es el origen de los 1465 B/transferencia:
   la media mezclaba recargas de rspq de 256 B con volcados de IMEM completo.
3. junkrunner64 **si** es una ROM de libdragon (`libdragon`, `rspq`, `RSPQ` en la imagen; nombre
   interno `SpellCraft`), o sea que el camino de rspq esta de verdad en juego; lo que pasa es que
   no es lo que domina su trafico.

Aviso de lectura de `[rdram]`: los numeros por maestro son **MB/s, no porcentajes**. El unico
porcentaje es el de cabecera, y es contra `Memory::kRdramPeakBps` = 562,5 MB/s.

### La cache de imagenes de microcodigo, comprobada contra ese mismo caso

Pregunta encadenada del usuario: si hay una cache de cambios de IMEM, esos cambios deberian
salir casi gratis. **Salen.** Son dos cosas distintas y conviene no mezclarlas:

- El DMA de 4 KB a IMEM es trafico de INVITADO. En consola real esos bytes viajan por el bus
  de RDRAM, asi que `[spdma]`/`[rdram]` tienen que contarlos. Quitarlos seria falsear el
  hardware.
- El coste de ANFITRION de un cambio de imagen es retraducir el microcodigo, y eso es lo que
  ahorra `Rsp::jitSelectImage`.

Medido con `KESTREL_RSPJIT_STATS=1`, misma ventana que la tabla de arriba:

| ROM | cambios de IMEM | aciertos / fallos | tasa | bloques compilados | ranuras usadas |
|---|---|---|---|---|---|
| junkrunner64 | 106296 | 104715 / 1870 | **98,2 %** | 2882 | 8 de 16 |
| Perfect Dark | 3416 | 3406 / 10 | **99,7 %** | 1680 | 11 de 16 |
| SM64 | 4746 | 2777 / 1969 | 58,5 % | 4038 | 16 de 16 |

junkrunner64, que es el caso extremo, cambia de microcodigo 106296 veces y compila 2882 bloques
en toda la corrida: ~37 cambios por bloque compilado, y sin agotar ranuras (usa 8 de 16). O sea
que la parte cara del cambio ya es gratis y lo que queda en `[spdma]` es el bus del invitado,
que es irreductible por definicion.

El unico con mala tasa es SM64 (58,5 %), y es tambien el unico que agota las 16 ranuras. Ya
estaba medido que subir a 32 no cambia nada (usa 17 y compila los mismos bloques), y el umbral
`kJitNewWay` esta barrido: 4 y 64 son peores. Se queda.

## 2026-09-18 -- El bug #2 de junkrunner64 NO es el enlace de bloques: es una carrera de ANFITRION

Corte por brazos, ocho corridas de 800 campos por brazo, sonda `KESTREL_FIELDHASH=1` (FNV
del estado de CPU al cierre de cada campo, mas fina que las columnas de `[ft]`). La
divergencia de junkrunner64 es INTERMITENTE, asi que un brazo solo se declara limpio con
las ocho corridas identicas entre si, no con una pareja.

| brazo | corridas identicas | primera divergencia |
|---|---|---|
| base (threaded + JIT de CPU + JIT de RSP) | 3 de 8 | **715** |
| `KESTREL_RSPJIT=0` | -- | 715 |
| `KESTREL_JIT=0` | 8 de 8 | -- |
| `KESTREL_JIT_NOLINK=1` | 8 de 8 | -- |
| `KESTREL_JIT_NOITC=1` | 8 de 8 | -- |
| `KESTREL_JIT_CHAIN=1` | 7 de 8 | 715 |
| `KESTREL_JIT_CHAIN=8` | 6 de 8 | 715 y 716 |
| **`KESTREL_VITICKS=64` (control de velocidad)** | 8 de 8 | -- |
| `KESTREL_THREADS=0` (lockstep, el oraculo) | 8 de 8 | -- |

EL CONTROL MATA LA HIPOTESIS DEL ENLACE. `KESTREL_VITICKS=64` no toca NI UNA semantica del
invitado -- los plazos de `MI_VI` y `MI_AI` caen en la instruccion exacta y por eso subirlo
no mueve el `[statehash]`, cosa que ya estaba comprobada con `KESTREL_IRQTRACE` --, solo
frena el anfitrion. Y hace desaparecer el 715 con la misma fuerza que `NOLINK` (0 de 8
frente a 3 de 8 del brazo base, p ~ 0,02). O sea que lo que quitan `JIT=0` y `NOLINK=1` no
es el enlace de bloques: es VELOCIDAD. Frenar suprime el 715 se frene como se frene.

Lo que queda indicado, entonces, es una carrera sensible al tiempo de ANFITRION, no una
semantica del dynarec. El dynarec del RSP sigue absuelto por su lado (con el apagado la
divergencia sale en el mismo campo).

CORRECCION DE METODO, dos veces. Primera: comparar todas las corridas contra la corrida 1
esta MAL cuando el fallo es intermitente, porque la 1 puede ser ella la rara; hay que
agrupar en clases de equivalencia y buscar donde se separa la minoria. Segunda: comparar
los ficheros LINEA A LINEA tambien esta mal. Las "divergencias del campo 2" que aparecian
en varios brazos eran ARTEFACTO DEL LOG -- una linea `[fh]` comida o pegada a la anterior
por el volcado `[fd]`, que hasta ahora salia en unos setenta `fprintf` sueltos y se
entrelazaba con lo que escriben los hilos del RCP en el mismo stderr. Al reparsear con
expresion regular `\[fh\] <campo> <hash>` y comparar POR CAMPO, esas divergencias
desaparecen: 48 corridas con `VITICKS=64` dan el mismo hash en todos los campos. El
volcado esta arreglado (una sola `fwrite`, `src/core/system.cpp`), y la regla nueva es que
una sonda de divergencia se compara por CLAVE, nunca por posicion de linea.

Escotillas de pared a cero en las tres corridas del barrido largo anterior
(`[pared] renuncias sp=0 dp=0 diario=0 barSP=0 barDP=0`, `[spvenc] 0 vencidos`, sin
excepcion de anfitrion), o sea que no es un salvavidas disparando.

Siguiente paso: dejar de barrer perillas y VOLCAR ESTADO en el campo 715 del brazo base,
muchas corridas, para poder decir que registro o que contador se separa primero.

## 2026-09-18 -- RESUELTO el bug #2: la sombra del FIFO del RDP se reutilizaba SUCIA

Volcando el estado entero en el campo 715 (`KESTREL_FIELDDUMP=715`, 24 corridas del brazo
base) la divergencia deja de ser un hash y se lee de un vistazo: las corridas minoritarias
**CASCAN**. Dos clases distintas, y las dos con la misma pinta.

| | clase mayoritaria (12/22) | minoria A (5) | minoria B (3) |
|---|---|---|---|
| `pc` | `80059128` (codigo normal) | `800007dc` | `800041c4` |
| `cop0_13` Cause | 0 | `0x408` = IP2 + TLBL | `0x28` = instruccion reservada |
| `cop0_08` BadVAddr | 0 | `3c0239e0` | `80003767` |
| `cop0_14` EPC | `80031df0` | `3c0239e0` | `80006be8` |

`3c0239e0` no es una direccion: es la palabra de una instruccion (`lui $2,0x39e0`). O sea
que el invitado esta ejecutando datos, y salta al manejador de excepciones. Eso no es un
desfase de temporizacion, es MEMORIA PISADA -- la misma firma que `docs/PD-DERAIL.md`.

Quien la pisa: el rasterizador leyendo comandos reescritos por debajo. La sombra del FIFO
(`Memory::rdpShadow`) tenia DOS generaciones alternas, y el razonamiento era que con dos
basta porque entre un buffer y el siguiente la copia vive en el otro. Falso en cuanto el
productor se adelanta DOS buffers: al tercer START fresco vuelve a la generacion 0, que
todavia tiene tramos sin pintar, y la copia nueva les reescribe los comandos. Como el
adelanto depende de lo rapido que vaya el ANFITRION, encaja exactamente con lo que decia el
barrido de perillas: frenar como sea (`JIT=0`, `NOLINK=1`, `VITICKS=64`) lo hace
desaparecer, y ninguna de esas perillas era la causa.

Medido con un contador nuevo (`[dpgen]`, reutilizaciones sucias por corrida):

| generaciones | reutilizaciones sucias | corridas identicas (800 campos) |
|---|---|---|
| 2 (historico) | 842 -- 1036 en CADA corrida | **6 de 8** (divergen en 715 y en 775) |
| 8, por turno | 0 -- 7 | **8 de 8** |
| 8, cogiendo la libre mas baja | 0 -- 2 | **8 de 8** |

Arreglo: `kRdpGens = 8` sombras y, al instalar un START fresco, se coge la generacion LIBRE
mas baja distinta de la actual (`rdpGenBusy[]` = trabajos vivos que leen de cada una,
encolados mas el que se esta pintando). La mas baja a proposito: en regimen normal el
worker va al dia y siempre queda libre la 0 o la 1, asi que las de arriba ni se reservan --
cada sombra ocupa una RDRAM entera y se pide al vuelo. Si no hubiera ninguna libre se drena
el RDP, que es lento pero correcto. Ojo al leer `[dpgen]` tras el arreglo: con mas de dos
generaciones el contador ya no son lecturas sucias sino DRENADOS forzosos, seguros por
definicion -- salen 0-2 por corrida de junkrunner64 y las ocho corridas siguen siendo
identicas bit a bit. Con `KESTREL_RDPGENS=2` no hay adonde huir y vuelve a contar
reutilizaciones sucias de verdad; esa perilla recupera el comportamiento viejo para bisecar.
`[dpgen]` sale en el cierre.

Coste en pared: CERO. Min-de-4 intercalado con el MISMO exe, cambiando solo la perilla:
jr 7.738 -> 7.785 (+0,61 %), PD 10.976 -> 10.981 (+0,05 %), SM64 7.532 -> 7.531 (-0,01 %),
DK64 11.702 -> 11.720 (+0,15 %), con md5 del framebuffer identico en los cuatro juegos. Las
sombras de arriba solo se reservan cuando el rasterizador se queda atras de verdad, y la
copia es la misma que ya se hacia.

Lo que NO era, y queda documentado para no volver: el enlace de bloques del dynarec de CPU,
la cache de destinos indirectos, el dynarec del RSP, los salvavidas de pared (`[pared]` y
`[spvenc]` a cero en todas las corridas) y el diario de DPC.

## 2026-09-18 -- Auditoria de licencias antes de publicar binarios

Pregunta del usuario: si hay algun problema de licencias, poner el repositorio privado.
No lo hay, y el repositorio se queda publico. Toda la cadena es permisiva:

| pieza | licencia |
|---|---|
| kestrel64 | MIT, (c) 2026 celgadis84 |
| `third_party/parallel-rdp` | MIT, (c) 2020 Themaister |
| volk (dentro de parallel-rdp) | MIT, (c) Arseny Kapoulkine |
| Vulkan-Headers (dentro) | Apache-2.0, The Khronos Group |
| libc++ / libc++abi / libunwind | Apache-2.0 WITH LLVM-exception |
| GLFW | zlib |

Ni una licencia viral. Ni una ROM ni BIOS en el arbol (`git ls-files` no tiene un solo
`.z64/.n64/.v64/.rom/.bin`), y el README lo dice explicito.

Las citas a ares, cen64, angrylion y Project64 que hay en los comentarios de `src/` se
revisaron una a una: son referencias a como esos proyectos DOCUMENTAN un detalle de
hardware -- un numero de ciclos de parada de cache, la expansion de 5 a 8 bits de un canal
por replicacion de bits, la tabla de longitudes de comando del RDP, el estado de los
registros tras el IPL3. Comportamiento de hardware es un HECHO, no una obra: no hay codigo
copiado y ninguno de esos proyectos entra en el binario.

EL HUECO QUE SI HABIA, y estaba en el paquete, no en el repositorio: el zip no llevaba
ningun aviso de licencia. Los ejecutables que se reparten van enlazados ESTATICOS, o sea
que parallel-rdp, volk, libc++ y GLFW estan literalmente dentro del binario, y MIT y zlib
exigen que el aviso viaje con la copia. Arreglado: `THIRD-PARTY.txt` en la raiz con los
avisos completos, y `scripts/dist.sh` lo copia al paquete junto con `LICENSE.txt`.

## 2026-09-18 -- Bajar la prioridad de los workers del RCP: medido, empate (descartado)

Hipotesis del anfitrion, no del invitado: tres hilos calientes del RCP sobre cuatro nucleos
fisicos (i7-870). Cuando no caben, el planificador de Windows reparte a partes iguales, y eso
no es lo que interesa -- el hilo del RSP gira porque ESPERA al de CPU, y el worker del RDP gira
para ahorrarle al productor un `notify_all` (seccion anterior). Los dos pueden ceder sin perder
nada; el de CPU no. Bajarles la prioridad deberia devolverle nucleo al camino critico.

Parche: `setSelfPriority(const char*)` leyendo `KESTREL_PRIORSP` / `KESTREL_PRIORDP` en el rango
-2..2 sobre `SetThreadPriority(GetCurrentThread(), ...)`, llamado desde cada worker justo tras
publicar su asa. Sin variable puesta no hace nada, o sea que las puertas son bit-identicas.

Los dos workers a `THREAD_PRIORITY_BELOW_NORMAL`, minimo de tres corridas intercaladas por juego:

| juego | base | -1/-1 | delta |
|-------|------|-------|-------|
| junkrunner64 | 7.837 | 7.760 | -1,0 % |
| Perfect Dark | 13.370 | 13.468 | +0,7 % |
| SM64 | 8.169 | 8.184 | +0,2 % |
| DK64 | 13.019 | 13.080 | +0,5 % |

Todo dentro del ruido de pared (~2 %), md5 de framebuffer identico en los cuatro. Tres de los
cuatro salen peor por poco: no hay senal. **Descartado**, parche fuera del arbol.

Por que no funciona, que es lo que se aprende: el problema no es COMO reparte el planificador
cuando los tres hilos estan listos, es que los workers estan listos casi siempre aunque no
tengan trabajo -- el worker del RDP quema el 65 % de un nucleo pintando el 10 % del tiempo. Un
hilo de prioridad baja que gira sigue ocupando el nucleo entero mientras el de prioridad normal
no lo pida en ese instante exacto. La prioridad no convierte un giro en un hueco. La palanca que
si movia la aguja fue espaciar el sondeo del reloj dentro del giro (seccion del 2026-09-17), que
ataca el coste real: la linea de cache que el worker le robaba al hilo de CPU.

La ronda que intentaba separar RDP-solo de RSP-solo salio contaminada (el usuario estaba jugando
en la misma maquina: jr 16.303 ms, dk 23.930 ms contra ~8.000 / ~13.100 normales) y se tira, no
se interpreta.

## 2026-09-18 -- No encolar los tramos VACIOS: medido, neutro (descartado)

Seguia el hilo de la seccion anterior ("la salida no es tunear el giro, es que haya menos
tramos"). Contados en junkrunner64: de los 325.551 tramos de 200 cuadros, **82.940 son vacios**
-- `DPC_END` reescrito con el valor que ya tenia, `current == end` -- o sea uno de cada cuatro
no tiene un solo byte que pintar. La idea era no meterlos en `rdpQueue`: el horario del invitado
(`dpScheduleSpan`) se hace igual, asi que es reparto de trabajo del anfitrion, invisible para el
juego, exactamente como la union de tramos contiguos que ya esta ahi.

El parche (fuera del arbol) marcaba `nothingToPaint` ANTES del horario -- `dpScheduleSpan`
machaca `rdpCostHasResume`/`rdpCostLastEnd` -- y exigia tres cosas, no solo `current == end`:
ningun comando del tramo anterior partido por el borde (`rdpHasResume` del pase de pintado ni
`rdpCostHasResume` del de coste; un tramo de longitud cero SI pinta cuando reanuda uno de esos
trozos, via `if(rdpHasResume && rawCur == rdpLastEnd)` en `rdpRunJob`) y `dpPending == 0`, que
ademas es lo que hace legitimo leer desde el productor una variable del worker: con el motor
parado, el mutex que tenemos cogido es el mismo con el que el worker publico su ultimo fin de
trabajo. Tambien habia que dejar `rdpBusy` sin levantar y `wake` en falso para el tramo saltado,
o el bit de ocupado se quedaba en alto para siempre.

A/B intercalado, `build-prdp`, minimo de tres rondas por juego, md5 de framebuffer identico en
las 24 corridas:

| juego | encolando (ms) | saltando (ms) | delta |
|-------|----------------|---------------|-------|
| junkrunner64 | 7.359 | 7.348 | -0,1 % |
| Perfect Dark | 11.861 | 11.816 | -0,4 % |
| SM64 | 7.708 | 7.761 | +0,7 % |
| DK64 | 11.963 | 11.937 | -0,2 % |

Todo dentro del ruido (~2 %). **Descartado.** La primera ronda daba -5,7 % en jr y era
calentamiento: el lado A corre siempre primero y paga el disco frio, lo que sesga cualquier
lectura de ronda unica. Min de tres rondas intercaladas existe justamente para eso.

Por que no mueve, que es lo que se aprende y mata la linea entera:

1. **La fusion ya se los comia.** La rama de fusion va ANTES y tiene prioridad: si el tramo
   vacio continua donde acababa el ultimo encolado, `rdpQueue.back().end = end` con `end ==
   current == back().end` es una asignacion que no hace nada. Esos vacios ya costaban cero.
2. **Cuando no se fusiona, la vuelta de cola es gratis.** El salto solo entra con la cola
   drenada (`dpPending == 0`), y ahi el worker esta GIRANDO -- quema el 65 % de un nucleo
   pintando el 10 % del tiempo (seccion del giro). Una vuelta mas de su bucle no le cuesta a
   nadie tiempo de pared, porque ese nucleo ya estaba ocupado girando.
3. **El `notify_all` tampoco estaba ahi.** `wake = rdpWaiting && ...`, y `rdpWaiting` es falso
   casi siempre precisamente por el giro de `KESTREL_RDPSPIN`. La llamada al kernel que se
   queria ahorrar ya se la ahorraba el giro desde 2026-09-16.

O sea: de los 44.000 `DPC_END`/s, lo que cuesta NO es el enqueue. Encolar un tramo es un
`push_back` y dos atomicos sobre un mutex que ya esta cogido. Lo que cuesta es llegar hasta
ahi -- la escritura MMIO, el mutex `rdpMx` y el horario -- y de eso el horario no se puede
saltar (es lo que el invitado ve) y el mutex lo pide la propia estructura de dos hilos. Queda
descartada tambien la variante "menos tramos" por el lado de la cola: la cola nunca fue el
coste. Si hay una palanca aqui, esta en el camino de escritura a `DPC_END`, no en `rdpQueue`.

### Corolario medido: el traspaso al worker tampoco es el coste

Misma tanda, el probe que ya existia (`KESTREL_RDPINLINE=1`: en Threaded el RDP corre en el
hilo que escribe `DPC_END`, sin cola, sin mutex de traspaso, sin worker que despertar). Si el
coste de los 44.000 `DPC_END`/s fuera la entrega entre hilos, esto tendria que ganar mucho:

| juego | worker (ms) | en linea (ms) | |
|-------|-------------|---------------|--|
| junkrunner64 | 8.066 | 8.260 | +2,4 %, md5 igual |
| SM64 | 7.968 | 8.072 | +1,3 %, md5 igual |
| Perfect Dark | 12.656 | 2.230 | md5 distinto (el probe no hace el horario: se sale pronto) |
| DK64 | 12.474 | 1.336 | idem |

Pierde en los dos que llegan al final. O sea que el hilo del RDP, con su cola y su mutex, no
esta costando tiempo de pared: quitarlo entero sale peor. (El probe no vale como configuracion
-- en Threaded se salta `dpScheduleSpan`, asi que el invitado ve otra maquina y PD/DK64 no
terminan la tanda. Sirve exactamente para lo que se uso: acotar por arriba lo que se podria
ganar quitando la entrega entre hilos, y ese techo es negativo.)

Con esto quedan medidas y descartadas las **seis** variantes de "menos coste por tramo" en el
reparto CPU->RDP: juntar pops en el consumidor, girar mas, aplazar el reparto, giro adaptativo,
bajar la prioridad de los workers, no encolar los vacios, y ahora tambien no tener worker. El
perfil del hilo de CPU en jr lo explica: 22 % en codigo generado por el JIT, ~15 % en
`rcpRetire` (que es el giro de las barreras del RDP y del SP, ya contabilizado en 2026-09-11),
13 % dormido en ntdll. Lo que la CPU espera no es al anfitrion, es al RELOJ DEL INVITADO -- la
barrera no se abre hasta que el tramo con SYNC_FULL vence en el horario. Acelerar el anfitrion
por debajo de esa barrera no devuelve tiempo de pared. **Esta linea esta agotada**; lo que
queda aqui es horario de invitado, no reparto de hilos.

## 2026-09-18 -- Memoizar el veredicto de `jitIdleSkip`: medido, PIERDE (descartado)

Punto del backlog de `docs/GAPS.md`: el examen del bucle ocioso corre en CADA despacho del JIT
(5,07 % de las muestras del hilo de CPU en el perfil del 2026-09-11) y casi siempre sale que no,
asi que memoizar el veredicto NEGATIVO por PC deberia dejarlo en una comparacion.

Implementado tal cual: tabla de 256 entradas `{phys, seq}` en `CPU`, sellada con el numero de
relleno de la linea de I-cache (`ICacheLine::seq`) -- la misma prueba con la que se revalida un
bloque, o sea que memo y bloque ven el codigo igual de fresco. Solo se apuntan los rechazos por
la FORMA del codigo (no es un salto a si mismo, la ranura de retardo no es NOP); los que dependen
del estado (Status, modo, presupuesto) no se apuntan, que cambian sin que cambie ni un byte.

Correcto: `systemtest[prdp]` 0/3721 · 0/2 · 0/6, `sm64[prdp]` y `sm64[prdp-jit]` md5 `b5521b24`,
y los 48 framebuffers de la tanda A/B identicos entre las dos ramas.

**Threaded (el modo de uso), min de 6 rondas intercaladas, dos exes:**

| juego | base (ms) | memo (ms) | |
|-------|-----------|-----------|--|
| junkrunner64 | 7.313 | 7.341 | +0,4 % |
| Perfect Dark | 11.650 | 11.581 | -0,6 % |
| SM64 | 7.688 | 7.710 | +0,3 % |
| DK64 | 11.939 | 11.854 | -0,7 % |

Todo dentro del +-2 % de ruido de este anfitrion. Ojo con las rondas 1-3, que daban **-4,2 % en
SM64**: en las rondas 4-6 la maquina entera bajo ~10 % y el supuesto margen desaparecio. Es el
mismo sesgo que ya mordio con los tramos vacios; min de tres rondas NO basta cuando el efecto
buscado es del orden del ruido.

**JIT lockstep (`KESTREL_THREADS=0 KESTREL_JIT=1`), donde la CPU SI es el palo largo**, 3 rondas:

| juego | base (ms) | memo (ms) | |
|-------|-----------|-----------|--|
| junkrunner64 | 15.671 | 15.866 | +1,2 % |
| SM64 | 5.509 | 5.570 | +1,1 % |
| DK64 | 4.872 | 4.904 | +0,7 % |

Aqui el ruido es minimo (jr base 15.671/15.739/16.041 contra memo 15.866/15.914/15.940: los dos
grupos ni se tocan) y el memo **pierde de forma consistente**. Por que: el rechazo rapido de
`jitIdleSkip` ya era barato -- `jitPending`, la guarda de tamano, y dos `jitFetchWord` sobre una
linea de I-cache que acaba de leer el despachador. El memo mete DELANTE una sonda de I-cache mas
una tabla de 2 KB: mas cargas que las que ahorra, y una estructura extra que compite por la
cache del anfitrion en el bucle mas caliente que hay.

Leccion general, que es la misma de la linea CPU->RDP: **un % del perfil no es un % de pared**.
En Threaded no se mueve porque el hilo de CPU pasa el 77 % de las muestras en barreras
(`spBarrierWait` 43 % activa + `dpBarrierWait` 34 %) esperando al reloj del INVITADO; quitarle
trabajo a un hilo que espera no devuelve pared. Y en lockstep, donde si la devolveria, resulta
que el trabajo quitado era mas barato que la memoizacion. Revertido; el punto queda cerrado en
`docs/GAPS.md`.

## 2026-09-18 -- El grano con que el RSP publica su reloj: 512 -> 1024

Despues de dos negativos seguidos (los tramos vacios y el memo de `jitIdleSkip`) el perfil
apunta a lo mismo desde dos lados: el hilo de CPU pasa el 77 % de sus muestras en barreras
(`spBarrierWait` 43 % girando + `dpBarrierWait` 34 %) esperando al RSP, y el hilo del RSP pasa
el 26,9 % OCIOSO esperando a la CPU. Los dos esperan y ninguno esta saturado: eso no es falta
de caudal, es **latencia de ida y vuelta** entre los dos relojes de invitado. La palanca de esa
latencia ya existe y es `kRspTanda`, el grano con el que `Rsp::step` publica su reloj a la
barrera del SP. Estaba en 512 desde que se bajo de 8192, y aquel barrido es de ANTES de que
los diarios (`dpLog`, `spLog`, `dmaLog`) y `dpBarSync` quitaran casi todas las citas
`spReadSync`. Con menos citas, publicar fino ya no compra nada y solo cuesta el `fetch_add` y
el `notify` por tanda, asi que el optimo tenia que haberse movido. Re-barrido.

**Min de 4 rondas intercaladas, un solo barrido (las comparaciones entre barridos NO valen: se
midio 1,8 % de deriva de maquina entre dos de ellos), Parallel-RDP, ms de pared:**

| grano | junkrunner64 | Perfect Dark | SM64 | DK64 |
|-------|--------------|--------------|------|------|
| 512 (lo de antes) | 7.326 | 11.674 | 7.628 | 11.854 |
| **1024 (nuevo)** | **7.321** | **11.653** | **7.508** | **11.801** |
| 2048 | 7.391 | 11.549 | 7.428 | 11.774 |
| 4096 | 7.571 | 11.517 | 7.389 | 11.761 |

Se elige **1024 porque DOMINA al 512**: igual o mejor en los cuatro juegos, y -1,6 % en SM64.
2048 y 4096 compran otro 1-3 % en SM64/PD/DK64 pero se lo cobran a junkrunner64 (+0,9 % y
+3,3 %), que es justamente el que mas cita el RSP con la CPU y el que descubrio el problema en
su dia; ganar en tres juegos pagandolo en el cuarto no es una mejora, es mover el bulto.

La forma de las dos curvas dice de que va cada juego: junkrunner64 se degrada de forma
**monotona** por encima de 1024 (reproducible en tres barridos: 1024 7.296, 2048 7.384,
4096 7.503, 8192 7.628) porque ahi la CPU de verdad espera al reloj publicado; SM64 en cambio
sigue mejorando hasta 4096, porque lo suyo es el coste de publicar, no la espera. El barrido
viejo, con las citas puestas, daba el orden INVERTIDO en la parte baja (128 era mejor que
2048); hoy 128 es el peor de todos. O sea que el numero no es una constante del emulador sino
del acoplamiento que tenga en cada momento, y hay que re-barrerlo cuando ese acoplamiento
cambie.

Es un cambio de grano de publicacion y de sondeo, no de semantica: el reloj de invitado es el
mismo. Comprobado -- los 16 framebuffers del barrido con md5 identico por juego, y el
`[statehash]` de junkrunner64 a 400 M de instrucciones da `7f1b537e69aad3f4` en las cuatro
combinaciones de {512, 1024} x {lockstep, threaded}.

## 2026-09-18 -- Re-barrido de las perillas que se afinaron ANTES de los diarios

La tanda del RSP no fue un caso aislado. Varias perillas de espera se calibraron entre el
2026-09-11 y el 2026-09-16, y despues de eso entraron los diarios (`dpLog`, `spLog`, `dmaLog`) y
`dpBarSync`, que quitaron casi todas las citas `spReadSync` entre la CPU y el RSP. Una perilla de
espera no es una constante del emulador: es una constante del ACOPLAMIENTO que haya en ese
momento. Cambiado el acoplamiento, hay que re-barrer. Barridas las tres que quedaban, min de 4-5
rondas intercaladas, un solo barrido por perilla, md5 identico por juego en todas.

### `KESTREL_BARSPIN` 2048 -> 16384 (se coge)

Vueltas que gira la CPU en la barrera del SP antes de dormir.

| vueltas | jr | PD | SM64 | DK64 |
|---------|----|----|------|------|
| 256 | 7.525 | 11.788 | 7.662 | 11.984 |
| 2048 (lo de antes) | 7.245 | 11.568 | 7.520 | 11.827 |
| **16384 (nuevo)** | **7.240** | 11.571 | **7.484** | **11.773** |
| 131072 | 7.386 | **11.564** | 7.493 | 11.756 |

Confirmado con un A/B a dos bandas y 5 rondas: jr 7.286 -> 7.261, PD 11.579 -> 11.551,
DK64 11.810 -> 11.802, **SM64 7.599 -> 7.474 (-1,6 %)**. En SM64 las cinco lecturas de cada lado
casi no se solapan ({7.474, 7.490, 7.577, 7.579, 7.613} contra {7.599, 7.599, 7.646, 7.659,
7.808}); en los otros tres es empate limpio. El 2026-09-16 esto se midio **plano de 2048 a 1 M** y
por eso se dejo en 2048; hoy ya no es plano, y 131072 cobra +1,9 % en junkrunner64, asi que el
optimo esta en 16384 y no mas arriba.

Por que se movio: con los diarios la barrera se abre mucho antes -- el RSP apunta su escritura y
sigue en vez de citarse con la CPU -- asi que la espera que antes obligaba a dormir ahora cabe
dentro del giro, y dormir cuesta un viaje al kernel que el giro se ahorra. Antes girar mas no
servia porque la espera era larga de todos modos; ahora si.

### `KESTREL_RDVPOLL` se queda en 64 (medido, ya estaba en su optimo)

Una de cada n vueltas el bucle de espera del HILO DEL RSP mira el reloj de la CPU.

| n | jr | PD | SM64 | DK64 |
|---|----|----|------|------|
| 16 | 7.779 | 11.988 | **7.506** | 12.032 |
| **64 (actual)** | 7.254 | **11.656** | 7.521 | **11.806** |
| 256 | **7.190** | 11.954 | 8.093 | 11.919 |
| 1024 | 7.955 | 13.504 | 9.959 | 13.483 |

64 gana PD y DK64, empata con 16 en SM64 y solo pierde 0,9 % contra 256 en junkrunner64, que a
cambio cuesta +7,6 % en SM64. 1024 se hunde en los cuatro (+5 a +16 %). Es un optimo estrecho de
verdad y ya estaba puesto: no se toca.

### Regla que sale de aqui

Cuando se cierre una via que quite citas entre hilos, **re-barrer las perillas de espera** antes
de dar por buena ninguna. Dos de las tres se habian quedado desfasadas, y las dos por el mismo
motivo: menos citas ⇒ esperas mas cortas ⇒ conviene girar mas y publicar menos fino.

## 2026-09-18 -- KESTREL_DPSPIN re-barrido: sigue PLANO desde 262144, se queda

Tercera perilla de espera del re-barrido post-diarios. A diferencia de `KESTREL_BARSPIN`, esta
NO se ha movido: 262144 sigue siendo el sitio.

Primer barrido (min de 5 rondas intercaladas, Parallel-RDP, ms de pared):

| juego | 32768 | 262144 | 1048576 |
|---|---|---|---|
| junkrunner64 | 7294 | 7230 | 7230 |
| Perfect Dark | 11678 | 11670 | **11594** |
| SM64 | 7499 | 7563 | **7472** |
| DK64 | 11799 | 11824 | 11823 |

1 M no perdia en ninguno y ganaba 0,7 % en PD y 1,2 % en SM64, con las lecturas de SM64 casi sin
solaparse ({7472,7512,7515,7553,7682} contra {7563,7563,7565,7707,7964}). Con eso solo habria
bastado para subirlo. Pero el efecto era del tamano del ruido, asi que se pidio confirmacion --
segundo barrido, 262144 contra 1 M contra 4 M, otras 5 rondas:

| juego | 262144 | 1048576 | 4194304 |
|---|---|---|---|
| junkrunner64 | 7268 | 7264 | 7242 |
| Perfect Dark | **11551** | 11604 | 11556 |
| SM64 | **7479** | 7526 | 7494 |
| DK64 | 11802 | 11800 | 11743 |

**No reproduce.** En la segunda tanda 262144 gana PD y SM64, justo los dos juegos donde 1 M
parecia ganar en la primera, y 4 M solo roza en jr y DK64. La curva es plana desde 262144 hacia
arriba y lo que se vio antes era la maquina, no la perilla. **DPSPIN se queda en 262144.**

Es exactamente el fallo que casi se cuela con el memo de `jitIdleSkip`: una ventaja del tamano
del ruido en una sola tanda de 5 no es una ventaja. La regla de la casa: **si el margen cabe en
el ruido, hace falta una SEGUNDA tanda intercalada, y si no reproduce, no existe.** Lo de
`KESTREL_BARSPIN` paso el mismo filtro (distribuciones casi disjuntas y mecanismo claro: los
diarios abren la barrera antes, asi que la espera cabe en el giro); esto no.

Guest-neutro en las dos tandas: 15 volcados de framebuffer por juego, un solo md5 cada uno
(jr `75e331cb`, PD `0f0adee7`, SM64 `29a0e995`, DK64 `eca336ea`).

## 2026-09-18 -- Abaratar la vuelta del giro del SP: medido DOS veces, PIERDE (descartado)

La entrada del backlog decia "mirar si el giro hace falta tan largo". El re-barrido de
`KESTREL_BARSPIN` contesto que hace falta MAS largo, asi que lo que quedaba de esa via era
abaratar la VUELTA, no acortarla. El bucle de `Memory::spBarrierWait` lee seis lineas atomicas
por vuelta: `rcpPend`, `rspLogWait` y las cuatro de `spBarrierEff()` (`rspPark`, `rspParkWake`,
`rspRdvAt` y `rsp.cyclesRun`). Todas las escribe el hilo del RSP. La sospecha era que cada
vuelta le pedia en exclusiva lineas que el necesita para avanzar -- y avanzar es justo lo que
estabamos esperando.

**Variante B (detector de cambio).** Vigilar solo `rsp.cyclesRun` y hacer el predicado entero
cuando ese contador se mueva o una de cada 16 vueltas. Min de 5 rondas intercaladas, Threaded,
Parallel-RDP: jr +0,4 %, PD +0,1 %, SM64 +0,4 %, DK64 +0,3 %. **Pierde en los cuatro.** Y el
motivo deja claro que ni siquiera probaba la hipotesis: `cyclesRun` se mueve casi en cada vuelta
del giro -- es el reloj del RSP corriendo --, asi que `cy != seen` era cierto casi siempre y la
variante hacia el chequeo completo IGUAL, mas la carga y la comparacion de mas.

**Variante C (prueba rapida sobre la condicion de verdad).** La vuelta rapida mira solo
`spBarrierAt()`, o sea `rsp.cyclesRun` y nada mas, y nunca decide por su cuenta: solo abre la
puerta al predicado entero, que ademas se comprueba una de cada 16 vueltas pase lo que pase.
Asi los casos raros (aparcado, donde la barrera efectiva es el tope y esta POR DEBAJO de
`spBarrierAt`) se siguen resolviendo igual, y como mucho nos enteramos 15 vueltas tarde de un
cambio que no venga del reloj del RSP. Esta si ahorra las cinco cargas en las vueltas con la
barrera cerrada. Min de 5 rondas intercaladas: jr -0,11 %, PD **+0,84 %**, SM64 **+0,59 %**,
DK64 -0,07 %. **Tambien pierde.**

**Hipotesis refutada, via cerrada.** Las cinco lineas de mas no cuestan: `rspPark`,
`rspParkWake`, `rspRdvAt`, `rcpPend` y `rspLogWait` casi nunca se escriben, asi que viven en
estado compartido dentro de la L1 del hilo de CPU y leerlas es una carga de L1. La unica linea
que el RSP reescribe sin parar es `rsp.cyclesRun`, y esa hay que mirarla si o si porque ES la
barrera. O sea que la vuelta del giro ya era barata y la rama que se le anade cuesta mas que lo
que ahorra. **No volver a intentar adelgazar este bucle**: lo que se paga aqui no es el ancho de
la vuelta, es la latencia de ida y vuelta entre los dos relojes de invitado.

Guest-neutro las dos: `[statehash]` de jr a 400 M instrucciones `7f1b537e69aad3f4` en
{HEAD, B, C} x {lockstep, threaded}, y 20 volcados de framebuffer por juego con un solo md5.

## 2026-09-18 -- El giro del worker del RDP: 32768 -> 131072

Cuarta perilla del re-barrido post-diarios, y la segunda que SE MUEVE. `rdpSpinLen()` en
`src/core/memory.cpp` -- vueltas que gira el hilo del RDP sin trabajo antes de dormir en
`rdpCv`. Solo coste de anfitrion: el horario del tramo ya lo fecha quien lo lanza
(`dpScheduleSpan`), el invitado no ve cuando se pinta.

Tanda 1 (min de 5 rondas intercaladas, Parallel-RDP, ms de pared):

| juego | 8192 | 32768 | 131072 |
|---|---|---|---|
| junkrunner64 | 7664 | 7251 | **7185** |
| Perfect Dark | 11657 | 11569 | **11475** |
| SM64 | 7946 | **7483** | 7516 |
| DK64 | 12301 | 11770 | **11701** |

8192 se hunde en los cuatro, o sea que la meseta del 2026-09-16 sigue empezando en 32768. Lo
nuevo es que ya no es plana por arriba. Tres de cuatro a favor de 131072 y SM64 en contra por
0,4 %: margen de ruido, asi que segunda tanda obligatoria, y de paso 524288 para buscar el borde:

| juego | 32768 | 131072 | 524288 |
|---|---|---|---|
| junkrunner64 | 7266 | **7105** | 7207 |
| Perfect Dark | 11501 | **11475** | 11520 |
| SM64 | 7496 | 7466 | **7446** |
| DK64 | 11761 | 11716 | **11697** |

**Reproduce y ademas SM64 se da la vuelta.** 131072 gana los cuatro, y en junkrunner64 (-2,2 %)
y SM64 las cinco lecturas de cada lado son DISJUNTAS: jr {7105,7153,7191,7240,7249} contra
{7266,7292,7294,7327,7781}, SM64 {7466,7467,7468,7474,7484} contra {7496,7518,7564,7566,7570}.
524288 rasca en SM64 y DK64 pero cobra +1,4 % en junkrunner64, asi que el sitio es 131072.

**Por que se movio.** Es el mismo mecanismo que subio `KESTREL_BARSPIN`: con los diarios
(`dpLog`, `spLog`, `dmaLog`) el RSP archiva el tramo y sigue en vez de citarse con la CPU, asi
que los tramos llegan mas seguidos y mas pequenos -- y el hueco entre dos ya no cabe en 32768
vueltas, con lo que el worker se dormia y habia que pagarle un viaje al kernel para volver a
levantarlo. Tercera vez que el mismo cambio de acoplamiento mueve una perilla de espera.

Guest-neutro: `[statehash]` de junkrunner64 a 400 M instrucciones `7f1b537e69aad3f4` en
{32768, 131072} x {lockstep, threaded}, y 15 volcados de framebuffer por juego con un solo md5
en cada tanda (jr `75e331cb`, PD `0f0adee7`, SM64 `29a0e995`, DK64 `eca336ea`).

## 2026-09-18 -- KESTREL_RSPSPIN re-barrido: sigue NEUTRO en 0, se queda

Quinta y ultima perilla de espera del re-barrido post-diarios. El giro del worker del RSP entre
tareas estaba en 0 con la nota "medido neutro", y esa nota es de antes de los diarios, asi que
tocaba mirarla igual que las otras.

Tanda 1 (min de 5 rondas intercaladas, Parallel-RDP, ms de pared):

| juego | 0 | 8192 | 131072 |
|---|---|---|---|
| junkrunner64 | **7150** | 7186 | 7161 |
| Perfect Dark | 11501 | **11429** | 11561 |
| SM64 | 7478 | **7425** | 7482 |
| DK64 | **11729** | 11734 | 11733 |

8192 rascaba 0,6 % en PD y 0,7 % en SM64 y cobraba 0,5 % en jr, todo con las distribuciones muy
solapadas. Margen de ruido, o sea segunda tanda:

| juego | 0 | 8192 | 32768 |
|---|---|---|---|
| junkrunner64 | 7162 | **7151** | 7164 |
| Perfect Dark | **11359** | 11473 | 11425 |
| SM64 | 7517 | **7477** | 7502 |
| DK64 | 11725 | 11767 | **11720** |

**No reproduce.** En PD se da la vuelta entera (0 gana por 114 ms, justo donde 8192 ganaba por 72
en la primera) y en DK64 tambien. Lo unico que sobrevive a las dos tandas es SM64 por medio
punto, que es menos que el ruido de esta maquina. **RSPSPIN se queda en 0.**

Tiene sentido con lo que dice el perfil: aqui no hay decenas de miles de lanzamientos por
segundo como en el RDP sino unos cientos, asi que el viaje al kernel por despertar al worker se
reparte entre muchisimo mas trabajo. Es la misma razon por la que el giro del RDP SI importa y
este no.

**Con esto se cierra el re-barrido de las perillas de espera**: `KESTREL_RSPTANDA` 512 -> 1024,
`KESTREL_BARSPIN` 2048 -> 16384 y `KESTREL_RDPSPIN` 32768 -> 131072 se movieron;
`KESTREL_RDVPOLL` (64), `KESTREL_DPSPIN` (262144) y `KESTREL_RSPSPIN` (0) quedan confirmadas
donde estaban. Tres de seis. La regla que deja: **cuando se cierre una via que quite citas entre
hilos, re-barrer TODAS las perillas de espera antes de dar por buena ninguna**, porque una
perilla de espera es constante del acoplamiento y no del emulador.

Guest-neutro: 15 volcados de framebuffer por juego y tanda, un solo md5 cada uno
(jr `75e331cb`, PD `0f0adee7`, SM64 `29a0e995`, DK64 `eca336ea`).

## 2026-09-18 -- La holgura del regulador cuando las barreras son la autoridad: 4096 -> 65536

`kPaceSlack` (`KESTREL_PACESLACK`) es la ultima perilla del regulador que quedaba sin re-barrer
desde que los diarios (`dpLog`/`spLog`/`dmaLog`) y `dpBarSync` cambiaron el acoplamiento. El
barrido decia 65536 y el 2026-09-03 esa perilla se BAJO de 1 M a 4096 por **correccion**, no por
velocidad, asi que la primera reaccion fue no tocarla. Lo que cambio el veredicto es que las
barreras de invitado llegaron DESPUES de aquella nota.

**Lo que el hardware no justifica es el adelanto en tiempo de INVITADO.** Y hoy ese adelanto ya no
lo acota el regulador: `rspKick` arma `rcpPend|8` en CADA lanzamiento de tarea (Threaded con
`spBarrierOn()` y `rcpDeadlineOn()`), y `rcpRetire` llama a `spBarrierWait` en cada retiro, que
para el reloj del invitado en `spBarrierAt()` -- el instante al que el RSP ha trabajado de verdad
-- pase lo que pase con la holgura. El RDP tiene lo suyo con `dpBarrierWait` (`rcpPend|4`). Con las
dos puestas la holgura del regulador ya no decide CUANTO se adelanta la CPU emulada, solo cada
cuanto interviene el freno del ANFITRION antes de que mande la barrera. Ahi si es una perilla de
rendimiento, y una corta cuesta: el freno entra tantas veces por campo que la CPU pasa mas tiempo
en el condvar que emulando.

Por eso el cambio NO es subir la constante, es `Memory::paceSlack()`: 65536 cuando las barreras son
la autoridad (Threaded + `SPBARRIER` + `DPBARRIER` + `RCPDEADLINE`, o sea la configuracion normal)
y 4096 cuando alguna de esas escotillas de depuracion esta apagada y el regulador vuelve a ser el
unico freno de invitado. `KESTREL_PACESLACK`, si se pone, fija las dos: una perilla, un valor.
El regulador solo corre en Threaded (`system.cpp`, `const bool paced = rcpMode == Threaded`), asi
que Lockstep no se entera de nada de esto.

Barrido intercalado, min de 5, Parallel-RDP, ms de pared, DOS tandas independientes:

| juego | tanda 1: 4096 | 65536 | tanda 2: 4096 | 65536 | 1048576 |
|---|---|---|---|---|---|
| junkrunner64 | 7195 | **7051** | 7205 | **7057** | 7089 |
| Perfect Dark | 11423 | **11353** | 11445 | **11406** | 11239 |
| SM64 | 7459 | **7425** | 7485 | **7354** | 7341 |
| DK64 | 11741 | **11674** | 11774 | **11604** | 11598 |

Ocho de ocho a favor de 65536, y md5 de framebuffer identico en las 30 corridas (jr `75e331cb`,
PD `0f0adee7`, SM64 `29a0e995`, DK64 `eca336ea`).

**El liston de esta perilla NO es la pared.** Es el mismo con que se fijo el 4096: arranques
limpios de Perfect Dark. Con 1 M descarrilaba ~1 de cada 8 y acababa girando en un hilo con IE=0
tomando una excepcion de coprocesador por vuelta. Prueba hecha, 600 intercambios por arranque:
**30 de 30 limpios con 65536** (15 intercalados contra un control de 15 con 4096, mas 15 sueltos),
todos `rc=0` y todos con md5 `0f0adee7`. A una tasa de fallo de 1 de cada 8, 30 arranques limpios
dejan un 1,8 % de probabilidad de no haberlo visto.

**1 M sigue descartado** aunque en la tanda 2 midiera bien en tres juegos: es el orden de magnitud
que descarrilaba, no hay nada que lo justifique, y la barrera del SP se puede apagar por variable.

Solo coste de anfitrion: `[statehash]` de junkrunner64 a 400 M `7f1b537e69aad3f4` en Lockstep y en
Threaded con el cambio puesto. systemtest/sm64 PASS en los diez modos, md5 `d35bd8aa` y `b5521b24`,
krom interp 88,72/92,07 regress=0, krom prdp 89,27/92,56 regress=0.

## 2026-09-18 -- KESTREL_PACEGRAIN re-barrido: se queda en 1024

Ultima perilla del frente abierto el 2026-09-18 ("las perillas que se afinaron ANTES de los
diarios"). `kPaceGrain` es el suelo del permiso que el regulador concede de una vez: en
`Memory::paceGrant`, `if(left < kPaceGrain) left = kPaceGrain;`. Grano pequeno = el freno
interviene mas veces y mas fino; grano grande = menos intervenciones pero el adelanto real
se pasa del objetivo antes de que nadie lo mire.

Min de 5, intercalado, Parallel-RDP, pared en ms:

| juego | 256 | **1024 (actual)** | 4096 |
|---|---|---|---|
| junkrunner64 | 7563 | **7128** | 7531 |
| Perfect Dark | 12142 | 11805 | **11761** |
| SM64 | 7888 | 7734 | **7605** |
| DK64 | 11822 | **11746** | 11749 |

md5 identico en los cuatro por juego (jr `75e331cb`, PD `0f0adee7`, SM64 `29a0e995`,
DK64 `eca336ea`): la perilla es de anfitrion, el invitado sale igual.

**Veredicto: 1024 se queda, y no hace falta segunda tanda.** 256 pierde en los cuatro, o
sea que el suelo importa y esta por encima de 256. Entre 1024 y 4096 no hay ganador: 4096
gana PD por 0,4 % y SM64 por 1,7 %, empata DK64, y **cobra +5,7 % en junkrunner64**
(7531 contra 7128). La regla de la casa pide segunda tanda cuando el margen cabe en el
ruido, pero aqui no hace falta llegar a eso: aunque los tres margenes pequenos fueran
reales, el de junkrunner64 los triplica y va en contra. Una perilla que gana 1 % de media
en tres juegos y pierde 5,7 % en el cuarto no se toca.

El porque encaja con el mecanismo: junkrunner64 es el juego con las tareas de RSP mas
cortas y seguidas, o sea el que mas veces cruza el umbral del regulador por unidad de
tiempo; con grano 4096 cada concesion se pasa, la CPU adelanta de mas y acaba esperando en
la barrera del SP, que es exactamente el coste que el grano fino evita. Los juegos con
tareas largas (PD, SM64) apenas notan el grano porque entre dos intervenciones hay trabajo
de sobra.

Con esto el re-barrido queda **CERRADO**: ocho perillas revisadas, tres movidas
(`RSPTANDA` 512->1024, `BARSPIN` 2048->16384, `RDPSPIN` 32768->131072), una movida con
condicion (`PACESLACK` 4096->65536 solo cuando las barreras de invitado mandan) y cuatro
confirmadas donde estaban (`RDVPOLL` 64, `DPSPIN` 262144, `RSPSPIN` 0, `PACEGRAIN` 1024).

## 2026-09-18 -- El DMA del PI dura lo que dura: plazo con los tiempos de PI_BSD_DOM*

Segundo plazo de periferico, hermano del que el SI estreno el 2026-09-08. Hasta hoy
`piDma()` copiaba los bytes y en la MISMA instruccion ponia `PI_STATUS = 0x8` (DMA hecho) y
levantaba `MI_PI`. O sea que un `osPiStartDma` de 64 KB de cartucho terminaba en cero tiempo
de invitado: el hilo que se dormia en `osRecvMesg(&dmaMessageQ)` se despertaba antes de
ceder, y el reparto de trabajo dentro del cuadro no se parecia al del aparato.

### El bus del cartucho, y de donde salen sus tiempos

Fuente: n64brew, *Peripheral Interface* y *ROM Header*. El bus del PI es de **16 bits** y va
por **paginas**: se manda la direccion base una vez y luego se leen `2^(PGS+2)` bytes
seguidos; al cruzar la pagina hay que volver a mandarla. Los cuatro registros
`PI_BSD_DOM1_{LAT,PWD,PGS,RLS}` (`0x0460_0014`..`0x0460_0020`) son todos **ciclos del RCP
menos uno**:

- `LAT+1` ciclos entre el flanco de la direccion (ALE_L) y el primer `/RD` de la pagina
- `PWD+1` ciclos con `/RD` abajo, por cada 16 bits
- `RLS+1` ciclos con `/RD` arriba entre dos palabras de 16 bits

`Memory::piXferCycles` recorre la transferencia pagina a pagina con esa cuenta y devuelve
ciclos de RCP; `rcpCyclesToInsns` los pasa a instrucciones retiradas con la misma regla de
tres que ya usaba el VI (`viFieldInsns` / `viFieldHzMilli`), que es el reloj con el que
vence todo lo demas.

**Cuadre con la realidad.** Con los valores de casi cualquier cartucho comercial
(`0x80371240` -> LAT 64, PWD 18, PGS 7, RLS 3) sale, por pagina de 512 B:
`65 + 256*(19+4) = 65 + 5888 = 5953` ciclos de RCP. A 62,5 MHz son **95,2 us por pagina**,
o sea **5,375 MB/s**: exactamente la tasa de lectura de cartucho que la documentacion da
por conocida. El modelo no se calibro para que diera eso; da eso porque los tiempos son los
del hardware.

### El agujero que habia debajo: los PI_BSD_DOM1 estaban a CERO

Al escribir el modelo salio un cartucho imposible (tiempos cero = ancho de banda infinito).
La razon es que en la consola quien programa esos cuatro registros es el **IPL2**, copiando
los bytes 0x01..0x03 de la cabecera de la ROM; aqui el arranque es HLE y no lo hacia nadie.
Ahora lo hace `Memory::loadRom`. Reparto de bits, que se documenta mal por ahi:

| byte | contenido |
|---|---|
| 0x00 | **reservado** (0x80 en los comerciales; NO es configuracion, pese a lo que se lee a veces) |
| 0x01 | bits 4-5 = RLS, bits 0-3 = PGS |
| 0x02 | PWD |
| 0x03 | LAT |

El **dominio 2** (SRAM/FlashRAM, bus de `0x0500_0000`) se deja como estaba, a cero: la
cabecera no lo lleva, el IPL2 no lo toca y el juego que use la pila del save lo programa el
mismo antes de su primer DMA. Inventarle un valor de reinicio seria fingir un dato que no
tenemos; con los registros a cero el modelo cuenta de menos, que es justo lo que hacia antes
de existir el plazo.

### Maquinaria

Identica a la del SI, que para eso se hizo generica:

- `piBusy` / `piDoneAt` = el motor esta ocupado hasta ese valor de `cpu.retired`.
  `PI_STATUS` devuelve `PI_DMA_BUSY` mientras tanto, que es lo que el invitado sondea.
- `piDma()` empieza con `if(piBusy) piFinish();` -- en el aparato un DMA nuevo mientras hay
  otro en vuelo no existe (el juego mira el bit de ocupado antes), pero si pasa, el anterior
  se da por terminado en vez de perderse.
- **La copia se hace al armar, no al vencer.** El motor del aparato va escribiendo la RDRAM
  durante la ventana, asi que un invitado que lea antes de la interrupcion lee basura en las
  dos maquinas; lo unico que observa de verdad es el FINAL, y eso es lo que se retrasa.
- El vencimiento se mira por instruccion en `System::stepCpu()` (dos sitios, en espejo de los
  del SI) y el JIT tiene prohibido compilar un bloque que se tragaria el plazo: los tres
  `siDueIn()` de `jit.cpp` pasan a `ioDueIn()`, que es el minimo de los dos plazos de E/S.
- `piArm` pone `*jitGuardPtr = 0` porque lo dispara un store que con el JIT puede ir en mitad
  de una cadena enlazada cuyo permiso no conocia este plazo (mismo caso que `siDma`).
- La foto de estado lleva `piBusy` y `piDoneAt`; `kVersion` 12 -> 13.

De paso se arreglo la **escritura a PI_STATUS**, que zapeaba el registro entero. En el
hardware es un registro de ordenes: bit 0 = reiniciar el controlador (aborta el DMA en
vuelo), bit 1 = limpiar la interrupcion (y SOLO eso, `pi_status &= ~0x8`). Un juego que
escriba 2 para reconocer la interrupcion ya no borra de paso el bit de ocupado.

### Validacion

Este es el primer cambio del dia que toca **semantica de invitado**, no coste de anfitrion,
asi que se esperaba que alguna huella se moviera y habia que mirar cual y por que.

| prueba | resultado |
|---|---|
| systemtest interp | PASS 0/3721 - 0/2 - 0/6 |
| systemtest threaded-jit | PASS 0/3721 - 0/2 - 0/6 |
| sm64 60 campos, los 9 modos de `gate_all` | md5 `d35bd8aa...` **sin cambio** |
| krom 371 ROMs | 88,72 / 92,07, regress=0 improve=0 new=0 |
| junkrunner64 `[statehash]` Lockstep | `6c21ef859df54730` |
| junkrunner64 `[statehash]` Threaded x3 | `6c21ef859df54730` (3/3, **== Lockstep**) |
| Perfect Dark, 15 arranques de 600 campos | **15/15 limpios**, md5 `6ff31a96` los quince |

El `[statehash]` de junkrunner64 **si se movio**, de `7f1b537e69aad3f4` a `6c21ef859df54730`,
y es legitimo: la huella son los registros arquitectonicos de la CPU en el campo 60, o sea
donde estaba el programa en ese instante, y ahora el programa pasa por un `osPiStartDma` que
tarda. Que `KESTREL_PIINSTANT=1` tampoco devuelva el valor viejo (`5c38c4a6c74d3be4`) lo
confirma desde el otro lado: parte del desplazamiento no es el plazo sino los
`PI_BSD_DOM1_*` ya programados, que antes valian cero. Las dos mitades son cambios de
hardware genuinos y las dos tenian que mover la huella. Lo que NO podia moverse -- y no se
movio -- es la igualdad Lockstep == Threaded, que es el oraculo de verdad.

El md5 del framebuffer de Perfect Dark en el campo 600 tambien se movio, de `0f0adee7` a
`6ff31a96`, por la misma razon: el juego llega a ese campo habiendo hecho las cargas de
cartucho en un instante distinto. Lo que importa de esa prueba no es el valor sino que sea
**el mismo en los quince arranques** y que los quince acaben limpios: Perfect Dark es el
juego que descarrila cuando el acoplamiento CPU-RCP se afloja de mas (1 de cada 8 con
`kPaceSlack` a 1 M), y es el unico liston que dice si un cambio de tiempos de invitado ha
roto algo que las puertas no ven.

## 2026-09-18 -- MI_VI y MI_AI dejan de llegar tarde: agenda de eventos por instante

El SI y el PI ya rematan su plazo en la instruccion exacta. El barrido de video no: `viTick`
se llamaba UNA vez por subtramo del bucle (`Clocks::tickInsns()` = campo / `viTicksPerField`,
16 por defecto), asi que `MI_VI` no caia en el cruce de la linea programada en `VI_INTR` sino
en el borde del subtramo siguiente -- **hasta ~1 ms tarde**. Y `aiTick`, que cuelga de
`viTick`, arrastraba el mismo defecto para `MI_AI`.

Lo del AI merece una nota, porque en el barrido anterior lo di por bueno y NO lo era. `aiTick`
drena por muestras del DAC y acumula el credito en `aiAcc`, asi que la CANTIDAD de audio que
consume es correcta e independiente de la granularidad. Lo que no era independiente es el
INSTANTE en que se ve que un bufer se ha acabado: eso se miraba solo cuando alguien llamaba a
`aiTick`, o sea en el borde del subtramo. Drenar bien la cantidad y levantar tarde la
interrupcion son dos cosas distintas.

### La sonda: un ajuste de anfitrion no puede mover al invitado

`viTicksPerField` es un ajuste de ANFITRION -- cada cuanto vuelve el bucle a mirar el RCP --
y por tanto cambiarlo no puede cambiar ni una instruccion de lo que ve el juego. Esa es la
prueba, y es binaria. Antes de este cambio, junkrunner64 a 200 M instrucciones daba:

| `KESTREL_VITICKS` | 1 | 4 | 16 | 64 |
|---|---|---|---|---|
| `[statehash]` ANTES | `045d2dfe…` | `49f0daf8…` | `e403ad4e…` | `49f0daf8…` |
| `[statehash]` AHORA | `e403ad4e65ba9c4d` | igual | igual | igual |

Cuatro huellas distintas donde tenia que haber una. Ahora hay una, y la misma en Lockstep y
en Threaded. Con SM64 (que es el que tiene audio de verdad) pasa lo mismo: `cec13be0a57c7e8a`
con `VITICKS` 4, 16 y 64 en interprete.

Aviso para la proxima vez: con JIT y `KESTREL_MAXINSN` la huella SI puede moverse aunque el
emulador sea exacto, porque el tope corta a mitad de cadena y el ultimo bloque se pasa por un
puñado de ops. Eso es la sonda, no el emulador. Se distingue mirando la traza de
interrupciones (`KESTREL_IRQTRACE=<n>`, que ahora imprime el instante de invitado de cada
subida): si las dos listas son identicas y solo cambia el corte final, no hay divergencia.

### La maquinaria

Un plazo armado por evento, en el mismo reloj de invitado que ya usan el SI y el PI:

- `viNextEvent(now)` resuelve la MISMA aritmetica que `viTick` usa para detectar cruces
  (mismo `off`, misma division entera) pero al reves: cuando cae el proximo cruce de la linea
  de `VI_INTR` o el proximo cierre de campo, lo que llegue antes. Si no coincidieran, el
  plazo apuntaria a una instruccion en la que `viTick` no dispara nada.
- `aiNextEvent()` hace lo propio con el DAC: cuantas instrucciones faltan para que el credito
  acumulado llegue a los bytes que le quedan al bufer en curso.
- `evNextAt` es el minimo de los dos, ya plegado, para que la comprobacion del camino caliente
  sea UNA comparacion por instruccion.
- `eventDueIn(now)` = min(`ioDueIn`, `evDueIn`) es lo que consultan las TRES guardas de
  `jit.cpp`, que antes plegaban a mano `siDueIn`/`piDueIn`. Un plazo nuevo ya no es otra
  guarda suelta: se mete en `eventDueIn` y las tres guardas lo respetan solas.

El subtramo se queda como estaba: `stepCpu` remata el plazo en la instruccion exacta y le
pasa el cierre de campo al bucle por `viFieldPend`, porque los trucos, el avance por
fotogramas y los volcados de diagnostico siguen colgando de ahi.

### El detalle que costo encontrar

La primera version dejaba `MI_AI` **peor** que antes. La traza lo señalo en una linea: la
PRIMERA `MI_AI` caia en 53844235 con `VITICKS=4` y en 53844052 con 16, 183 instrucciones de
diferencia. El motivo es que `aiAcc`/`aiLastRetired` son un credito FECHADO, y al encolar un
bufer (escritura de `AI_LEN`) se armaba el plazo sobre un `aiLastRetired` viejo -- tan viejo
como llevara el AI sin mirarse, o sea un trozo de subtramo. La correccion es poner el DAC al
dia **antes** de tocar la cola: `aiTick(cartNow())` al principio del manejador de `AI_LEN` y
de `AI_DACRATE`. El VI no necesita esto porque sus eventos son posiciones ABSOLUTAS del
campo, no un credito acumulado.

### Efecto lateral: `viTicksPerField` se queda sin trabajo de precision

Su unica razon de ser era esa: cuanto mas fino el subtramo, menos tarde llegaba `MI_VI`. Ya
no. A partir de ahora es solo cada cuanto vuelve el bucle a mirar, o sea coste de anfitrion
puro, y subirlo es gratis en exactitud.

Barrido hecho el mismo dia, y el resultado es el CONTRARIO del esperado: subirlo es una
perdida pura. Minimo de 5 rondas intercaladas, Parallel-RDP, ms de pared:

| `KESTREL_VITICKS` | 16 | 64 | 256 |
|---|---|---|---|
| junkrunner64 | 7766 | 8046 (+3,6 %) | 8299 (+6,9 %) |
| Perfect Dark | 11981 | 11945 (-0,3 %) | 12166 (+1,5 %) |
| SM64 | 7572 | 8516 (+12,5 %) | 10851 (+43,3 %) |
| DK64 | 12082 | 12568 (+4,0 %) | 14878 (+23,1 %) |

El subtramo no era peso muerto para el anfitrion: es tambien la CADENCIA DE SERVICIO de todo
lo demas que hace el bucle exterior -- empuje de audio, presentacion, marcapasos -- y sobre
todo de cuando los workers del RCP vuelven a encontrar a la CPU. Con subtramos largos la CPU
corre tramos mas largos de un tiron y los hilos del RSP y del RDP esperan mas. Se queda en 16.

De propina, la huella del framebuffer sale IDENTICA con los tres valores en los cuatro juegos
(`75e331cb`, `817b7132`, `29a0e995`, `af650b0b`), que es evidencia extra de la invariancia de
arriba: la perilla mueve pared, no invitado.

### Validacion

`gate_all` 734 s: systemtest `Base 0/3721 Timing 0/2 Cycle 0/6` y sm64
`d35bd8aa9b13d459ce9332c07a79a53a` en los diez modos software, krom interp 371/371
`mean_exact` 88,72 / `mean_close` 92,07 regress=0. `gate_prdp` 518 s: systemtest 0/3721,
sm64 `b5521b24d8fc280fbf102df22d7d30cb` en prdp y prdp-jit -- o sea la huella de
parallel-RDP tampoco se mueve --, krom prdp 371/371 89,27 / 92,56 regress=0. Perfect Dark
con Parallel-RDP y threaded-jit, 15 arranques de 15 limpios. Las dos puertas recompilan
`build/` y `build-prdp/` enteros porque cambia `memory.hpp`.

## 2026-09-18 — De que esta hecho `rdpSubmit`: el sondeo `[dpsnap]`

El hilo del RSP es el que patea el RDP, y el perfil de anfitrion del 2026-09-11 le ponia un
10,6 % de sus muestras "fuera de imagen desde `Memory::rdpSubmit`". Eso no dice QUE cuesta.
Ahora el emulador lo parte en piezas: `KESTREL_DPSUBPROF=1` mide con `steady_clock` el tramo
entero, lo que cuesta COGER `rdpMx`, la copia a la sombra del FIFO, `dpScheduleSpan`, el paseo
de coste de dentro y el `notify_all` de fuera, y `System::run` lo saca en `[dpsnap]` al final.
Apagado no cuesta nada: un `bool` estatico por rama.

Lo primero que dice es el TAMANO del problema, y no era el que se suponia:

```
[dpsnap] 519603 copias del FIFO, 38.6 MB (77 B de media), ... / 518473 cmds
```

**Un envio por comando.** El microcodigo escribe `DPC_END` 519 603 veces en 300 campos de SM64
para 518 473 comandos de RDP, con 77 B de media por tramo (Perfect Dark: 464 639 envios, 75 B).
O sea que aqui no hay ancho de banda que optimizar -- 38 MB en 8 s es nada --, lo que se paga
es la LLAMADA. Eso ya mato por si solo la idea de copiar con almacenes no temporales
(`_mm_stream_si128`): el umbral razonable son 4 KB y el tramo medio son 77 B, asi que la rama
no llegaria a entrar nunca; y ademas obligaria al paseo de coste, que lee esa misma copia acto
seguido, a traersela de vuelta de la DRAM.

Descontando el coste del propio reloj --- medido de paso: subir el sondeo de 2 a 10 lecturas de
`steady_clock::now()` por llamada sube la cuenta de 0,372 a 0,578 s, o sea **~50 ns por lectura**
en esta maquina --- el reparto real de los 0,32 s (de 7,9 s de pared, **4,0 %**) es:

| pieza | s | % del envio |
|---|---|---|
| paseo de coste (`rdpCostPass`) | 0,129 | 40 % |
| cola y banderas (`rdpQueue`, `dpPending`, `rcpPend`) | 0,123 | 39 % |
| papeleo de `dpScheduleSpan` (anillo, `dpWrLo/dpWrHi`, plazos) | 0,062 | 19 % |
| `notify_all` | 0,004 | 1 % |
| coger `rdpMx` | ~0 | ~0 |
| copia a la sombra | ~0 | ~0 |

Dos sorpresas. **El mutex no tiene contencion** y **la copia no se nota**: las dos sospechas
"naturales" son falsas. Y el `notify_all` sale 771 veces de 519 603, que es la prueba de que el
giro del worker del RDP (`KESTREL_RDPSPIN`) hace exactamente lo que se le pidio.

Lo que queda es papeleo (0,185 s) y exactitud (0,129 s, el modelo de ciclos del RDP, intocable).
El techo de esta via es por tanto 2,4 % de pared, y encima cae en el hilo del RSP, que va al
70 % de nucleo mientras el de CPU va al 99 %: recortarlo puede no mover la pared.

### Hipotesis de falso compartir: MEDIDA Y DESCARTADA

El worker del RDP gira sobre `dpPending` leyendola en CADA vuelta, asi que su linea vive
permanentemente en estado compartido en ese nucleo; el hilo del RSP le hace un `fetch_add` en
cada envio, medio millon por corrida, y cada uno tiene que pedir la linea en exclusiva contra
un nucleo que no para de leerla. Encaja con los ~237 ns por envio del bloque "cola y banderas".

Se anadio `KESTREL_RDPSPINMASK=<n>`: leer `dpPending` una vuelta de cada `n+1` sin cambiar el
numero de vueltas, o sea misma duracion del giro y 16 o 64 veces menos trafico de coherencia.
Un solo binario, los dos brazos por entorno. Resultado en SM64, 300 campos:

| mascara | `rdpSubmit` | pared |
|---|---|---|
| 0 (cada vuelta) | 0,597 s | 8,01 s |
| 15 | 0,588 s | 8,01 s |
| 63 | 0,578 s | 7,91 s |

Un 3 % sobre el coste del envio, dentro del ruido, y el barrido intercalado de pared sobre los
cuatro juegos no dio ganador en tres rondas (SM64 7749 contra 7942 ms de minimo, jr 8389 contra
8241, PD 11528 contra 11926, DK64 12121 contra 12422 -- reparto, no tendencia). La perilla se retira del arbol
(no se deja una perilla muerta). **El coste de la cola no es coherencia de cache.**

## 2026-09-18 — Clavar los hilos a nucleos fisicos: MEDIDO Y DESCARTADO

La telemetria `[bloque]` muestra tres hilos calientes muy desiguales en este anfitrion
(i7-870, 4 nucleos / 8 hilos): CPU al 99 % de nucleo, RSP al ~70 %, RDP al ~53 % de reloj
aunque solo este ocupado el 11,8 % del tiempo. Con SMT el planificador de Windows puede
dejar dos de esos tres en los DOS HERMANOS del mismo nucleo fisico, donde comparten unidades
de emision y L1: ahi uno le roba al otro de verdad, y el que suele perder es el hilo de CPU,
que es el palo largo. Nunca se habia probado a clavarlos (cero coincidencias de
`SetThreadAffinityMask` en el arbol).

Se metio `KESTREL_AFFINITY=1`: `GetLogicalProcessorInformationEx(RelationProcessorCore)` da
la mascara de cada nucleo fisico, y cada hilo se clava a un nucleo DISTINTO -- a los dos
hermanos de ese nucleo, no a un procesador logico suelto, para que una interrupcion que se
lleve a un hermano no deje al hilo sin sitio. Un solo binario, los dos brazos por entorno.

Barrido intercalado de cuatro rondas, minimo de cuatro por juego:

| juego | suelto | clavado | |
|---|---|---|---|
| junkrunner64 | 7579 ms | 7672 ms | +1,2 % |
| Perfect Dark | 11571 ms | 11511 ms | −0,5 % |
| SM64 | 7631 ms | 7768 ms | +1,8 % |
| Donkey Kong 64 | 11424 ms | 11629 ms | +1,8 % |

Tres perdidas y una ganancia que cabe en el ruido: **no hay ganador, y si tendencia a
perder**. Tiene sentido a posteriori. Los tres hilos no estan calientes a la vez: el del RDP
esta ocupado el 11,8 % del tiempo y el del RSP tiene holgura, asi que lo que el planificador
hace por su cuenta -- mover el hilo que despierta al nucleo que en ese instante esta libre y
con la cache aun templada -- es mejor que una particion fija, que ademas impide que el hilo
de CPU use los dos hermanos de su nucleo cuando los otros dos duermen. Clavar solo ganaria
si los tres estuvieran saturados de verdad.

El codigo se quita del arbol (no se deja una perilla muerta). Lo que si queda anotado es que
los md5 del framebuffer salieron **identicos en los cuatro juegos y en las dos ramas**: la
afinidad es ajuste de anfitrion puro y no mueve ni un bit de invitado, que es lo que tenia
que pasar.

## 2026-09-18 — El freno del RCP se preguntaba demasiado: `KESTREL_PACEASK`

Leyendo `System::stepCpu` salta una asimetria vieja. El camino del interprete pregunta al
regulador **una vez cada 64 instrucciones** (`if(paced && (i & 0x3F) == 0)`); el camino del
JIT lo hacia **tras cada bloque, sin filtro**. Como un bloque son unas pocas decenas de ops,
el dynarec acababa preguntando mas veces por op que el interprete, justo al reves de lo que
uno esperaria del camino rapido.

Y preguntar no es gratis. `rcpPace` -> `rspPace`/`rdpPace` lee `rspBusy`, `rsp.cyclesRun` y
`rdpBusy`: tres lineas que los workers reescriben sin parar. Cada consulta se las pide en
exclusiva al nucleo que las esta escribiendo, o sea que el hilo de CPU frena precisamente al
hilo que tiene que avanzar para que el freno se suelte. `docs/GAPS.md` ya atribuia ~7 % de
las muestras del hilo de CPU a estas dos funciones.

Tampoco hace falta esa cadencia. Quien acota el adelanto **en tiempo de invitado** es la
barrera del SP (`spBarrierWait` en `spBarrierAt()`, en cada retiro); el regulador es un freno
de ANFITRION con una holgura de 65536 ops, asi que mirar cada mil no mueve donde muerde. Y
la cadena enlazada del JIT ya vuelve a preguntar por su cuenta cuando agota el permiso
(`jitReenterProceed`), que es el camino que de verdad regula.

`KESTREL_PACEASK=<ops>` pone el grano de esa pregunta; `=0` es el comportamiento de antes.

Barrido intercalado con Parallel-RDP + threaded-jit, minimos por juego:

| juego | preguntando cada bloque | cada 1024 ops | |
|---|---|---|---|
| Perfect Dark | 11734 ms | 11341 ms | **−2,5 %** |
| SM64 | 7544 ms | 7453 ms | **−1,4 %** |
| junkrunner64 | 7518 ms | 7437 ms | **−1,1 %** |
| Donkey Kong 64 | 11403 ms | 11370 ms | −0,3 % |

PD y SM64 se midieron **dos veces** por la regla de la casa (el margen rozaba el ruido en la
primera tanda): −2,3 %/−3,0 % y −0,1 %/−1,0 %, y en la segunda las lecturas de los dos
brazos ni se solapan. La calibracion del grano es monotona hasta 1024 y ahi hace **meseta**:
64 → 1024 vale otro −2,2 % en PD y −1,4 % en SM64, pero 1024, 8192 y "casi nunca" (10^6)
empatan dentro del ruido. Se queda **1024**, que es el primer punto de la meseta y el que
deja el freno mas despierto.

El md5 del framebuffer es identico en los cuatro juegos y en todos los granos, incluido el
de "casi nunca": el regulador es ajuste de anfitrion y no mueve estado de invitado.

## 2026-09-18 -- Perfil fresco del hilo de CPU, y por que el 15 % de `div` NO se cobra

El perfil de `docs/GAPS.md` era del 2026-09-11 y ya no valia. Tomado uno nuevo con
`build-prof-prdp` (Perfect Dark, 600 campos, Parallel-RDP + threaded-jit, 1243 muestras,
89 % dentro de imagen):

| % | funcion | donde |
|---|---------|-------|
| 15,1 | `PaceDiv::div` | dentro de `spBarrierWait` |
| 9,3 | `atomic_load<u64>` | idem (`rsp.cyclesRun`) |
| 6,5 | `spBarrierWait` | |
| 6,0 | `jitTryBlock` | compilador del dynarec |
| 5,9 | `dpLogApply` | + 1,9 % fuera de imagen en su `notify_all` |
| 3,9 | `rcpRetire` | |
| 3,8 | `spCycleAt` | |
| 2,3 + 1,6 | `rspPace` + `rdpPace` | el 7,0 % viejo sigue ahi, ya cobrado en parte |

Sumando lo que cae dentro de `spBarrierWait` y sus inlinees salen ~44 % del hilo de CPU, y
de eso la mitad es ARITMETICA: `spBarrierAt()` convierte ciclos de RCP a ops en cada retiro
con un multiplicar de 64 bits mas el reciproco de 128 de `PaceDiv`.

### MEDIDO Y DESCARTADO: memoizar `spBarrierAt()`

`spBarrierAt()` es funcion pura de `spKickEdge`, `spKickCycles` (que solo escribe el hilo de
CPU al lanzar) y `rsp.cyclesRun` (que el worker publica cada pocos miles de instrucciones de
RSP). Se pregunta en CADA retiro, o sea que la inmensa mayoria de las llamadas repiten la
misma cuenta. Se probo un memo exacto -- si el contador no se ha movido, se devuelve el valor
de antes; si se ha movido, se recalcula entero -- en una entrada aparte (`spBarrierAtCpu`),
porque `spBarrierAt()` la llama TAMBIEN el hilo del RSP por `rspGuestNow()` y un memo en
miembros planos ahi seria una carrera.

md5 de framebuffer identico en los cuatro juegos y en los cuatro cruces memo-si/no x
Lockstep/Threaded. O sea que la cuenta sale bit a bit igual. Pero la pared no se mueve:

| juego | tanda 1 (min de 5) | tanda 2 (min de 6) |
|-------|--------------------|--------------------|
| jr | -0,70 % | -- |
| PD | +0,03 % | -0,26 % |
| SM64 | +1,47 % | +0,52 % |
| DK64 | +0,38 % | -- |

Dos tandas, ninguna reproduce nada y SM64 sale peor en las dos. Codigo retirado del arbol.

### La leccion, que vale mas que la perilla

**Quitarle ARITMETICA al hilo de CPU no se cobra: ese hilo esta bloqueado en la barrera
esperando al RSP, asi que su trabajo local es gratis.** Un 15 % de muestras no es un 15 % de
pared cuando el hilo se pasa la vida esperando -- ahorrarle ciclos solo le hace llegar antes
al mismo `wait_for`.

Lo que SI se cobro (`KESTREL_PACEASK`, -2,5 % en PD el mismo dia) no quitaba aritmetica:
quitaba LECTURAS de lineas que los workers reescriben. Esa es la regla para el proximo
candidato del hilo de CPU: se mide en trafico de coherencia y en bloqueos, no en muestras.

Y por eso mismo el memo no se puede llevar mas lejos. La variante fuerte seria saltarse
tambien la lectura de `cyclesRun` cuando el valor memorizado ya prueba que la barrera no
muerde, pero no vale: `spBarrierEff()` puede BAJAR sin que `cyclesRun` se mueva (el RSP se
aparca y manda `rspParkCap`, o se cierra una cita y cae el `kRdvLead`), asi que la lectura es
inherente. No hay version de esta idea que ahorre coherencia.


## 2026-09-18 -- El palo largo es el hilo del RSP, y ceder el nucleo 256 veces menos

Con el perfil del hilo de CPU ya explicado (la seccion de arriba), perfilo el OTRO lado:
`KESTREL_HOSTPROF=1 KESTREL_HOSTPROF_WHO=rsp`, Perfect Dark, 600 campos, `build-prof-prdp`,
Parallel-RDP + threaded-jit.

| | |
|---|---|
| hilo del RSP ocupado | **63,4 %** del tiempo de pared |
| `cpuWait` | 7,5 % |
| `dpLogWait` | ~38 % de sus muestras (17,9 % dentro de imagen + **20,3 % fuera**) |
| `spReadSync` | ~15,6 % |

El 20,3 % que cae fuera de la imagen con `dpLogWait` de llamante es `std::this_thread::yield()`.
En Windows eso es `SwitchToThread()`: una llamada al kernel que solo hace algo si hay otro hilo
listo en ESTE nucleo. Aqui hay 4 nucleos / 8 hilos y tres hilos calientes que ya viven cada uno
en el suyo, asi que la inmensa mayoria de las veces entra al kernel, mira, y vuelve sin haber
hecho nada.

Las esperas no sobran: `[dplog] ... 1 807 544 esperas` es, una a una, cada lectura de DPC que
hace el microcodigo, y cada lectura es una cita de orden de invitado con el hilo de CPU
(`Rsp::mfc0`, `rsp.cpp:494-498`). Eso es SEMANTICA, no se toca. Lo que se toca es el precio de
cada vuelta de la cita.

### `KESTREL_RDVYIELD`

Los tres bucles de cita (`dpLogWait`, la fase obligatoria de `rspParkWait`, `spReadSync`) cedian
el nucleo una de cada 256 vueltas. Ahora una de cada **65536**, con la constante sacada a un
`KESTREL_RDVYIELD` (potencia de dos; 256 = comportamiento viejo).

Barrido intercalado, minimo de 4, ms de pared, Parallel-RDP. **Dos tandas independientes**, que
es lo que pide la casa cuando el margen cabe en el ruido:

| juego | tanda A (256 -> 4096 -> 65536) | tanda B (256 -> 65536 -> 262144 -> 1 M) |
|---|---|---|
| junkrunner64 | 8041 -> 8014 (-0,34) -> 8000 (**-0,51**) | 8023 -> 7985 (**-0,47**) -> 7947 (-0,95) -> 7993 (-0,37) |
| Perfect Dark | 11456 -> 11428 (-0,24) -> 11382 (**-0,65**) | 11418 -> 11422 (**+0,04**) -> 11403 (-0,13) -> 11471 (+0,46) |
| SM64 | 7930 -> 7900 (-0,38) -> 7851 (**-1,00**) | 7867 -> 7820 (**-0,60**) -> 7811 (-0,71) -> 7838 (-0,37) |
| DK64 | 11909 -> 11873 (-0,30) -> 11865 (**-0,37**) | 11905 -> 11870 (**-0,29**) -> 11907 (+0,02) -> 11836 (-0,58) |

Siete de ocho lecturas a favor, y md5 del framebuffer IDENTICO en las 4 x 7 corridas (el pomo no
toca estado de invitado, solo cuando se entra al kernel). Lo que separa esto del ruido es que la
tanda A sale **monotona en los cuatro juegos**.

Por que 65536 y no 262144, que en tanda B sale un pelin mejor en jr y SM64: porque detras del
mismo `if` van tambien el aviso al hilo de CPU (`rspCv.notify_all`) y el salvavidas de pared
(`rdvWaiveDue`), asi que espaciarlo mas los retrasa a los dos. Y se nota: a 1 M, PD ya es PEOR
(+0,46 %) y DK64 no reproduce su ganancia. 65536 es el primer punto de la meseta -- el que deja
el aviso y el salvavidas mas despiertos -- y es el que reproduce en tanda A y tanda B.

Comprobado ademas lo que este pomo pone en riesgo:

- `scratchpad/pdboot.sh`: **ok=15 bad=0**.
- `[sprdv] 93762 citas, 0 renuncias, 0 relanzados` y `[dplog] 1182524 apuntadas, 1134580 esperas,
  0 renuncias` -- el salvavidas de 20 ms no llega a dispararse ni una vez. Tiene sentido: 65536
  vueltas de unos pocos ns siguen cayendo muy por debajo de 20 ms.

Que queda: el OTRO 17,9 % de `dpLogWait`, el que si esta dentro de la imagen.


## 2026-09-18 -- Lo que quedaba dentro de la vuelta de la cita: dos lineas que casi nunca se mueven

Con el yield ya espaciado a 65536 vueltas, la vuelta del bucle de cita se queda en esto: mirar la
condicion de salida (`ready()` / `cartNow()`, ya espaciada a 1 de cada 64 por `KESTREL_RDVPOLL`),
y DOS lecturas atomicas que no son condicion de salida y que si se hacian en cada vuelta:

- `dpLogFlush` -- aviso de vaciado del diario, que solo escribe la CPU al pararse
  (`System::quiesceRcp`).
- `rspStop` / `rsp.hostStop` -- la parada del anfitrion, que solo se escribe al cerrar.

Ninguna de las dos cambia mas de un punado de veces por corrida. `KESTREL_RDVCHEAP` (por defecto
puesto) las mete en la MISMA cadencia que la condicion de salida, o sea 1 de cada 64 vueltas. El
cierre se retrasa como mucho 63 vueltas de unos pocos ns.

Dos tandas intercaladas de min-de-4, Parallel-RDP, ms de pared:

| juego | tanda A (0 -> 1) | tanda B (0 -> 1) |
|---|---|---|
| Perfect Dark | 10925 -> 10604 (**-2,94 %**) | 10936 -> 10637 (**-2,73 %**) |
| SM64 | 7354 -> 7224 (**-1,77 %**) | 7404 -> 7243 (**-2,17 %**) |
| junkrunner64 | 7414 -> 7395 (-0,26 %) | 7337 -> 7428 (+1,24 %) |
| DK64 | 11276 -> 11301 (+0,22 %) | 11323 -> 11300 (-0,20 %) |

En PD y SM64 las CUATRO lecturas de cada brazo son disjuntas en las dos tandas (PD tanda A:
10604..10814 contra 10925..11066), o sea que no es el minimo el que gana, es la distribucion
entera. jr y DK64 salen planos: jr tiene la muestra sucia (su brazo `0` trae 7947 y 7821 de
cola) y es ademas el juego que menos se cita por el diario DPC. md5 del framebuffer identico en
las 4 x 4 corridas: esto no toca estado de invitado.

Por que pega tanto en PD: es el que mas sondea DPC (1,81 M de citas por corrida), o sea el que
mas vueltas de bucle da, y cada vuelta se ahorra dos lecturas de lineas compartidas. Es la misma
leccion de la manana pero por el lado bueno -- quitar TRAFICO DE COHERENCIA si paga.


## 2026-09-18 -- Los cinco campos del reloj de invitado, en UNA linea de cache

Tercera del dia por el mismo hilo, y la mas gorda: no cambia ni una instruccion de logica, solo
DONDE viven cinco campos de `CPU`.

`Memory::cartNow()` -- lo que contesta "por donde va la CPU" -- lee cinco sitios:

| campo | donde estaba |
|---|---|
| `retired` | bloque de control de ejecucion |
| `jitPending` | bloque del JIT |
| `stallCycles` | bloque de coste de cache |
| `stallOps` | idem, unas lineas mas abajo |
| `stallOpsRem` | idem |

Sueltos por el struct, a cientos de bytes unos de otros. Y quien mas llama a `cartNow()` es el
HILO DEL RSP: cada vuelta de sondeo de sus citas (`spReadSync`, `dpLogWait`) pregunta por ahi.
O sea que cada sondeo tiraba de VARIAS lineas que el hilo de CPU reescribe sin parar, y cada
una es un viaje de coherencia entre nucleos.

Juntos ocupan 28 bytes: **una sola linea**. Van con `alignas(64)` justo detras de `gpr[32]`
(offset 256, ya alineado; el JIT exige que `gpr` siga siendo el primer miembro, `RBX == cpu`).
Escribirlos los escribe solo el hilo de CPU, asi que compartir linea entre ellos no cuesta nada.

Dos tandas intercaladas de min-de-4, dos binarios que solo se diferencian en esto:

| juego | tanda A | tanda B |
|---|---|---|
| Perfect Dark | 10666 -> 10350 (**-2,96 %**) | 10609 -> 10378 (**-2,18 %**) |
| junkrunner64 | 7438 -> 7238 (**-2,69 %**) | 7430 -> 7223 (**-2,79 %**) |
| DK64 | 11351 -> 11174 (**-1,56 %**) | 11320 -> 11147 (**-1,53 %**) |
| SM64 | 7236 -> 7143 (**-1,29 %**) | 7204 -> 7084 (**-1,67 %**) |

Ocho de ocho, y en las dos tandas las cuatro lecturas de cada brazo son DISJUNTAS en los cuatro
juegos. md5 del framebuffer identico en las 4 x 4 x 2 corridas, y el `[statehash]` de
junkrunner64 a 400 M da `dc07d7ac23fef2e1` en los CUATRO cruces {base, colocado} x {lockstep,
threaded}: es colocacion pura.

Por que esta sale mas cara que la del yield: aqui no se ahorra una llamada al kernel de vez en
cuando, se ahorra un viaje de coherencia en CADA sondeo, y jr -- que en los dos cambios
anteriores salia plano porque casi no se cita por el diario DPC -- si lo nota, porque `cartNow()`
se pregunta pase lo que pase.

Cambio de colocacion, no de semantica: la foto de estado serializa campo a campo
(`savestate.cpp`, `io.pod(c.retired)`) y el JIT saca los desplazamientos con `offsetof`.

## 2026-09-18 -- junkrunner64 tumbaba el emulador: division entera por cero en `aiArm()`

`junkrunner64` es, por diseno, una ROM que escribe basura en los registros del RCP. Con
`KESTREL_MAXINSN=3000000000` el anfitrion se moria:

```
HOST EXCEPTION 0xc0000094
```

0xc0000094 es `STATUS_INTEGER_DIVIDE_BY_ZERO`: no es un fallo del invitado, es el
procesador del ANFITRION lanzando `#DE`. El RIP crudo no dice nada -- con ASLR cambia en
cada arranque --, asi que la primera pieza fue saber de que imagen era. Con el modulo y su
base, RVA = `0x9a993`, y `llvm-symbolizer` sobre el exe lo puso en `kestrel::Memory::aiArm()`.

Debajo, `aiNextEvent()`:

```cpp
const u64 rate = rcp.ai_dacrate ? (u64)(aiVidClock / (rcp.ai_dacrate + 1)) : 32'000ull;
```

`rcp.ai_dacrate` es `u32`. Con `0xffffffff` dentro, el `+ 1` da la vuelta a 0 EN ARITMETICA
DE 32 BITS antes de la division, y `aiVidClock / 0` mata el proceso. La guarda de `?:` no
sirve de nada: 0xffffffff no es cero.

La division no era el fallo, era el sintoma. El fallo estaba en la ESCRITURA: el registro se
guardaba crudo. AI_DACRATE tiene CATORCE bits -- n64brew, Audio Interface, `DACRATE[13:0]` --
y AI_BITRATE tiene CUATRO, `BITRATE[3:0]`; lo que se escriba por encima el hardware no lo
guarda. O sea que en una consola real `0xffffffff` se queda en `0x3fff` y `+1` no da la
vuelta nunca. Enmascarar en la escritura es la semantica de hardware, y de paso el `#DE` se
vuelve imposible por construccion:

```cpp
case 0x10: aiTick(cartNow()); rcp.ai_dacrate = v & 0x3fff; aiArm(); ...
case 0x14: rcp.ai_bitrate = v & 0xf; break;
```

Es la misma convencion que ya seguia el fichero tres lineas mas abajo con el PI
(`rcp.pi_dram_addr = v & 0x00ff'fffe;`).

Con el arreglo, cuatro corridas de junkrunner64 a 3e9 instrucciones terminan con `rc=0` y
cero `HOST EXCEPTION`.

### El manejador de fallos ahora dice DONDE

Lo que costo tiempo aqui fue el diagnostico, no el arreglo, asi que el manejador aprende la
leccion: antes de nada mira si el RIP cae dentro de una imagen cargada. Si cae, imprime el
fichero, la base y el RVA -- que es lo estable y lo que se le puede dar a `addr2line`. Si no
cae en ninguna, lo dice, porque en este emulador eso significa una cosa concreta: el codigo
que el dynarec genera al vuelo. Esa distincion decide a que mitad del programa se mira.

## 2026-09-18 -- Separar en lineas de cache los indices del diario DPC: NO REPRODUCE

Hipotesis razonable y de la misma familia que las tres anteriores: `dpLogHead` la escribe
SOLO la CPU y `dpLogTail` SOLO el hilo del RSP, pero cada uno LEE la del otro en su vuelta
caliente, y estaban en la MISMA linea. Ping-pong de escritura puro. Se probo el reparto
(`alignas(64)` a cada lado, los contadores con la cola) y lo mismo con el anillo `dmaPay`.

Dos tandas intercaladas, min-de-N, mismos binarios:

| juego | tanda 1 | tanda 2 |
|---|---|---|
| junkrunner64 | -0,96 % | **+0,21 %** |
| Perfect Dark | -0,41 % | -0,55 % |
| SM64 | -0,56 % | **+0,03 %** |
| DK64 | -0,30 % | -0,13 % |

Ni una sola lectura disjunta en ningun juego, y jr y SM64 cambian de signo entre tandas. Por
la regla de la casa -- si el margen cabe dentro del ruido hace falta una SEGUNDA tanda
intercalada, y si no reproduce no existe -- se revierte.

Por que esta no paga y la de los cinco campos del reloj si: alli lo que se junto era lo que
lee `cartNow()`, que el hilo del RSP pregunta en CADA vuelta de sondeo. Aqui el diario DPC se
toca una vez por tramo, no por vuelta, asi que el trafico de coherencia que se ahorra es de
otro orden de magnitud.

## 2026-09-18 -- El centinela de "no enlazado" del JIT era una direccion que el invitado SI puede pedir

junkrunner64 tumbaba el anfitrion, otra vez, y esta vez dentro del codigo emitido:

```
==== HOST EXCEPTION 0xc0000005 at host RIP 0000000000000000 ====
  RIP FUERA de toda imagen -> codigo emitido por el dynarec
  access violation: EXEC at host addr 0x0
  guest pc=0x0000000000000001 nextPc=0x0000000000000005 halted=0
```

`jit::kNoLink` vale **1**, y su comentario decia "VA imposible (impar: toda PC de N64 esta
alineada a 4)". La premisa es falsa: un `JR`/`JALR` con un registro impar produce una PC impar
-- lo que toca entonces es AdEL en el fetch, no que la direccion no exista. Y ese mismo 1 es:

- el valor con el que nace DESACTIVADA la guarda de cada sitio de enlace, y
- la etiqueta de cada entrada VACIA de la cache de destinos indirectos (ITC).

O sea que un salto indirecto a la VA 1 -- junkrunner64 los hace a proposito -- casaba con TODAS
las entradas vacias de la ITC, y el `jmp qword [rdx+8]` se iba al `code` de una entrada sin
rellenar, que es 0. Salto a RIP 0.

Arreglo (`src/cpu/jit.cpp`, cola de salida de control): antes de comparar nada, la ruta
INDIRECTA descarta los destinos desalineados y los manda a la salida lenta, donde el interprete
levanta el AdEL que el hardware levanta (`src/cpu/cpu.cpp:1212`). Con eso el centinela vuelve a
ser inalcanzable por construccion. Son tres instrucciones (`mov rax,rcx` / `test al,3` / `jne`) y
solo en `JR`/`JALR`: el destino de un `J` o de un branch sale de la codificacion de la
instruccion y siempre esta alineado, asi que en esa ruta no se emite nada.

La guarda del enlace ESTATICO comparte el centinela pero no comparte el agujero, y por la misma
razon: alli el `RCX` de tiempo de ejecucion tambien viene de la codificacion.

## 2026-09-18 -- Telemetria: todos los salvavidas de PARED, juntos y en una linea

Perseguir una divergencia obligaba a descartar uno por uno los puntos donde decide el anfitrion
y no el invitado, y varios de sus contadores existian pero **no se imprimian en ningun sitio**
(`dpRdvWaives`, `rspParkWv`, `spBarWaives`, `dpBarWaives`). Ahora el bloque de cierre saca dos
lineas mas:

```
[pared]  renuncias sp=.. dp=.. diario=.. barSP=.. barDP=.. aparcado=../..
[spvenc] N vencidos: adelanto=.. aparcado=.. otro=.., rebase max=.. ops
```

`[spvenc]` reparte los plazos de fin de SP nacidos vencidos por la escotilla que dejo pasar a la
CPU -- el adelanto `kRdvLead` de la cita, el tope del aparcamiento, o ninguno de los dos -- y da
el mayor rebase en ops. Un plazo vencido significa que `MI_SP` cae donde haya llegado el
anfitrion, que es divergencia directa; hasta ahora solo se sabia CUANTOS, no POR QUE.

OJO: estas lineas solo salen si la corrida para por `KESTREL_MAXFLIPS`, `KESTREL_MAXSYNCS` o
`KESTREL_MAXFIELDS`. Con `KESTREL_MAXINSN` el bloque de cierre no se ejecuta.

## 2026-09-18 -- Excepcion Watch de COP0: implementada, y lo que destapo el test

**Barrido LLE pedido por el usuario.** Repaso de que queda de alto nivel en el emulador:
CPU R4300i completa (ISA entera, LL/SC/LLD/SCD, los cuatro no alineados, traps, CACHE,
TLBR/TLBWI/TLBWR/TLBP, ERET, 64 bits), caches primarias con tags y coste, TLB con ASID,
FPU con banderas Cause del FCSR y Unimplemented Operation, RSP LLE (ISA vectorial entera),
RDP LLE (parallel-rdp, con SoftRDP como oraculo), VI con AA/divot/de-dither, AI que saca
las muestras de la RDRAM por DMA, PI/SI/joybus con los tiempos de bus medidos. Lo que
queda de HLE: (1) el arranque IPL3 (`CPU::fastBoot`), opcional ya con `KESTREL_LLE_IPL3=1`;
(2) el PIF-NUS (no hay nucleo SM5 ni PIF ROM; el joybus se resuelve en C y el CIC se
identifica por CRC, sin reto/respuesta); (3) Transfer Pak, VRU y 64DD. Y **una excepcion
del R4300i sin implementar: Watch**.

**El hueco.** WatchLo (18) y WatchHi (19) se escribian y se leian como registros, pero no
vigilaban nada: un invitado que armara el vigia no recibia jamas la excepcion 23. No lo
usa un juego normal -- lo usan depuradores, el `osSetWatchLo` del SDK y los tests -- pero
es una excepcion del procesador que faltaba.

**Lo implementado.** `CPU::watchTrip` compara la direccion FISICA por doblepalabra:
PAddr0 en WatchLo[31:3], R en el bit 1, W en el bit 0 (el bit 2 no existe y lee 0), y
PAddr1 en WatchHi[3:0], que son los bits [35:32] de la fisica y en N64 solo pueden ser
cero porque no hay nada por encima de 4 GB. Es **precisa**: se toma ANTES de completar el
acceso, asi que ni el store llega a memoria ni el load al registro. Y se **difiere** con
Status.EXL o ERL puestos, que es lo que impide que el propio vector se cuelgue sobre si
mismo. Mientras el vigia esta armado manda el interprete (`cpu.watchArmed`, un booleano
por bloque en el driver): el codigo emitido no compara cada direccion contra WatchLo.

**Dos fallos que caza el test nuevo, no la lectura del codigo.**
1. Los ganchos en `read*`/`write*` no bastaban: SB, SH, SW, SD, LL y LLD estan INLINE en el
   decodificador y no pasan por esas funciones. Con solo esos ganchos el vigia veia los
   loads y NO veia ni un store. Ademas los ganchos estaban antes de comprobar `memAbort`,
   asi que un fallo de TLB podia encadenar una segunda excepcion sobre una fisica basura.
2. SWL/SWR/SDL/SDR se implementan aqui como lectura-modificacion-escritura, pero en el bus
   son SOLO un store: su lectura interna no debe disparar el vigia de LECTURA
   (`readNoWatch32/64`).

**De regalo, un fallo viejo y general.** En CUALQUIER acceso abortado (AdE, TLB o Watch) el
registro destino se escribia con el cero que devuelve `read*()`. En el hardware la
instruccion no se completa y el registro se queda como estaba. Ahora `set()` respeta
`memAbort`, que se limpia al principio de cada paso, asi que el alcance es la instruccion
en curso. Invisible en juego (tras un fallo de TLB el manejador vuelve y la instruccion se
repite), visible para un manejador que mire el registro.

**Test.** `test/watch_test.cpp` (objetivo `watch_test`, ya dentro de `gate_all.sh`): 15
casos -- direccion, granularidad de doblepalabra, R contra W por separado, cacheado
(ckseg0) y sin cachear (kseg1, misma fisica), WatchHi imposible, diferido por EXL y por
ERL, mascaras de lectura de los dos registros y paridad con el dynarec. ALL PASS.

## 2026-09-18 -- IPL3 LLE en cartuchos CIC-6105/7105: no habia regresion, habia mala prueba

Durante el barrido de "que queda de HLE" apunte que Perfect Dark y Donkey Kong 64 se colgaban
con `KESTREL_LLE_IPL3=1`. **Es falso, y la culpa era de la prueba.** La medida se hizo con
`KESTREL_MAXINSN=30000000`, y ese tope esta por debajo de lo que cuesta arrancar de verdad:

- El camino HLE **se salta el IPL3 entero** -- copia el segmento de arranque desde ROM y salta
  al punto de entrada. El LLE ejecuta el IPL3 real: inicializacion de RDRAM, copia del segmento
  por DMA del PI y la **suma de comprobacion del CIC sobre 1 MB**, que es un bucle largo.
- En PD, ademas, detras del IPL3 va su propio cargador. A 30 M instrucciones el kernel aun no
  ha tocado `Status.IM` (sigue `00`, `IE=0`) y no ha caido **ni una** interrupcion; a 300 M ya
  van `IE=1`, `IM=ff` y 3220 interrupciones. O sea que a 30 M no estaba colgado: estaba dentro
  del arranque.

Medido otra vez con la senal correcta -- **intercambios de buffer**, que es lo que usan las
puertas -- en lockstep, `KESTREL_MAXFLIPS=20`:

| cartucho | IPL3 | pared | framebuffer |
|---|---|---|---|
| Donkey Kong 64 | LLE | 20 s | `5683d22e66c393d50602b648b1ec660d` |
| Donkey Kong 64 | HLE | 18 s | `5683d22e66c393d50602b648b1ec660d` (identico) |
| Perfect Dark | LLE | 17 s | `1d1a7056828ee55bac9756f10e7e2a33` |
| Perfect Dark | HLE | 15 s | `9392cd488ce6fe6e068e0379e8e046a8` |

DK64 sale **byte a byte igual** por los dos caminos, que es exactamente lo que ya se apunto el
2026-09-04. PD difiere en **3586 pixeles de 331776 (1,08 %)**, todos dentro del logo que esta
entrando por fundido: un fotograma de desfase por lo que cuesta ejecutar el IPL3 de verdad, no
un fallo. Sigue sin cambiarse el defecto, por la razon de siempre (solo hay ROMs de tres CICs;
ver `docs/GAPS.md`).

**La leccion, que vale para cualquier prueba futura:** un tope de instrucciones NO sirve para
decidir si un arranque progresa. Dos caminos de arranque distintos gastan cantidades de
instrucciones distintas ANTES de la misma escena, asi que el tope corta en sitios distintos del
juego y el de arranque mas fiel parece muerto. Las senales validas son el intercambio de buffer
(estado del juego) y la cuenta de interrupciones (`[exchist]`), no el contador de instrucciones.

## 2026-09-18 -- El byte de control de la PIF RAM y el desafio del CIC-NUS-6105

**El hueco, encontrado en el barrido LLE.** El byte 0x3F de la PIF RAM **no es un byte de
datos**: es el buzon con el que la CPU le pide trabajo al PIF, y el PIF apaga cada bit en
cuanto acepta el encargo. kestrel lo ignoraba por completo. Tres consecuencias:

1. El bloque de ordenes del joybus se ejecutaba en **toda** lectura de 64 bytes, pidiera o
   no el juego que se ejecutara.
2. El bit 0 (`CONT_CMD_EXE` del SDK, que libultra escribe en `OSPifRam.pifstatus`
   -- desplazamiento 0x3C de la estructura, 0x3F del bloque -- antes de **cada** escritura
   del bloque, en 13 sitios distintos de la libreria) no se apagaba nunca. Un juego que
   relea ese byte esperando a que el PIF lo baje se queda dando vueltas para siempre.
3. El bit 1, el **desafio anti-pirateria del CIC**, no estaba implementado.

**Lo implementado, con el instante correcto de cada bit.** El bit 0 lo consume el PIF al
RECIBIR el bloque, o sea en el DMA **RDRAM -> PIF**; los transferimientos del joybus en si
siguen donde estaban, en la lectura, que es donde el hardware los corre. El bit 1 se sirve
en el DMA **PIF -> RDRAM**, y **no es una transaccion de joybus**: el PIF habla con el chip
CIC del cartucho por su linea serie propia, asi que durante esa lectura los mandos no se
sondean. Los demas bits documentados (0x08 terminar arranque, 0x10 cerrar la PIF ROM, 0x20
acuse de la suma, 0x40 comprobar la suma) se dejan intactos: un juego que empaquete banderas
ahi tiene que releer lo que escribio.

**El desafio del 6105.** El juego deja 15 bytes (30 nibbles) en PIF RAM 0x30..0x3E, pone el
bit 1 y lee el bloque; el PIF pasa los nibbles al CIC y escribe la respuesta de 30 nibbles
en el mismo sitio. El algoritmo es una maquina de estados por nibble con una tabla de 32
entradas indexada por `(sel << 4 | data)`, `key` arranca en 0xB y `data = key + 5*mem[i]`.
Publicado en n64brew (paginas PIF-NUS y CIC-NUS); solo lo llevan el 6105 y el 7105. Un
cartucho que no sea de ese chip **no recibe respuesta inventada**: el bloque se queda como
estaba, que es lo que hace el hardware. `Memory::cic6105` lo pone `CPU::fastBoot` al
identificar la imagen del IPL3, ANTES de la bifurcacion HLE/LLE, asi que los dos caminos de
arranque lo tienen.

**Por que hay vector de oro y no traza de juego.** Ninguno de los tres juegos de la mesa
(PD, DK64, SM64) pide el desafio durante la intro -- `KESTREL_SILOG=1` da `desafios=0` en
los tres, y **tampoco con el IPL3 real**: repetida la medida con `KESTREL_LLE_IPL3=1` en los
dos cartuchos que SI llevan el chip (PD PAL = 7105, DK64 USA = 6105), siguen en `desafios=0`
hasta el quinto intercambio de buffer, asi que no lo pide ni el codigo de arranque del propio
cartucho --, asi que no hay ROM que sirva de oraculo aqui. La respuesta se fija contra una
**transcripcion independiente** del algoritmo publicado: los mismos 30 nibbles pasados por
las dos implementaciones dan la misma salida, asi que una errata en la tabla o en la maquina
de estados hace fallar el test en vez de producir una respuesta con buena pinta.

**Test.** `test/pif_test.cpp` (objetivo `pif_test`, ya dentro de `gate_all.sh`), conducido
por los REGISTROS DEL SI, no por las tripas, para que una regresion en el descodificado de
registro tambien salte: desafio contra el vector de oro; el desafio apaga su bit; sin 6105 el
bloque queda intacto; el desafio NO sondea el joybus (zona de respuesta envenenada con 0xAA
que sigue en 0xAA); el bit 0 se consume en el DMA de escritura; estado del mando 1
(`0x05 0x00 0x00`); y solo se apaga el bit 0 (`0x31` -> `0x30`). ALL PASS 7/7.

## 2026-09-22 -- Perfect Dark en juego 15 -> 32 fps: cita CPU<->RSP en `dpLogWait`

**Hipotesis del usuario, probada primero.** "Todo lo de tiempos exactos ha ralentizado el
emulador; un modo sin esperas". Medido con su estado guardado de PD en juego (ranura 5):
apagar las perillas de tiempo (`KESTREL_DPRDV=0`, `KESTREL_SPSIGQ=20`, `KESTREL_DPLOG=0`,
`KESTREL_RSPTANDA` 256/4096/16384) deja 15-16 fps en todos los casos; lockstep da 6-7.
`KESTREL_DPRDV=1` da 32,4. O sea el coste no era el modelo de tiempos, era la FORMA de la
cita del RSP con la CPU al leer DPC.

**Mecanismo.** El microcodigo de PD sondea DPC en bucle esperando hueco en el FIFO. Cada
lectura acaba en `dpLogWait(now, clock=true)`, que espera a `cartNow() >= now` pero no abria
el adelanto de la barrera del SP (`rspRdvAt`). Con la barrera clavando a la CPU en el reloj
del RSP, la CPU llegaba justo a `now`, paraba, y la siguiente vuelta del bucle del RSP pedia
otro `now` unas pocas instrucciones mas alla: ping-pong de hilos a grano de decenas de ops.
Telemetria `[plazo]` (nueva, `KESTREL_JIT_STATS`): el permiso del JIT quedaba atado por
`spBar` 5,1 M veces y por el diario 4,1 M, por debajo de 64 ops.

**Arreglo.** Igual que `dpReadSync`: en Threaded, las citas de reloj de `dpLogWait` ponen
`rspRdvAt = now` (la barrera suma `kRdvLead`) y, cumplida la espera, giran hasta que la CPU
avance `kRdvGrain` (tope 8192 vueltas) antes de cerrar. El instante leido sigue siendo `now`;
solo cambia cuantas citas hacen falta. Resultado: **31,8 fps, CPU 64 %** (antes 15-16, 33 %).

**Cache de codigo del JIT.** A 16 MB PD en juego vaciaba la cache entera sin parar (248 k
compilaciones). Ahora 64 MB y 2^17 ranuras por defecto: 35 k compilaciones, cero vaciados.
`KESTREL_JIT_BUFMB` / `KESTREL_JIT_SLOTBITS` para bisecar. Telemetria `[compila]`.

**Pendiente.** `spReadSync` (lectura de SP_STATUS) sigue siendo cita exacta sin adelanto;
es el siguiente candidato. La demo de las lianas de DK64 sigue divergiendo (DK cae al agua).

## 2026-09-22 (b) -- CORRECCION: el adelanto de `dpLogWait` rompia el determinismo

**Lo de arriba estaba mal en una cosa: "no toca correccion" era falso.** junkrunner64 a
400 M instrucciones (`KESTREL_MAXINSN=400000000`) daba un `statehash` distinto en cada
corrida threaded con el adelanto puesto; sin el, `dc07d7ac23fef2e1` en lockstep y en 3 de 3
corridas threaded. El md5 de SM64 de las puertas no lo cazo: SM64 no vive en ese bucle.
Motivo, el mismo que avisa `spReadSync`: con la CPU por delante del RSP (`kRdvLead`), los
eventos y plazos que NACEN del RSP llegan con la CPU ya pasada de su instante, y el reajuste
depende de cuanto se haya adelantado el anfitrion.

**Ahora.** Adelanto opcional y apagado de fabrica: `KESTREL_DPLOGLEAD=1` (menu RCP, "Adelanto
de la CPU en la espera del FIFO", marcado NO fiel). Con el: PD en juego ~39 fps en anfitrion
libre. Sin el: ~15 fps, determinista. La regla sigue: threaded == lockstep bit a bit.

**Metodo que falto.** Tras tocar cualquier cita CPU<->RSP, comprobar el `statehash` de
junkrunner64 threaded varias veces contra lockstep, no solo el md5 de SM64.

**Diagnostico del bucle de PD (para la version determinista).** Con el adelanto apagado,
1,003 M de 1,010 M lecturas de DPC del RSP piden cita (`cartNow() < now`). De ellas 363 k
tienen ademas el diario de DPC pendiente. `Rsp::idleSkip` casi nunca salta (55 k de 1,01 M):
955 k fallan por la longitud del periodo. El bucle esta en el pc 0x1b8 del microcodigo: lee
DPC_STATUS y un ciclo despues DPC_CURRENT, con un contador en algun registro que cambia cada
vuelta (el hash de r1..r31 nunca repite) y periodos de 61 a 347 ciclos. O sea NO es un bucle
de espera puro sino trabajo + sondeo, y la firma de `idleSkip` (misma lectura que la ANTERIOR)
compara STATUS contra CURRENT y nunca casa. Si la visibilidad de la CPU se cuantizara a 16 k
ciclos (estilo SPSIGQ) las citas bajarian de 1,003 M a ~364 k -- pero eso cambia semantica y
hay que hacerlo igual en lockstep; pendiente de decidir si es defendible como latencia de bus.

## 2026-09-22 (c) -- El adelanto de `dpLogWait` sigue al modo de velocidad

**Hipotesis del usuario, probada primero.** "No habras metido esperas de SYNC_FULL en comandos
que no lo necesitan". A/B con el estado de PD en juego (ranura 5, 8 s, exe estatico):
base 22,9 fps; `KESTREL_DPBARRIER=0` 20,8 (la barrera del RDP, la de SYNC_FULL, NO es);
`KESTREL_SPBARRIER=0` 26,8; las dos fuera 35,9. Perfil de anfitrion: hilo del RSP 92 % esperando
(`dpLogWait` 72 %, `spReadSync` 21 %, microcodigo real ~6 %), hilo de CPU 40 % en `rcpRetire`.
El coste es la cita CPU<->RSP en cada sondeo de DPC del bucle de PD, no SYNC_FULL.
`KESTREL_RSPTANDA` 32/128 no cambia nada (21,7 / 20,9).

**Por que no hay arreglo fiel barato.** La lectura de DPC del RSP en el instante `r` depende de
lo que la CPU escriba en DPC antes de `r`, y la barrera del SP deja a la CPU siempre detras del
RSP: o se espera (fiel, lento) o se deja adelantarse a la CPU (rapido, eventos del RSP tarde).
Lo fiel y rapido pide especulacion del RSP con vuelta atras (foto de DMEM/IMEM/registros y
recorte del diario si la CPU escribe DPC por detras de una lectura ya hecha). Trabajo grande,
anotado, no hecho.

**Ahora.** `KESTREL_DPLOGLEAD` acepta `auto` (defecto): puesto en velocidad libre, quitado en
"Fiel a consola" (`KESTREL_SPEEDMODE=hw`). Menu RCP con las tres opciones. `scripts/validate.py`
lo fija a 0 para que las puertas sigan comparando threaded contra lockstep bit a bit.
Medido PD en juego: libre 37,9 fps (CPU 78 % de N64), hw 19,7. junkrunner64 400 M con
`SPEEDMODE=hw`: `dc07d7ac23fef2e1` 3 de 3 threaded, igual que lockstep.

## 2026-09-22 (d) -- El diario del RCP deja de cortar el bloque del JIT: PD 25,5 -> 37,3 fps

Rediseno de `docs/ARCH-SYNC.md` puntos 1-2, segunda mitad. El plazo del JIT acotaba cada bloque
al instante de la primera entrada del diario sin aplicar: 21,0 M de cortes por corrida de
Perfect Dark en juego. Ninguna de esas dos clases de entrada manda de verdad ahi.

1. **Vistas de DPC (reg = 32)** -- solo las mira la CPU al leer o escribir DPC, y los dos
   caminos aplican el diario hasta su instante antes de mirar (la escritura no lo hacia; se
   anadio en `mmioWrite32`, caso `BASE_DPC`). Cortes 21,0 M -> 14,1 M, PD 25,5 -> 28,5 fps.
   Commit `f8f41fc`.
2. **DMA del SP (reg = 16)** -- sus bytes solo se notan MIRANDO RDRAM. Se cambia el corte por
   un asiento perezoso: contador por pagina de 4 KB de entradas sin aplicar (`Memory::dmaPg`,
   `dmaPgPend`) y `Memory::dmaSettle(lo, hi)` en cada sitio del hilo de CPU que mira RDRAM
   -- fallo/volcado de linea de D, relleno de linea de I y `CACHE Hit_Writeback`, accesos no
   cacheados, `jitPeekWord`, PI, SI, AI y la difusion de `MI_MODE` repeat. Con nada pendiente
   la pregunta es una lectura. El instante que usa `dpLogApply` es exacto en todos ellos: el
   camino rapido de RDRAM del JIT nunca llega (un fallo de linea sale por el CALL lento, que
   ajusta `jitPending` antes de entrar) y el interprete lleva el reloj al dia.
   Un ACIERTO de D-cache no pregunta a proposito: el VR4300 no tiene coherencia con el RCP.

Medido: PD en juego (ranura 5, Parallel-RDP) **28,4 -> 37,3 fps (+31 %)**. `statehash`
`dc07d7ac23fef2e1` threaded x4 == lockstep. La cita de DMA del RSP (`spReadSync` sitio 4), que
era el 93 % de las vueltas de giro del hilo del RSP (705 360 citas / 4,59e9 vueltas frente a
11 784 / 1,9e8 de la siguiente), deja de pagarse.

Telemetria nueva: `[hb] citas rsp` da citas y vueltas de giro del hilo del RSP por SITIO, que es
como se localizo que el palo largo era el DMA y no las lecturas de DPC.

### Caches primarias: revision y telemetria

Repaso del modelo a peticion del usuario. Esta bien puesto y no habia nada que arreglar:
D$ 8 KB / lineas de 16 B / directa / write-back con bit sucio, I$ 16 KB / lineas de 32 B con
sello de relleno (`seq`) que el JIT usa para validar bloques, instruccion CACHE con sus
variantes, coste de fallo configurable (`KESTREL_ICACHECOST`/`DCACHECOST`/`CACHECOST`, 0 de
fabrica y encendido en los modos `phys`) cobrado a `stallCycles` y convertido a ops retiradas
equivalentes, y las dos caches en el savestate.

Lo que faltaba era la medida: habia `dcMisses`/`icMisses` pero NINGUN contador de accesos, asi
que la unica tasa posible era "fallos por instruccion retirada", no una tasa de acierto.
(`dcbHits` no vale: es el enclavamiento store -> acceso, no un muestreo de aciertos.) Anadido:

- `[hb] cache` en el latido: fallos/kop de D$ e I$ y ciclos de parada por op, en vivo.
- `KESTREL_CACHESTAT=1` cuenta los accesos en `dcRead`/`dcWrite`/`icFetch` y saca la tasa de
  acierto al cerrar. Apagado de fabrica: el camino rapido de RDRAM del JIT no pasa por
  `dcRead`, asi que la variable lo apaga entero para que la muestra no salga sesgada. Mide, no
  corre. SM64 60 campos: **D$ 93,97 % (32,0 M accesos), I$ 98,18 %** (I$ solo el tramo
  interpretado; el JIT no busca instruccion por instruccion).

## 2026-09-23 -- La lentitud "con ventana" no existia: la causaban mis propias pruebas

Reporte del usuario: "va horrible, un pase de diapositivas, ni la intro se salva", y que
empeoraba con cada cambio. Medido antes con `--run` (lote, SIN ventana) todo salia bien, asi
que la sospecha era que el camino de ventana -- el unico que el usuario usa -- costaba algo
que el lote no paga. Habia un candidato concreto y creible: `presentFrame` toma
`vrdp::queueLock()` alrededor de `vkQueueSubmit` + `vkQueuePresentKHR`, y ese candado es el
MISMO que Granite usa para todos los envios de parallel-rdp (`set_queue_lock`,
`src/vrdp/vrdp.cpp:203`). Con `VK_PRESENT_MODE_FIFO_KHR` el present puede bloquear dentro del
driver hasta el vblank, y bloquearia con el candado cogido: el worker del RDP no podria
mandar nada a la GPU durante ese rato.

**Medido: el candidato es falso y la lentitud tambien.** Perfect Dark (PAL), 300 intercambios
de buffer, mismo exe, cuatro configuraciones:

| configuracion | pared |
|---|---|
| ventana, MAILBOX (nuevo) | 14,28 s |
| ventana, FIFO (`KESTREL_VSYNC=1`) | 14,28 s |
| ventana, sin presentar (`KESTREL_NOPRESENT=1`) | 14,28 s |
| ventana, regulador apagado | **4,90 s** |
| sin ventana, regulador apagado | **4,80 s** |

Los tres primeros son 14,28 s CLAVADOS porque 714 campos PAL / 50 Hz = 14,28 s: el emulador
estaba **regulado a tiempo real exacto**, y con el regulador puesto la pared no puede medir
capacidad. Con el regulador quitado, ventana 4,90 s contra lote 4,80 s: la ventana cuesta
**2 %**, no 6x. Corrida larga de 75 s con ventana: `CPU 100,0 %` sostenido, present 45-48
cuadros/s (PAL emite 50 campos/s), audio `silencio 0,00 % descartadas=0`. O sea PD va a
tiempo real con casi 3x de margen (14,28 / 4,90).

**De donde salia entonces el pase de diapositivas.** De mi: lance hasta tres instancias de PD
a la vez en un anfitrion de 4 nucleos mientras el usuario probaba. Las cifras "29,3 s con
ventana" y ">120 s en arbol limpio" que motivaron toda esta caza estaban contaminadas por eso;
no son reproducibles en cuanto la maquina esta libre. Leccion operativa, no tecnica: **no
medir ni lanzar nada mientras el usuario tiene el emulador delante**, y desconfiar de un numero
de pared que no se repite en una maquina ociosa.

Leccion tecnica que si vale: **con el regulador puesto la pared mide el reloj del invitado, no
el emulador.** Cualquier medida de velocidad con ventana tiene que llevar `KESTREL_THROTTLE=0`
o no mide nada. El `bench` de `validate.py` ya lo hace; las pruebas a mano no lo hacian.

### Lo que si se queda del barrido
- **Modo de presentacion elegido, no fijo** (`src/video/present.cpp`, `createSwapchain`). Se
  consulta `vkGetPhysicalDeviceSurfacePresentModesKHR` y se prefiere `MAILBOX` (con
  `minImageCount >= 3`, que si no degrada a FIFO), luego `IMMEDIATE`, y FIFO de ultimo recurso.
  `KESTREL_VSYNC=1` fuerza FIFO. Medido NEUTRO en pared en este anfitrion; se queda porque
  quita la latencia de un vblank en el camino que sostiene el candado de cola compartido, y
  porque deja de depender de que el driver decida no bloquear en `vkQueuePresentKHR`.
- **Telemetria de presentacion** en el latido: `[hb] present: N cuadros/s (M ms de media en
  present) WxH`. El invitado puede ir al 100 % y verse a tirones igual si el bucle de ventana
  no sigue el ritmo; hasta ahora no habia forma de distinguir los dos casos.
- `KESTREL_NOPRESENT=1`: ventana abierta y cuadro construido, sin tocar la cola de Vulkan. Es
  la biseccion que separa "construir el cuadro" de "presentarlo".

### Descartado: quitar la cita de DMA del SP (`KESTREL_DMARDV=0`)
Tentador -- PD 300 intercambios, tres corridas por brazo y lecturas disjuntas: 4,78/4,89/4,90 s
con cita contra 4,11/4,14/4,17 s sin ella, **-15 %**, y en PD el statehash no se mueve
(`0ce0913c17abf0db` en los seis). Pero junkrunner64 lo caza en el acto: `be43cd2ed3a10522` con
cita, `efbb2460c5a1f9f6` sin ella. Es exactamente lo que `docs/ARCH-SYNC.md` ya habia
dictaminado ("ese 45,7 fps es inalcanzable siendo exacto, no volver a intentarlo por esta
via"): el DMA del SP lee RDRAM en el instante de invitado del RSP, y sin la cita lee un buffer
que la CPU todavia no ha escrito. No es sobrecoste de protocolo, es trabajo real. Queda como
estaba.

## 2026-09-23 (b) -- El RSP se cobraba 637 M de ops inventadas esperando a la CPU

Perfect Dark rendia 15,7 fps de juego (1082 intercambios / 3436 campos VI en PAL) con el
emulador corriendo a 10,7x tiempo real. O sea: el anfitrion sobraba y el cuello estaba en el
TIEMPO DE INVITADO -- el modelo le daba al juego menos presupuesto del que tiene la consola.

### Como se encontro

Primero se descarto el dynarec: interprete lockstep y JIT threaded salen **bit a bit iguales**
(1022 intercambios, 2983 campos, 3999 M insns, `rspCycles=1065583603`, `rdpGclk=33544459`).
Solo cambia la pared. El numero de operaciones lo fija el modelo del RCP.

Luego, tres sondas nuevas (ver "Telemetria" abajo):

- `[ociosoquien]`: el 65,6 % del tiempo de invitado la CPU esta en el hilo ocioso de libultra
  (`0x70001938`), y el **98,2 % de ese ocio tiene `rspBusy` puesto**. La CPU espera al RSP,
  casi nunca al RDP.
- `idleCyc` en `[det]`: el **45 % de los ciclos del RSP eran giro puro** (159 M de 350 M).
- `[rspgiro]`: todo ese giro cae en UNA instruccion de IMEM, `pc=0x1A4`, leyendo DPC_CURRENT:

  ```
  1A4: 40175000   mfc0 $s7, DPC_CURRENT
  1A8: 8FB30040   lw   $s3, 0x40($29)
  1AC: 12F3FFFD   beq  $s7, $s3, 0x1A4     <- gira mientras CURRENT == $s3
  1B4: 40934000   mtc0 $s3, DPC_START
  ```

- El desglose `rdp/cpu` de ese giro: **`rdp0M / cpu159M`**. Ni un ciclo esperaba a un evento
  fechado del RDP. El motor estaba drenado el 100 % de las veces.
- `KESTREL_PARKLOG`: **38 de 38 aparcamientos salian por el tope**, ninguno por evento.

  ```
  [pk] now=3762080136 until=0 cap=3778857352 sched=3760962671 via=cap salto=16777216 cart=3778857352
  ```

### La raiz

`Rsp::idleSkip` detecta el bucle de espera del FIFO por firma y cobra las vueltas en bloque
hasta el siguiente instante YA FECHADO. Con el motor del RDP drenado no hay ninguno, asi que
`Memory::rspParkWait` aparcaba el RSP y acababa devolviendo `cap = now + kParkLead` (16,7 M de
ops). Eso **no es un instante que produzca el chip**: es el tope del regulador. Y se
realimentaba, porque `spBarrierAt()` para a la CPU justo en ese tope mientras el RSP esta
aparcado (`rspPark + kParkLead`), de modo que la CPU corria hasta el tope, se paraba, y el RSP
saltaba exactamente a donde ella se habia parado. Abrazo mortal en tiempo de invitado roto por
un numero nuestro.

38 saltos x 16,7 M = **637 M de ops de 4606 M, el 13,8 % del tiempo del juego, inventadas**.
Y ademas ese giro infla `cyclesUsed` de la tarea, lo que retrasa el plazo de fin de SP, lo que
deja a la CPU mas tiempo en el hilo ocioso: se retroalimenta.

### El arreglo

`Rsp::idleSkip` solo se aparca cuando hay un cambio FECHADO por delante (`until`). Sin el, el
unico que puede sacar al RSP del bucle es la CPU y su escritura no tiene instante conocido: no
hay nada que saltar. Queda la carrera de publicacion -- un tramo lanzado entre que el RSP miro
el horario y ahora --, que si es un instante de invitado, y que se comprueba sin esperar con el
nuevo `Memory::rspParkMissed`. El salto con motor ocupado (`until` fechado), que es el que
existe por libdragon/DK64, no cambia.

### Medido (Perfect Dark PAL, savestate 0, 1082 intercambios de buffer)

| | campos VI | fps de juego | pared |
|---|---|---|---|
| antes | 3436 | 15,7 | 5,6-6,2 s |
| despues | **2924** | **18,5** | **4,6-5,2 s** |

+17,5 % de fotogramas de juego y -17 % de pared a la vez. Los ciclos de giro inventados pasan
de 159 M a 0; los saltos legitimos siguen ahi (`idle=7446/68929`).

### Telemetria nueva

- `KESTREL_GPCPROF=<topN>` -- perfil por PC de INVITADO del dynarec, muestreado por tiempo (una
  muestra cada 1024 ops retiradas, no por entrada al bloque, que sesga hacia los bloques cortos)
  y con las 12 instrucciones de cada sitio desensambladas.
- `[ociosoquien]` dentro de `KESTREL_JIT_STATS` -- reparto del ocio del invitado segun quien
  trabajaba: nadie / solo RSP / solo RDP / los dos.
- `KESTREL_RSPPROF=<topN>` -- perfil de ranura de IMEM (solo camino interprete, o sea que pide
  `KESTREL_RSPJIT=0`), mas `[rspgiro]`: donde gira el microcodigo, cuantos ciclos y el volcado
  de IMEM alrededor.
- `KESTREL_RSPSHOW=<n>` -- las n primeras vueltas saltadas con PC, valor leido y registros.
- `KESTREL_RSPTASKS=1` -- reparto de tareas y ciclos del RSP por `OSTask.type`.
- `[det]` lleva ahora `ciclos=<giro>M(rdp<n>M/cpu<n>M ...)`: ciclos de giro cobrados en bloque y
  a quien esperaban.

## 2026-09-23 (c) -- VI_WIDTH es el PASO de linea, no el ancho: DK64 arrancaba en negro

Donkey Kong 64 no ensenaba NADA durante los ~300 primeros intercambios de buffer: ni el
logo de Nintendo ni el de Rare. El juego SI pintaba (77 tareas de grafico del RSP y 76
SYNC_FULL en 90 intercambios), y con SoftRDP salia igual de negro, o sea que no era el
backend.

Causa: DK64 arranca en **640x480 entrelazado** (`VI_CONTROL` con serrate) y programa
`VI_WIDTH=1280`. VI_WIDTH es el paso de linea del framebuffer EN PIXELES, no el ancho
visible: con 1280 de paso cada campo lee lineas alternas del mismo framebuffer de 640x480,
que es como se hace el entrelazado en la consola. Lo visible siguen siendo 640, y sale de
la ventana activa de `VI_H_VIDEO` escalada por `X_SCALE`.

Aqui los dos consumidores del framebuffer trataban VI_WIDTH como ancho:

- `dumpFramebufferBmp` (`src/cpu/cpu.cpp`) capaba `srcW > 640 -> 320`. Capar el PASO
  desplaza cada fila: salia una imagen negra de 320 columnas.
- El presentador (`src/video/present.cpp`) usaba `width` a la vez de paso y de ancho, y
  ademas lo capaba a `kMaxSrcW` (1024), con lo que el paso quedaba mal y la imagen salia
  cizallada. Eso es lo que se veia en la ventana.

Arreglado en los dos: el paso es `VI_WIDTH` (tope = los 12 bits del registro) y el ancho
sale de `((H_END - H_START) * X_SCALE) >> 10`. Solo se RECORTA -- barrer mas pixeles de los
que hay en la linea no pasa nunca --, asi que ninguna ROM donde paso y ancho coinciden
cambia ni un byte. Y coinciden en casi todas: H_VIDEO estandar son 640 relojes activos, o
sea X_SCALE 0x200 -> 320 y 0x400 -> 640.

Verificado: krom 371/371, `regress=0 improve=0 new=0` (mean_exact 88,71). El volcado de DK64
pasa de 0,0 % de pixeles no negros a 22,1 % (logo N64 girando, 640x240) y 7,6 %.

## 2026-09-23 (d) -- Enlace TLB entre paginas y pre-armado del permiso: PD -15 % de pared

Dos cambios en el dynarec, los dos con `[statehash]` y `[frames]` identicos.

**1. Enlace de bloques cuyo destino cae en otro marco de 4 KB** (`g_jitTlbXPage`, ahora por
defecto puesto; `KESTREL_JIT_NOTLBXPAGE=1` vuelve atras). Perfect Dark ejecuta desde
`0x70000000`, o sea todo mapeado por TLB, y la restriccion de "mismo marco" dejaba sin enlazar
cualquier `JAL` a otra funcion: **1,28 M de salidas lentas directas por corrida, el 41 % de las
entradas al driver**. El destino se resuelve con `c.tlbProbePhys(va)`, una sonda sin efectos
secundarios. Es sano por la misma razon que el enlace TLB de mismo marco: la traduccion queda
congelada en el sitio, y cualquier remapeo (TLBWI/TLBWR/ASID) sube `cpu.tlbGen`, que desenlaza
TODO y re-sondea la VA de cada sitio antes del siguiente despacho (`[icache] desenlaceTLB=0` en
esta ventana, o sea que ni se toca). Medido F993->F1082, tres tandas intercaladas: 4590/4656 ms
-> 4042/4122 ms, **-12 %**. `lentaDirecta` 1 280 000 -> 11 580, `ops/entrada` 27,5 -> 45,5.

**2. Pre-armado del permiso en el driver** (`KESTREL_JIT_NOPREARM=1` para bisecar). El camino
rapido en linea veia `jitGuard == 0`, saltaba a `kestrel_jitProceedTramp` y este llamaba a
`jitReenterProceed`: una llamada Win64 y una rama fallada por CADA entrada al driver, 3,1 M por
corrida de PD y 3,85 % del hilo de CPU en el perfil de anfitrion. El trampolin no hace nada mas
que estadisticas y esa llamada, asi que el driver la hace directo con la MISMA K y con
`jitChain` recien puesto a 0 -- el mismo `jitChain == 1` que veia el trampolin. min-de-5:
4318/4103/4051/4057/4043 -> 4066/3967/3963/4035/3893, **-3,7 %**, lecturas casi disjuntas.

**Resultado negativo del mismo barrido**: la hipotesis de que el borde del timer trocea las
cadenas era FALSA. Instrumentado el permiso concedido de verdad (`[permiso]` con medias y
`[permisohist]`, histograma log2): media 718 ops, moda en el cubo 256-1024. El tope
`kGuardMaxOps` se concede 16 411 veces con media 30 010. Re-barrido `KESTREL_RSPTANDA` tras los
dos cambios: 128 -> 4390/4182/4142, 256 -> 4013/3998/3996, 1024 -> 3931/3939/3977, 4096 ->
3928/3974/3994. **1024 se queda.**

Validado: sm64 md5 `d35bd8aa9b13d459ce9332c07a79a53a` en interp / jit / threaded / threaded-jit,
systemtest threaded-jit 0/3721 0/2 0/6.

## 2026-09-23 (e) -- `KESTREL_SPLEAD`: se rompe la alternancia estricta CPU<->RSP, PD -25 %

Con los dos cambios de arriba los dos hilos salian **saturados** (`[block] rsp ocupado 93,4 % |
CPU real: cpu 101,4 % rsp 96,4 %`) y el 18 % del hilo de CPU caia en `Memory::rcpRetire`, o sea
girando en la barrera del SP. La razon es estructural: la barrera del SP clava a la CPU en
`spBarrierAt()`, el instante al que el RSP ha trabajado DE VERDAD, y la cita de `SP_RD_LEN`
obliga al RSP a cumplir `cartNow() >= now`. Las dos juntas fuerzan **reloj de CPU == reloj de
RSP**: alternancia estricta, cero solape entre los dos hilos por construccion. 177 441 citas y
243 M de vueltas de giro por corrida de PD.

`KESTREL_SPLEAD=<ops>` da a la CPU un adelanto FIJO sobre la barrera, siempre, no solo mientras
dura una cita (que es lo que ya hacia `kRdvLead`). Medido en PD F993->F1082, min de 3:

| adelanto | pared | citas | vueltas de giro |
|---|---|---|---|
| 0 | 3999-4250 ms | 177 441 | 243 M |
| 1024 | 2927-3013 ms | 70 128 | 107 M |
| 4096 | 2910-2950 ms | | |
| 16384 | 2857-2982 ms | | |

**El primer intento NO era determinista** y hubo que arreglarlo: con la CPU por delante, el
instante crudo del BREAK puede nacer ya vencido y habia que reencajarlo en `cartNow()`, que es
hora de anfitrion -- 193 plazos vencidos por corrida y `[statehash]` distinto entre corridas del
mismo binario. La cura es sumar la MISMA L al instante del fin de tarea en `Memory::spEndArm`:
asi el plazo es funcion pura del instante del RSP y no puede nacer vencido, porque la barrera
garantiza `cartNow() <= spBarrierAt() + L <= T + L`. Con eso `[spvenc] 0 vencidos` y el
`[statehash]` sale **identico corrida tras corrida** para cada L.

Lo que si cambia es el MODELO de tiempo: `MI_SP` sube L ops de invitado mas tarde (con 1024,
~15 us de invitado), y el contador `stale=` de `[det]` pasa de 0 a 62 -- respuestas de DPC
calculadas contra un FIFO al que le faltaba un tramo que la CPU instalo mas adelante. O sea,
threaded deja de coincidir con lockstep. Misma clase que `KESTREL_DPLOGLEAD` y **misma
politica**: sin variable (o `auto`) manda el modo de velocidad, puesto en "libre" con **1024** y
quitado en `KESTREL_SPEEDMODE=hw`; `scripts/validate.py` lo fija a 0, asi que las puertas siguen
siendo el oraculo determinista. Opcion en el lanzador y en la barra de menu.

Otros juegos, 200 intercambios desde arranque en frio: DK64 3003-3026 -> 2569-2587 ms (**-15 %**,
`[statehash]` identico con y sin adelanto), SM64 3843-3948 -> 3525-3580 ms (**-8 %**; el
statehash de SM64 desde arranque en frio ya variaba entre corridas SIN adelanto, no es cosa de
esto). sm64 md5 `d35bd8aa9b13d459ce9332c07a79a53a` MATCH en los cuatro modos incluso con
`KESTREL_SPLEAD=4096`.

**Descartado en el mismo sitio**: `KESTREL_DMAGRAIN` (pedir un grano de mas en la cita del DMA
del SP). Con el adelanto puesto ya cabria, pero medido es PEOR y no reproducible: grano 0 ->
2965/2987 ms, 4096 -> 3227/3305, 16384 -> 3516/3527, y tres `[statehash]` distintos entre
corridas. Codigo retirado, queda la nota en `src/rsp/rsp.cpp`. Retirado tambien `KESTREL_BARSLOW`,
que era un andamio de biseccion.

**Resumen de la tanda**: PD F993->F1082 de ~4600 ms a ~2950 ms, **-36 %**.

---

## 2026-09-23/24 — El banco de pruebas cambio: la intro NO era el juego

Durante toda la tanda anterior el banco era la ranura 5/6 del savestate de Perfect Dark PAL.
Volcando el framebuffer con `KESTREL_VIDEO_DUMP` resulto ser **la cinematica de atraccion**,
no partida. El usuario grabo una partida de verdad en la **ranura 0** (la vieja quedo en
`test_roms/pd-pal-intro-bench.st0.bak`, sigue valiendo para A/B si se restaura).

**Banco de partida (el que manda a partir de ahora)**:

```sh
. scripts/localenv.sh; B=$(romcfg "$ROM_PD")
KESTREL_LOADSTATE=0 KESTREL_THROTTLE=0 KESTREL_MAXFLIPS=1793 ./build-prdp-static/kestrel64.exe "$B" --run
```

Invariantes que NO pueden moverse:

```
[frames] 1793 buffer swaps, 3221 VI fields, 1717 RDP syncs, 332 lecturas de mando after 4318M insns, origin=663140
[statehash] 58e909a726442e1c
```

El savestate arranca ya en el intercambio 1613 / campo 2889, asi que el tramo medido es
**180 intercambios y 332 campos VI = 6,64 s de invitado** (PAL, 50 campos/s) y **444 M de
instrucciones de CPU** (CPI ~1,4 a 93,75 MHz: cuadra con la maquina). El juego va a
**27 fps**, que es su ritmo real. La carga se reparte `rsp ocupado ~90 % | rdp ~16 % |
cpuWait ~12 %`: manda el RSP.

**Cuidado con la aritmetica**: "332 lecturas de mando" NO son campos VI. Tomandolo por campos
salia un invitado de 6,64 s donde en realidad hay 64,4 s **desde arranque en frio**; el tramo
del banco si son 6,64 s. Un rato se creyo que ibamos a 8x tiempo real y no.

### Punto de partida

Pared 7,42-7,64 s para 6,64 s de invitado = **0,87-0,92x tiempo real**. Faltaba un 10-15 %.

Perfil de anfitrion (`KESTREL_HOSTPROF`), hilo del RSP: `33,88 % Rsp::mfc0`, `19,02 % <<JIT>>`
(microcodigo de verdad), `15,20 % Memory::spReadSync`, `4,57 % dpcCurrentFor`. Hilo de CPU:
`37,85 % Memory::rcpRetire`, `23,74 % <<JIT>>`. O sea: solo una quinta parte del hilo del RSP
ejecuta microcodigo; el resto es el sondeo del FIFO y el apreton con la CPU.

### Diseccion del sondeo

`[det]` del banco: `dpcRd=26779941/953183` — **26,8 M lecturas de DPC_CURRENT** en 6,64 s de
invitado. El delta de `rspCycles` es 401,6 M en ese tramo = 60,5 MHz sobre 62,5 MHz: el RSP va
al 97 % de ocupacion **de invitado**, y 26,8 M sondeos a 15 ciclos de media se lo comen. El
bucle es de 4 ciclos (`len=4`) en `pc=0x1A4`.

Contadores nuevos (temporales) partiendo `idleNoRoom` en sus tres salidas:

```
idle=38815/223649   nr=25709793/49/212 u=25709793
```

- `nr1` = 25 709 793 renuncias por `tgt <= now`, y **las mismas 25,7 M** con `until == 0`.
- `nr2`/`nr3` = 49 + 212. El camino con motor ocupado casi siempre SI salta (38 815 saltos).

Volcando el estado en esas renuncias:

```
[nr1] pc=1A4 val=000C2DE0 start=000C2DE0 end=000D2DA8 cur=000C2DE0 st=00000002 sub=694603 comp=694603 len=4
```

`sub == comp` siempre: **motor drenado**. Y ahi esta el hallazgo: con el motor drenado
`dpNextChangeAt` devuelve 0 por construccion (todos los tramos han cerrado antes de `now`), y
con `until` vacio el unico destino posible es `rspParkMissed`, que solo responde a la **carrera
de publicacion** — un tramo que entre entre las dos cargas de `dpSubSeq`. Medido: **0 aciertos
en 25,7 M de sondeos**. O sea que ese camino no puede saltar nunca, pero pagaba entero el
precio de intentarlo: huella FNV de los 31 escalares en cadena, `dpNextChangeAt`,
`dpDrainedAt`, la carga de `dpSubSeq`.

(De paso queda apuntado: `sub=694603` tramos de FIFO en 180 cuadros = **3859 tramos por
cuadro**. El microcodigo de Rare empuja DPC_END en trozos minusculos. No se toca ahora, pero es
el numero que hay que mirar si algun dia el coste por tramo vuelve a aparecer en el perfil.)

### Lo que se hizo

**1. Salida barata con el motor drenado** (`Rsp::idleSkip`). Una carga de `dpSchedEnd` y fuera,
antes de la huella. La cadena de firma se marca rota (`idleHashOk`), asi que para saltar hacen
falta dos lecturas seguidas con huella — se pierden 152 vueltas de salto de 223 649, nada.

**2. Huella en cuatro carriles.** El FNV-1a en serie son 31 multiplicaciones dependientes
(~155 ciclos de latencia) y se pagaban en cada sondeo. Cuatro cadenas independientes de siete,
mismo papel (funcion de todo el banco escalar), misma deteccion: `idle=38815/223497` frente a
`38815/223649`.

Medida aislada del coste de la huella: sustituyendola por `r[1]^r[2]^r[3]^r[4]`
(`KESTREL_CHEAPHASH`, andamio ya retirado) la pared bajaba de 7,42-7,64 a 6,79-6,91 s = **8 %**.

### Resultado

| version | pared (min de 3) | statehash |
|---|---|---|
| base | 7,42 s | `58e909a726442e1c` |
| + huella en 4 carriles | 7,22 s | `58e909a726442e1c` |
| + salida con motor drenado | **6,49 s** | `58e909a726442e1c` |

**-12 %**, y el invitado NO se mueve: mismos 1793 intercambios, 3221 campos, 1717 sincronias de
RDP, 4318 M de instrucciones, mismo `[statehash]`. Con 6,64 s de invitado en ~6,55 s de pared,
**Perfect Dark PAL en partida va a tiempo real (1,01x)** en el i7-870.

### Puertas

`gate_prdp.sh` verde entero: systemtest `0/3721 · 0/2 · 0/6`, sm64 prdp y prdp-jit
`MATCH md5=b5521b24d8fc280fbf102df22d7d30cb`, krom 371/371 `mean_exact=89,25 mean_close=92,57`
con `regress=0 improve=0 new=0`. De paso queda resuelta la deuda de la linea base vieja de
sm64 prdp-jit (`d35bd8aa...`): la actual casa con la referencia.

### 3. El reloj de la CPU, recordado en vez de releido

`cartNow()` no es una variable: es `*cartClock + *cartClockPend + atasco`, o sea tres o cuatro
lineas de cache que el hilo de CPU esta escribiendo continuamente. El bucle de espera del FIFO
las pedia desde el otro nucleo en **cada vuelta** — `dpReadAhead(wq)` es exactamente
`cartNow() < wq` — 26,8 M de veces por partida. Cada una de esas lecturas es un viaje de
coherencia y ademas le roba la linea al hilo que la esta escribiendo.

El reloj de la CPU solo puede crecer. Entonces basta con que el hilo del RSP recuerde el ultimo
valor que vio (`Rsp::cpuSeen`): mientras el borde de grano pedido no lo pase, la respuesta a
"ya ha llegado?" es **exacta** sin mirar nada; solo cuando lo pasa hay que ir a leer de verdad,
y tras una cita se refresca. Es memoizacion de un valor monotono: no cambia ni una decision.
Se reseteta al cargar un savestate, igual que la firma del bucle.

Aplicado en los tres sitios de `Rsp::mfc0` que pedian cita (DPC_CURRENT/STATUS, SP_STATUS y el
resto de DPC).

| version | pared (min de 3) | statehash |
|---|---|---|
| base | 7,42 s | `58e909a726442e1c` |
| + huella en 4 carriles | 7,22 s | `58e909a726442e1c` |
| + salida con motor drenado | 6,49 s | `58e909a726442e1c` |
| + `cpuSeen` | **5,95 s** | `58e909a726442e1c` |

**-20 % sobre la base**, invitado idéntico byte a byte. 6,64 s de invitado en 5,95 s de pared =
**1,12x tiempo real**.

### Donde esta el techo ahora

Perfil de anfitrion tras los tres cambios (`build-prof-prdp`, mismo banco):

```
=== RSP (dentro de imagen 70,8 %, JIT 25,0 %)
 23.89%  spReadSync          memory.cpp:4178
  2.93%  exactCycles
  2.86%  mfc0
=== CPU (dentro de imagen 70,7 %, JIT 23,0 %)
 17.70%  spBarrierWait       memory.cpp:4548
 11.10%  (atomicos de esa misma linea)
  3.30%  jitTryBlock
  2.05%  dpSpinUntil
```

`Rsp::mfc0` ha pasado del 33,9 % al 2,9 %: el sondeo del FIFO ya no cuesta. Lo que queda es
**los dos hilos esperandose**: el RSP en `spReadSync` (que la CPU llegue al borde de grano) y la
CPU en `spBarrierWait` (que el RSP publique). El ancho de esa ventana es `SPLEAD + grano`.

Barrido de `KESTREL_SPLEAD` en este banco (2 corridas por valor):

| SPLEAD | pared | campos VI | statehash |
|---|---|---|---|
| (auto, por defecto) | 5,95-6,17 s | 3221 | `58e909a726442e1c` estable |
| 1024 | 6,22-6,25 s | 3211 | estable |
| 4096 | 6,05-6,14 s | 3221 | estable |
| 16384 | 5,96-6,10 s | 3221 | estable |
| 65536 | 5,68-5,80 s | 3239 | **DOS statehash distintos entre corridas** |
| 262144 | 5,21-5,27 s | 3250 | estable |

Con 65536 se **pierde el determinismo**, asi que ese valor queda descartado de raiz. Los que
corren mas mueven ademas los campos VI (3221 -> 3250), o sea que cambian el modelo de tiempo,
no solo la pared: es la misma clase de compromiso que ya tiene documentada la variable. El
valor por defecto no se toca.

El siguiente frente real no es un pomo, es la **publicacion del reloj de la CPU**: hoy el RSP
sondea las lineas calientes del otro hilo y viceversa. Una linea de publicacion dedicada
(escrita por la CPU en bordes gruesos, leida solo por el RSP) quitaria el robo de linea de los
dos giros. Pendiente de medir.

## 2026-09-24 -- Medido donde se pierde el tiempo: la cita del DMA del SP, no el sondeo del FIFO

Tras los tres cambios del dia anterior el banco de partida de Perfect Dark va a 5,95-6,17 s de
pared para 6,64 s de invitado. Queda un 10-15 % en "los dos hilos esperandose", y hasta ahora
eso era una frase, no un numero. Se ha instrumentado para convertirlo en numeros.

### Telemetria nueva (solo cuenta, no cambia semantica)

- `[barspin] N llamadas, M vueltas, M/N vueltas/llamada (renuncias R)` -- escala del GIRO de
  `spBarrierWait`. El bloqueo dormido ya salia en `spBarBlockNs`; lo que faltaba era saber si la
  CPU da dos vueltas o mil antes de que el RSP levante la barrera.
- `[sprdv hueco]` -- por sitio de cita, la suma de `now - cartNow()` al ENTRAR. Es el hueco de
  invitado que le faltaba a la CPU. Separa "el RSP se ha ido lejos" de "la CPU va lenta": las
  vueltas de giro dicen lo que cuesta, solo el hueco dice cuanto trabajo falta de verdad.

`[statehash] 58e909a726442e1c` sin mover con la telemetria puesta.

### Lo que dice el banco

```
[sprdv sitios] dpcCur=3831/28386249  spStatus=1198/2282386  dpcOtros=0/0
               wDpc=302/741714  dma=74238/161745922  break=0/0
[sprdv hueco]  dpcCur=9453638  spStatus=746610  dpcOtros=0  wDpc=261263
               dma=38519848  break=0
[barspin] 1035630 llamadas, 138894819 vueltas, 134,1 vueltas/llamada (renuncias 0)
[block] pared 6,24 s | cpuWait 9,9 % (freno 0,0 % barSP 0,4 % barDP 8,7 %)
        | rsp ocupado 92,3 % aparcado 0,1 % | rdp ocupado 14,6 %
        | CPU real: cpu 99,1 % rsp 91,3 % rdp 43,0 %
```

Perfiles de anfitrion (`build-prof-prdp`, mismo banco):

```
=== RSP   22,27 % spReadSync · 3,33 % exactCycles · 2,71 % publishExact
          · 2,32 % mfc0 · 1,70 % dpcCurrentFor · 1,62 % cartNow   (JIT 25,1 %)
=== CPU   18,24 % spBarrierWait + 8,42 % (atomico u64) + 4,51 % (atomico u32),
          los tres en memory.cpp:4553 = 31,2 % en el giro de la barrera
          · 2,22 % dpSpinUntil · 1,85 % dpLogApply · 1,77 % dcMiss
          · 1,77 % jitTryBlock · 1,70 % chargeFpu   (JIT 21,8 %)
```

**Conclusion 1: la cita cara NO es el sondeo del FIFO.** `dpcCur` son 3831 citas; el **DMA del
SP** (sitio 4, `rsp.cpp:708`, SP_RD_LEN = RDRAM -> DMEM) son **74 238 citas y 161,7 M de vueltas
de giro = el 84 % de todo lo que gira el hilo del RSP**. Las escrituras SP_WR_LEN casi no pasan
por ahi porque el diario (`spDmaLogPush`) se las lleva; lo que queda son las lecturas.

**Conclusion 2: el hueco por cita es minusculo.** 38,5 M de ops repartidas en 74 238 citas de
DMA = **519 ops de invitado por cita**. En `dpcCur` son 2467. O sea que el RSP no espera a que la
CPU haga trabajo: espera a que la CPU *reaccione*. Lo que se paga es **latencia de relevo dentro
de la ventana CPU<->RSP**, no trabajo real. Ahi hay margen; el problema es que no hay pomo que
lo suelte sin mentir.

Descartada de paso la compilacion del JIT como sospechosa: `[compila] bloques=22601 vaciados=0
sobreMuerto=0 muertosProceed=0`.

### Tres palancas probadas y RECHAZADAS con medida

**(a) Retroceso por linea de cache en el giro de la barrera** (`KESTREL_BARBACKOFF` /
`KESTREL_BARNEAR`). Hipotesis razonable: los cinco atomicos que lee el giro viven en cinco
lineas distintas y las escribe el hilo del RSP, o sea robo de linea. Barrido 0/4/16/64/256 x 3
corridas: **6,35-6,53 s en todos**, statehash identico. Sin efecto -- el giro es espera de
verdad, no traqueteo de coherencia. Pomo retirado; se queda solo la telemetria `[barspin]`.

**(b) Aparcar el RSP con el motor del RDP drenado** (`KESTREL_DRAINPARK`, con `capOut` en
`rspParkWait` para rechazar el destino inventado del tope). `DRAINPARK=64` -> **16,0 s**,
statehash `c2ba1545f99500c5`, **10 555 campos VI en vez de 3221**, `idle=0/0` (todos los
aparcamientos salian por el tope). `DRAINPARK=1024` -> 10,6 s, `772fb37e37d16621`, 4789 campos.
Infiel y mucho mas lento; revertido entero. Confirma el comentario que ya habia en `idleSkip`.

**(c) Grano de publicacion del reloj del RSP** (`KESTREL_SPSIGQ`, la ultima palanca sin tocar de
la ventana). 14/12/10/8, dos corridas cada uno: 6,31-6,46 s frente a 6,41-6,45 de base = dentro
del ruido, campos VI clavados en 3221, pero el **statehash salta de `58e909a726442e1c` a
`35cb1c4fbfc6815a` en CUALQUIER valor por debajo de 14** (determinista por valor). El grano de
publicacion es parte del modelo de tiempo, no un pomo de anfitrion. Se queda en 14.

### Estado del frente

La ventana CPU<->RSP esta medida y acotada: el coste es relevo, el hueco es de 519 ops, y los
tres pomos baratos que la rodean estan probados y rechazados. `KESTREL_SPLEAD` la ensancha pero
es pomo de FIDELIDAD (a 65536 el RSP lee RDRAM que la CPU ya ha sobrepasado -> dos statehash), y
por eso el defecto no se toca. Lo que queda no es un pomo: es cambiar la forma del relevo (una
linea de publicacion dedicada CPU -> RSP, escrita en bordes gruesos y leida solo por el RSP), y
eso es trabajo de diseno, no un barrido.

## 2026-09-24 (b) -- El suelo de la sincronizacion: 15 % de la pared, y de ahi no se baja sin mentir

Con la ventana CPU<->RSP ya medida (entrada anterior), la pregunta que faltaba era cuanto vale
ENTERA. Se mide apagando las dos mitades a la vez en el banco de partida de Perfect Dark
-- `KESTREL_DMARDV=0` (el RSP deja de esperar a la CPU antes de un DMA del SP) y
`KESTREL_SPLEAD=262144` (la CPU deja de esperar al RSP en la practica) --, las dos infieles y
solo para saber donde esta el suelo:

| configuracion | pared (min de 2) | campos VI | statehash |
|---|---|---|---|
| base | 6,37 s | 3221 | `58e909a726442e1c` |
| sin cita de DMA | 6,03 s | 3221 | `58e909a726442e1c` |
| ventana ancha | 5,53 s | 3250 | `6655e1f75605c663` |
| las dos | **5,39 s** | 3250 | `6655e1f75605c663` |

**Toda la sincronizacion cuesta el 15,4 %.** La cita del DMA sola, el 4,5 %, y ademas en este
juego no mueve el statehash (en junkrunner64 si: por eso sigue puesta). El resto, 11 %, es el
ancho de ventana, que es pomo de fidelidad. O sea: aunque el relevo fuese gratis se pasaria de
1,05x a 1,23x tiempo real; los otros 5,39 s son emulacion de verdad.

### Donde va el tiempo del hilo del RSP

```
muestras 1280 · dentro de imagen 68,8 % · fuera 31,2 % (de ella, codigo JIT 27,3 %)
 20,16 % spReadSync      3,36 % mfc0         2,97 % idleSkip     2,97 % LOCK XADD (memory.cpp:1845)
  2,97 % exec            2,66 % exactCycles  2,27 % publishExact 2,19 % carga atomica (dpcMbRsp)
  1,95 % div (rspGuestNowAt)  1,88 % fetch_or (rspDpcWrite)  1,80 % carga atomica (idleSkip)
  1,33 % dpcCurrentFor   1,25 % cartNow      0,86 % dpScanFwd
```

Lectura: el microcodigo de verdad es el 27,3 % (el "fuera de imagen" es casi todo codigo
generado por el dynarec del RSP, no kernel: el kernel se queda en ~4 %). La espera es el 20 %.
Y **queda otro ~18 % en el camino de leer DPC_CURRENT**: 26,8 M lecturas por partida, cada una
con `exactCycles` + `rspGuestNowAt` + buzon + `dpcCurrentFor` + `idleSkip`. Ese es el siguiente
sitio con grasa de verdad, y no es sincronizacion: es contabilidad.

### Palancas probadas y rechazadas en esta tanda

- **`KESTREL_RSPTANDA` re-barrido en el banco de partida** (grano con que el RSP publica su
  reloj; 1024 de fabrica). 1024/2048/4096/8192 x3: minimos 6307 / 6257 / 6345 / 6401 ms. El 2048
  gana 0,8 % pero las lecturas NO son disjuntas (6307 < 6335) y en los otros tres juegos el 1024
  ya habia ganado. Se queda en 1024.
- **Espaciar las lecturas auxiliares del giro de la barrera** (`KESTREL_BARCHEAP`, la simetrica
  de `KESTREL_RDVCHEAP` en el lado del RSP): de las cinco lineas que mira el giro solo
  `rsp.cyclesRun` se mueve. Mirar las otras cuatro 1 de cada 16 vueltas baja las vueltas por
  llamada de 126 a 120 y deja la pared IGUAL (min de 3: 6302 contra 6314 ms). Misma leccion que
  el retroceso por linea de cache: **ahi no se espera por trafico de coherencia, se espera por
  TIEMPO**, y abaratar la vuelta solo da mas vueltas. Revertido, la leccion queda en el codigo.

### Lo que si se queda

`dmaLogPushes` y `dpcMbPosts` eran `fetch_add` (LOCK XADD en x86) sobre contadores con UN solo
hilo escritor -- el primero salia al 2,97 % del hilo del RSP en el perfil. Pasan a `bumpOwned`,
que es el idioma que ya usa el resto del emulador para eso. Cuentan igual.

## 2026-09-24 (c) -- El sondeo de DPC_CURRENT NO es el cuello: memo medido PLANO, y el perfil del hilo de CPU dice por que

La seccion anterior senalaba como "el siguiente sitio con grasa de verdad" el camino de lectura de
DPC_CURRENT: ~18 % del hilo del RSP, 26,8 M de lecturas por partida de Perfect Dark, y de ellas el
96,9 % con el motor del RDP drenado. Con el motor drenado el valor es una CONSTANTE -- la direccion
de cierre del ultimo tramo -- y no puede cambiar hasta que entre otro tramo, o sea hasta que se mueva
`dpSubSeq`. Eso permite un memo exacto: guardar el par `(dpSubSeq, valor)` en el hilo del RSP y
responder sin recorrer el anillo.

**Implementado, correcto y medido PLANO. Revertido.**

El memo funcionaba: `[dpcmemo] aciertos=25954896 fallos=825197 (96,91 %)`, con los invariantes del
banco de juego intactos (`1793 intercambios, 3221 campos VI, 1717 sincronias RDP, 332 lecturas de
mando`) y `[statehash] 58e909a726442e1c` identico. Ahorraba los DOS recorridos del anillo de
`dpcCurrentFor` (`dpCompletedAt` + `dpVisibleAt`, cada uno con su cursor en almacenamiento de hilo)
en 25,95 M de las 26,78 M lecturas.

Pared, cinco pares intercalados en el mismo ejecutable con la perilla `KESTREL_DPCMEMO`:

| brazo | lecturas (ms) | min |
|---|---|---|
| memo puesto | 6347 / 6324 / 6330 / 6267 / 6273 | 6267 |
| memo quitado | 6257 / 6307 / 6340 / 6357 / 6336 | 6257 |

Las lecturas se solapan enteras. Segunda ronda quitando ademas del camino de acierto las dos
anotaciones de diagnostico que quedaban (`dpMaxQuery`, que es una escritura a una linea compartida
25,7 M de veces, y `dpcRdCur`), cuatro pares intercalados: memo 6412/6290/6318/6317 (min **6290**)
contra base 6333/6393/6291/6327 (min **6291**). Un milisegundo. Nada.

### Por que no gana: los dos hilos se esperan MUTUAMENTE

Perfil del anfitrion del hilo de **CPU** en el mismo banco (1259 muestras, dentro de imagen 70,7 %,
fuera 29,3 % de la cual codigo JIT 22,7 %):

| % | sitio |
|---|---|
| 18,11 | `spBarrierWait` |
| 7,07 | carga atomica de 64 bits, dentro de `spBarrierWait` |
| 4,69 | carga atomica de 32 bits, dentro de `spBarrierWait` |
| 3,73 | `jitTryBlock` |
| 2,62 | `dpSpinUntil` |
| 1,51 | `chargeFpu` |
| 1,51 | `dcMiss` |
| 1,43 | `spBarrierEff` |
| 1,43 | `emit` (JIT) |
| 1,11 | `dpLogApply` |
| 1,03 | `jitIdleSkip` |

y fuera de la imagen, por llamante: **21,37 % `jitIdleSkip`** (el hilo ocioso de libultra del propio
invitado, que en PD es el 65,6 % del tiempo de invitado) y 1,27 % la espera con plazo de la barrera.

Sumando lo que es ESPERA en la barrera del SP -- `spBarrierWait` mas sus dos atomicas mas
`spBarrierEff` mas `dpSpinUntil` -- sale **33,9 %** del hilo de CPU. Y el perfil del hilo del RSP de
la seccion (b) daba **20,2 % en `spReadSync`**. O sea: la CPU espera al RSP un tercio de su tiempo y
el RSP espera a la CPU un quinto del suyo. Se esperan el uno al otro.

Con ese reparto, quitar trabajo de CONTABILIDAD a cualquiera de los dos no mueve la pared: el hilo
al que se le quita trabajo simplemente llega antes a la siguiente espera. Es la tercera vez que sale
la misma leccion, y ya con tres experimentos independientes que la respaldan -- el retroceso por
linea de cache, `KESTREL_BARCHEAP` y ahora el memo de DPC_CURRENT. **Queda escrito para no volver a
gastar aqui: en este emulador, abaratar la vuelta de una espera o el bookkeeping de un hilo que
espera no es una optimizacion, es cambiar trabajo por giro.**

Lo que SI queda como frontera real, por orden de tamano:

1. **El suelo de sincronizacion, 15,4 % de la pared** (seccion (b)), y solo se baja rompiendo la
   fidelidad (`KESTREL_DMARDV=0` + ventana ancha cambian los campos VI y el statehash).
2. **El trabajo de verdad**: 27,3 % del hilo del RSP es microcodigo compilado y 22,7 % del hilo de
   CPU es codigo JIT del invitado. Ahi si, cada instruccion que se quite es pared que baja.
3. El hilo ocioso de libultra (21,4 % del hilo de CPU) ya se cobra en bloque (`KESTREL_CPUIDLE`);
   lo que queda ahi es el coste de entrar y salir del bloque, no las vueltas.

El memo no esta en el arbol. La perilla `KESTREL_DPCMEMO` tampoco: una perilla que no cambia nada
medible es ruido en la matriz de biseccion.

## 2026-09-24 (d) -- Camino rapido FIEL del sondeo de DPC_CURRENT: -3,6 % de pared en Perfect Dark en juego

El memo de la entrada (c) quitaba solo los dos recorridos del anillo de `dpcCurrentFor` y salio
plano. La aritmetica del perfil decia por que: `dpcCurrentFor` era el 2,7 % del hilo del RSP,
pero el CAMINO ENTERO del sondeo era el ~23 % (`mfc0` 3,36 + `idleSkip` 2,97 + `exactCycles`
2,66 + `publishExact` 2,27 + la carga de `dpcMbRsp` 2,19 + la division del reloj 1,95 +
`rspjit_cop0` 1,33 + `dpcCurrentFor` 1,33 + `cartNow` 1,25 + `dpScanFwd` 0,86 + ...). O sea:
recortar un 1,3 % no se ve bajo la banda de ruido de +-200 ms, pero recortar el camino entero
si puede verse.

Cota superior medida primero, con una chapuza deliberadamente INFIEL (responder el sondeo con
el ultimo valor 63 de cada 64 veces, sin tocar nada): 6372 -> 4961 ms = **-22 %**. No es
alcanzable -- los campos VI bajan de 3221 a 3146 y el `statehash` cambia --, pero decia que
habia sitio.

### Lo que se ha hecho

`Rsp::dpcFastFill` / camino rapido al entrar en `Rsp::mfc0` (ver el comentario largo en
`src/rsp/rsp.hpp`). Mientras se cumplan a la vez estas dos cosas, la respuesta del sondeo esta
FIJADA y ninguna espera del camino largo se iba a producir:

1. el motor del RDP esta **drenado** (`dpSchedEnd <= now`) y `dpSubSeq` no se ha movido.
   Entonces `dpcCurrentFor` devuelve `dpJobEndAddr[sub-1]`, que no cambia: TODO cambio del
   valor (lanzar tramo, recargar START) publica `dpSubSeq` en la misma seccion critica que
   `dpSchedEnd` (`dpScheduleReload`, `dpScheduleSpan`, `rcpSchedReset`), y las escrituras
   diferidas de la CPU van por el buzon, que se comprueba con `dpcMbN`.
2. el instante de invitado del RSP no ha pasado del ultimo borde de grano al que la CPU ya
   habia llegado (`now <= cpuSeen | (Q-1)`). Entonces `cpuReached(wq)` habria dicho que si y
   no habria habido cita.

La clave para que salga barato es que la condicion (2) se guarda **ya convertida a ciclos
locales del RSP** (`dpcFastEnd = spKickCycles + rcpOpsToCycles(nowMax) - spKickEdge`,
redondeo a la baja), asi que comprobarla NO pasa por la division del reloj ni por `cartNow`.
El acierto cuesta una comparacion de ciclos y dos cargas atomicas; el camino largo costaba
division + `cartNow` + buzon + dos barridos del anillo. Al caducar la ventana se toma un
camino largo, que refresca `cpuSeen` y la vuelve a armar: la ventana solo se acorta con el
tiempo, nunca se alarga sola. Se desarma en `spMarkKick` (cambia el ancla ciclos<->ops),
en `rcpSchedReset` (savestate) y en cualquier `mtc0` del microcodigo a DPC.

El acierto replica ademas, letra por letra, la salida temprana por motor drenado de
`Rsp::idleSkip` (cadena de firma rota, `idleNoRoom++`), que es lo que el camino largo habria
hecho: el motor sigue drenado por construccion.

### Medido

Banco de juego real (ranura 0, `KESTREL_MAXFLIPS=1793`), cuatro parejas intercaladas en el
mismo binario con `KESTREL_DPCFAST=0|1`:

| | 1 | 2 | 3 | 4 | min |
|---|---|---|---|---|---|
| con camino rapido | 6379 | 6207 | 6234 | 6261 | **6207** |
| sin el | 6440 | 6481 | 6449 | 6513 | 6440 |

Cuatro de cuatro a favor y las dos lecturas **disjuntas**: -3,6 % de pared. `[statehash]
58e909a726442e1c` en las ocho corridas y las invariantes intactas (`1793 intercambios, 3221
campos VI, 1717 sincronias RDP, 332 lecturas de mando, origin=663140`).

`[dpcfast] aciertos=25394428 armados=307129`: el 95 % de las 26,8 M lecturas se responden sin
tocar nada, y `cartNow()` -- la linea que el hilo de CPU reescribe sin parar -- se mira 307 k
veces en vez de 26,8 M.

SM64 y DK64 (300 intercambios, tres parejas cada uno) salen PLANOS, y era de esperar: en ellos
el microcodigo no gasta la corrida sondeando el FIFO con el motor drenado.

### El efecto de segundo orden, que confirma la entrada (b)

Con el camino rapido puesto, el hilo del RSP llega ANTES a su siguiente cita: `[sprdv sitios]`
pasa de `dpcCur=3831/28386249` a `dpcCur=7102/71467970`. O sea, el doble de citas y dos veces
y media de vueltas de giro esperando a que la CPU alcance el borde de grano. Abaratar el
sondeo no mueve el suelo de sincronizacion del 15,4 % (entrada (b)): solo hace que el RSP
llegue a el mas deprisa. Lo que se gana es el trabajo que se deja de hacer, no la espera.

**Sigue siendo la misma conclusion de (b) y (c)**: el techo de este banco es que los dos
hilos se esperan mutuamente en tiempo de INVITADO, y eso no se baja con contabilidad. Lo unico
que queda por raspar en el sondeo son las dos cargas atomicas del acierto.


## 2026-09-24 (e) -- Salto de las vueltas del bucle de espera del FIFO: otro -5,6 % en Perfect Dark en juego

El camino rapido de (d) abarata el sondeo pero NO lo elimina: el microcodigo seguia dando las
25,7 M de vueltas al bucle de espera del FIFO, y ejecutar ese bucle era el 27 % del hilo del RSP.
`Rsp::idleSkip` ya sabe saltar vueltas, pero solo con un destino FECHADO (cierre o lanzamiento de
tramo). Con el motor drenado no hay ninguno, y por eso su rama drenada se salia sin saltar nada.

La ventana que arma `dpcFastFill` SI es un destino valido: hasta `dpcFastEnd` el motor sigue
drenado y la epoca no se ha movido, luego DPC_CURRENT es una CONSTANTE, y ademas todas esas
lecturas caen en granos que la CPU YA ha retirado, o sea que ninguna tiene cita que atender.
El bucle no tiene efecto lateral: emular sus vueltas una a una solo produce avance de reloj.

`Rsp::dpcFastJump` cobra ese avance de golpe, con la misma firma que `idleSkip` (mismo PC, misma
huella de los 31 escalares, mismo valor, misma distancia en ciclos que la lectura anterior).

El reloj no se inventa. Se saltan k vueltas COMPLETAS de longitud `len`, asi que aterriza en la
misma rejilla `cyc + j*len` que habria recorrido vuelta a vuelta y siempre por debajo de
`dpcFastEnd`. La vuelta en la que el bucle SALE la fija el instante en que la CPU escribe DPC,
no lo lejos que hayamos saltado: el reloj de salida es identico al de la corrida sin salto. Por
eso el destino puede colgarse de `cartNow()` sin contaminar nada, al reves que el aparcamiento
de (b) -- aquel aterrizaba en `now + kParkLead`, un numero nuestro, e inventaba 637 M de ops.
Para que el argumento cierre, `dpcFastFill` lee ahora `cartNow()` ANTES de confirmar la epoca:
si tras leerlo la epoca no se ha movido, nada se habia publicado todavia, y lo que la CPU
publique despues lo fechara en el instante en que este, que ya es posterior a la ventana.

Medido (mismo banco de juego, ranura 0, 1793 volteos, 5 pares intercalados, rangos DISJUNTOS):

| | min | mediana | max |
|---|---|---|---|
| `KESTREL_DPCJUMP=0` | 6330 | 6402 | 6474 ms |
| salto activo (defecto) | 6004 | 6045 | 6259 ms |

-5,6 %. `[statehash] 58e909a726442e1c` y `[frames] 1793 / 3221 campos VI / 1717 syncs RDP /
332 lecturas de mando / 4318M insns / origin=663140` identicos en las diez corridas.
`[dpcfast] aciertos=13592 armados=307084 saltos=6796 vueltas=25689694`: 6796 saltos absorben
los 25,7 M de sondeos enteros, 3780 vueltas de media cada uno. Acumulado con (d): 6440 -> 6004
ms, -6,8 %.

### Las correas NO son margen recuperable

Antes de esto se probo el techo por el otro lado, ensanchando las ventanas de sincronizacion.
Sale PEOR, y ademas cambia el estado:

```
base                                       6371 ms  statehash 58e909a726442e1c
KESTREL_SPLEAD=1000000                     7994 ms  statehash 9c6b4d42862aa8da
KESTREL_SPSIGQ=20                          6714 ms  statehash e93194f05447e8c1
KESTREL_SPLEAD=1000000 KESTREL_SPSIGQ=20   6825 ms  statehash cc9cedb3ecf4fea4
```

Con mas correa un hilo se adelanta mucho, el otro tiene que recuperarlo en una rafaga larga y
el primero duerme mientras: mismo total y peor localidad. La espera mutua no es tiempo
desperdiciado que se pueda reclamar aflojando -- es la dependencia de tiempo de invitado. Lo
unico que si baja la pared es QUITAR TRABAJO de los caminos que generan reloj, que es lo que
hacen (d) y (e).

### Fusionar `dpSubSeq` + `dpcMbN` en `dpcEpoch`

Hecho: una sola atomica que resume todo lo que puede mover la respuesta, en vez de dos lineas
distintas que reescribe el hilo de CPU. En pared salio PLANO frente a las dos cargas (6250 vs
6207 ms de minimo, dentro de la banda de ruido de +-200 ms). Se queda porque el salto de (e)
necesita un unico punto de confirmacion para el orden `cartNow` -> epoca; el beneficio es de
correccion estructural, no de velocidad.

Interruptor nuevo: `KESTREL_DPCJUMP=0` desactiva el salto (deja solo el camino rapido de (d)).

## 2026-09-24 (f) -- Por que Lockstep y Threaded no dan el mismo estado en SM64: es el adelanto del fin de tarea del SP, y solo eso

Pregunta de fondo: `KESTREL_THREADS=0` (Lockstep, oraculo) y el modo de hilos daban `[statehash]`
distinto en SM64, con `[frames]` y `[maxinsn]` identicos. Mientras eso no se explique, cualquier
medida de fidelidad del modo rapido vale poco.

### Como se cazo

1. `KESTREL_STATEDUMP=1` (nuevo, `src/cpu/cpu.cpp`) vuelca los 32 gpr + 32 cop0 + 32 fpr +
   pc/nextPc/hi/lo al llegar al tope. El statehash dice SI dos modos acabaron en el mismo sitio;
   esto dice EN QUE se separaron. Resultado: solo `cp01` (Random), `cp09` (Count) y en topes
   intermedios `cp013` (Cause) diferian. Todo lo demas, byte a byte igual.
2. Biseccion por tope de instrucciones: identicos hasta 8 M, distintos a 11 M.
3. `KESTREL_EXCTRACE=999999` en los dos modos y `diff` de las 65 excepciones hasta 11 M. Las dos
   primeras que se separan son interrupciones con `mi_intr=0x01` (SP), y la diferencia de
   `retired` es **exactamente 8192 ops** las tres veces. No es ruido: es una constante.
4. 8192 es `Memory::spLeadOps()`, el desplazamiento con que `spEndArm` fecha el fin de la tarea
   del RSP (`spDoneAt = spCycleAt(cyclesUsed) + spLeadOps()`).

### Confirmacion

Con `KESTREL_SPLEAD=0` el modo de hilos sale **identico al Lockstep**: mismo volcado completo de
estado a 11 M, las 6630 excepciones del arranque entero de SM64 (tope 1052514415) iguales una a
una, y los mismos `[det]` salvo el numero de armados. El resto que quedaba a tope maximo
(`Count` +333 ticks, `Random` +4) es **artefacto de la medida, no divergencia**: el nuevo
`[sd] cnt ops=... ret=...` enseña que el modo de hilos se pasa del tope en 476 ops (el Lockstep
para clavado), y 476 ops x 0,699 ticks/op = 333 ticks. Cuadra exacto.

Ademas, con `SPLEAD=0` desaparece la fuga de fidelidad de `KESTREL_RSPTANDA`: el statehash de SM64
pasa a ser el MISMO con tanda 1024 y con 4096 (`3108e5108d932398`), y en Perfect Dark el statehash
es invariante a la tanda (128/256/1024/4096 -> `0a64f3863fd236b1`). O sea: la tanda no filtraba por
si misma; filtraba a traves del adelanto.

### Lo que cuesta la exactitud

Perfect Dark en juego (ranura 0, 1793 flips, alternado):

| Adelanto | Pared | statehash |
|---|---|---|
| 0 | 7426-7479 ms | `0a64f386...` (= Lockstep) |
| 512 | 6151-6303 ms | `0a64f386...` |
| 2048 | 6016-6116 ms | `915f2435...` |
| 4096 | 6082-6085 ms | `4f6612d5...` |
| **8192 (fabrica)** | **6069-6329 ms** | `58e909a7...` |

El adelanto exacto cuesta **+22 %** de pared. Y no se recupera por otro lado: con `SPLEAD=0` la
tanda del RSP no compra nada (128 -> 8082 ms, 256 -> 7711, 1024 -> 7451, 4096 -> 7421), lo que dice
que la CPU no espera a que el RSP PUBLIQUE su reloj sino a que lo ALCANCE. Con adelanto 0 los dos
hilos se serializan y se pierde justo el solape que da el modo de hilos.

En Perfect Dark el adelanto 512 sale gratis y da el mismo estado que el 0, pero eso es suerte del
juego: en SM64 con 512 siguen difiriendo 343 excepciones. No es un ajuste seguro en general.

### Fechar exacto con barrera holgada: NO vale

`KESTREL_SPDATE=<ops>` (nuevo, prueba) separa el adelanto de la BARRERA del desplazamiento con que
se FECHA el fin. Con barrera 8192 y fecha 0 el plazo nace vencido: dos corridas del mismo binario
dan `spArm=215/107` y `215/108` vencidos. El numero de vencidos depende del anfitrion, asi que ese
camino no es determinista -- exactamente lo que avisaba el comentario de `spEndArm`. Descartado.

### Veredicto

El adelanto se queda en 8192 de fabrica. La divergencia Lockstep/Threaded esta **explicada al
completo y es un desplazamiento fijo y conocido**: MI_SP sube 8192 ops de invitado (~87 us de
invitado) mas tarde que en hardware, del orden de la latencia real de la interrupcion del SP.
`KESTREL_SPLEAD=0` es el modo "fiel al oraculo" y vale para auditar cualquier cambio futuro:
si con el puesto el modo de hilos no sale identico al Lockstep, hay un bug de verdad.

## 2026-09-24 (g) -- El adelanto de 8192 NO era reproducible: SM64 daba cinco estados distintos en ocho corridas. Defecto a 256

Siguiendo el hilo de (f) se comprobo lo que alli se daba por hecho: que con el defecto la corrida
es la misma siempre. **No lo era.** SM64 (Parallel-RDP, JIT, threaded, parada por 400 swaps) daba
cinco `[statehash]` distintos en ocho corridas del mismo binario.

### No es el punto de parada

Primero hubo que descartar el artefacto que ya aparecio en (f): parando por `KESTREL_MAXINSN` el
modo de hilos se pasa del tope una cantidad variable (`[sd] cnt ret=` 1052517833 en una corrida y
1052518005 en otra, 172 ops), y con eso Count y Random ya cambian solos. Parando por **swaps de
buffer** el contador sale clavado -- `ops=1052524185` en todas -- y el statehash SIGUE cambiando.
Divergencia de verdad.

### En que se separan

`KESTREL_STATEDUMP=1` sobre seis volcados: de los 32 gpr, 32 cop0, 32 fpr, pc, nextPc, hi y lo,
lo unico que cambia es `cop0[13]`, o sea **Cause**, y dentro de Cause solo el bit BD:
`ffffffff80000000` contra `0`. BD solo se escribe al tomar una excepcion, asi que lo que cambia es
**en que instruccion cae la ultima interrupcion** (en una corrida en un delay slot, en otra no).

El resto del cierre dice de donde viene:

| | corrida A | corrida B |
|---|---|---|
| `rspCycles` | 420826365 | 420770470 |
| `spdma` lecturas | 540918 | 540986 |
| excepciones `Int(0)` | 6352 | 6349 |
| renuncias / plazos vencidos | 0 / 0 | 0 / 0 |
| `ooo` / `stale` | 0 / 0 | 0 / 0 |

O sea: **el RSP ejecuta distinto**. Y ninguna de las escotillas contadas ha disparado, asi que no
es ninguna de las fugas que ya estaban vigiladas.

### La causa es el adelanto en si

La cita de DMA (`spReadSync`, sitio `dma`) obliga a la CPU a **llegar** al reloj del RSP. No le
puede obligar a no haberse pasado: con adelanto L la CPU ya ha escrito en RDRAM hasta L ops en el
futuro del RSP, y lo que el RSP se lleva de esa zona depende de por donde ande el anfitrion. Es la
asimetria de la barrera, no un fallo de un sitio concreto.

Barrido en SM64, 6 corridas por valor, contando statehash distintos:

| L | 0 | 64 | 256 | 512 | 1024 | 4096 | 8192 |
|---|---|---|---|---|---|---|---|
| estados distintos | 1 | 1 | 1 | 2 | 2 | 2 | 1 (y 5 en la tanda de 8) |

DK64 y Perfect Dark salen reproducibles con todos los valores, asi que el margen lo pone el juego.

### Lo que cuesta cerrarlo

Perfect Dark en juego (1793 swaps, minimo de tres):

| L | 8192 | 1024 | 256 | 64 | 0 |
|---|---|---|---|---|---|
| pared | 6041 ms | 6037 | 6235 | 6594 | 7423 |
| statehash | 58e909a7 | fd0cdf65 | 0a64f386 | 7caf1f73 | 0a64f386 |

Casi toda la ganancia del adelanto esta en el adelanto **pequeno**: 256 cuesta un 3 % sobre 8192 y
0 cuesta un 23 %. Y 256 da en PD el MISMO estado que 0.

### Y el oraculo no estaba donde se creia

De paso se midio contra Lockstep de verdad, con la misma parada:

| | Lockstep | Threaded L=0 |
|---|---|---|
| Perfect Dark 1793 swaps | `14995cfadedc7f38` (54,1 s) | `0a64f3863fd236b1` |
| SM64 400 swaps | `b5f10ec436221af5` | `b6f551242339420c` |

O sea **L=0 no compra fidelidad**, solo lentitud: sigue sin ser el estado de Lockstep. La igualdad
que se apunto en (f) era con parada por `MAXINSN` y no se sostiene con parada por swaps. Queda
pendiente (y aparte) por que Threaded no llega a Lockstep ni con el adelanto a cero.

### Decision

`KESTREL_SPLEAD=auto` pasa de **8192 a 256**. Reproducible en SM64 12/12, DK64 4/4 y PD 3/3, por
un 3 % de pared. Un defecto que no repite no vale nada: cualquier medida A/B hecha con 8192 sobre
SM64 estaba comparando contra ruido de estado, no solo de reloj.

## 2026-09-24 (h) -- Al bajar el adelanto, la tanda del RSP se queda corta: 1024 -> 4096

Consecuencia directa de (g). El barrido que fijo la tanda en 1024 (`KESTREL_RSPTANDA`, cada cuantas
instrucciones publica `Rsp::step` el reloj del RSP a la barrera del SP) se hizo con el adelanto de
la CPU en 8192. Con el adelanto en 256 ese barrido ya no vale, asi que se rehizo.

El optimo se movio **arriba**, y tiene sentido: cuanto menos adelanto tiene la CPU, mas veces se
para en la barrera, y publicar el reloj del RSP mas a menudo no la desbloquea antes -- lo que la
desbloquea es que el RSP AVANCE --, solo anade vueltas de contabilidad al bucle del RSP.

Parejas intercaladas, rangos de 3-4 corridas, **mismo `[statehash]` en todos los valores**:

| juego | 1024 | 2048 | 4096 | 8192 |
|---|---|---|---|---|
| SM64, 400 swaps | 7440-7595 | 7333-7374 | 7254-7359 | 7265-7277 |
| Perfect Dark en juego | 6206-6311 | 6202-6331 | 6191-6212 | 6191-6229 |
| DK64, 400 swaps | 4751-4763 | 4769-4792 | 4772-4790 | 4767-4793 |

SM64 -2,5 %, PD -1,5 %, DK64 plano. 4096 y 8192 empatan; se coge **4096** por dejar margen de grano.

Detalle que conviene anotar: el statehash ya **no depende** de la tanda en ninguno de los tres
juegos. Antes si dependia (era una de las fugas apuntadas en (f)), y deja de hacerlo por el mismo
motivo que (g) -- con el adelanto corto la CPU no puede escribir RDRAM tan lejos en el futuro del
RSP, asi que el grano con que el RSP mira el reloj deja de decidir lo que el RSP se lleva.

## 2026-09-24 (i) -- La barrera de escritura: media fuga cerrada, el adelanto sube de 256 a 512

### El coste que se buscaba

Antes de tocar nada, perfil de anfitrion con `KESTREL_HOSTPROF` sobre Perfect Dark en juego
(1793 swaps, threaded+JIT+Parallel-RDP), atribuyendo tambien el codigo JIT y el externo:

- hilo del RSP: **44,8 % dentro de `spReadSync`**, esperando a que la CPU llegue a su instante.
- hilo de la CPU: **~27 %** entre `spBarrierWait` y sus atomicos.
- la cita del DMA tiene **1731 ops de invitado** de hueco de media (`[sprdv sitios]`).

O sea que los dos hilos **se turnan**, no se solapan. El del RDP si solapa (ocupacion 15 %).

### Por donde ve el RSP a la CPU

Por RDRAM y por DMEM/IMEM, y por nada mas: su bus no llega a otro sitio y los registros
(SP_STATUS, DPC) ya van fechados por sus diarios. Y una escritura de la CPU **no llega a RDRAM
cuando el invitado la ejecuta**: un store cacheado se queda en la cache-D y solo baja en
`CPU::dcFlush` (vuelco de linea sucia) o por el camino no cacheado (`CPU::ramUncached`).

Asi que la cita no hace falta por instruccion: hace falta en esos sitios. `Memory::cpuRamWrBarrier`
para ahi al hilo de la CPU hasta que el reloj del RSP alcanza el instante de la CPU **con adelanto
cero**, y entre medias la deja correr con el adelanto normal. Sin abrazo mortal: la CPU solo
espera cuando va por delante y el RSP solo espera cuando va por detras. `KESTREL_WRBARRIER=0` la
apaga; telemetria en `[wrbar]`. Es barata: **3479 esperas y 5 ms dormidos** por corrida de SM64,
0 renuncias.

De paso, `Rsp::step` pedia cita en el sitio 3 (escritura de DPC) **sin publicar antes su reloj**,
al reves que los otros cinco sitios. Con la barrera de escritura eso es un abrazo que solo se
deshace por el salvavidas de pared, o sea perdiendo fidelidad. Arreglado.

### Lo que compra, medido

A/B con el **mismo binario**, corridas intercaladas, viejo (`SPLEAD=256`, sin barrera) contra
nuevo (`SPLEAD=512`, con barrera):

| juego | viejo | nuevo | statehash |
|---|---|---|---|
| SM64, 400 swaps | 6,97-7,09 s | **6,80-6,96** | cambia, repite 16/16 |
| Perfect Dark en juego | 5,85-5,94 s | **5,68-5,74** | **el mismo que antes** |
| DK64, 400 swaps | 4,49-4,50 s | **4,36-4,39** | **el mismo que antes** |

Entre **-2,5 % y -3 %**. En PD y DK64 el cambio no toca la conducta en absoluto: mismo estado
final, menos pared.

### Lo que NO compra, y conviene no adornarlo

La barrera cierra **media** fuga. Por encima de 512 el adelanto sigue sin repetir. Barrido honesto
en SM64 (400 swaps, 8-16 corridas por valor, con la barrera puesta):

| adelanto | 512 | 1024 | 2048 | 4096 |
|---|---|---|---|---|
| statehashes | **16/16 uno** | 8/2 | 10/2 | 7/3 |

Primero se apunto "4096 reproducible, 4/4". Con 13 corridas salieron **tres** hashes distintos:
la muestra corta mentia. Descartado que la causa sea el grano del RSP (con `KESTREL_RSPTANDA=64`
filtra igual) y descartado que sea DMEM (extender ahi la barrera no limpio 1024 ni 4096). Los dos
hashes de cada valor comparten los **28 bits bajos**, o sea que se mueve un campo, no el estado
entero. Con 0 plazos del RDP vencidos y 0 renuncias en las tres escotillas contadas, la fuga que
queda no es ninguna de las conocidas. Es la misma pregunta abierta que (g).

### Lo estructural

Mientras la exactitud obligue a que la CPU **llegue** al instante del RSP, ese trabajo es serie:
el turnarse no es overhead, es la forma del problema. El hueco de 1731 ops de la cita del DMA es
trabajo de CPU que tiene que estar hecho antes de que el RSP lea. Lo que queda por ganar sale de
**emular mas barato** (calidad del JIT), no de sincronizar mejor.

### Decision

`KESTREL_SPLEAD=auto` pasa de **256 a 512**, barrera de escritura **encendida** de fabrica.

## 2026-09-24 (j) -- Un plazo armado a mitad de cadena: el dynarec no lo veia, y por eso el estado final de SM64 salia distinto entre corridas del MISMO binario

**Sintoma.** Con el adelanto de fabrica (`KESTREL_SPLEAD=512`, ver (i)) SM64 a 400
intercambios daba TRES estados finales distintos en ocho corridas del mismo ejecutable
(`aef8faa47154aa4a` x5, `1389d35cf154aa4a` x2, `9357703a9e498081` x1). No es el tope de
instrucciones cortando a mitad de cadena: dos de los tres difieren tambien en la mitad
baja del hash, o sea trayectoria distinta de verdad.

**Donde estaba.** El permiso de la cadena enlazada (`jitGuard`, ver `jitReenterProceed`)
se calcula UNA vez y luego el prologo en linea lo descuenta bloque a bloque sin volver a
preguntar. Ese permiso ya contaba los plazos que habia EN ESE MOMENTO — `rcpDueIn` entra
en el mismo cupo que el plazo del SI — pero un plazo que ARMA EL OTRO HILO mientras la
cadena corre no lo ve nadie hasta que el permiso se agota. Y cuanto dura el permiso lo
recorta `Memory::rcpPace`, que lee el reloj VIVO del RSP: host-dependiente. Resultado:
`MI_SP` se entrega en una instruccion que depende de como fueron de rapidos los hilos.

Medido con `KESTREL_IRQTRACE=4000`, dos corridas que acaban en estados distintos: las
6566 subidas de interrupcion son las MISMAS salvo un punado de `SP`, y ahi el instante de
invitado baila 1-34 ops (`SP #109 at=120840810` contra `at=120840776`).

La prueba que lo senalo: `KESTREL_JIT_CHAIN=1` (romper la cadena en cada bloque, con lo
que el driver vuelve a mirar los plazos cada vez) da UN solo estado, 6/6 con adelanto 1024
y 3/3 con 8192 — o sea no es "la CPU va mas lenta y el adelanto no se usa", porque los dos
adelantos dan hashes distintos entre si.

**Arreglo.** `CPU::jitPendSeen` guarda el mapa de plazos del RCP (`Memory::rcpPend`,
bits 0 fin de SP / 1 fin de RDP / 4 escritura DPC en el diario — los otros dos los escribe
el hilo de CPU y no pueden cambiar a mitad de cadena) con el que se calculo el permiso, y
el camino rapido del prologo lo compara con el vivo: si no coinciden, la cadena vuelve al
trampolin y el permiso se recalcula con el plazo nuevo dentro. El mapa se lee ANTES de
`rcpDueIn`, no despues, para que una carrera entre las dos lecturas deje el mapa VIEJO y
corte de mas en vez de de menos. Son dos instrucciones x86 y una lectura de linea
compartida por bloque. Solo se emite en Threaded con plazos; `KESTREL_DUEWATCH=0` lo quita.

**Resultado.** SM64 400 intercambios, adelanto de fabrica: **8/8 el mismo estado** con la
comprobacion puesta contra 3 estados distintos en 8 sin ella. PD en juego 4/4
`0a64f3863fd236b1` y DK64 400 intercambios 4/4 `d2417ef1c80c80e2`, los dos ya con ella.
Cuesta **~1,3 % de pared** (PD en juego, lecturas intercaladas y disjuntas: 6141-6228 ms
con, 6081-6113 sin; SM64 7200-7283 contra 7150-7191). Mismo `[statehash]` en los dos
brazos cuando el brazo sin ella no se descarrila, o sea que no cambia la semantica: cambia
DONDE se corta la cadena.

**Lo que NO arregla.** El adelanto sigue sin poder subir. Con la comprobacion puesta,
adelanto 768 se parte (5/6 + 1) y 1024 se parte (dos estados, 6 corridas), aunque 1024
valdria **-2,6 %** de pared en PD. La razon es otra y es estructural: con adelanto L la
CPU puede haberse PASADO del instante en que el RSP lee, y por cuanto depende del
anfitrion. La barrera obliga a la CPU a LLEGAR, no a no haberse pasado. 512 se queda.

**Descartado y medido plano, para que no se vuelva a intentar:**
- `KESTREL_RSPTANDAW` (acortar el grano con que el RSP publica su reloj MIENTRAS la CPU
  espera en la barrera): pared 6037-6316 contra 6081-6176 ms y las vueltas de la barrera
  iguales (111,9 M / 112,7 M / 115,2 M para 0/256/64). La CPU no espera al grano, espera a
  que el RSP AVANCE. Revertido.
- `KESTREL_IDLEPACE=0` (quitar el recorte del regulador dentro de `jitIdleSkip`, que era
  el primer sospechoso por leer el reloj vivo del RSP): sigue partiendose a 1024. Se queda
  como palanca de A/B.
- `KESTREL_CPUIDLE=0` (apagar el cobro en bloque del hilo ocioso entero): igual, dos
  estados.

## 2026-09-24 (k) -- La barrera de escritura tambien para las transferencias, y donde esta AHORA el palo largo

Quedaba un hueco por donde el hilo de CPU podia ensenarle al RSP su propio futuro: la barrera
`Memory::cpuRamWrBarrier` solo la llamaban TRES sitios, los tres en `src/cpu/cpu.cpp` (vaciado
de D-cache, stores a DMEM/IMEM, escritura no cacheada). Pero la CPU escribe RDRAM por dos vias
mas, y las dos corren en su hilo:

- `Memory::piDma` en el sentido cartucho -> RDRAM y guardado -> RDRAM. Es la fuente de los datos
  NUEVOS que luego lee el RSP (microcodigo, listas, texturas): justo lo que no debe aparecer
  antes de tiempo.
- `Memory::siFinish` en el sentido PIF -> RDRAM.

Puestas las dos barreras (`KESTREL_DMABARRIER=0` las quita, para A/B). Es la misma semantica que
la de los stores, asi que se queda; pero la medida hay que contarla como es:

**PLANA.** SM64 400 intercambios, adelanto 512: 8/8 `aef8faa47154aa4a` con la barrera y 6/6 sin
ella. Perfect Dark en juego: 4/4 `0a64f3863fd236b1`, pared 6126-6278 ms contra 6141-6228 de la
medida anterior = empate. DK64: 4/4 `d2417ef1c80c80e2` con y sin.

**Y NO desbloquea subir el adelanto,** que era la hipotesis. Con la barrera puesta, adelanto
1024 en SM64 da DOS estados en 8 corridas (`17c49bf696bf7680` x6, `b85a5f3216bf7680` x2), y sin
ella da los mismos dos en 4. O sea: el adelanto sigue siendo la tolerancia, y la tolerancia es
lo que se ve. Una primera tanda de 6 corridas que salio 6/6 a 1024 fue CASUALIDAD -- anotado
aqui para no volver a creersela: con dos estados posibles, seis corridas iguales no prueban nada.

### Donde esta el palo largo ahora (Perfect Dark en juego, `KESTREL_HEARTBEAT=1`)

```
[block] pared 5.89 s | cpuWait 9.3% (freno 0.0% barSP 0.6% barDP 8.1%)
        | rsp ocupado 92.1% aparcado 0.5% | rdp ocupado 15.1%
        | CPU real: cpu 99.6% rsp 95.4% rdp 50.3%
```

El hilo del RSP esta ocupado el **92,1 %** de la pared. El hilo de CPU se bloquea el 9,3 %, y de
eso 8,1 puntos son la barrera del RDP, no la del SP (0,6 %). Conclusion dura: **la sincronia ya
no es el techo en Perfect Dark**. Aunque el adelanto pudiera subir a infinito sin perder
determinismo, el premio maximo es ese ~9 %, y medido en pared el salto de 512 a 1024 vale 2,3 %
(6126-6278 -> 6007-6023 ms). Lo que manda es lo que cuesta EMULAR el RSP.

Lo que sigue, por tanto, no es mas sincronia: es el coste del hilo del RSP (perfil de anfitrion
sobre Perfect Dark, que es el caso pesado; el perfil del RSP que hay en `docs/GAPS.md` es de
SM64, donde ese hilo iba al 65 % y no al 92 %).

## 2026-09-24 (l) -- CORRECCION: el adelanto 512 TAMPOCO es reproducible, y donde se va el tiempo de verdad

**Correccion de STATUS (j).** Alli se apunto que con `KESTREL_DUEWATCH` el adelanto 512 daba 8/8
el mismo statehash en SM64. Con 12 corridas sale **8 x `aef8faa47154aa4a` + 4 x
`1389d35cf154aa4a`**: dos estados, no uno. Ocho corridas iguales con dos estados posibles no
prueban nada, y esto es la segunda vez en el dia que esa trampa cuela (la otra, el 6/6 a 1024 de
STATUS (k)). Regla para el futuro: **una afirmacion de determinismo pide 12 corridas minimo, y
si el barrido dice que un valor se parte, el de al lado tambien se parte hasta que se demuestre
lo contrario.**

Lo que sigue siendo cierto de (j) es el arreglo en si -- el prologo en linea no veia un plazo
armado a mitad de cadena, y ahora lo ve -- y que quita la mayor parte de la varianza (de tres
estados a dos). Lo que NO es cierto es que la cierre. La causa que queda es la de siempre y esta
descrita en `CLAUDE.md`: con adelanto L la CPU puede haberse PASADO del instante en que el RSP
lee, y por cuanto se pasa depende del anfitrion. Solo L=0 es reproducible, y cuesta +23 %.

### Siesta de la cita del RSP: MEDIDA PLANA

Hipotesis: el hilo del RSP gira 382 M de vueltas por corrida en `spReadSync` -- 167 M de ellas en
el sitio del sondeo de DPC, que espera **11 150 ops de invitado de media** (~117 us) -- y ese giro
golpea lineas que el hilo de CPU, que es quien tiene que avanzar, esta reescribiendo. Puesto
`KESTREL_RDVSLEEP=<ops>`: pasado ese hueco el RSP apunta su instante en `Memory::rspWaitAt`,
duerme en su propio condvar, y el hilo de CPU lo despierta al pasar por el (`rspWakeIfDue`, una
lectura relajada por bloque cuando no hay nadie dormido).

Funciona y el invitado sale identico (statehash igual en los cuatro juegos), pero **no compra
pared**. Dos rondas intercaladas de min-de-4, PD en juego: ronda 1 `0` 6090 ms contra `2048`
6089; ronda 2 6095 contra 6061. SM64 min-de-3: 7288/7300 contra 7261/7280. DK64: 4745/4765 contra
4765/4763. Queda **apagada de fabrica** (`0`) y documentada, no como mejora.

Primer intento fallido, anotado porque es facil repetirlo: la siesta estaba DETRAS del portillo
del yield (`KESTREL_RDVYIELD`, 1 de cada 65536 vueltas), asi que una espera de 17 000 vueltas no
llegaba a ella nunca y la medida salia plana por no ejecutarse. Ahora va con cadencia propia
(1 de cada 1024).

### El reparto real del anfitrion (perfiles de los dos hilos, Perfect Dark en juego)

Hilo del RSP (1253 muestras, `KESTREL_HOSTPROF_WHO=rsp`):

| % | donde |
|---|---|
| 46,29 % | `spReadSync` -- esperando a que la CPU llegue |
| 18,0 % | codigo emitido (JIT del RSP) |
| 3,27 % | `cartNow` (dentro de la cita) |
| 2,55 % | `Rsp::publishExact` |
| resto | atomicas, mmio, `spDmaLogPush`, `Rsp::exec` 0,72 % |

Hilo de CPU (1232 muestras):

| % | donde |
|---|---|
| 26,5 % | codigo emitido (JIT de la CPU) |
| ~28 % | `Memory::spBarrierWait` + sus atomicas + `dpSpinUntil` |
| 2,92 % | `CPU::jitTryBlock` (compilar) |
| 2,19 % | `CPU::dcMiss` |

O sea: los dos hilos se pasan casi un tercio de su tiempo esperandose. **Pero eso NO es el
techo**, y hay una medida vieja que lo dice: con el adelanto a 65536 -- casi desacoplados -- la
pared solo baja un 4 %. Lo que cuesta es emular, no citarse.

### Velocidad real medida hoy (tiempo de invitado / pared)

| juego | campos | invitado | pared | ratio |
|---|---|---|---|---|
| Perfect Dark PAL, en juego | 332 | 6,64 s | 5,89 s | **1,13x** |
| SM64 (400 intercambios) | 941 | 15,70 s | 7,02 s | **2,24x** |
| DK64 (400 intercambios) | 977 | 16,30 s | 4,42 s | **2,70x** |

Los tres por encima del tiempo real en este anfitrion (i7-870 de 2009). El caso apretado es
Perfect Dark en juego, que es justo el que el usuario mira.

## 2026-09-24 (m) -- PGO: el primer -7 % que no sale de tocar la sincronizacion

La entrada (l) cierra el frente de la cita: los dos hilos se esperan mucho, pero desacoplarlos
del todo vale un 4 %. El techo es lo que cuesta EMULAR. Asi que por primera vez se mira el
anfitrion y no el invitado.

**Compilacion guiada por perfil (PGO).** Se instrumenta el binario (`-fprofile-generate`), se
corren los tres juegos, se fusiona el perfil (`llvm-profdata merge`) y se recompila con
`-fprofile-use`. El compilador deja de adivinar que rama es la caliente: la pone en linea, se
lleva la fria lejos, hace inline solo de lo que se ejecuta y junta las funciones calientes en
las mismas paginas.

Aqui pega fuerte porque la mitad del tiempo del anfitrion se va en codigo lleno de saltos
impredecibles -- despachador del JIT, ayudantes de memoria, la cita CPU<->RSP --, que es
justo donde un compilador a ciegas coloca mal.

**Medida (min de 4, intercalado A/B en la misma tanda):**

| juego | sin PGO | con PGO | |
|---|---|---|---|
| PD PAL, en juego (1793 swaps) | 6409 ms | 5956 ms | **-7,1 %** |
| SM64 (400 swaps) | 7318 ms | 6688 ms | **-8,6 %** |
| DK64 (400 swaps) | 4981 ms | 4774 ms | **-4,2 %** |

Las propias puertas bajan: `gate_all` 760 -> **720 s**, `gate_prdp` 378 -> **362 s**.

**No cambia el invitado.** El statehash sale identico en los tres (PD `0a64f3863fd236b1`,
DK64 `d2417ef1c80c80e2`, SM64 sus dos estados conocidos de (l)). `gate_all` RC=0 con
systemtest 0/3721 Timing 0/2 Cycle 0/6 en los diez modos y krom regress=0; `gate_prdp` RC=0
regress=0 improve=0 new=0. Es colocacion de codigo del ANFITRION, nada mas.

**No hace falta un perfil por juego.** DK64 aporto muy poco al perfil y aun asi gana 4,2 %:
lo caliente es el codigo compartido. Un perfil de PD solo ya serviria.

**Como se usa.** `KESTREL_PGO=gen|use` en cmake; `release.sh` pone `use` SOLO si existe
`pgo/kestrel.profdata` (commiteado, 445 KB), asi que un arbol sin el fichero compila como
siempre. `sh scripts/pgo.sh` rehace el perfil con el lote de tres juegos.

**Captura jugando** (idea del usuario, y es la buena): `sh scripts/pgo.sh --capture "<rom>"`
construye el instrumentado y lo lanza con `--pgo-capture`; se juega un nivel de verdad, se
sale normal y el `.profraw` cae en `pgo/raw/` nombrado con la ROM. `--merge` fusiona lo que
haya sin volver a correr nada, y varias capturas se suman. El contador se pone a cero tras
cargar la ROM para que el arranque no ensucie el perfil.

Coste de la instrumentacion, medido: **1,24x** mas lento (PD en juego 7377 contra 5951 ms),
o sea 0,90x tiempo real en el juego mas apretado y de sobra en los otros dos. Se juega bien
para capturar; ese binario NO se distribuye.

**Lo que NO esta**: AutoFDO (muestrear el binario normal, coste cero) pide muestreo por
hardware -- LBR / Intel PT -- y una cadena de herramientas que en Windows no existe; el
muestreador propio (`KESTREL_HOSTPROF`) va a 1 ms y sin pila de llamadas, demasiado grueso
para alimentarlo. Anotado como via, no como disponible.

## 2026-09-24 (n) -- capturar el perfil JUGANDO, desde la interfaz

Idea del usuario: el perfil bueno es el del juego de verdad, no el de una tanda de 400
campos; y pedirselo a la gente por linea de ordenes es pedir que no lo haga nunca. Asi que la
captura es ahora una casilla mas.

**Opcion `pgocap`** ("Grabar perfil de compilacion (PGO)", grupo de depuracion), en el
lanzador y en el menu de la ventana -- una sola definicion, `tools/launcher/options.py`, de la
que `src/ui/optdefs.cpp` se genera con `python tools/gen_optdefs.py`.

No es una variable de entorno, porque la instrumentacion se decide al COMPILAR: grabar perfil
significa lanzar OTRO ejecutable.

- `tools/launcher/kestrel_launcher.py`: `pgo_exe()` busca `build-pgogen/kestrel64.exe` (arbol
  de desarrollo) o `kestrel64-pgo.exe` al lado del lanzador (instalado); `_launch` cambia el
  ejecutable Y la carpeta de trabajo a la raiz del proyecto.
- `src/ui/menu_win32.cpp`: lo mismo en el relanzado desde la ventana (`relaunchNow`), con
  `lpCurrentDirectory` puesto por primera vez.
- `src/ui/profile.cpp` y `options.py:to_env`: la casilla anade `--pgo-capture` a la linea de
  ordenes.

La carpeta de trabajo importa: el tiempo de ejecucion de clang escribe `pgo/raw/<rom>.profraw`
con ruta RELATIVA, y ahi es donde mira `sh scripts/pgo.sh --merge`.

Si el binario instrumentado no esta compilado, la casilla avisa de como hacerlo
(`sh scripts/pgo.sh --capture "<rom>"` o `cmake -DKESTREL_PGO=gen`) y se apaga sola en vez de
lanzar el normal y dejar creer que se grabo algo. El paquete no lo trae: va 1,24x mas lento.

Comprobado: `--pgo-capture` con SM64 deja `pgo/raw/Super-Mario-64--USA--<pid>.profraw` y el
statehash del binario instrumentado sigue siendo el mismo que el del normal.

## 2026-09-24 (o) -- el VI no descuadra nada, y los mandos ya se leen cuando toca

Dos preguntas del usuario, las dos contestadas con medidas y no con teoria.

**"No puede venir algun problema de sincronia del VI?"** No. `KESTREL_VITICKS` (4 / 16 / 64)
solo trocea el bucle del ANFITRION; no mueve ni un instante de invitado. Comprobado con PD:
la lista `[irq]` de instantes de invitado (1466 lineas: VI, AI, SP, PI) sale BYTE A BYTE
identica con los tres valores, el md5 del framebuffer a los 60 intercambios es el mismo y
`[frames]` tambien. La razon es de construccion: `viTick` se llama desde DENTRO de `stepCpu`
en la instruccion exacta del cruce de la linea de VI_INTR, y `VI_V_CURRENT` se deriva del
MISMO contador (`viFieldInsns`) que dispara la interrupcion. Lo unico que se mueve con
VITICKS es donde PARA la corrida (statehash final, +-1 lectura de mando), que es efecto de
recorte, no de sincronia.

**"Los mandos se leian una vez al final de cada frame?"** Ya no, y hace tiempo. El joybus se
ejecuta DENTRO de la DMA de lectura PIF->RDRAM (`pifProcessJoybus`, llamada desde `siDma`),
con su plazo de reloj de invitado (`siDoneAt`), y la entrega mas el MI_SI ocurren en
`siFinish`. La DMA de escritura solo deposita el bloque y consume el bit 0 del byte de
control 0x3F. O sea: se lee cuando el JUEGO lo pide, no una vez por campo. Medido en PD: 322
lecturas de mando en 1793 campos. `KESTREL_SIINSTANT=1` recupera el comportamiento
instantaneo de antes, solo para bisecar.

Quien espera a quien, medido (PD, hilo a hilo): el RSP NUNCA espera al RDP (0,0%); ~95% de
las muestras del hilo del RSP estan en `spReadSync`, o sea el RSP va POR DELANTE y espera a
la CPU -- espera gratis, no cuesta pared. La CPU espera 13,3% en la barrera del DP, pero
`KESTREL_DPBARRIER=0` no da pared (5980/5926 vs 6057/5901 ms, mismo statehash): el cuello
esta en el HILO DE CPU, que va al 100% de un nucleo. Ahi es donde hay que seguir apretando.

## 2026-09-24 (p) -- LTO monolitico contra thin: EMPATE, se queda thin

Ultimo hueco sin medir de la linea de compilacion. Nueva opcion `KESTREL_LTO`
(`thin` de fabrica | `full` | `off`) para poder hacer el A/B sin editar el CMakeLists.

Arbol `build-lto-full` con la MISMA configuracion que el distribuible (PRDP + static + PGO),
solo cambia `-flto=thin` por `-flto`. Parejas intercaladas para que la deriva termica no se
lleve a uno de los dos.

PD (ranura 0, `MAXFLIPS=1793`), descartada la primera corrida de cada exe (paginacion en
frio): thin 5664/5850/5898/5918/5925/5946/6063 -> mediana **5918 ms**; full
5626/5860/5892/5892/5961/6111 -> mediana **5892 ms**. SM64 (400 intercambios): thin
6945/7020/7033, full 6955/6960/7164. Diferencia **0,4 %** en PD y **0,3 %** en SM64, o sea
dentro del ruido de la maquina (~1,5 %). Statehash identico en todo (PD
`0a64f3863fd236b1`; en SM64 la alternancia conocida sale igual en los dos binarios, asi que
no es del LTO).

Enlazar cuesta mas con full y no paga: **se queda thin**. La opcion se conserva porque el
A/B habra que repetirlo cuando cambie clang o cuando el reparto de coste se mueva de sitio.

## 2026-09-24 (q) -- El latido mentia: la barrera del SP no costaba 0,6 % sino 18 %

Perfil de anfitrion del hilo de CPU en PD (partida, 1793 intercambios), con el JIT y PGO de
hoy: **75 % de las muestras dentro de la imagen caen en `Memory::rcpRetire`** (31,7 % del
total; el codigo emitido por el JIT es otro 24,7 % y `jitTryBlock` un 3,6 %). Eso no cuadraba
con el latido, que daba `barSP 0,6 %`.

No cuadraba porque el latido **solo cronometraba el sueno** de `spBarrierWait`, no su giro. Y
el giro es lo que hay: `[barspin] 767 k llamadas, 103 M vueltas, 134 vueltas/llamada`. Con el
giro cronometrado (dos lecturas de reloj por llamada que gire, ~800 k por corrida):

```
antes:  cpuWait 14.1% (barSP  0.6%  barDP 12.4%)
ahora:  cpuWait 31.1% (barSP 17.9%  barDP 12.4%)
```

Contadores nuevos `[retire]` (2,9 M llamadas por corrida, 16,5 % salen por el camino corto):
la llamada en si no es el coste -- son 540 k/s --, el coste es lo que se espera dentro.

Y el otro lado: perfil del hilo del RSP, **77,8 % de lo que cae dentro de la imagen esta en
`spReadSync`** (48 % del hilo), esperando a que la CPU llegue a su instante. Los dos hilos se
esperan: CPU 31 % y RSP 48 %.

**El adelanto no es la causa.** Barrido `KESTREL_SPLEAD` 512 / 1024 / 2048 / 4096 en PD, dos
corridas cada uno: 5686-5953 / 5775-5825 / 5687-5699 / 5582-5647 ms, y `barSP` se queda en
17-18 % en los cuatro. O sea que multiplicar por 8 el adelanto ni quita la espera ni da pared
(y cambia el statehash, porque cambia el intercalado -- determinista dentro de cada valor).
Lo que serializa no es el tope conservador: es la dependencia de datos real entre los dos.

Trabajo real de cada hilo, descontadas las esperas: CPU ~69 % de la pared, RSP ~44 %. El
siguiente sitio donde hay algo que ganar es el coste de emular, no el reparto.

## 2026-09-24 (r) -- Auditoria A-D de sincronizacion: el bloque del JIT ya no se traga un plazo recien armado

Repaso pedido punto por punto sobre los cuatro frentes de sincronizacion: bloques del JIT
contra `cartNow()`, sondeo de la CPU sobre el RSP, barreras de escritura a RDRAM y publicacion
de las interrupciones del MI. Dos agujeros reales, dos confirmaciones de que no habia nada que
tocar. Lo de fondo es siempre la misma frontera: **un bloque compilado no muestrea nada por
dentro**, asi que cualquier cosa que nazca a mitad de bloque se ve tarde.

### (A) Salida inmediata del bloque cuando el acceso ARMA algo -- ARREGLADO

El permiso de la cadena ya estaba bien acotado (borde del timer, `eventDueIn`, `rcpDueIn`,
`jitOpsBudget`, `rcpPace`) y el ayudante lento de memoria ya fechaba bien el acceso MMIO (el
prologo suma las ops del bloque a `jitPending` antes de la llamada). El hueco estaba en otro
sitio: `*jitGuardPtr = 0` corta la **cadena** -- lo mira el prologo del bloque SIGUIENTE -- y
no el bloque en curso. O sea que un plazo armado a mitad de bloque (`VI_INTR`, `AI_DACRATE`,
un tramo corto de RDP por `DPC_END`, el DMA del SI/PI, el arranque del SP) podia vencer dentro
de las ops que le quedaban al bloque, y ahi no mira nadie: el conductor no vuelve a mirar
plazos ni interrupciones hasta el final. El interprete, en cambio, lo ve en la instruccion
siguiente.

El disparo es un sello, `Memory::armEpoch`, que sube `Memory::jitCancelChain()` -- la funcion
por la que pasan ahora los nueve sitios que antes escribian `*jitGuardPtr = 0` a pelo, mas la
escritura de `MI_MASK` y el `clearIntr(MI_DP)` de `MI_MODE`, que no arman plazo pero cambian lo
que se VE de una interrupcion ya pendiente. `CPU::jitMemOp` lee el sello antes y despues del
acceso y, si cambio, devuelve **2**; el codigo emitido compara `al` y salta a un stub que sale
del bloque contando esa op como retirada y sin bandera de control, o sea que el conductor
avanza `pc` y acto seguido remata SI/PI/VI, `rcpRetire` y el muestreo de interrupcion **en la
instruccion exacta**, igual que el interprete. Nada que deshacer del interlock: la op se
completo.

Detalles que importan:
- Vale para **cargas** tambien, no solo para stores: leer un registro DPC aplica el diario del
  RSP (`dpLogApply`) y eso puede armar el fin de tramo del RDP. La instantanea del cache de
  registros del stub de la carga se toma DESPUES de `forget(rt)`, que si no el volcado pisaria
  con la copia vieja el valor que acaba de escribir el ayudante.
- Solo paga la **ruta lenta**: el camino rapido de RDRAM del JIT se reune despues del `jne`.
- Con el sello no hay falsos positivos (un MMIO inocuo no paga salida) ni falsos negativos (un
  sitio que arme sube el sello). Un rango de direcciones, que fue el primer intento, tenia las
  dos cosas.
- Desde el hilo del RSP (`dpLogApply` cuando la CPU se para o cuando salta el salvavidas de
  pared) `jitCancelChain` **no** toca el sello: seria carrera y, peor, una salida de bloque
  decidida por el anfitrion.

Lo que NO cubre esto es un plazo que arme el OTRO hilo a mitad de cadena (fin de tarea del SP,
fin del RDP): eso es lo que ya mira `KESTREL_DUEWATCH` en el prologo, ver (j).

### (A, lado RSP) -- ya estaba bien

`Rsp::jitCop0` pasa MFC0/MTC0 por el interprete con el reloj exacto de esa instruccion y
devuelve true (cortar el bloque) cuando hay `halt` o cambia la generacion de IMEM. Cada
escritura de DPC/DMA/SP_STATUS hace su `spReadSync` o su apunte al diario en linea. No hay
rafaga que se trague un instante.

### (B) Sondeo de la CPU sobre `SP_STATUS` -- no hacia falta tocar nada

Los bloques terminan en el salto, asi que un bucle de sondeo compilado es un bloque que se
enlaza consigo mismo, y el **permiso** de esa cadena ya incluye `rcpDueIn()`: cuando el plazo
del SP se acerca, el permiso lo recorta y se vuelve al conductor. La lectura de `SP_STATUS`
aplica antes el diario del RSP, y HALT/BROKE se hacen visibles en `spDoneAt` por `rcpRetire`.
El arreglo de (A) ademas garantiza que se vuelve a muestrear justo despues de cualquier
escritura de control. El hilo del RSP progresa en `spReadSync` mientras tanto: la CPU no lo
bloquea por girar.

### (C) Barreras de escritura CPU -> RDRAM -- dos huecos cerrados, uno de lectura tambien

Repasadas TODAS las vias por las que el hilo de CPU deja bytes donde el RSP mira:
- `dcFlush` (unica via por la que un store cacheado llega a RDRAM) -- ya cubierta.
- `ramUncached` (RDRAM sin cachear + DMEM/IMEM) -- ya cubierta.
- PI DMA -> RDRAM y SI PIF -> RDRAM -- ya cubiertas (`KESTREL_DMABARRIER`).
- **`Memory::wordStoreQuirk`**: SB/SH/SD a DMEM/IMEM. Esta rareza NO pasa por `ramUncached`, o
  sea que se colaba una escritura de la CPU en la memoria que el RSP esta leyendo ahora mismo.
  CERRADO.
- **`Memory::miRepeatStore`**: la difusion a RDRAM del modo repeat del MI escribe RDRAM de
  verdad desde el hilo de CPU. CERRADO, misma cita que un volcado de linea sucia.
- **`SP_SEMAPHORE`**: es el unico registro del RCP cuya LECTURA tiene efecto (devuelve el valor
  y deja 1), o sea el cerrojo entre CPU y RSP. Quien se lo lleva lo decide en que instante lee
  cada uno, y sin cita eso lo decidia el anfitrion. Ahora `Rsp::mfc0` le da la misma cita de
  tiempo de invitado que a `SP_STATUS`: esperar al ultimo borde de grano al que la CPU ha
  llegado y leer ahi.

Los stores del camino rapido del JIT caen en la linea de D-cache con dirty=1, asi que los cubre
`dcFlush`: no hay hueco por ahi.

### (D) `rcpRetire` y las interrupciones del MI -- verificado, sin cambios

En Threaded cada fin de tarea/tramo arma su plazo (`spEndArm`/`dpEndArm`) y **solo la CPU**
publica, dentro de `rcpRetire`. Las dos unicas llamadas a `raiseIntr(MI_SP)` fuera de ahi son
el camino no diferido de Lockstep y el de depuracion `KESTREL_RSPBUDGET`. `raiseIntr` usa
`fetch_or(release)`, `clearIntr` `fetch_and(acq_rel)` y los lectores carga seq_cst; `mi_mask`
es solo del hilo de CPU. Ningun `MI_SP`/`MI_DP` puede subir en hora de anfitrion.

### Medidas

- **Puertas**: `gate_all` RC=0 dos veces, con la version de rango (12m32s) y con la del sello
  (12m10s). Los diez modos con `systemtest Base:0/3721 Timing:0/2 Cycle:0/6`, sm64
  `d35bd8aa9b13d459ce9332c07a79a53a` en todos, krom 371/371 `mean_exact=88.71
  mean_close=92.08` con **regress=0 improve=0 new=0**.
- **Pared**: A/B intercalado, minimo de 4, `bench --mode threaded-jit --bench-flips 400`. Ronda
  1 base SM64 10,99 s / DK64 10,73 contra nuevo 10,60 / 10,47 (gana el nuevo); ronda 2 base
  10,38 / 10,37 contra nuevo 10,78 / 10,66 (gana la base). Las lecturas se cruzan y los rangos
  se solapan: **ruido, coste no medible**. El trabajo de invitado es identico (1013 campos VI
  en SM64, 977 en DK64), o sea que la salida de bloque no anade vueltas.
- **Invitado intacto**: Perfect Dark, 300 intercambios desde el arranque, `[statehash]
  34771a4b3df1e28b` con el binario nuevo y con el de HEAD. Es lo esperado: el sello adelanta
  CUANDO se mira, no cambia lo que se ve.

### Lo que esto NO arregla

SM64 a 400 intercambios, ocho corridas del binario nuevo con el adelanto de fabrica
(`KESTREL_SPLEAD=512`): **seis `2f2c588f16c4d89d` y dos `bf9ecc5296c4d89d`**. O sea que la
alternancia de (l) sigue viva y no era esto. Coherente con el diagnostico: lo que queda es la
CPU pasandose del instante en que el RSP lee, que el sello no toca. Solo `SPLEAD=0` es
reproducible.

## 2026-09-24 (s) -- De donde sale la varianza de SM64 con adelanto: el reparto diario/cita del DMA del SP

Barrido sobre SM64, 400 intercambios, ocho corridas del MISMO binario por variante, todo con
los defectos de fabrica salvo lo que dice cada fila (o sea `KESTREL_SPLEAD=512` y
`KESTREL_DPLOGLEAD` PUESTO, que es lo que lleva una corrida a mano; las puertas fijan los dos
a 0 y por eso son el oraculo):

| variante | ocho corridas |
|---|---|
| de fabrica | 6x `2f2c588f16c4d89d` / 2x `bf9ecc5296c4d89d` |
| `KESTREL_SPLEAD=0` | **8/8** `4bd7f68b8baf1907` |
| `KESTREL_DMALOG=0` | **8/8** `bc287601a798938d` |
| `KESTREL_DPLOG=0` | 6/2, LOS MISMOS dos hashes |
| `KESTREL_SPLOG=0` | 7/1, los mismos dos |
| `KESTREL_DPCFAST=0 KESTREL_DPCJUMP=0` | 6/2, los mismos dos |
| `KESTREL_DMARDV=3 KESTREL_DMASPAN=0` | 4/4, los mismos dos |

Lo que se aprende:

- **Descartados** el diario de DPC, el de SP_STATUS y el camino rapido de sondeo de
  DPC_CURRENT: los cuatro siguen partiendo y ademas dan **los mismos dos** estados, o sea que
  no mueven al invitado, solo el reparto. Con `KESTREL_DPLOG=0` no hay diario y por tanto
  tampoco adelanto de `dpLogWait`, asi que **`KESTREL_DPLOGLEAD` queda descartado** tambien:
  no es el culpable de la alternancia (y su comentario, que decia "APAGADO de fabrica", estaba
  al reves y se ha corregido).
- Solo cierran la alternancia las dos cosas que quitan la **combinacion** adelanto + diario de
  DMA: `SPLEAD=0` (sin adelanto) y `DMALOG=0` (todos los DMA por cita).

Y la pieza que lo explica: en `Memory::spDmaLogPush` la eleccion entre **diario** y **cita** no
es de invitado. El push se rinde (`return false`, camino de siempre) cuando la transferencia
pisa una imagen que el RDP pueda estar pintando, y eso se decide mirando `rcpPend & 4` y los
rangos `dpWrLo`/`dpWrHi`, que los mueve el worker del RDP **en tiempo de pared**. Medido: en
tres corridas seguidas salen 831825, 831867 y 831905 DMA apuntados, y **dos de ellas con el
mismo statehash final** -- o sea que el reparto baila SIEMPRE y solo a veces arrastra el
estado. Arrastrarlo puede, porque las dos vias no son equivalentes para la CPU: la cita para al
RSP hasta que la CPU llega, el diario no, y con `SPLEAD > 0` el estado depende de cuanto
adelanto real le queda a la CPU.

O sea que la raiz sigue siendo la de (g) -- el adelanto es infiel por definicion --, pero **la
varianza no la mete el adelanto, la mete el reparto host-dependiente que lo modula**. Camino
para cerrarlo de verdad: que la eleccion diario/cita no dependa de lo que el RDP tenga en vuelo
en hora de anfitrion (marcar las paginas y que el consumidor del FIFO consulte el diario, como
ya hace `dmaSettle` en el lado de la CPU). Mientras tanto, lo reproducible sigue siendo
`SPLEAD=0`, que es lo que fijan las puertas.

## 2026-09-29 (a) -- Coste fijo de los SYNC del RDP (PD64_pending P1) y el paseo solo-coste volvia a cobrar Z Fail

- SYNC_LOAD/PIPE/TILE cobran 25/50/33 GCLK fijos (n64brew: "stalls the RDP pipeline for
  exactly N GCLK", no espera ninguna senal, asi que un sync redundante paga entero) en
  DPC_CLOCK/PIPEBUSY/BUFBUSY y `rdpGclk`, solo con `charge`. `SoftRdp::accountStall`.
- Al verificar Thar0 salio rmse **0.988** (doc: 0.1332) ANTES y DESPUES del cambio: regresion
  vieja del paseo solo-coste (b91848b). Su atajo de FILL_RECTANGLE cobraba todos los pixeles
  como escritos, asi que "Z Fail" (+2,7 cyc/px) y "Alpha Compare" (+0,74) pagaban escrituras
  que el HW no hace. Arreglo: el paseo evalua alpha compare (color constante, una vez) y el
  test de profundidad de solo lectura (`depthPasses`, z de primitiva constante). Thar0 vuelve
  a 0.1332 exacto. Los triangulos del paseo siguen suponiendo que todo pasa (aproximacion).
- Nueva `scripts/gate_quick.sh` (~1,5 min) por cambio; `thar0` como extra que exige 0.1332.
  Completo (gate_all + gate_prdp) al cerrar fase. Politica en CLAUDE.md.

## 2026-09-30 (a) -- rdp.stats: histograma del RDP por ventana (PD64_pending P3)

- `RdpStats` en Memory, escrito solo por el paseo que cobra cada tramo y solo encendido
  (`rdp.stats.reset`); telemetria `rdp.stats`/`.reset`/`.off`, tool MCP `rdp_stats`.
- Opcodes, GCLK pixel/fill/tmem/sync, pixeles por modo y IM_RD/Z_CMP/Z_UPD, SYNC_* sin
  primitiva desde el anterior, cargas que dejan TMEM+TLUT identicas (instantanea 4,5 KB por
  carga, solo encendido), SET_OTHER_MODES/SET_COMBINE repetidos; `perFlip`.
- SM64 titulo: 186 SyncPipe/flip (~80 redundantes), 127 cargas/flip (~29 redundantes).

## 2026-09-30 (b) -- banco A/B de Perfect Dark reproducible (PD64_pending P6)

- `scripts/pdbench.py` / `pdbench.sh`: arranca PAUSADO y avanza por campos (`frame_advance`),
  warp por RAM con el `.map` de cada ROM, START contado en lecturas del joybus para saltar
  la intro, ventana de 2400 ticks del juego. Dos lockstep = misma fila exacta; threaded con
  `SPEEDMODE=hw` = lockstep. fps = contadores del propio juego; `rdp_ms_per_frame` = GCLK del
  modelo / 62,5 MHz. Tabla de siete ROMs en `docs/baselines/pd-opt.md`.
- `rdp.stats` `redundant.sync{Pipe,Load,Tile}Pure`: SYNC sin primitiva NI carga de TMEM desde
  el anterior. PD Villa: sync_pipe 291/f, 182 sin primitiva, 61 puros; sync_load 0 puros.
- Hallazgo: AA fuera en salas = -10,6 % GCLK y fps igual; el modelo da el RDP en ~54 % del
  fotograma. El modelo no cobra setup por primitiva/span (sin oraculo HW) -> anotado en GAPS.
- `rspBusyPct` > 100 %: la tarea se cobraba entera en la ventana donde acababa. Ahora
  `Memory::rspBusyNow()` suma la parte en vuelo (t0 y aparcado al empezar, publicados por el
  worker). Recordatorio: "ocupado" incluye el giro de las citas y la espera al RDP.
- `scripts/killown.sh`: `release.sh`/`pack.sh`/`pgo.sh` ya no hacen `taskkill //IM` (mataban
  las corridas de la otra sesion); solo mata exes con ruta dentro del repo.
- Puertas: `release.sh --quick`, `gate_quick.sh thar0` ALL OK (Thar0 0.1332).

## 2026-09-30 (c) -- simbolos del invitado desde un map de GNU ld (PD64_pending P5)

- `src/telemetry/symbols.{hpp,cpp}`: `--symbols <map>` / orden `sym.load`; `sym.lookup`
  addr->funcion+off o nombre->addr; `prof.cpu` y `cpu.disasm` anaden `sym`. Codigo solo si la
  direccion cae en un `.text` de entrada (static sin simbolo = `objeto.o+off`). PC fisico ->
  VA por las paginas del TLB (PD matching corre en 0x70000000) y si no KSEG0.
- Tools MCP `sym_load`, `sym_lookup`. `pdbench.py` lanza con `--symbols`.
- Puertas: `release.sh --quick`, `gate_quick.sh` ALL OK; pdbench v2-03 misma fila.

## 2026-09-30 (d) -- reparto de tiempo de invitado por ventana (PD64_pending P4)

- `rdp.stats` publica `guest`: `rdpBusyPct`, `rspRunPct`, `rspPollPct`, `cpuIdlePct`,
  `msPerFlip`, `ms`, `cpuOps` de la ventana, en tiempo de INVITADO (`cartNow`, no pared).
  `CPU::idleSkipOps` cuenta lo que `jitIdleSkip` cobra en bloque. `prof.rsp` anade `word`.
- `pdbench.py`: columna `invitado % RDP/RSP (sondeo)/CPU-ocio` y `--prof N` (top CPU con
  simbolo + top RSP a `out["prof"]`).
- Hallazgo: PD v2 en Villa esta limitado por el RSP (1,178 M instr/fotograma = el
  fotograma entero, sin sondeo; perfil plano = trabajo real del ucode). RDP 54 %.
- Puertas: `release.sh --quick`, `gate_quick.sh` ALL OK; pdbench v2-03 misma fila.

## 2026-09-30 (e) -- DPC_CLOCK libre; P2 bloqueado sin oraculo (PD64_pending P2, P7)

- `DPC_CLOCK` corre al reloj del RCP desde el arranque y no para (n64brew, RDP/Interface):
  `Memory::dpcClockNow()` = reloj de invitado del lector en ciclos de 62,5 MHz menos la base
  del ultimo borrado (bit 9 de DPC_STATUS). El RDP ya no le suma trabajo. BUF/PIPE/TMEM igual.
- P2 (coste de cargas TMEM): sin oraculo publico (n64brew, manual, Thar0 solo fill, MiSTer
  no es RDRAM real). Se queda 1 GCLK/8 B como estimacion; falta ROM + medida en consola.
- P7: FILL a 64 bits/clock y la separacion BUF/PIPE por huecos, bloqueados sin oraculo.
- Puertas: `gate_quick.sh krom thar0` ALL OK (krom regress=0, Thar0 0.1332).

## 2026-10-01 -- JIT nivel 2 cerrado; Transfer Pak (GAP 13, el ultimo P2 de accesorios)

- JIT nivel 2, pasos 4-6 (inmediatos cortos, KSU conocido por bloque, rango de `roundTail`
  por exponente), cada uno con su toggle `KESTREL_JIT_NO*`. Lockstep DK64/PD identico; SM64
  -0,7..-1,3 % por paso, DK64 plano. Cierre de fase: `gate_all` 767 s + `gate_prdp` 373 s
  RC=0.
- Transfer Pak (accesorio 3): `src/core/gbcart.hpp` (MBC1/2/3+RTC/5, `.sav`) + rama del
  joybus 0x02/0x03 en `memory.cpp` (ventanas 0x8000/0xA000/0xB000/0xC000 de libultra gbpak).
  ROM de GB por `KESTREL_TPAK_ROM1..4` o el dialogo de mandos; la carga la hace el joybus en
  el hilo de CPU al ver subir `rt::tpakGen`. Estado guardado v15 (acepta v14).
  `test/tpak_test.cpp` ALL PASS. PD con `KESTREL_PADACC=3` arranca normal; con 1 el
  statehash sigue `9b05129b`. `gate_quick lock phys` ALL OK.

## 2026-10-04 (i) -- Texturas HD (packs Rice/GLideN64), volcado y realce de texturas (GAPS #6)

- `KESTREL_TEXPACK=<carpeta>` carga packs en formato Rice/GLideN64 tal cual;
  `KESTREL_TEXDUMP=<carpeta>` vuelca cada textura con nombre de pack;
  `KESTREL_TEXFX=scale4x|cel|poster` realza las originales por algoritmo (Scale2x x2 propio,
  bandas de luma, contorno Sobel). Solo SoftRDP (`kestrel64-soft.exe`); con el exe de GPU,
  aviso `[texpack]`. Lanzador/menu: opciones `texpack`, `texfx`, `texdump`.
- Hash RiceCRC32 sobre la RDRAM vista en palabras del anfitrion, con los parametros de la
  ultima carga a esa TMEM (LOAD_TILE directo, LOAD_BLOCK por tile de dibujo + ReverseDXT) y
  CRC de paleta para CI. Comprobado: las 10 texturas del logo/titulo de SM64 tienen el nombre
  exacto de un fichero de SM64 Reloaded (10/10).
- Muestreo: pliegue del tile en continuo, escala HD/original, piramide de mips propia y
  nivel por la huella del pixel; bilineal si el juego filtra. Memo por tile + generacion de
  cargas: el hash no se calcula por pixel.
- Coste SM64 titulo 300 swaps: base 10,5-11,0 s, pack 12,1 s, `cel` 11,9 s.
- Apagado no toca nada: `release --quick` RC=0, `gate_quick krom` ALL OK (sm64 `b5521b24` x2,
  krom 371/371 regress=0). Detalle en `docs/TEXTURAS-HD.md`.

## 2026-10-04 (h) -- Filtros de imagen del presentador: FSR, Anime4K, CRT, cel, oleo (GAPS #6)

- `KESTREL_FILTER=nearest|bilinear|sharp|fsr|a4k|crt|cel|oleo`, en caliente
  (`rt::videoFilter`, menu y lanzador). Pases compute de Vulkan sobre el cuadro ya
  compuesto, antes del swapchain (`src/video/postfx.{hpp,cpp}`); salida RGBA16F del tamano
  del rectangulo util, copiada 1:1. Cualquier fallo vuelve al blit nearest.
- FSR 1.0 (EASU+RCAS, AMD, MIT) portado; Anime4K CNN x2 M (bloc97, MIT) traducido desde el
  formato mpv por `tools/gen_present_shaders.py`; sharp/CRT/cel/Kuwahara propios. SPIR-V
  embebido en `src/video/postfx_spv.inc`. Atribucion en `THIRD-PARTY.txt` (6, 7).
- Cel = Kuwahara r=1 + bandas de luma con tono conservado + Sobel a 1,5 texeles del
  invitado. Es estetica de imagen: la luz de N64 viene horneada en el color de vertice.
- `KESTREL_FXDUMP=<f.ppm>` vuelca la salida del filtro (capturar la ventana Vulkan desde
  fuera sale vacio). Las seis cadenas comprobadas en SM64 960x720.
- Coste `a4k` (el mayor): presentador 0,93 -> 3,72 ms/cuadro en RX 570, invitado igual.
- De fabrica `nearest` = blit de siempre. `release --quick` RC=0, `gate_quick` ALL OK (72 s).
  Detalle en `docs/FILTROS-IMAGEN.md`.

## 2026-10-04 (e) -- LOAD_TLUT ignoraba TL: paleta leida de los texeles (SoftRDP)

Informe de la sesion kestrel64-sdk (port nativo de PD): caras de guardias CI8 + TLUT de ~200
entradas salian como ruido arcoiris en SoftRDP y bien en parallel-rdp, mismo estado. Los
cuerpos (CI4) bien.

Raiz: el port guarda la paleta DETRAS de los texeles en el mismo bloque y la carga con
`SETTIMG 16b ancho 1` + `LOAD_TLUT` con **TL != 0** (p.ej. `f03c8c38 0678cc38`: SL=242,
TL=782, SH=483 -> fuente = ti + (782*1 + 242)*2 = ti + 2048, justo tras los 1024 texeles del
LOAD_BLOCK). LOAD_TLUT en hardware es un LOAD_TILE de una fila: la fuente es el texel
(s, TL) de la imagen, `ti_addr + (TL*ti_width + s)*2`. SoftRDP usaba `ti_addr + s*2`, o sea
leia como paleta parte de la propia textura. Con TL = 0 (lo que hace gDPLoadTLUT de
libultra) da lo mismo, por eso no habia salido nunca.

Arreglo en `rdp.cpp` (case 0x30): fila base = `ti_addr + (TL>>2) * ti_width * 2`. Verificado
con el estado congelado del sdk (`kestrel64-sdk/build/ci8repro`, ranura 5): caras con piel.
`release --quick` + `gate_quick krom` ALL OK: systemtest 0/3721, sm64 `b5521b24` x2, krom
371/371 regress=0 improve=0.

Aparte, sigue sin modelar el intercambio de palabras de 32 bits en filas impares de TMEM
(LOAD_BLOCK con dxt / LOAD_TILE al escribir, el muestreador al leer) -> HECHO en (f).

## 2026-10-04 (g) -- PIF: modo de arranque (bits 0x08/0x10/0x20/0x40 del byte 0x3F) (GAPS #14)

El byte de control de la PIF RAM cambia de significado segun el modo del PIF (n64brew
PIF-NUS). En MODO RESET, desde el encendido hasta que el cartucho da el arranque por
terminado: 0x10 bloquea la PIF ROM, 0x20 hace que el PIF recoja los 6 bytes de checksum en
0x32 (los borra y contesta 0x80), 0x40 los compara con los del CIC y si no casan congela la
consola, y 0x08 termina el arranque y pasa a MODO NORMAL. Si 0x08 no llega en ~5 s desde el
encendido el PIF para la CPU por NMI. Antes kestrel no tenia modo: esos bits se quedaban
escritos en la PIF RAM sin efecto.

Ahora (`Memory::pifCommand`, `pifBootHle`, `pifFreeze`):
- `pifCommand` se llama tras el DMA RDRAM->PIF y tras un SW de la CPU a la palabra 0x7FC
  (asi manda libultra el 0x08 en `__osInitialize`). Solo actua en modo reset; en modo
  normal 0x04/0x08 son banderas del joybus y se quedan.
- IPL1/IPL2 son HLE: `CPU::fastBoot` deja el PIF como lo deja el IPL2 real (ROM bloqueada,
  checksum IPL2 del CIC entregado), aun en modo reset. Checksums de la tabla de n64brew por
  chip (6101, 6102/7101, 7102, 6103/7103, 6105/7105, 6106/7106). IPL3 desconocido = sin
  checksum: 0x40 avisa y no congela (no se inventa veredicto).
- Plazo: en cada cierre de campo, si sigue en modo reset y el reloj de invitado pasa de
  `usToInsns(5 s)`, congela; System pone `cpu.halted`. `KESTREL_PIFBOOTWAIT=0` lo quita
  (solo bisecar).
- Estado guardado v18 (modo, ROM bloqueada, checksum, plazo). Un v14..v17 carga en modo
  normal: nadie guarda en los primeros 5 s y el plazo ya vencido congelaria al cargar.

`test/pif_test.cpp` +12 casos (secuencia 0x10/0x20/0x40/0x08 por SW real, checksum malo
congela, IPL2 HLE, CIC desconocido, plazo por el reloj de campos VI): 19/19. SM64, PD, DK64,
systemtest y snapper64 corridos 700 M ops (>5 s de invitado): ninguno se congela, o sea
todos mandan 0x08. systemtest 0/3721 (threaded-jit, interp, phys-threaded), sm64 `b5521b24`
interp/prdp-jit/phys.

Sigue fuera (sin PIF ROM volcada ni documentacion): boton de reset (pre-NMI INT2, 500 ms,
NMI, osResetType=1), formato de la palabra de arranque 0x24, y el algoritmo real de la suma
IPL2 (que el IPL2 HLE no calcula: se da por buena).

## 2026-10-04 (f) -- TMEM: filas impares con las mitades de 32 bits intercambiadas (SoftRDP)

El hardware guarda cada fila impar de TMEM con las dos mitades de 32 bits de cada palabra de
64 intercambiadas y el muestreador las deshace con la paridad de T. SoftRDP no modelaba
ninguno de los dos lados, lo que es identidad SOLO si la fila que se escribe y la que se lee
coinciden. No coinciden en tres casos: LOAD_BLOCK con DXT (las filas las decide el contador
DXT, no la geometria del tile), datos pre-intercambiados en RDRAM con DXT=0 (port nativo de
PD), y T plegado por mask/mirror/shift a una fila de paridad distinta de la cargada.

Ahora (`rdp.cpp`, ref parallel-rdp `tmem_update.comp`):
- LOAD_TILE: filas impares de la carga se escriben con XOR 4 (XOR 8 en 32 bpp: en este TMEM
  lineal de 4 B/texel el intercambio HW es de pares de texeles).
- LOAD_BLOCK: palabra i -> T = (i*DXT) >> 11; destino `i + T*line`, XOR si T impar. DXT=0 y
  line=0 sigue siendo la copia recta de siempre.
- Muestreador (`fetchK`, `sampleRawIndex`): XOR con la paridad de la T plegada.

krom 371/371, **regress=0 improve=13**, mean_exact 88.75 -> 89.04: TexturesMaskShiftMirror
CMShiftT0_1 79.6 -> 98.3, T1_1 80.5 -> 98.8, T15_1 83.7 -> 98.1 (y las _2.._4 +2..+8),
TextureCoordinates 87.4 -> 93.5; RGBA32/YUV +0.05. Baja dentro de tolerancia:
CombinerOverflow 45.54 -> 45.41, SetPrimColor32BPP 0.79 -> 0.78. Baseline
`krom-interp.tsv` regenerada. systemtest 0/3721, sm64 `b5521b24` x2 (SoftRDP y prdp).

## 2026-10-04 (d) -- Cargas de textura: coste fijo por rafaga (PD64_pending P2)

- `SoftRdp::accountLoad`: LOAD_BLOCK = 14 + ceil(bytes/8), LOAD_TILE = filas x (14 +
  ceil(bytes_fila/8)) (la rafaga se rompe en cada fila), LOAD_TLUT = 14 + ceil(entradas*2/8).
  LOAD_TLUT antes no cobraba NADA. Cifras = especificacion del usuario, no medida de consola;
  `KESTREL_TMEMSETUP=<gclk>` (14 de fabrica, 0 = modelo viejo). Detalle en `docs/RDP-TIMING.md`.
- PD Villa lockstep, por frame: `gclk_tmem` 21999 -> 25222 (+14,6 %), GCLK RDP total +0,5 %.
- gate_quick + thar0 OK (rmse 0,1332 igual; Thar0 no tiene cargas), sm64 md5 sin cambio.

## 2026-10-04 (c) -- SRAM 768K: bancos a 256 KiB, no a 64 KiB (aviso n64-70)

- `saveOffset` elegia banco con los bits 16-17 (0x08000000/0x08010000/0x08020000). El
  cartucho (Dezaemon 3D) tiene tres bancos de 32 KiB elegidos por los bits 18-19:
  0x08000000, 0x08040000, 0x08080000; el juego comprueba su partida leyendo 0x08040000.
  Fuentes: mapa de cartucho de ares y n64js PR #84 (Dezaemon pasa de colgarse a 4,75 s a
  correr). Fuera de los 32 KiB de cada ventana = sin mapear. Ningun formato de fichero cambia:
  el `.sra` sigue siendo los 96 KiB contiguos.
- save_test ALL PASS (bancos 1/2 en 0x40004/0x80004 + escritura en el hueco ignorada),
  gate_quick OK.

## 2026-10-04 (b) -- Tipo de partida por cabecera ED + FlashRAM con el protocolo de libultra (peticion n64-70)

- **Cabecera avanzada de homebrew** (n64brew, ROM Header): si `rom[0x3C..0x3D] == "ED"`,
  el tipo de partida es `rom[0x3F] >> 4` (0 nada, 1 eep4k, 2 eep16k, 3 sram256k, 4 sram768k,
  5 flash, 6 sram1m). Precedencia `KESTREL_SAVETYPE` > cabecera ED > tabla de IDs de cartucho.
  Nuevo `SaveType::Sram1m` (128 KiB lineal), AL FINAL del enum porque el estado guardado lo
  serializa por numero; `.sra`, telemetria `sram1m`, opcion en el lanzador.
- Arreglado de paso: el parser de `KESTREL_SAVETYPE` no entendia `eeprom4k`/`sram256k`/
  `flash1m`/`auto`, que es justo lo que escribe el lanzador; caia a EEPROM 16k y se saltaba
  la tabla de IDs.
- **FlashRAM**, oraculo = libultra (`hackerlibultra/src/flash/*.c`, el codigo que corrio en
  consola), contrastado con mupen64plus (`flashram.c`) y MiSTer (`PI.vhd`):
  - 0x78 EJECUTA el borrado y 0xA5|pagina PROGRAMA en el acto; 0xD2 solo pasa a modo estado.
    Antes el trabajo esperaba a 0xD2 (modelo viejo): `osFlashSectorErase`/`osFlashWriteArray`
    sondean 0x08000000 justo tras 0x78/0xA5 sin 0xD2, asi que leian la matriz como estado
    (bit de ocupado = byte 3 de la partida: cuelgue posible) y el borrado/programa solo caia
    luego por el 0xD2 de `osFlashClearStatus`.
  - Registro de estado = byte bajo de la palabra alta (0x1111800S): bit0/1 ocupado,
    bit2 programa OK, bit3 borrado OK; escritura en modo estado lo fija (limpieza de libultra).
    Fuera de modo Read toda lectura da la ventana estado/id.
  - 0x3C = borrado del chip entero (no estaba). Sector de 0x4B = 128 paginas = 16 KiB
    (`erase_page & 0xff80`, como mupen; MiSTer borra 128 B y n64brew no tiene pagina de
    FlashRAM: con el patron de libultra los dos modelos dan lo mismo).
  - **Lectura de la matriz en chip OLD**: el id que damos, 0x00C2001E (MX "C"), libultra lo
    marca OLD_FLASH y pide la pagina N en N*64 (`__osFlashGetAddr`): las lineas de direccion
    del chip van corridas un bit. La DIRECCION DE ARRANQUE se dobla y la rafaga DMA sigue lineal
    (`flashArrayOff` + `piDma`); antes era identidad y toda pagina >= 1 se leia de la mitad de
    su sitio. MiSTer usa identidad porque anuncia 0x00C2001D (NEW).
- `save_test` ALL PASS (con y sin `KESTREL_SAVETYPE`): tipos ED 0..6, sram1m lineal, estado
  tras programar/borrar, limpieza, lectura OLD x2, sector 16 KiB sin tocar el siguiente,
  borrado de chip. E2E con `14_save_sram`/`14_save_eeprom` del SDK: detectados por cabecera
  ED sin variable y persistentes. gate_quick OK (systemtest 0/3721, sm64 `b5521b24` x2).

## 2026-10-04 -- Threaded: CLEAR_HALT entre el BREAK y el plazo de fin de tarea relanza (libdragon rspq) + VI_V_CURRENT sin deriva

- Repro (sesion kestrel64-sdk): libdragon actual (preview 43c67dc) moria al arrancar con
  "RSP CRASH rspq_syncpoint_wait ... wait loop timed out", RSP parado en HALT|BROKE con SIG7.
  Solo en Threaded con adelanto (`KESTREL_SPLEAD` > 0, el defecto 512 en velocidad libre);
  lockstep y SPLEAD=0 no.
- Causa: en Threaded el HALT|BROKE del BREAK se publica en un plazo `spDateOps()` ops detras
  del BREAK (`spEndArm`). `rspq_flush_internal` escribe dos veces SET_SIG7|CLEAR_HALT|
  CLEAR_BROKE para cubrir la carrera mfc0/break del bucle de espera del microcodigo. Si la
  escritura cae en ese hueco, ve el nucleo "en marcha" y no hace nada; al vencer el plazo se
  publicaba HALT|BROKE encima y nadie lo volvia a lanzar. En hardware el RSP ya estaba parado
  y el CLEAR_HALT lo relanza.
- Fix (`Memory::spClearHaltAfter`, llamado en `rcpFlushPending` al vencer el fin de tarea): si
  hay en `spSigRing` un CLEAR_HALT marcado lateHalt con instante posterior al BREAK, se
  cobra el BREAK (MI_SP si intr_on_break, BROKE salvo CLEAR_BROKE) y se relanza el RSP en vez
  de pararlo. Con SPLEAD=0 (puertas) la rama no se ejecuta. `KESTREL_SPRELAUNCH=0` = A/B
  (vuelve a parar; el fallo de libdragon reaparece con la misma ROM).
- VI_V_CURRENT: la lectura dividia por `cph = campo / total` truncado (NTSC 1118437/525 deja
  ~1187 ops por campo sin repartir), asi que el contador iba algo mas rapido que el campo de
  `viTick` y la deriva se acumulaba: a los ~100 campos MI_VI subia al cruzar V_INTR=2 y el
  handler leia V_CURRENT = 11-12 (libdragon: "VI WARNING: __vblank_interrupt outside of vblank
  period: 12", 28 avisos). Ahora usa la misma formula que `viTick`
  (`(t % campo) * total / campo`). Queda un aviso "374" en el arranque: MI_VI pendiente del
  V_INTR anterior, atendido cuando libdragon reabre interrupciones tras poner V_INTR=2.
- gate_quick krom thar0 lock ALL OK (sm64 `b5521b24` sin cambio, krom regress=0, thar0 0,1332);
  junkrunner64 threaded x3 == lockstep `1041662d`; SM64/PD a velocidad libre 300 swaps OK.

## 2026-10-03 (d) -- SoftRDP: etapa de profundidad con delta-z + desplazadores y divisor del blender

- Oraculo parallel-rdp (`depth_test.h`, `blender.h`, `rdp_renderer.cpp build_derived_attributes`,
  `luts.hpp`). Los 4566 px de SM64 que quedaban distintos de prdp eran todos bordes de
  triangulo del logo con AA + IM_RD: el depth test era un "menor estricto" sin delta-z.
- Delta-z por primitiva: |DzDx|+|DzDy| (entero, negativo en complemento a uno) a la potencia
  de dos siguiente, tope 0x8000; con Z_SOURCE_SEL el de SET_PRIM_DEPTH (bits 15:0, antes
  ignorados). Se guarda comprimido (log2, 4 bits) junto al z: 2 bits en 1:0 de la palabra y
  2 en la RAM oculta.
- Prueba de z completa: tolerancia = suma de pendientes (memoria ensanchada si su exponente
  < 3, 0x8000 = coplanar), modos OPAQUE (si desborda, delante estricto; si no, "misma
  superficie" con tolerancia), INTERPENETRATING (recorta la cobertura en el cruce),
  TRANSPARENT y DECAL. `blend_en` exige ademas `farther`. La etapa va ahora DENTRO de
  `blendPixel`, despues de CVG_TIMES_ALPHA (como el HW), y el z ya no se escribe si el
  pixel muere por cobertura 0.
- Blender con B = MEM_ALPHA: desplazadores de la diferencia de delta-z (sin Z_CMP el de
  memoria = min(15-dzc, 4)) y `a0 & 0x3c`, `a1 | 3`, en los dos ciclos. Divisor final = tabla
  MEDIDA de 32 K (fuera del caso normal no es n/d), FORCE_BLEND da la vuelta en 8 bits.
- Estado guardado v17 (`prim_dz`), acepta v14..v16.
- **SM64 SoftRDP == parallel-rdp bit a bit**: md5 `b5521b24` en los dos backends (0 px
  distintos, antes 4566). krom 371/371 88,75/92,11 regress=0, thar0 rmse 0,1332,
  systemtest 0/3721.

## 2026-10-03 (c) -- SoftRDP: interpolacion de atributos en ENTERO anclada como el HW

- Oraculo parallel-rdp (`span_setup.comp`, `interpolation.h`, `clamping.h`). Shade, Z y
  S/T/W dejan de ser `double` y pasan a la aritmetica s15.16 cruda del triangulo, modular
  a 32 bits: arranque de fila en el borde mayor (`base_x = XH >> 15`, fraccion de 8 bits
  descontada con `DxDx >> 8`, bits bajos `& ~0x1ff` / `& ~0x3ff`), `do_offset` (latch en la
  ultima sub-scanline, +3 pasos de XH y 3/4 de DxDe - DxDy), paso por x sin los 5 bits
  bajos. Shade y Z se evaluan en el CENTROIDE (primera muestra cubierta, desfase en cuartos
  de pixel) y se sujetan con las reglas de 9 bits (color) y 18+1 bits (z). S/T salen en
  1/32 de texel (`>> 16`); los vecinos de LOD tambien en entero. Fuera: SSE `shadeVec`,
  `lowCut`, `zPass` con `lroundExact`.
- Cycle1ShadeTriangle 16/32, FillZBufferTriangle y CubeFillTriangle: SoftRDP sale
  **bit-exacto con parallel-rdp** (0 px distintos). Por eso ShadeTriangle16BPP baja contra
  el PNG de krom 96,08 -> 93,77 (=prdp, 93,77/99,67/1,49): antes se redondeaba +0,5 y el HW
  trunca; se acepta y se rebasa la fila.
- SM64 60 campos vs prdp: pixeles distintos 14874 -> 4566, error sumado -34 %; en los
  13914 que cambian, error medio 15,16 -> 8,64. md5 SoftRDP nuevo `87cf46c0` (interp ==
  threaded-jit). krom 371/371 88,75/92,11, sin otra bajada; thar0 0,1332 igual.

## 2026-10-03 (b) -- SoftRDP: dither de alfa (ALPHA_DITHER_SEL)

- Oraculo parallel-rdp (`dither.h dither_coefficients`, `combiner.h combiner_cycle1`,
  `shading.h`). Modo en other_hi bits 5:4: 0 patron, 1 patron invertido, 2 ruido (hash
  por pixel reproducible, como el RGB), 3 apagado. Patron = matriz del bit bajo del modo RGB.
- El valor 0..7 se suma al alfa expandido de la salida del combinador (sin
  ALPHA_CVG_SELECT), al alfa de referencia del alpha compare (`SoftRdp::alphaRef`) y al
  alfa de shade que ve el blender (`pxShadeA`, saturado).
- krom regress=0, AlphaCompare 95,95 -> 96,86, CombinerOverflow 45,04 -> 45,54. sm64 igual.

## 2026-10-03 -- SoftRDP: unidad de LOD (mipmap), TEXEL1 de tile1, texels cruzados en ciclo 1

- Oraculo parallel-rdp (`texture.h compute_lod_2cycle`, `interpolation.h interpolate_stz`,
  `shading.h`). La unidad de LOD corre con TEX_LOD_EN o en 2-cycle si el combinador lee
  LOD_FRAC: vecinos +x (sentido del recorrido, DxDx sin 5 bits bajos) y +y (DxDy, ahora
  parseado, sin 15 bits bajos), divididos por W con perspectiva (desborde = distante).
  Da LOD_FRAC por pixel (`SoftRdp::lodFracV`, antes constante 0xff) y con TEX_LOD_EN
  elige tile0/tile1 (sharpen, detail, `min_level` de SET_PRIM_COLOR bits 44:40, nivel
  maximo bits 53:51 del triangulo). Sin LOD sigue 0xff (testigo krom GRB intacto).
- 2-cycle: TEXEL1 es un segundo muestreo de tile1 en el mismo S/T (antes = TEXEL0), y el
  ciclo 1 del combinador ve TEXEL0/TEXEL1 cruzados (desfase de la tuberia). Triangulos y
  texrects. 1-cycle sigue aproximando el TEXEL1 "del pixel siguiente" con TEXEL0.
- Estado guardado v16 (`prim_min_level`), acepta v14/v15.
- krom 371/371 88,74/92,10 regress=0 (RDPTex0And1 95,34 -> 98,83). sm64 `2c542f7d` igual.
  DK64 intro (2e9 insn) vs prdp: 604 px cambian, error medio en ellos 25,72 -> 24,92.

## 2026-10-02 (e) -- SoftRDP: ciclo 0 del blender en 2-cycle (niebla) + mux SHADE_ALPHA

- Aviso n64-be (sdk 12_static, G_RM_FOG_SHADE_A + G_RM_ZB_OPA_SURF2): SoftRDP solo evaluaba
  el ciclo 1 del blender; la niebla nunca se aplicaba. En HW el ciclo 0 corre SIEMPRE (sin
  FORCE_BLEND ni blend_en ni atajos, >>5 sin divisor) y su RGB es el IN del ciclo 1
  (parallel-rdp `blender(final_cycle=false)`, angrylion blender_equation_cycle0_2).
- Mux A = SHADE_ALPHA usaba el alfa del pixel combinado; ahora es el alfa de shade
  interpolado (`SoftRdp::pxShadeA`, 0 sin shade). Sin dither de alfa (no modelado).
- 12_static vs prdp close 93,32 -> 98,44 %. krom improve=5 regress=0 (88,73/92,09).
  sm64 sin cambio.

## 2026-10-02 (d) -- SoftRDP: division perspectiva de texturas (TEX_PERSP)

- Aviso n64-be (sdk 12_static): mallas con S,T constantes muestreaban texeles que variaban.
  SoftRDP ignoraba W: con TEX_PERSP el RSP manda S/W, T/W y 1/W y el RDP divide por pixel.
- `perspDivide` en rdp.cpp = parallel-rdp shaders/perspective.h bit a bit (tabla 64 de
  reciproco + pendiente, saturacion, W<=0 -> 0x7fff); entra la parte entera (>>16) de S/T/W.
- 12_static igual que prdp. sm64 SoftRDP `8c0b9ee6` -> `2c542f7d`, close vs prdp 87,24 % ->
  94,88 %. krom regress=0, improve=2 (RDPTestCPU/RSP 99,07 -> 99,74). thar0 sin cambio.
- Sin modelar todavia: LOD/mipmap con st_dx/st_dy divididos.

## 2026-10-02 (c) -- Threaded: SP_RD_LEN tras SP_WR_LEN a la misma RDRAM leia dato viejo

- Aviso n64-be (kestrel64-sdk 11_audio, sin la guarda `ad_samebook`): 1-2 de 187 buffers
  RSP != CPU, intermitente, solo con `KESTREL_THREADS=1`. La escritura SP_WR_LEN del RSP va
  al diario (`spDmaLogPush`) y la aplica la CPU al llegar a su instante; la lectura
  SP_RD_LEN siguiente leia RDRAM directo sin mirar el diario. En HW la cola DMA del SP es
  FIFO: la lectura ve lo escrito.
- Fix `Rsp::mtc0`: antes de lanzar SP_RD_LEN/SP_WR_LEN directo, si alguna pagina de 4 KB del
  rango tiene DMA pendiente (`Memory::dmaPgAny`, mismo `dmaPg[]` que `dmaSettle`) se vacia
  el diario con `dpLogWait`. Caso normal (nada pendiente) = una lectura atomica.
- Repro antes: bad=1 en 2/4 corridas; despues 0/8. junkrunner64 threaded x4 `32a0ccb4` igual
  que antes. CORREGIDO 2026-10-03: esa "diferencia" era de la MEDIDA, no del emulador. Se
  corrio sin `KESTREL_SPLEAD=0 KESTREL_DPLOGLEAD=0`, y de fabrica (`auto`) el adelanto separa
  threaded de lockstep a proposito. Con el entorno del oraculo (el de `validate.py`) lockstep
  y threaded x3 dan `39ca62901d1a3e2c` los cuatro. Nada pendiente.

## 2026-10-02 (b) -- Coste RDP: camino FILL/COPY y coste por linea

- Pedido n64-be (09_rdp_bench). FILL/COPY ya no pasan por el modelo de chunks: 1 GCLK por
  palabra de 64 bits alineada (n64brew: escriben directo a RDRAM sin span buffer) x T_VI.
  Cada linea de cada primitiva paga 1 GCLK muerto (n64brew) y, en 1/2 ciclos, chunks de 8 px
  redondeados por linea. Ninguna constante nueva.
- fill rect 75451 -> 21150 (4,4x mas rapido que 1 ciclo, libdragon "approx 4x"); 1200 tris
  de 8x8 91200 -> 140400; canvas 2x2 191160 -> 440320. Thar0 rmse 0.1332 sin cambio.
- Sin modelar: setup por primitiva (sin fuente con numero). Ver docs/RDP-TIMING.md.

## 2026-10-02 -- SoftRDP: recorrido de bordes de triangulo en entero (costuras)

- Reporte n64-be: costuras de fondo de 1 px en aristas compartidas (kestrel64-sdk
  05_kgfx_cube / 03_cube), parallel-rdp limpio. Causa: el tramo se calculaba en double con
  XH/XM anclados en el `yh` FRACCIONARIO y la primera fila en ceil(yh). El HW ancla XH/XM
  en la scanline entera (`yh & ~3` en cuartos) y XL en ym, evalua las 4 sub-scanlines,
  recorta cada una contra [yh, yl), cuantiza x a 1/8 px con bit sticky y decide el pixel
  por la cobertura de 8 tomas (AA off: toma 0; AA on: alguna). Oraculo: parallel-rdp
  `span_setup.comp` + `compute_coverage()` + `shading.h`, copiado en entero.
- kgfx: pixeles de fondo donde prdp pinta 424 -> 35 (simetrico 36: silueta). SM64 titulo
  contra prdp: close 86,23 % -> 87,24 %, exact 68,31 -> 68,50; las costuras del logo
  desaparecen. Nuevo md5 SoftRDP sm64 `8c0b9ee6` (todos los modos soft iguales).
- Atributos (shade/z/tex) siguen en double desde yh; pendiente pasarlos al mismo ancla.
  (CERRADO 2026-10-03 (c): atributos en entero con el mismo ancla.)
- Puertas: krom 371/371 regress=0, thar0 rmse=0.1332 sin cambio, gate_quick lock ALL OK.

## 2026-10-01 (c) -- modelo de ciclos del pipeline RSP (peticion n64-be)

- `KESTREL_RSP_TIMING=1` (apagado por defecto): `src/rsp/rsptiming.hpp`, solo contabilidad.
  Reglas = port de RSPL evalCost que usa `kestrel64-sdk/tools/rsp_cycles.py`: emision doble
  SU+VU (sin RAW/WAW, sin saltos, no ranura de retardo, CFC2/CTC2 no con productor), latencias
  4 (vector, LWC2, MTC2) / 3 (loads, MFC0/MFC2/CFC2), store a 2 ciclos de un load +1, salto
  TOMADO +1 burbuja (el modelo estatico los cobra todos). VRCP/VRSQ/VMOV solo leen vt, VSAR nada.
  La pareja se decide con la siguiente instruccion que de verdad se ejecuta.
- DMA del SP (estimacion): `fin = max(ahora, fin anterior) + 10 + filas*ceil(bytes/8)`; MFC0
  DMA_BUSY espera a que acaben, DMA_FULL a que quede uno. El emulador sigue completando el DMA
  en el acto; solo se cobra la espera.
- Encendido fuerza interprete del RSP y apaga el salto de bucles de espera (los dos fieles):
  SM64 interp y threaded-jit con el modelo puesto dan `d35bd8aa` igual; systemtest 0/3721.
- MCP: `profile_rsp` anade `cycles/cyclesPct/stalls/pairs` por ranura, `metric=cycles|stalls`,
  y `timing`; `rsp_registers` trae `timing` {cycles, insns, ipc, stalls, pairs, bubbles,
  dmaStall, dmas, tasks, lastTask, byType[{type,tasks,cycles,avgCycles}]}. prof.start/reset
  ponen a cero la ventana.
- Validado con `05_kgfx_cube` contra `rsp_cycles.py` (camino completo por ranura): tri_s3 108,1
  contra 112 (3 saltos de culling no tomados + tick final del estatico = 4), vtx_loop 77,8/80,
  tri_w2 78/80. kgfx: IPC 0,98, 147 tareas de ~44 k ciclos.
- No hecho: que los ciclos muevan el reloj global (bandera aparte, futuro).
- Puertas: `release.sh` RC=0 (120 s), `gate_quick.sh lock` ALL OK (82 s).

## 2026-10-01 (b) -- fallos de cache por PC en el profiler (PD64_pending P8)

- `prof.cpu metric=exec|dmiss|imiss|dline` (bridge `profile_cpu(metric=...)`). `dmiss`/`imiss`
  cargan cada fallo de D$/I$ al cubo de 16 B del PC FISICO que lo provoco (`dcMiss`/`icFill`,
  PC apuntado por el muestreador de `step()`); `dline` = fallos de D$ por LINEA de datos
  (fisica >> 4) con su `set` de la D$ (0..511): ahi se ven las estructuras que se pisan en la
  D$ direct-mapped de 8 KB. Respuesta trae `dmissTotal`/`imissTotal`/`execTotal`.
- Solo con el interprete (`KESTREL_JIT=0`): el camino rapido del JIT no pasa por la D$;
  con JIT puesto la respuesta avisa en `warn`. Coste apagado: un bool en la ruta fria de fallo.
- PD titulo, 6 s interp: 220 k fallos D$, 29,5 k I$; `dline` saca 0x521d0 <-> 0x3fe1d0 en el
  set 29 (y sus vecinas en el 30) = conflicto real de la D$.
- Puertas: `release.sh` RC=0, `gate_quick.sh lock phys` ALL OK.

## 2026-10-05 (a) -- Un solo exe con rasterizador elegible; GDI sin Vulkan; ROMs recursivas

- **Un ejecutable**: `kestrel64-soft.exe` fuera del paquete. `kestrel64.exe` ya llevaba los dos
  rasterizadores; faltaba que sobreviviese sin Vulkan. `Memory::vrdpFailed` (el arranque de
  parallel-RDP se intento y no quedo activo) hace que `vrdpWaitReady` salga al momento y que
  `System` abra la ventana igual. Antes: 15 s parado y sin ventana.
- **Presentacion GDI** (`presentGdi`, `src/video/present.cpp`): si falla cargador, instancia,
  superficie, dispositivo o cola, la ventana se pinta con `StretchDIBits` (aspecto + bandas).
  `KESTREL_FORCEGDI=1` para probarlo. Probado: SM64 con `VK_ICD_FILENAMES` a un json
  inexistente -> "vkCreateInstance failed" -> "presentacion GDI", ventana y titulo pintado.
- Rasterizador `auto` + texturas HD o realce -> SoftRDP (unico que las admite), en el menu
  (`profile.cpp`) y en el lanzador (`options.py`). Lanzador instalado: un exe `prdp` ofrece
  tambien `soft`.
- **Carpeta de ROMs recursiva** (peticion del usuario) en la biblioteca del exe
  (`scanRec`, `library_win32.cpp`) y en el lanzador (`_roms`): tope 8 niveles, sin enlaces ni
  uniones, sin ocultas/sistema. test_roms: 6 -> 417 ROMs en los dos.
- SDK (`kestrel64-sdk` 4696782): `k64_runtime_init` escribe el bit 0x08 del byte de control del
  PIF (fin de arranque), como `osInitialize` de libultra y el IPL3 de libdragon; sin el, el PIF
  real congela la CPU a los ~5 s y kestrel lo modela.
- gate_quick ALL OK x2 (68 s), sm64 `b5521b24`.

## 2026-10-05 (b) -- GPU-RDP propio, fase 0 (FILL_RECTANGLE en compute)

- `src/gpurdp/`: Vulkan a pelo sobre volk (sin Granite), `KESTREL_GPURDP=1`, apagado por
  defecto. SoftRDP decodifica el FIFO y encola los FILL_RECTANGLE de ciclo FILL/COPY en la
  GPU; baja la cola antes de cualquier comando que toque RDRAM y al final de cada tramo.
  Shader `fill.comp`, un hilo por palabra del espejo de RDRAM, pase de bits ocultos 16 bpp.
- Dispositivo propio compartido con el presentador (como el de parallel-RDP).
- Modos `gpurdp`/`gpurdp-jit` en `validate.py`; puerta nueva `scripts/gate_gpurdp.sh`;
  `gate_quick` corre `sm64 gpurdp-jit`.
- gate_gpurdp ALL OK (6 m 47 s): systemtest 0/3721, sm64 `b5521b24` = SoftRDP, krom 372/372
  puntuaciones identicas. gate_quick ALL OK. md5 por defecto sin cambio.

## 2026-10-05 (c) -- GPU-RDP propio, fase 1 (triangulos sin textura)

- `shaders/tri.comp`: un hilo por pixel de la caja cubierta; cobertura 4x2, centroide, shade/z en
  entero, combinador 1/2 ciclos con el plan de `buildCombPlan`, blender entero (LUT de `luts.hpp`,
  AA con IM_RD, z con dz y bits ocultos, dither). Medias palabras con atomicAnd/atomicOr.
- `SoftRdp::gpuTriangle`: criterio de elegibilidad (sin textura, 16 bpp, no COPY, sin NOISE ni
  COMBINED en el primer ciclo, filas dentro de RDRAM y color/z sin solaparse); recorrido de
  cobertura en CPU para cobrar y dar caja y ultimo pixel. El resto sigue en CPU, vaciando antes.
- `accountPixels` = `acctSnap` + `acctFinish`: la GPU devuelve pixeles escritos en color/z y el
  COMBINED del ultimo pixel; `gpuFlush` cierra el cobro en orden de FIFO.
- Flush: sube las filas de color/z de los triangulos al espejo, ejecuta rellenos y triangulos en
  orden con barreras, baja zonas. Los triangulos ya no vacian la cola en `run()`.
- gate_gpurdp ALL OK (6 m 53 s): systemtest 0/3721, sm64 `b5521b24` x2, krom 371/371 identicas.
  gate_quick krom + thar0 ALL OK (rmse 0,1332). md5 por defecto sin cambio.

## 2026-10-05 (d) -- GPU-RDP propio, fase 2 (triangulos con textura)

- Instantanea de TMEM + TLUT por triangulo texturado (ranuras deduplicadas, binding 5).
- `tri.comp`: pliegue de tiles, 10 formatos, TLUT, filtro de 3 puntos/MID_TEXEL, perspectiva,
  LOD/mipmap, TEXEL1 en 2 ciclos, alpha compare. Fuera: texpack (HD) y COPY.
- gate_gpurdp ALL OK (6 m 23 s), krom 371/371 identicas; gate_quick krom + thar0 ALL OK.
  SM64: 462104 de 475513 triangulos GPU con textura.

## 2026-10-05 (e) -- GPU-RDP propio, fase 4 parte 1 (texrect)

- TEXTURE_RECTANGLE/FLIP 1/2 ciclos + COPY 16 bpp en `tri.comp` (`rectPixel`, S/T entero exacto).
- Cargas de TMEM/TLUT no vacian la cola si no leen lo encolado; `KESTREL_GPUFLUSHSTAT=1`.
- gate_gpurdp ALL OK (7 m 22 s), krom 371/371 identicas; gate_quick krom + thar0 ALL OK.
  SM64 600 cuadros: vaciados 105584 -> 73698.
- Fase 4 parte 2: color images de 8 y 32 bits en GPU (`T_CISZ`); FILL de 32 bits crudo.
  gate_gpurdp ALL OK, krom 371/371 identicas.

## 2026-10-06 -- GPU-RDP propio, fases 5-7 (rendimiento, escalado, HD, de fabrica)

- Fase 5: coherencia (lecturas de framebuffer por CPU), reparto CPU/GPU por tramo
  (`KESTREL_GPURDP_MINPX`, defecto 4096). Bench min-de-N contra parallel-RDP: SM64 3,94 vs
  3,58 s, PD intro 3,58 vs 3,52 s (SoftRDP 6,66 / 7,01). Fix: COPY/FILL sin dither en GPU.
- Telemetria: `rdp.stats` con `backend`, `exactPixels` y bloque `gpurdp` (vaciados, tiempos,
  tramos GPU/CPU, caidas al CPU). Con parallel-RDP los pixeles escritos son cota superior.
- Fase 6: escalado interno x2/x4 y texturas HD muestreadas en GPU (`tri_hd`, double), md5 igual.
- Fase 7: GPU-RDP de fabrica en `kestrel64.exe`; parallel-RDP alternativa (`KESTREL_PRDP=1`).
  Detalle en `docs/GPU-RDP.md`.

## 2026-10-08 -- SoftRDP/GPU-RDP a la par de parallel-rdp en RDP/

- Cerrados los huecos de textura frente a parallel-rdp, los dos backends: texrect como triangulo
  plano (b8c2d67), YUV (4fb6d40), FILL cubre el tramo entero (e3b457d), TEXEL1 de 1 ciclo
  canalizado = TEXEL0 del pixel siguiente (60855b6). Detalle en docs/FIDELITY.md.
- krom RDP/ (133): framebuffer identico a parallel-rdp en todas las que este gana o empata;
  RDPTex0And1 98,83 -> 99,42, HelloWorldRDP16BPP 99,06 -> 100. RSPXBUSRDP ya = prdp.
- Lo que queda por debajo de prdp en krom-prdp.tsv no es rasterizador: FastZigZag (carrera
  CPU/RSP contra DPC_CURRENT, los dos lejos del PNG) y SNES PPU (programas con animacion).

## 2026-10-23 — depurador (MCP + ventana), USB SC64, carga en caliente

- Capas de depuración estilo ares reimplementadas: `dbg.*`, `cpu.tlb`, `ev.log`, `mem.watch`, `usb.log`.
- Carga en caliente: `code.load`, `rsp.load`, `rom.load` (relanza el sistema en el mismo proceso).
- Ventana del depurador Win32/D3D11/ImGui (`--debugger`, menú Depurar). Ver `docs/DEBUGGER.md`.
- `System::CoreMutex` justo: las órdenes de telemetría ya no esperan segundos con la emulación libre.
- Verificado: systemtest interp/jit PASS, `dbg_smoke` PASS, `debugger_smoke` PASS.

### 2026-10-23 (2) — arreglos de la revisión de código

- RSP Threaded: `SET_HALT` suelto de la CPU ya no se pierde (`Rsp::extHalt`, se atiende en el borde de tanda).
- Store sin caché: `ramSettle` antes de escribir (GAPS, hueco del diario de DMA cerrado).
- Savestate: tamaños de bloque validados (`vecFixed` para rdramHidden/dmem/imem/pifram, tope 1 GiB).
- Telemetría: `mem.read coherent` bajo `CoreMutex`; `cpu.step` con tope 64 Mi (`capped`).
- Presentador: recreación de swapchain destruye la vieja antes (sin NATIVE_WINDOW_IN_USE), `vkDeviceWaitIdle` bajo el candado de cola; GPU-RDP descarta el lote si el fence falla (dispositivo perdido).
- Nuevo `scripts/swapchain_smoke.py` (redimensiona/minimiza la ventana por Win32): PASS en build/ y build-prdp/.
- Verificado: systemtest interp/threaded-jit ALL OK; sm64 threaded-jit/interp/gpurdp-jit/prdp-jit/rewind-rtt ALL OK.

### 2026-10-23 (3) — puntos de ruptura del RSP

- MCP `rsp.bp.add/del/list` (+ `rsp_breakpoint_*` en el puente). Mapa de 1024 ranuras de IMEM;
  con puntos puestos RSP y CPU van por intérprete. Acierto = RSP quieto antes del PC y CPU
  pausada; `resume` lo suelta y ejecuta ese PC una vez. Detalle en `docs/DEBUGGER.md`.
- Verificado: `rspbp_smoke` PASS (Threaded y Lockstep), systemtest interp/threaded-jit ALL OK,
  sm64 threaded-jit/interp/prdp-jit ALL OK.

### 2026-10-23 (4) — más arreglos de la revisión (CPU)

- `cacheable()`: una dirección de 64 bits no extendida en signo (xkphys/xkseg) ya no se toma
  por kseg0/kseg1 por sus 32 bits bajos; decide el atributo de la traducción (xkphys sin caché
  con bits bajos 0x8... salía cacheada).
- `translate()`: Status.ERL=1 deja kuseg (y xkuseg < 2 GiB) directo y sin caché, virtual = física.
- `bumpXlat()` tira también la softTLB de PC del dynarec (no veía KSU/EXL/ERL: veredicto de
  kernel reutilizado en usuario se saltaba el AdEL de ksseg/kseg3).
- SB/SH/SW del intérprete, camino no cacheado: `ramSettle` + `ramUncached` como write8/16/32 y
  el JIT (faltaba asentar el diario de DMA y la barrera de escritura a RDRAM/DMEM en Threaded).
- LL aplica `reXor` como SC (con RE=1 en usuario leía la otra palabra).
- No cambiado a propósito: escribir Count no resetea `countFrac` (el divisor de PClock del HW
  sigue libre; resetearlo sería inventar).
- Verificado: systemtest interp/threaded/threaded-jit/phys-threaded ALL OK, sm64
  interp/threaded/threaded-jit/phys ALL OK, `rspbp_smoke` PASS.

### 2026-10-23 (5) — arreglos MCP

- `cpu.regs`/`cpu.step`/`cpu.disasm`/`run_until`: el op se lee por la dirección VIRTUAL
  (traducción en sondeo, sin excepción); antes `Memory::read32` enmascaraba 29 bits y un PC en
  kuseg/TLB mostraba otra página. No mapeada -> 0.
- `vi.capture` sin `height`: alto de lo que barre el VI (240/288 por Y_SCALE), no 240 fijo.
- `state.save/load` exige `slot` (sin él pisaba la ranura 0 del jugador).
- Prueba: `scripts/mcpfix_smoke.py --port 9174` PASS; `dbg_smoke` PASS.

### 2026-10-23 (6) — AI_LEN/AI_STATUS al día

- Leer AI_LEN o AI_STATUS hace `aiTick(cartNow())` antes: el DAC drena por muestras y el valor
  se quedaba en el último tick (fin de búfer / campo / escritura). El crédito lleva resto exacto,
  así que trocearlo no mueve el fin de cada búfer. sm64 interp/threaded/threaded-jit ALL OK
  (md5 igual), systemtest interp ALL OK.

### 2026-10-23 (7) — cargas de TMEM envuelven

- LOAD_TILE/LOAD_BLOCK (SoftRDP, y por tanto GPU-RDP, que copia su TMEM): la dirección de TMEM
  es de 12 bits y envuelve en vez de recortarse en 0x1000 (como el contador del HW y
  parallel-rdp). Las mitades de 32 bpp ya envolvían (`& 0x7fe`). El muestreo fuera de rango
  (`off >= 0x1000 -> 0`) sigue igual: va a la par con el shader del GPU-RDP, se toca junto.
- krom `--filter Texture` regress=0, sm64 interp y gpurdp-jit ALL OK.

### 2026-10-23 (8) — SB/SH/SD a registros del RCP

- `wordStoreQuirk` cubre también el espacio MMIO (`isMmio`): el RCP ignora byte-enables y un
  SB/SH/SD le llega como palabra con el dato desplazado (SD: los 32 bits altos), igual que DMEM.
  Antes `write8/16` hacían leer-modificar-escribir del registro. systemtest interp/threaded-jit
  y sm64 interp/threaded-jit ALL OK.
- No cambiado: JAL/JALR/BxxAL y EPC enlazan `sext32` del PC. Correcto en direccionamiento de 32
  bits; con PC fuera de compatibilidad (código en xkphys/xkseg) haría falta el VA de 64 bits
  también en el JIT, que liga con VA de 32. Anotado en GAPS.

### 2026-10-23 (9) — carreras del JIT del RSP y del MCP

- `Rsp::jitInvalidate` desde OTRO hilo (telemetria `mem.write`/`rsp.load` a IMEM, DMA de la CPU
  con el RSP en marcha en Threaded) llamaba a `jc->syncImem` mientras el hilo del RSP leia la
  tabla de bloques: carrera. Ahora deja `jitImemSyncReq` y el propio hilo del RSP sincroniza al
  empezar la siguiente tanda (una carga atomica por tanda de 1024). `jitImemGen` (no atomico)
  solo lo toca el hilo propio.
- `dispatchMx` se sostenia durante las ordenes que esperan al nucleo (`frame.advance`,
  `cpu.run_until`, `state.*`, `rewind.step`: hasta `timeout_ms`), congelando a los demas
  clientes (ventana del depurador, pad.py). Esas ordenes solo usan atomicos y coreMutex en
  tramos cortos: van fuera del mutex. `scripts/mcpwait_smoke.py`: PASS (ping 0 ms durante un
  run_until de 3 s; 40 reescrituras de IMEM con el RSP vivo). sm64 interp/threaded-jit y
  systemtest threaded-jit ALL OK; rspbp_smoke y mcpfix_smoke PASS.

### 2026-10-23 (10) — desensamblado del RSP y panel de puntos de ruptura; lianas de DK64

- `rsp.disasm` (server_dbg.cpp, wrapper `rsp_disasm`): IMEM desensamblada con mnemonicos del
  RSP (operaciones de la VU con elemento, LWC2/SWC2 con offset escalado por tamano, mfc2/cfc2/
  mtc2/ctc2, COP0 con nombres SP_*/DPC_*); lo escalar va por `CPU::disasm`. Marca `bp` en las
  filas con punto de ruptura. Sin candado con el RSP aparcado en un punto (como `rsp.regs`).
- Ventana del depurador: panel "RSP: codigo" (seguir PC, clic = punto de ruptura, fila naranja
  = RSP parado ahi, Continuar, Quitar todos). `scripts/rspdis_smoke.py` y debugger_smoke PASS.
- Lianas de DK64 (demo de atraccion): con todo lo de hoy (AI_LEN/AI_STATUS incluido) DK sigue
  cayendo al agua. `scripts/dk_vine_check.py` (capturas cada N s tras un START). No se pierden
  cuadros; sigue siendo divergencia de logica (algo que el juego lee vale distinto), ver la
  seccion "Estado de la prueba de la liana de DK64" mas arriba. Ninguna correccion de hoy la
  toca.

## 2026-10-30 — capturas: foto PNG y video MP4/AVI (teclas, menu, MCP)

`src/video/capture.{hpp,cpp}`, sin dependencias nuevas (encoders propios):
- **Foto**: PNG (deflate Huffman fijo + LZ77, filtro por fila). F9, Video > Captura de
  pantalla, MCP `screenshot(path)` (`capture.screenshot`). Se atiende en el hilo del nucleo al
  cerrar el campo o, en pausa, en la vuelta de espera del bucle.
- **Video**: AVI 1.0 MJPEG (JPEG base 4:2:0, tablas anexo K) + PCM s16 estereo. F8 / Video >
  Grabar video (marcado mientras graba), MCP `video_start(path, every, quality, scale, audio)`
  / `video_stop` / `video_status` (`capture.video.*`), `KESTREL_RECORD`. Un cuadro por campo
  VI en tiempo de INVITADO (`dwRate = viFieldHzMilli`), audio del AI en ese mismo tiempo:
  casan a cualquier velocidad de emulacion. Silencio de relleno cuando el AI se calla >3
  campos (cargas), para no adelantar el audio. Codifica un hilo propio con cola de 16; llena,
  el nucleo espera (nunca se tira un cuadro). Trozos de 1 GiB (`_002.avi`...). Tamano fijado
  por el primer cuadro; cambios de resolucion se reescalan a el.
- Ambos leen el framebuffer de la RDRAM con la geometria de `KESTREL_FBDUMP`
  (`grabFramebuffer` en cpu.cpp, extraida del volcado BMP; md5 del BMP sin cambios).
  Con parallel-rdp vivo la RDRAM puede no llevar la imagen final (`capture_framebuffer`
  usa `vrdp::scanout`); las capturas nuevas siguen en RDRAM.
- Validado (SM64, build/): AVI 357 cuadros 59,94 fps 5,96 s, audio 32006 Hz 5,92 s, JPEG
  decodifican (PIL); MCP: foto corriendo/en pausa, video every=2 scale=2 640x480 29,97 fps;
  PNG = `capture_framebuffer` pixel a pixel.
- **MP4** (mismo dia): H.264 + AAC por Media Foundation (`Mp4Writer`, IMFSinkWriter).
  Las funciones de mfplat/mfreadwrite/ole32 se cargan con LoadLibrary y los GUID salen de
  `initguid.h` en capture.cpp: cero librerias nuevas (los 8 tests que compilan capture.cpp
  no cambian) y un Windows N sin MF cae a AVI con aviso. Formato: `format` pedido, si no la
  extension; sin ruta (F8, `KESTREL_RECORD=1`) = MP4. Video convertido a NV12 a mano (BT.709
  rango limitado, etiquetado en el tipo; lados pares repitiendo borde), tiempos de muestra =
  cuadro*scale/rate (tiempo de invitado). Audio remuestreado lineal a 48 kHz en el hilo del
  codificador: el AAC de Windows no admite 32006 Hz y asi las pistas se declaran antes del
  primer buffer. Sin trozos; si el proceso muere el MP4 no vale (el AVI si).
  Validado (SM64): 357 cuadros 59,94 fps 5,96 s, AAC 48 kHz 5,93 s, cuadro decodificado por
  Windows (WinRT MediaComposition) con colores correctos; MCP mp4/avi/"mkv" rechazado; a
  960x720 el MP4 sale ~6x menor que el AVI. AVI sin regresion.

## 2026-10-30 — juego en red (lockstep de entradas) + pantalla partida

`src/net/netplay.{hpp,cpp}`, `tcpConnect` y `listen(anyAddr)` en `src/net/tcp.*`.
- **Modelo**: todas las maquinas corren la misma emulacion; solo viajan mandos. Estrella:
  anfitrion (jugador 1) + hasta 3 invitados. Cada invitado manda su mando del campo f+D; el
  anfitrion completa el campo cuando estan todos los conectores de la partida y lo reparte
  ("in"). D = `KESTREL_NETPLAY_DELAY` (2). Campos 0..D-1 en reposo.
- **Arranque comun**: al entrar alguien (o al detectar desincronia) `System::netSyncReq` ->
  `serviceStateReq` con el RCP quieto -> `netplay::serviceSync`: el anfitrion fotografia el
  estado (~12 MB con partida guardada y reloj), lo manda y lo **carga el tambien**, asi todos
  parten del estado restaurado. Epocas descartan mensajes viejos.
- **Determinismo en red**: `spLeadOps()` = 0 (SPLEAD=0), sin trucos, sin cargar estado ni
  rebobinar; el invitado queda "tainted" y no escribe su fichero de partida. Mando del joybus
  0x01 pisado por `netplay::pad` (antes de `movie::sample`).
- **Desincronia**: cada 60 campos los invitados mandan hash FNV del estado de CPU; el
  anfitrion compara (`checks`) y si difiere resincroniza (`desyncs`).
- **Pantalla partida** (lo pidio el usuario: la activa el ANFITRION, porque los menus van a
  pantalla completa y solo en juego se parte): byte `view` dentro de cada cuadro de entrada
  (protocolo v2), fijado por el anfitrion al mandar su mando de f+D -> todas las maquinas
  cambian en el mismo campo. El presentador (`present.cpp`) recorta el trozo del conector
  propio (`netplay::viewCrop`: franjas arriba/abajo, columnas, cuadrantes) antes del HUD y
  conserva la forma que tenia en la tele (media pantalla 4:3 -> 8:3). Fotos/video siguen
  grabando el cuadro entero.
- **Interfaz**: menu Red (Partida en red... = dialogo Crear/Unirse/Salir con estado vivo;
  Pantalla partida F4; Salir). MCP `netplay_host/join/stop/status/view`. Env
  `KESTREL_NETPLAY_HOST/JOIN/DELAY`.
- **Validado** (SM64, dos procesos locales): sincronizados, 2 jugadores, 11 hashes 0
  desincronias, espera media ~0 ms, campos a la par; vista rows/cols/full cambia en los dos y
  el cuadro presentado sale 320x120 / 160x240 / 320x240; un invitado no puede cambiarla.
- **Pendiente**: servidor publico de encuentro/NAT (no hay; hoy IP+puerto directos), rollback
  (hoy espera si la red pasa del retardo), invitados que entran a mitad sin parar al resto.

## 2026-10-30 — escalado en caliente de GPU-RDP, 4x automatico al partir pantalla

- `gpurdp::requestUpscale(f)` (1/2/4, 0 = el de arranque): lo aplica `flush` al empezar el
  siguiente vaciado (GPU parada). Primera vez crea hram/hhid y `setHi` a la medida; al encender
  pone a cero el espejo de 1x, asi `resyncHi`/`scanoutHi` dan por vieja la copia de alta: se
  rehace al repintar y mientras el barrido replica la fila de 1x. La RDRAM sigue a 1x: no
  afecta al lockstep.
- `present.cpp`: al activarse la pantalla partida pide `KESTREL_SPLIT_UPSCALE` (4) si el
  escalado es menor; al volver a completa, el de arranque.
- Validado (SM64 en red, GPU-RDP, arranque a 1x): rows 1280x480, cols 640x960, full 320x240
  en los dos, x1->x4->x1 dos veces, 0 desincronias. paraLLEl-RDP: sin cambio en caliente.

## 2026-10-30 — cabecera avanzada de homebrew y metadatos (n64brew)

- `src/core/hbmeta.{hpp,cpp}`: cabecera "ED" (0x34-0x37 mandos, 0x38 bit 0 metadatos, 0x3E
  region, 0x3F RTC/region libre/partida) y metadatos de "ROM Metadata": zip pegado al final de
  la ROM (posiciones rebasadas con el directorio central) o `<rom>.meta` al lado, que manda;
  `metadata.ini` con `[meta]`, `[meta.<idioma>]`, `[boxart]`, `[cartart]`, long-desc del .txt.
  Rutas solo relativas sin `.`/`..`; zip guardado o deflate (`archive::inflate`), CRC comprobado.
- `Memory::applyHomebrewPads` (tras `resolveSaveType`): conecta/quita puertos, raton, Rumble /
  Controller / Transfer Pak segun la cabecera; manda sobre el perfil (`KESTREL_HBPADS=0` no).
  Partida y RTC ya venian de `resolveSaveType`.
- Ficha del juego: pestana "Homebrew" (cabecera + metadatos + boton "Abrir web", solo http/s).
  Biblioteca: sin portada al lado usa la caja frontal (PNG) de los metadatos. MCP: `status`
  -> `game.homebrew` (puertos, partida, rtc, regionFree, embeddedMeta) y `game.meta`.
- Validado con una ROM de prueba (cabecera ED + zip pegado, solo en local): 3 lineas `[pad]`,
  EEPROM 4K, RTC, region libre, metadatos embebidos, idioma `es` y long-desc: VEREDICTO OK.

## 2026-10-30 — juego en red por internet: rele con sala y UPnP

- `src/net/relay.{hpp,cpp}`: `kestrel64 --relay [puerto]` (6465), sin ROM ni ventana. El
  anfitrion abre sala ("room.open" -> codigo de 6 letras sin ambiguas) y mantiene esa conexion
  de control; un invitado pide "room.join" con el codigo, el rele avisa al anfitrion con una
  ficha, el anfitrion abre una conexion nueva "room.accept" y el rele empalma las dos y reenvia
  tramas tal cual. Para netplay.cpp esa conexion es como una aceptada en su puerto (`admit`,
  el cuerpo que antes vivia en `acceptLoop`). Invitados sin recoger se purgan a los 30 s; al
  cerrar el control se borra la sala.
- `src/net/upnp.{hpp,cpp}`: SSDP (IGD v1/v2) -> descripcion -> WANIPConnection/WANPPPConnection
  -> AddPortMapping TCP (plazo 2 h; 725 -> sin plazo) + GetExternalIPAddress; DeletePortMapping
  al cerrar. Hilo suelto con numero de sesion: si la sesion cambia, deshace el mapeo.
- `netplay::host(sys, port, err, relay)`; join acepta `rele[:puerto]/SALA`. Status `room`,
  `publicAddr`. Env `KESTREL_NETPLAY_RELAY`, `KESTREL_NETPLAY_UPNP=0`. Dialogo Red: campo
  "con rele" y sala/IP publica en el estado. MCP `netplay_host(port, relay)`.
- Probado en local (SM64, exe de `build/`): sala abierta, sala falsa rechazada, invitado por el
  rele sincronizado con 2 jugadores, 4 hashes comparados y 0 desincronias, cierre del anfitrion
  detectado por el invitado. UPnP: en esta red ningun dispositivo responde a SSDP (ni
  `ssdp:all`), asi que solo esta probado el camino "sin router" (aviso y la partida sigue);
  el mapeo real queda por probar en una red con UPnP.

## 2026-10-30 — opciones en caliente: trucos, rebobinado y texturas HD sin relanzar

- Antes solo ventana/HUD/audio/limitador/aspecto/filtro se aplicaban en marcha; el resto pedia
  "Guardar y reiniciar". Ahora tambien trucos (`KESTREL_CHEATS`), rebobinado (encender, tope,
  ritmo) y texturas HD / realce / volcado (`KESTREL_TEXPACK/TEXFX/TEXDUMP`).
- Camino: menu -> `rt::LiveOpts` + `rt::liveReq` (`src/core/runtime.hpp`) -> `System::serviceStateReq`
  (reposo del RCP, nucleo parado, igual que un estado guardado) -> `System::applyLiveOpts`, que
  solo toca lo que cambio: `Cheats::reload`, `rewind::Engine::configure`, `texpack::reconfigure`.
  Telemetria `options.live`, MCP `options_live`. Detalle en `docs/LAUNCHER.md`.
- Probado (SM64, `build/` SoftRDP y `build-prdp/` GPU-RDP con escalado 2x): rebobinado
  encendido en marcha (80 pasos en 3 s, rebobinar 5 vale) y apagado (rewind_step rechazado);
  truco 81 cargado en marcha escribe su palabra; misma escena (rebobinar 3 + avanzar 6 campos
  en pausa) da el mismo md5 dos veces, otro con realce `poster` y otra vez el original al
  quitarlo.
- GAPS #6 decia que faltaban texturas HD en la GPU: ya estaban en GPU-RDP desde 2026-10-06.
  Corregido; queda solo el contorno cel por profundidad.

## 2026-10-30 — biblioteca de trucos y manuales; descargas en linea opcionales

- Ficha del exe, Trucos: biblioteca global `<estado>/cheats/` bajada de una fuente (de fabrica
  libretro-database N64, CC BY-SA 4.0), "Bajar este juego" / "Bajar todos", convertida al formato
  del emulador y toda apagada; al tocar un truco se copia a `<base>.cht`. Detalle en
  `docs/LAUNCHER.md` "Ficha de juego en el exe".
- Manuales: "Descargar todos" lleva el indice del usuario entero a `<estado>/manuals/`, que la
  ficha tambien recorre. Sigue sin fuente de fabrica.
- **Toda descarga en linea viene apagada**: casilla "Bajar de" (trucos) e interruptor
  "Caratulas en linea" del lanzador (`boxart_online`). Apagadas, solo se usa lo que ya hay.
- Prueba `gamecard_test`: fuente on/off, resolver URL/carpeta, arbol, casado por region,
  conversion RetroArch, copia al tocar y biblioteca intacta. OK.

## 2026-10-30 (b) — PIF: suma IPL2 real y CIC por firma (GAPS #14 cerrado)

- `src/core/cic.hpp`: algoritmo de la suma IPL2 de 48 bits (transcrito de ares, ISC) y tabla
  de chips con semilla y suma (5101 incluido). `CPU::fastBoot` la calcula sobre el IPL3 del
  cartucho y `Memory::pifBootHle(cicSum, ipl2Sum)` la compara como la orden 0x40.
- IPL3 desconocido: el chip sale de la semilla que lo firma, no se supone 6102. Sin firma:
  `[boot] IPL3 sin firma ...` y sin veredicto.
- Verificado: 59/59 ROMs locales casan con la tabla n64brew; SM64, DK64 y testrom de
  libdragon arrancan igual (20 swaps). `pif_test` 23/23 (vector de oro sintetico de una
  transcripcion independiente).

## 2026-10-30 (c) — GPU-RDP: escalado x8 (GAPS #15, retirada aun no)

- `KESTREL_UPSCALE=8` ya escala en GPU-RDP (antes se quedaba en x4): SM64 a 2560x1920, 1x
  intacto (md5 `b5521b24`). x8 GPU-RDP 17,3 s contra 52,5 s de parallel-RDP (100 intercambios).
- Pendiente para retirar parallel-RDP: x4 GPU-RDP 12,8-20 s contra 6,1 s (un vaciado sincrono
  por tramo con escalado). Mando `KESTREL_GPURDP_MINPX_HI` (apagado): tiempo real a cambio de
  tramos pequenos a 1x. Detalle `docs/GPU-RDP.md` Fase 7.

## 2026-10-30 (d) — RDP: aviso de DPC_START/END durante SYNC_FULL (WIP c29c42b cerrado)

- Riesgo de HW visto en consola por el SDK (capa compat tiny3d, `rdpq_detach_show` encolaba un
  SYNC_FULL sin esperarlo y el siguiente DPC_START colgaba el RDP: STATUS 0x740, CURRENT a mitad
  de triangulo). `Memory::dpcHazardCheck` lo detecta: escritura de START o END dentro del tramo
  en curso que acaba en SYNC_FULL. Aviso una vez; `KESTREL_RDP_STRICT=1` congela como el HW.
  Observado en HW solo con START; END se cubre por simetria (sin verificar).
- Quitada la otra mitad del WIP (CMD_BUSY puesto en reposo tras comandos sin SYNC_FULL): era
  una inferencia, y n64-systemtest "RDP STATUS: Flags during a run" (verificado en consola)
  espera 0xa8 sin CMD_BUSY. systemtest 0/3721 en interp y jit; sm64 `b5521b24` en interp y
  threaded-jit, sin avisos falsos.

## 2026-10-30 (e) — GPU-RDP: modo sombra, escalado asincrono (GAPS #15)

- Con escalado el CPU (SoftRDP) pinta todo a 1x (autoridad) y la GPU solo la copia de alta, sin
  esperarla: `queueTriHi`/`queueFillHi` por primitiva, `submitHi` al final de `run()`, fence
  esperado en el siguiente envio. Parches por diferencia contra el espejo para lo que el
  invitado escribe por otras vias.
- SM64 100 intercambios: x4 12,8-20 -> 5,9-6,0 s (parallel-RDP 6,1), x8 17,3 -> 7,2 s
  (parallel-RDP 52,5), x2 5,9 s. Detalle x4 igual que el camino sincrono (0,336 / 0,337); md5
  1x `b5521b24` con y sin x4. `KESTREL_GPURDP_MINPX_HI` retirado; `KESTREL_GPURDP_HISYNC=1` =
  camino anterior. Detalle `docs/GPU-RDP.md` Fase 7.

## 2026-10-30 (f) — parallel-RDP retirado del menu y de las puertas (GAPS #15, fase 1)

- Opcion Rasterizador (exe y lanzador): solo Automatico / GPU-RDP / SoftRDP; un `prdp` guardado
  se lee como GPU-RDP. `KESTREL_PRDP_STATS` fuera del menu.
- `release.sh --gates`: `gate_all` + `gate_gpurdp` (sobre el exe estatico); `gate_prdp` ya no.
  `pdbench.py` mide con GPU-RDP; `fidelity.py --rdp gpu` por defecto.
- El codigo sigue una version mas: `KESTREL_PRDP=1` a mano lo elige y avisa por stderr. Fase 2
  (borrar `third_party/`, Granite de `src/vrdp/`, `gate_prdp` y baselines) en `docs/GPU-RDP.md`.

## 2026-11-02 — Coste del RDP: sombra de z y desglose de pixel en `rdp.stats`

- El paseo solo-coste cobraba todo pixel con Z_CMP como escrito (color + z). Ahora lleva una
  sombra de z propia (`SoftRdp::zSh`, u32 por palabra de 16 bits: bit 16 = conocida, 16 bits
  bajos = z codificada). Se aprende de los FILL de 16 bits sobre el z image (o sobre zona ya
  conocida) y del Z_UPD del paseo; `costZ` compara por modo como `pixelPass` sin delta-z
  (opaco `<=`, decal `<`, transparente pasa, maxZ pasa) y un pixel muerto ya no paga escritura.
  Lo desconocido se cobra como antes. `zShColour` olvida la sombra bajo cualquier escritura de
  color (triangulo, texrect, fill no-z) que caiga en el rango conocido.
- Primer intento rompia Thar0 (rmse 0,4684): la sombra de una prueba anterior sobrevivia a un
  borrado de z hecho con el z image apuntando a otro sitio. Con el borrado por FILL de 16 bits
  sobre zona conocida y el olvido por escritura de color vuelve a 0,1332.
- No se serializa (el resto del paseo tampoco). `rewind-rtt` recarga instantaneas en el mismo
  proceso: no limpiarla en `afterLoad` mantiene el RTT igual que la corrida continua.
- `rdp.stats` gana `pixelDetail`: chunks, lineas, gclk de z / IM_RD / limitados por memoria y
  primitivas por tamaño (lt16 .. ge1024) con su gclk.
- Efecto en un port 3D del SDK (creditos, 60 flips): RDP ocupado 85 % -> 66 % del campo,
  ~39 % de los pixeles 1cyc muertos por z. La z sigue siendo ~85-90 % del gclk de pixel.
- La version mas rapida del coste destapo una carrera SP/DP en el planificador de ese port
  (DP done antes que SP done); era del invitado, arreglada en el SDK.
- `KESTREL_RDPCOST_Z=0` apaga la sombra.

## 2026-11-02 (b) — Fase 5 de calidad: higiene, retirada de parallel-RDP, dos negativos de rendimiento

- parallel-RDP: fuera `KESTREL_PRDP`, el alias de CMake, la migracion "prdp" del lanzador y
  de los perfiles, y `docs/parallel-rdp-integration.md`. Arboles `build-prdp*` -> `build-gpu*`
  (scripts, docs y los worktrees del SDK).
- Higiene: `emitVecRight` (LRV) muerto en el JIT del RSP, `sext` duplicado en SoftRDP,
  `peekBe32Coherent` y `loadBe32` en lugar de lambdas repetidas, avisos de variables sin uso.
  statehash junkrunner64 T0/T1 = `9f762d9182682e2e`.
- Negativo: retroceso exponencial en el giro de las barreras (SM64 5,70 -> 5,65 s, DK64 igual).
- Negativo: drenaje diferido del RDP parado visto por el RSP (SM64 5,77 -> 5,74 s, DK64
  4,08 -> 4,09 s, `ab_bench.py --mode ship`). Retirado.
- libdragon testrom: `test_rdpq_tex_upload_multi` falla (`SP_STATUS_SIG_RDPSYNCFULL`) con y
  sin el cambio: preexistente, en GAPS. El arnes espera entonces todo `--libdragon-secs`.

## 2026-11-03 — Fase 5 de rendimiento: tres negativos mas

- Perfil de anfitrion SM64 (ship): hilo CPU ~67 % esperando (dpSpinUntil + barreras); hilo
  RSP: `rspRdpHostDrain` 24,7 %, `spReadSync` 9 %, recorrido de coste ~12 %, codigo JIT 19,6 %.
- Negativo: interior de cobertura plena en el recorrido de coste (ruido). Retirado.
- Negativo: cota superior sin drenaje RSP -> worker sale +22,6 % mas lento. La espera sobra
  solo en apariencia.
- `scripts/statehash_ab.sh` acepta `SH_GPURDP=1` (ejercita el recorrido de solo coste).
  SM64 GPU-RDP T0 `2f41964924c4d26f`, T1 `97e0e8db361fbc43`.
- PGO rehecho (`sh scripts/pgo.sh`) tras la fase 5 + `release.sh`: statehash junkrunner64
  T0/T1 `9f762d9182682e2e` igual; SM64 ship 200 campos 5,32 -> 5,05 s (-5,1 %, min de 4)
  frente al perfil anterior. Fase 5 cerrada.

## 2026-11-03 (b) — Fase 6 de calidad: interfaces en inglés

- 32 cabeceras con uso entre subsistemas reciben un bloque en inglés (responsabilidad,
  invariantes, hilos) tras `#pragma once`; los comentarios en español no se tocan.
- `CONTRIBUTING.md` «Style»: comentarios nuevos en inglés y el bloque se mantiene al día.

## 2026-11-03 (c) — Ventana sin imagen con GPU-RDP: shaders recompilados en cada arranque

- Síntoma: `dist/` y los estáticos abrían sin ventana con GPU-RDP (de fábrica); con
  `KESTREL_GPURDP=0` sí. `System::runLoop` esperaba 15 s a GPU-RDP y luego seguía sin ventana.
- Causa (lldb + tiempo por hilo): el hilo del RDP pasaba ~61 s al 100 % dentro de
  `amdvlk64.dll` compilando `tri`/`tri_hd` (RX 570); la caché de shaders del driver estaba
  fría. Sin ventana (`--run`, puertas) solo retrasa: las puertas sí validaban GPU-RDP.
- Arreglo: `VkPipelineCache` propio en `%LOCALAPPDATA%\kestrel64\gpurdp-pipelines.bin`
  (`KESTREL_GPURDP_PIPECACHE`), y la ventana espera mientras GPU-RDP siga arrancando (aviso
  cada 5 s, tope 5 min). Con caché: pipelines 6 ms. SM64 en ventana con GPU-RDP correcto.

## 2026-11-09 — JIT con código paginado por TLB: `unlinkAll` O(armados), sondeo TLB perezoso

- Código paginado bajo demanda (SDK `k64/vm.h`, port NFS III): cada CACHE de un barrido de
  I$ volvía a recorrer todos los sitios y bloques (8,6 G desarmes en 140 s) y cada remapeo
  re-sondeaba todos los sitios TLB. Lista `CodeCache::armed` + `LinkSite::tlbOkGen`.
  Primer cuadro de la carrera 244 s -> 77 s. Detalle: `docs/PERF-CPU.md` §22.
- `prof.cpu metric=vexec`: perfil por PC virtual de kseg2 (código paginado), solo intérprete.
- systemtest jit / threaded-jit ALL OK, sm64 jit OK (exe de build-gpu; build-gpu-static
  bloqueado por otra sesión, `release.sh` pendiente).

## 2026-11-09 (b) — I-cache VIPT: índice por VA, tag por PA

- La I$ se indexaba con la dirección FÍSICA. El VR4300 la indexa con la VIRTUAL (bits 13:5;
  manual NEC: "direct-mapped, virtually-indexed, and physically-tagged"). Con código mapeado
  por TLB en páginas de 4 KB los bits 13:12 de VA y PA difieren, y el software invalida por
  índice de VA (CACHE Index_Invalidate vía kseg0).
- Síntoma: el SDK pagina código y, al reciclar un marco, invalida solo los 256 índices de la
  VA de la unidad saliente (correcto en HW). Aquí esas líneas vivían en el índice de la PA:
  seguían válidas con el tag del marco, el driver del JIT las daba por buenas (`lineSeq`
  intacto) y ejecutaba el bloque de la unidad anterior -> "TLB miss" en `c0175000`, que en
  el ELF es un `and`. Sin enlaces (`KESTREL_JIT_NOLINK`/`NOTLBLINK`) fallaba igual.
- Arreglo: `CPU::icVaDelta` (VA - PA del fetch en curso, lo fijan el fetch del intérprete y
  el driver del JIT) + `CPU::icIdx(phys)`; icFetch, jitPeekWord, validación del driver,
  jitIdleSkip y la I$ exacta horneada (el índice viaja a `jitIcRefill` en R9). La escritura
  del anfitrión en RDRAM mira los 4 índices posibles de la línea. Las ops Index ya usaban
  los bits de la VA. D$ sigue por PA (anotado en GAPS).
- systemtest interp / jit / threaded-jit / phys / phys-threaded ALL OK; sm64 interp / jit /
  phys OK (kseg0: VA y PA comparten los bits del índice, nada cambia para juegos sin TLB).

## 2026-12-09 — Fidelidad pedida por la auditoría del SDK: acarreo del AI y SYNC del validador

- AI: acarreo del contador de dirección del DMA. Un búfer que acaba en frontera de 8 KB deja
  el acarreo para la muestra siguiente, que ya es del búfer nuevo: este empieza 0x2000 más
  allá de lo escrito (libultra `osAiSetNextBuffer` resta 0x2000 por eso; ares lo modela con
  `dmaAddressCarry`). Antes kestrel64 reproducía mal el audio de libultra en ese caso (leía
  8 KB antes). Estado v23. Prueba: SDK `22_music` con los búferes forzados a acabar en
  frontera da `[ai] HW` (0x413780 -> 0x415780); el SDK actual (evita la frontera) da 0.
- `KESTREL_RDPVALID`: SYNC_TILE / SYNC_LOAD por tile y por palabra de TMEM ocupada, como
  el validador de libdragon. Antes cualquier primitiva (FILL_RECT incluido) pedía SYNC_TILE y
  SYNC_LOAD: falsos avisos en el SDK (04_rsp, 22_music). Ahora el SDK da 0 avisos en 04, 22,
  35, 38 y 40, y una variante sin SYNC_LOAD/SYNC_TILE en `tex.c` da 40 en 38 y 40.
- Cuelgue por DPC_END durante SYNC_FULL: ya estaba (`dpcHazardCheck`). Comprobado con el
  SDK: `k64_rdp_finish` + más comandos + flush avisa sin el arreglo A1 y no avisa con él.
- gate_quick ALL OK (systemtest threaded-jit, sm64 interp y gpurdp-jit md5 b5521b24...).

## 2026-12-16 — Modelo `phys` calibrado con 97_cachebench (consola)

- Cifras de consola (EverDrive, ROM del SDK c5458b97, min de 8, ciclos de CPU): alu 1,04; fallo
  de D$ limpio 34,51; sucio 66,52 (+32 de escribir la víctima); relleno de línea de I$ 43,67;
  sin caché 32,50. `phys` tenía I$ 48 / D$ 44 / sin caché 38 y no cobraba la víctima sucia.
- Costes en 1/16 de ciclo con resto fraccionario (`stallFrac`, estado de invitado, savestate v24;
  se aceptan v14..v23). Se cobra en un solo punto por camino (intérprete y JIT comparten
  `dcMiss`/`icFill`/`dcFlush`/`uncachedRead`): víctima sucia en el fallo de D$ y en `CACHE`
  writeback / writeback-invalidate / create-dirty-exclusive de una línea sucia (`Hit_Invalidate`
  descarta sin escribir, sin coste). El bit dirty por línea ya existía (`DCacheLine::dirty`).
- Un solo modelo: `KESTREL_CACHECOST=1|on` pasa a ser alias de los valores calibrados (antes
  60 planos); `ICACHECOST`/`DCACHECOST`/`UNCACHEDCOST`/`DCWBCOST` solo sobrescriben. `validate.py`
  PHYS = CPI 1,0 + `CACHECOST=1` + FPU/MULDIV/INTERLOCK.
- `97_cachebench` en kestrel64 (intérprete y JIT): antes 44,00 / 44,00 / 48,00 / 38,08; ahora
  34,50 / 66,50 / 43,67 / 32,56 (clean / dirty / i$ / uncached) contra 34,51 / 66,52 / 43,67 /
  32,50 de la consola. SM64 60 campos en phys: CPI real 1,076 -> 1,106.
- gate_quick phys + lock ALL OK (md5 sm64 b5521b24... sin cambios).

## 2026-12-25 — Linux x86-64 completo; macOS escrito sin probar (GAPS #8)

- Cuelgue de threaded-jit en Linux: `lwc2Thunk`/`swc2Thunk`/`cop2Thunk` se llamaban desde el JIT
  del RSP sin `KJIT_ABI` (SIGSEGV en SSV). El proceso que no salia: hilo bloqueado en `accept`,
  arreglado con `shutdown` antes de `close`.
- Nuevo fuera de Windows: menu, biblioteca y ficha en ImGui, audio por miniaudio, presentador
  OpenGL de respaldo, relanzado, `scripts/dist_unix.sh`, trabajo `unix` en CI y release.
- El invitado espera a que GPU-RDP termine de arrancar (`System::run`). Con los shaders sin
  cachear, el primer trabajo del RDP vencia el freno y se leia el framebuffer sin pintar.
- Vulkan por CPU (lavapipe) ya no se elige solo: cae a SoftRDP salvo `KESTREL_GPURDP=1`.
- Siete pruebas unitarias no enlazaban desde `d0e4cdc` (faltaba `cartnet.cpp`), tambien en Windows.
- Linux: systemtest 0/3721 · 0/2 · 0/6 en interp, jit, rspinterp, threaded, threaded-jit,
  rspnolink, gpurdp y gpurdp-jit; sm64 `b5521b24` en threaded-jit y gpurdp-jit.
