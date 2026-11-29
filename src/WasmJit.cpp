// SPDX-License-Identifier: GPL-2.0-or-later
// gc-webgpu: a PowerPC -> WebAssembly translator CPU core for Dolphin ("WebAssembly translator",
// CPU core id 6 on the page).
//
// How it works
//  * Code is cut into blocks with Dolphin's own analyser (the same one its other CPU cores use).
//  * Every block first runs in a small "cached interpreter" loop written here (tier 0), which also
//    counts how often the block runs.
//  * Blocks that turn out hot are queued. Queued blocks are translated in batches into ONE
//    WebAssembly module (one function per block), which is compiled and instantiated synchronously
//    on the CPU thread; its functions are put into the program's function table, so a translated
//    block is called exactly like a C function pointer.
//  * Inside a translated block, integer, branch, load/store and the common floating point /
//    paired-single instructions are real WebAssembly code working directly on Dolphin's CPU state
//    in memory. Every other instruction calls Dolphin's interpreter function for that instruction.
//  * A block whose final branch jumps back to its own start loops inside WebAssembly for as long
//    as the time slice lasts; idle loops hand the time back to the scheduler (idle skipping).
//
// Known simplifications of the translated floating point code (the interpreter fallback is exact):
//  FPSCR result/exception flags are not updated, a*c+b is not fused, NaN payloads follow
//  WebAssembly rules, single-precision multiply does not pre-round its operand to 25 bits.
//
// It plugs into Dolphin without a source patch: the linker wraps JitInterface::InitJitCore (see
// cmake/targets.cmake) and this file answers for core id 6.

#include <algorithm>
#include <cmath>
#include <iterator>
#include <cstddef>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <unordered_map>
#include <vector>

#include <emscripten.h>

#include "Common/CommonTypes.h"
#include "Common/FloatUtils.h"
#include "Common/Logging/Log.h"
#include "Core/Config/MainSettings.h"
#include "Core/Core.h"
#include "Core/CoreTiming.h"
#include "Core/HLE/HLE.h"
#include "Core/HW/CPU.h"
#include "Core/HW/GPFifo.h"
#include "Core/HW/MMIO.h"
#include "Core/HW/Memmap.h"
#include "Core/HW/SystemTimers.h"
#include "Core/Host.h"
#include "Core/PowerPC/Gekko.h"
#include "Core/PowerPC/Interpreter/Interpreter.h"
#include "Core/PowerPC/JitCommon/JitBase.h"
#include "Core/PowerPC/JitCommon/JitCache.h"
#include "Core/PowerPC/JitInterface.h"
#include "Core/PowerPC/MMU.h"
#include "Core/PowerPC/PPCAnalyst.h"
#include "Core/PowerPC/PPCTables.h"
#include <fmt/format.h>
#include "Core/PowerPC/PowerPC.h"
#include "Core/System.h"

#include "shared.h"

namespace
{
using InterpFn = void (*)(Interpreter&, UGeckoInstruction);

enum : u16
{
  F_WRITE_PC = 1,    // set pc/npc before the instruction (it may end the block)
  F_CHECK_EXC = 2,   // may raise a DSI / program exception: check afterwards
  F_CHECK_FPU = 4,   // first floating point instruction: FP must be enabled in MSR
  F_IDLE = 8,        // ends an idle loop
  F_END = 16,        // block ends after this instruction
  F_HLE = 32,        // call a high-level replacement function instead of an instruction
  F_BROKEN = 64,     // synthetic end of a block the analyser cut short: npc = pc field
  F_FOLLOW = 128,    // unconditional branch the analyser followed: only its LR write happens
  F_CONDEXIT = 256,  // conditional branch inside a block: leave the block here when taken
};

struct Op
{
  InterpFn func;
  u32 inst;       // instruction word (or HLE hook index)
  u32 pc;
  u32 downcount;  // cycles of the block up to and including this instruction
  u16 flags;
};

struct Block;
using BlockFn = void (*)(Block*);

struct Block
{
  BlockFn fn;
  u32 start;
  u32 hits;
  u32 nops;
  u32 num_load_stores;
  u32 num_fp;
  s32 table_index;  // -1 while interpreted
  u8 perfmon;       // performance monitor was on when built (part of Dolphin's block key)
  u8 state;         // 0 cold, 1 queued, 2 translated, 3 never translate
  Op ops[1];
};

constexpr u32 HOT_THRESHOLD = 24;   // runs before a block is queued for translation
constexpr size_t BATCH_BLOCKS = 32; // translate at once when this many are waiting
constexpr u32 BATCH_SLICES = 12;
size_t MAX_REGION = 4;    // blocks per region function    // ... or when the oldest has waited this many time slices

PowerPC::PowerPCState* s_ppc;
Interpreter* s_interp;
PowerPC::MMU* s_mmu;
PowerPC::PowerPCManager* s_power_pc;
CoreTiming::CoreTimingManager* s_core_timing;
Core::System* s_system;
class WasmJit;
WasmJit* s_jit;
// Direct RAM access: effective addresses 0x80000000.. / 0xC0000000.. (the standard BAT mapping every
// game uses) inside main RAM are read and written straight from Dolphin's RAM buffer, everything else
// goes through the MMU helpers.
u32 s_ram_base;   // address of emulated RAM in WebAssembly memory
u32 s_ram_limit;  // RAM size minus 8, so an 8-byte access cannot run past the end
u32 s_ram_mask;
u32 s_l1_base, s_l1_size;
u32 s_dbat, s_vmem_base, s_vmem_mask;  // Dolphin's data BAT table and fake-VMEM area (0x7E000000)
bool s_fast_bat = true;  // translate other addresses through the BAT table in generated code  // the locked L1 cache (games use it at 0xE0000000 as fast scratch memory)   // RAM allocation (a power of two) minus 1
bool s_direct_abi = true;
// Block chaining: at the end of a block, look up the next block in Dolphin's fast block map and
// tail-call it while the time slice lasts, instead of returning to C++ for every block.
bool s_chain = true;  // switched off if the browser rejects tail calls
u32 s_fast_map;       // address of JitBaseBlockCache's fast block map (fallback variant)
bool s_chain_stats = false;
bool s_prof_names = false;
bool s_chain_ext = true;
bool s_region_lazy = true;
bool s_fast_l1 = true;  // direct access to the locked cache at 0xE0000000 (?jitoff=16384: off)  // region members load registers lazily, like plain blocks (?jitoff=8192: off)  // keep chaining while an external/decrementer interrupt waits (?jitoff=4096: off)  // ?jitoff=512 (profiling): name functions after their block, log blocks to /blocks.txt  // count chain misses (?jitoff=256); off: the counters share a cache line with the GPU thread
u32 s_gp_batch = 256;  // gather pipe bytes collected before the FIFO hand-over (?jitoff=128: 32)
bool s_fast_ram = true, s_fast_psq = true, s_cache_cr = true, s_lazy_regs = true, s_regions = true;
}  // namespace

// ---- helpers the generated WebAssembly imports (plain C names, kept alive for the page) ----------
extern "C" {
EMSCRIPTEN_KEEPALIVE void gcw_j_interp(InterpFn fn, u32 inst)
{
  gcw::g_shared.jit_cnt[2]++;
  gcw::g_shared.ph_cpu = 4;
  fn(*s_interp, UGeckoInstruction(inst));
  gcw::g_shared.ph_cpu = 1;
}
EMSCRIPTEN_KEEPALIVE u32 gcw_j_r8(u32 a) { gcw::g_shared.jit_cnt[0]++; gcw::g_shared.ph_cpu = 5; const u32 v = s_mmu->Read<u8>(a); gcw::g_shared.ph_cpu = 1; return v; }
EMSCRIPTEN_KEEPALIVE u32 gcw_j_r16(u32 a) { gcw::g_shared.jit_cnt[0]++; gcw::g_shared.ph_cpu = 5; const u32 v = s_mmu->Read<u16>(a); gcw::g_shared.ph_cpu = 1; return v; }
EMSCRIPTEN_KEEPALIVE u32 gcw_j_r32(u32 a) { gcw::g_shared.jit_cnt[0]++; gcw::g_shared.ph_cpu = 5; const u32 v = s_mmu->Read<u32>(a); gcw::g_shared.ph_cpu = 1; return v; }
EMSCRIPTEN_KEEPALIVE u64 gcw_j_r64(u32 a) { gcw::g_shared.jit_cnt[0]++; gcw::g_shared.ph_cpu = 5; const u64 v = s_mmu->Read<u64>(a); gcw::g_shared.ph_cpu = 1; return v; }
EMSCRIPTEN_KEEPALIVE void gcw_j_w8(u32 v, u32 a) { gcw::g_shared.jit_cnt[1]++; gcw::g_shared.ph_cpu = 5; s_mmu->Write<u8>(v & 0xFF, a); gcw::g_shared.ph_cpu = 1; }
EMSCRIPTEN_KEEPALIVE void gcw_j_w16(u32 v, u32 a) { gcw::g_shared.jit_cnt[1]++; gcw::g_shared.ph_cpu = 5; s_mmu->Write<u16>(v & 0xFFFF, a); gcw::g_shared.ph_cpu = 1; }
EMSCRIPTEN_KEEPALIVE void gcw_j_w32(u32 v, u32 a) { gcw::g_shared.jit_cnt[1]++; gcw::g_shared.ph_cpu = 5; s_mmu->Write<u32>(v, a); gcw::g_shared.ph_cpu = 1; }
EMSCRIPTEN_KEEPALIVE void gcw_j_w64(u64 v, u32 a) { gcw::g_shared.jit_cnt[1]++; gcw::g_shared.ph_cpu = 5; s_mmu->Write<u64>(v, a); gcw::g_shared.ph_cpu = 1; }
// writes to the graphics FIFO ("gather pipe" at 0xCC008000) without the general MMU path
EMSCRIPTEN_KEEPALIVE void gcw_j_gp8(u32 v) { s_system->GetGPFifo().Write8(static_cast<u8>(v)); }
EMSCRIPTEN_KEEPALIVE void gcw_j_gp16(u32 v) { s_system->GetGPFifo().Write16(static_cast<u16>(v)); }
EMSCRIPTEN_KEEPALIVE void gcw_j_gp32(u32 v) { s_system->GetGPFifo().Write32(v); }
EMSCRIPTEN_KEEPALIVE void gcw_j_gp64(u64 v) { s_system->GetGPFifo().Write64(v); }
// hardware registers (0xCC00xxxx with the standard mapping) straight to Dolphin's MMIO handlers
EMSCRIPTEN_KEEPALIVE u32 gcw_j_io_r16(u32 a) { gcw::g_shared.ph_cpu = 5; struct B { ~B() { gcw::g_shared.ph_cpu = 1; } } b; return s_system->GetMemory().GetMMIOMapping()->Read<u16>(*s_system, a & 0x0FFFFFFF); }
EMSCRIPTEN_KEEPALIVE u32 gcw_j_io_r32(u32 a) { gcw::g_shared.ph_cpu = 5; struct B { ~B() { gcw::g_shared.ph_cpu = 1; } } b; return s_system->GetMemory().GetMMIOMapping()->Read<u32>(*s_system, a & 0x0FFFFFFF); }
EMSCRIPTEN_KEEPALIVE void gcw_j_io_w16(u32 v, u32 a) { gcw::g_shared.ph_cpu = 5; struct B { ~B() { gcw::g_shared.ph_cpu = 1; } } b; s_system->GetMemory().GetMMIOMapping()->Write<u16>(*s_system, a & 0x0FFFFFFF, static_cast<u16>(v)); }
EMSCRIPTEN_KEEPALIVE void gcw_j_io_w32(u32 v, u32 a) { gcw::g_shared.ph_cpu = 5; struct B { ~B() { gcw::g_shared.ph_cpu = 1; } } b; s_system->GetMemory().GetMMIOMapping()->Write<u32>(*s_system, a & 0x0FFFFFFF, v); }
EMSCRIPTEN_KEEPALIVE double gcw_j_frsqrte(double v) { return Common::ApproximateReciprocalSquareRoot(v); }
EMSCRIPTEN_KEEPALIVE double gcw_j_fres(double v) { return Common::ApproximateReciprocal(v); }
// dcbf with the data cache not emulated: Dolphin only drops translated code on that cache line
EMSCRIPTEN_KEEPALIVE void gcw_j_dcbf(u32 a) { s_system->GetJitInterface().InvalidateICacheLine(a); }
// mftb: refresh the time base exactly as Dolphin's mfspr does, return the requested half
EMSCRIPTEN_KEEPALIVE u32 gcw_j_mftb(u32 index)
{
  s_system->GetPowerPC().WriteFullTimeBaseValue(s_system->GetSystemTimers().GetFakeTimeBase());
  return s_ppc->spr[index];
}
EMSCRIPTEN_KEEPALIVE void gcw_j_gpcheck()
{
  gcw::g_shared.ph_cpu = 6;  // profiling: FIFO hand-over (shown as "translating" slot 6 -> renamed on the page)
  s_system->GetGPFifo().FastCheckGatherPipe();
  gcw::g_shared.ph_cpu = 1;
}
EMSCRIPTEN_KEEPALIVE void gcw_j_checkexc() { s_power_pc->CheckExceptions(); }
EMSCRIPTEN_KEEPALIVE void gcw_j_idle() { s_system->GetGPFifo().FastCheckGatherPipe(); s_core_timing->Idle(); }
EMSCRIPTEN_KEEPALIVE void gcw_j_perf(u32 cycles, u32 nls, u32 nfp)
{
  PowerPC::UpdatePerformanceMonitor(cycles, nls, nfp, *s_ppc);
}
}

// Compiles one module and puts its functions "f0".."f<n-1>" into this thread's function table.
// Writes the table indices to out[]. Returns 0 on failure.
EM_JS(int, gcw_jit_instantiate, (const u8* ptr, int len, int count, int* out, int reset), {
  var st = globalThis.__gcwJit;
  if (!st) st = globalThis.__gcwJit = { free: [], all: [], imports: null };
  if (reset) { st.free = st.all.slice(); }
  try {
    if (!st.imports) {
      var x = wasmExports;
      var names = ['interp', 'r8', 'r16', 'r32', 'w8', 'w16', 'w32', 'checkexc', 'idle', 'perf', 'r64', 'w64', 'gp8', 'gp16', 'gp32', 'gp64', 'io_r16', 'io_r32', 'io_w16', 'io_w32', 'gpcheck', 'frsqrte', 'fres', 'dcbf', 'mftb'];
      var e = { m: wasmMemory, t: wasmTable };
      for (var i = 0; i < names.length; i++) {
        e[names[i]] = x['gcw_j_' + names[i]];
        if (!e[names[i]]) throw new Error('missing export gcw_j_' + names[i]);
      }
      st.imports = { e: e };
    }
    var bytes = new Uint8Array(len);
    bytes.set(HEAPU8.subarray(ptr, ptr + len));
    var inst = new WebAssembly.Instance(new WebAssembly.Module(bytes), st.imports);
    for (var k = 0; k < count; k++) {
      var idx;
      if (st.free.length) idx = st.free.pop();
      else { idx = wasmTable.length; wasmTable.grow(256); for (var g = 1; g < 256; g++) { st.free.push(idx + g); st.all.push(idx + g); } st.all.push(idx); }
      wasmTable.set(idx, inst.exports['f' + k]);
      HEAP32[(out >> 2) + k] = idx;
    }
    return 1;
  } catch (ex) {
    err('gc-webgpu translator: ' + ex);
    return 0;
  }
});

EM_JS(void, gcw_jit_release, (int idx), {
  var st = globalThis.__gcwJit;
  if (st) st.free.push(idx);
});

namespace
{
// ---- a very small WebAssembly binary writer ------------------------------------------------------
struct W
{
  std::vector<u8> b;
  void byte(u8 v) { b.push_back(v); }
  void uleb(u64 v)
  {
    do
    {
      u8 c = v & 0x7F;
      v >>= 7;
      if (v)
        c |= 0x80;
      b.push_back(c);
    } while (v);
  }
  void sleb(s64 v)
  {
    while (true)
    {
      u8 c = v & 0x7F;
      v >>= 7;
      if ((v == 0 && !(c & 0x40)) || (v == -1 && (c & 0x40)))
      {
        b.push_back(c);
        return;
      }
      b.push_back(c | 0x80);
    }
  }
  void str(const char* s)
  {
    const size_t n = std::strlen(s);
    uleb(n);
    b.insert(b.end(), s, s + n);
  }
  void append(const W& o) { b.insert(b.end(), o.b.begin(), o.b.end()); }
  void section(u8 id, const W& body)
  {
    byte(id);
    uleb(body.b.size());
    append(body);
  }
};

// Locals of every generated function: 0 = block pointer (unused), 1-4 i32, 5-6 i64, 7-9 f64.
enum { T0 = 1, T1 = 2, T2 = 3, T3 = 4, L0 = 5, L1 = 6, D0 = 7, D1 = 8, D2 = 9, M0 = 10, M1 = 11, M2 = 12,
       RL = 13,      // 13..44: the 32 GPRs, cached in locals for the whole block
       CONT = 45,    // block end: 1 while time is left and no exception is pending
       FL = 46,      // 46..109: FPRs ps0/ps1 cached as f64 locals (FL + 2*r + slot)
       CRL = 110,    // 110..117: CR fields (Dolphin's 64-bit format) cached as i64 locals
       IDX = 118 };  // region functions: which member block runs next
// Imported helper function indices (order of the import section).
enum { FN_INTERP, FN_R8, FN_R16, FN_R32, FN_W8, FN_W16, FN_W32, FN_CHECKEXC, FN_IDLE, FN_PERF, FN_R64, FN_W64, FN_GP8, FN_GP16, FN_GP32, FN_GP64,
       FN_IO_R16, FN_IO_R32, FN_IO_W16, FN_IO_W32, FN_GPCHECK,
       FN_FRSQRTE, FN_FRES, FN_DCBF, FN_MFTB, FN_COUNT };

class Gen
{
public:
  W c;  // function body code
  u32 inline_ops = 0, fallback_ops = 0;

  // -- tiny emit helpers
  void op(u8 o) { c.byte(o); }
  void I32(u32 v) { op(0x41); c.sleb(static_cast<s32>(v)); }
  void I64(u64 v) { op(0x42); c.sleb(static_cast<s64>(v)); }
  void get(int l) { op(0x20); c.uleb(l); }
  void set(int l) { op(0x21); c.uleb(l); }
  void tee(int l) { op(0x22); c.uleb(l); }
  void call(int f) { op(0x10); c.uleb(f); }
  void mem(u8 o, u8 align) { op(o); c.uleb(align); c.uleb(0); }
  void ld32() { mem(0x28, 2); }
  void st32() { mem(0x36, 2); }
  void ld64() { mem(0x29, 3); }
  void st64() { mem(0x37, 3); }
  void ldf() { mem(0x2B, 3); }
  void stf() { mem(0x39, 3); }
  void If() { op(0x04); op(0x40); }
  void Else() { op(0x05); }
  void End() { op(0x0B); }

  static u32 addr(const void* p) { return static_cast<u32>(reinterpret_cast<uintptr_t>(p)); }
  u32 gpr(u32 r) const { return addr(&s_ppc->gpr[r]); }
  u32 ps(u32 r, u32 off = 0) const { return addr(&s_ppc->ps[r]) + off; }
  u32 cr(u32 f) const { return addr(&s_ppc->cr.fields[f]); }
  u32 spr(u32 n) const { return addr(&s_ppc->spr[n]); }

  // GPRs live in locals RL+r inside a block. Pass 1 of Function() finds which registers a block uses
  // and writes (used/dirty); pass 2 loads the used ones on entry, and writes the dirty ones back
  // before anything outside the block can look at them (exits, interpreter calls), see Flush/Reload.
  bool used[32] = {}, dirty[32] = {};
  // Lazy mode (blocks that never branch back to their own start): each cached register is loaded just
  // before the first instruction that touches it (first_*, found in pass 1), and exits write back only
  // what has been written so far (the pass-2 dirty marks). Loop blocks load everything on entry.
  bool lazy = false, pass2 = false;
  int cur_op = 0;
  int first_g[32], first_f[64], first_c[8];
  void Touch(int* first, int k) { if (!pass2 && first[k] < 0) first[k] = cur_op; }
  bool f_used[32] = {}, f_dirty[32] = {};  // final sets from pass 1, used by pass 2
  void G(u32 r) { used[r] = true; Touch(first_g, r); get(RL + r); }      // push gpr
  void A(u32 a) { I32(a); }                           // push address (before the value of a store)
  void setG(u32 r, int local) { used[r] = dirty[r] = true; Touch(first_g, r); get(local); set(RL + r); }
  void Flush()
  {
    for (u32 r = 0; r < 32; r++)
      if (lazy ? dirty[r] : f_dirty[r]) { A(gpr(r)); get(RL + r); st32(); }
    for (u32 k = 0; k < 64; k++)
      if (lazy ? fdirty[k] : ff_dirty[k]) { A(ps(k / 2, (k & 1) * 8)); get(FL + k); stf(); }
    for (u32 f = 0; f < 8; f++)
      if (lazy ? cdirty[f] : fc_dirty[f]) { A(cr(f)); get(CRL + f); st64(); }
  }
  void Reload()
  {
    for (u32 r = 0; r < 32; r++)
      if (lazy ? (first_g[r] >= 0 && first_g[r] <= cur_op && f_used[r]) : f_used[r]) { I32(gpr(r)); ld32(); set(RL + r); }
    for (u32 k = 0; k < 64; k++)
      if (lazy ? (first_f[k] >= 0 && first_f[k] <= cur_op && ff_used[k]) : ff_used[k]) { I32(ps(k / 2, (k & 1) * 8)); ldf(); set(FL + k); }
    for (u32 f = 0; f < 8; f++)
      if (lazy ? (first_c[f] >= 0 && first_c[f] <= cur_op && fc_used[f]) : fc_used[f]) { I32(cr(f)); ld64(); set(CRL + f); }
  }
  // FPRs (ps0 / ps1 of each register) live in f64 locals, handled like the GPRs.
  bool fused[64] = {}, fdirty[64] = {}, ff_used[64] = {}, ff_dirty[64] = {};
  static int FI(u32 r, u32 off) { return static_cast<int>(r * 2 + (off ? 1 : 0)); }
  void F(u32 r, u32 off = 0) { fused[FI(r, off)] = true; Touch(first_f, FI(r, off)); get(FL + FI(r, off)); }  // push f64
  void FB(u32 r, u32 off = 0) { F(r, off); op(0xBD); }                                         // push i64 bits
  void setF(u32 r, u32 off) { fused[FI(r, off)] = fdirty[FI(r, off)] = true; Touch(first_f, FI(r, off)); set(FL + FI(r, off)); }  // pop f64
  void setFB(u32 r, u32 off) { op(0xBF); setF(r, off); }                                       // pop i64 bits
  // CR fields, the same way
  bool cused[8] = {}, cdirty[8] = {}, fc_used[8] = {}, fc_dirty[8] = {};
  void CRF(u32 f) { if (!s_cache_cr) { I32(cr(f)); ld64(); return; } cused[f] = true; Touch(first_c, f); get(CRL + f); }  // push i64
  void setCR(u32 f)  // pop i64
  {
    if (!s_cache_cr) { set(L0); A(cr(f)); get(L0); st64(); return; }
    cused[f] = cdirty[f] = true; Touch(first_c, f); set(CRL + f);
  }
  void setCA(int local) { A(addr(&s_ppc->xer_ca)); get(local); mem(0x3A, 0); }
  void CA() { A(addr(&s_ppc->xer_ca)); mem(0x2D, 0); }

  // i64 on stack -> same value with the "summary overflow" bit taken from XER
  void FixSO()
  {
    I64(~(1ULL << PowerPC::CR_EMU_SO_BIT)); op(0x83);
    A(addr(&s_ppc->xer_so_ov)); mem(0x2D, 0); I32(1); op(0x76); op(0xAD); I64(PowerPC::CR_EMU_SO_BIT); op(0x86);
    op(0x84);
  }
  void CR0(int local)  // record form: CR0 from a 32-bit result
  {
    get(local); op(0xAC); FixSO(); setCR(0);
  }
  void WritePC(u32 pc) { A(addr(&s_ppc->pc)); I32(pc); st32(); }
  void WriteNPC(u32 npc) { A(addr(&s_ppc->npc)); I32(npc); st32(); }
  void SubDowncount(u32 n)
  {
    const u32 a = addr(&s_ppc->downcount);
    A(a); A(a); ld32(); I32(n); op(0x6B); st32();
  }
  void ExitWithException(const Op& o)
  {
    Flush(); WritePC(o.pc); SubDowncount(o.downcount); call(FN_CHECKEXC); op(0x0F);
  }
  void CheckExc(const Op& o)
  {
    if (!(o.flags & F_CHECK_EXC))
      return;
    A(addr(&s_ppc->Exceptions)); ld32(); I32(EXCEPTION_DSI | EXCEPTION_PROGRAM); op(0x71);
    If(); ExitWithException(o); End();
  }
  // push 0/1: condition register bit `bi` (PowerPC numbering) is set
  void CRBit(u32 bi)
  {
    CRF(bi >> 2);
    switch (bi & 3)
    {
    case 0: I64(PowerPC::CR_EMU_LT_BIT); op(0x88); op(0xA7); I32(1); op(0x71); break;  // LT
    case 1: I64(0); op(0x55); break;                                                    // GT
    case 2: op(0xA7); op(0x45); break;                                                  // EQ
    default: I64(PowerPC::CR_EMU_SO_BIT); op(0x88); op(0xA7); I32(1); op(0x71); break; // SO
    }
  }

  void Fallback(const Op& o)
  {
    fallback_ops++;
    if (o.flags & F_WRITE_PC)
    {
      WritePC(o.pc);
      WriteNPC(o.pc + 4);
    }
    Flush();
    I32(addr(reinterpret_cast<void*>(o.func))); I32(o.inst); call(FN_INTERP);
    Reload();
    CheckExc(o);
  }

  // ---- direct RAM access (address in T0) ----
  // pushes 1 when T0 is plain main RAM, and leaves its offset into RAM in M0
  void RamCheck()
  {
    get(T0); I32(0xBFFFFFFFu); op(0x71); I32(0x80000000u); op(0x6B); tee(M0); I32(s_ram_limit); op(0x49);
  }
  // RAM accesses: the base of emulated RAM goes into the load/store offset immediate (memb)
  void RamPtr() { get(M0); }
  void memb(u8 o, u8 align) { op(o); c.uleb(align); c.uleb(s_ram_base); }
  // locked cache: 0xE0000000 + n with the whole access inside it (MMU.cpp does the same check)
  bool UseL1() const { return s_l1_size != 0 && s_fast_l1; }
  void L1Check(u32 size) { get(T0); I32(0xE0000000u); op(0x6B); I32(s_l1_size - size + 1); op(0x49); }
  void L1Ptr() { get(T0); I32(0x0FFFFFFF); op(0x71); }
  void meml(u8 o, u8 align) { op(o); c.uleb(align); c.uleb(s_l1_base); }
  // Other addresses (games that map memory with their own BATs, or Dolphin's fake VMEM at
  // 0x7E000000): translate like MMU.cpp does, M0 = host pointer for a `size`-byte access, or 0
  bool UseMap() const { return s_fast_bat; }
  void MapPtr(u32 size)
  {
    A(addr(&s_ppc->msr)); ld32(); I32(1u << 4); op(0x71);  // MSR.DR
    op(0x04); op(0x7F);
    get(T0); I32(PowerPC::BAT_INDEX_SHIFT); op(0x76); I32(2); op(0x74); I32(s_dbat); op(0x6A); ld32(); tee(M0);
    I32(PowerPC::BAT_MAPPED_BIT | PowerPC::BAT_PHYSICAL_BIT); op(0x71); I32(PowerPC::BAT_MAPPED_BIT | PowerPC::BAT_PHYSICAL_BIT); op(0x46);
    op(0x04); op(0x7F);
    get(M0); I32(PowerPC::BAT_RESULT_MASK); op(0x71); get(T0); I32(PowerPC::BAT_PAGE_SIZE - 1); op(0x71); op(0x72);
    Else(); I32(0xFFFFFFFFu); End();
    Else(); get(T0); End();
    set(M0);  // physical address (or all ones)
    get(M0); I32(s_ram_limit); op(0x49);
    op(0x04); op(0x7F);
    get(M0); I32(s_ram_base); op(0x6A);
    Else();
    if (s_vmem_base)
    {
      get(M0); I32(0xFE000000u); op(0x71); I32(0x7E000000u); op(0x46);
      get(M0); I32(s_vmem_mask); op(0x71); I32(s_vmem_mask - size + 1); op(0x49); op(0x71);
      op(0x04); op(0x7F);
      get(M0); I32(s_vmem_mask); op(0x71); I32(s_vmem_base); op(0x6A);
      Else(); I32(0); End();
    }
    else I32(0);
    End();
    set(M0);
  }
  void Bswap32()  // i32 on stack -> byte-swapped
  {
    set(M2);
    get(M2); I32(8); op(0x77); I32(0x00FF00FFu); op(0x71);
    get(M2); I32(8); op(0x78); I32(0xFF00FF00u); op(0x71);
    op(0x72);
  }
  void Bswap16()  // zero-extended u16 on stack -> byte-swapped, zero-extended
  {
    set(M2); get(M2); I32(8); op(0x74); get(M2); I32(8); op(0x76); op(0x72); I32(0xFFFF); op(0x71);
  }
  // kind: 0 u8, 1/2 u16, 3 u32. Pushes the (zero-extended) i32 value.
  void Read(int kind)
  {
    if (direct)
    {
      DirectPtr();
      if (kind == 0) memb(0x2D, 0);
      else if (kind == 3) { memb(0x28, 0); Bswap32(); }
      else { memb(0x2F, 0); Bswap16(); }
      return;
    }
    if (!s_fast_ram) { get(T0); call(kind == 0 ? FN_R8 : kind == 3 ? FN_R32 : FN_R16); return; }
    RamCheck(); op(0x04); op(0x7F);
    RamPtr();
    if (kind == 0) memb(0x2D, 0);
    else if (kind == 3) { memb(0x28, 0); Bswap32(); }
    else { memb(0x2F, 0); Bswap16(); }
    Else();
    if (UseL1())
    {
      L1Check(kind == 0 ? 1 : kind == 3 ? 4 : 2); op(0x04); op(0x7F);
      L1Ptr();
      if (kind == 0) meml(0x2D, 0);
      else if (kind == 3) { meml(0x28, 0); Bswap32(); }
      else { meml(0x2F, 0); Bswap16(); }
      Else();
    }
    if (UseMap())
    {
      MapPtr(kind == 0 ? 1 : kind == 3 ? 4 : 2); get(M0); op(0x04); op(0x7F);
      get(M0);
      if (kind == 0) mem(0x2D, 0);
      else if (kind == 3) { mem(0x28, 0); Bswap32(); }
      else { mem(0x2F, 0); Bswap16(); }
      Else();
    }
    if (kind == 0) { get(T0); call(FN_R8); }
    else
    {
      IoCheck(); op(0x04); op(0x7F);
      get(T0); call(kind == 3 ? FN_IO_R32 : FN_IO_R16);
      Else(); get(T0); call(kind == 3 ? FN_R32 : FN_R16); End();
    }
    if (UseMap()) End();
    if (UseL1()) End();
    End();
  }
  void Read64()  // pushes i64
  {
    if (direct)
    {
      DirectPtr(); memb(0x28, 0); Bswap32(); op(0xAD); I64(32); op(0x86);
      DirectPtr(); I32(4); op(0x6A); memb(0x28, 0); Bswap32(); op(0xAD); op(0x84);
      return;
    }
    if (!s_fast_ram) { get(T0); call(FN_R64); return; }
    RamCheck(); op(0x04); op(0x7E);
    RamPtr(); memb(0x28, 0); Bswap32(); op(0xAD); I64(32); op(0x86);
    RamPtr(); I32(4); op(0x6A); memb(0x28, 0); Bswap32(); op(0xAD); op(0x84);
    Else();
    if (UseL1())
    {
      L1Check(8); op(0x04); op(0x7E);
      L1Ptr(); meml(0x28, 0); Bswap32(); op(0xAD); I64(32); op(0x86);
      L1Ptr(); I32(4); op(0x6A); meml(0x28, 0); Bswap32(); op(0xAD); op(0x84);
      Else();
    }
    if (UseMap())
    {
      MapPtr(8); get(M0); op(0x04); op(0x7E);
      get(M0); mem(0x28, 0); Bswap32(); op(0xAD); I64(32); op(0x86);
      get(M0); I32(4); op(0x6A); mem(0x28, 0); Bswap32(); op(0xAD); op(0x84);
      Else();
    }
    get(T0); call(FN_R64);
    if (UseMap()) End();
    if (UseL1()) End();
    End();
  }
  // value in local `v` (i32), kind: 0 u8, 1 u16, 3 u32
  void Write(int kind, int v)
  {
    if (direct)
    {
      DirectPtr(); get(v);
      if (kind == 0) memb(0x3A, 0);
      else if (kind == 3) { Bswap32(); memb(0x36, 0); }
      else { I32(0xFFFF); op(0x71); Bswap16(); memb(0x3B, 0); }
      return;
    }
    if (!s_fast_ram) { get(v); get(T0); call(kind == 0 ? FN_W8 : kind == 3 ? FN_W32 : FN_W16); return; }
    RamCheck(); If();
    RamPtr(); get(v);
    if (kind == 0) memb(0x3A, 0);
    else if (kind == 3) { Bswap32(); memb(0x36, 0); }
    else { I32(0xFFFF); op(0x71); Bswap16(); memb(0x3B, 0); }
    Else();
    if (UseL1())
    {
      L1Check(kind == 0 ? 1 : kind == 3 ? 4 : 2); If();
      L1Ptr(); get(v);
      if (kind == 0) meml(0x3A, 0);
      else if (kind == 3) { Bswap32(); meml(0x36, 0); }
      else { I32(0xFFFF); op(0x71); Bswap16(); meml(0x3B, 0); }
      Else();
    }
    GatherPipeCheck(); If(); GpWrite(kind, v);
    Else();
    if (UseMap())
    {
      MapPtr(kind == 0 ? 1 : kind == 3 ? 4 : 2); get(M0); If();
      get(M0); get(v);
      if (kind == 0) mem(0x3A, 0);
      else if (kind == 3) { Bswap32(); mem(0x36, 0); }
      else { I32(0xFFFF); op(0x71); Bswap16(); mem(0x3B, 0); }
      Else();
    }
    if (kind == 0) { get(v); get(T0); call(FN_W8); }
    else
    {
      IoCheck(); If(); get(v); get(T0); call(kind == 3 ? FN_IO_W32 : FN_IO_W16);
      Else(); get(v); get(T0); call(kind == 3 ? FN_W32 : FN_W16); End();
    }
    if (UseMap()) End();
    End();
    if (UseL1()) End();
    End();
  }
  void Write64(int v)  // value in i64 local `v`
  {
    if (direct)
    {
      DirectPtr(); get(v); I64(32); op(0x88); op(0xA7); Bswap32(); memb(0x36, 0);
      DirectPtr(); I32(4); op(0x6A); get(v); op(0xA7); Bswap32(); memb(0x36, 0);
      return;
    }
    if (!s_fast_ram) { get(v); get(T0); call(FN_W64); return; }
    RamCheck(); If();
    RamPtr(); get(v); I64(32); op(0x88); op(0xA7); Bswap32(); memb(0x36, 0);
    RamPtr(); I32(4); op(0x6A); get(v); op(0xA7); Bswap32(); memb(0x36, 0);
    Else();
    if (UseL1())
    {
      L1Check(8); If();
      L1Ptr(); get(v); I64(32); op(0x88); op(0xA7); Bswap32(); meml(0x36, 0);
      L1Ptr(); I32(4); op(0x6A); get(v); op(0xA7); Bswap32(); meml(0x36, 0);
      Else();
    }
    GatherPipeCheck(); If();
    get(v); I64(32); op(0x88); op(0xA7); set(M1); GpWrite(3, M1);
    get(v); op(0xA7); set(M1); GpWrite(3, M1);
    Else();
    if (UseMap())
    {
      MapPtr(8); get(M0); If();
      get(M0); get(v); I64(32); op(0x88); op(0xA7); Bswap32(); mem(0x36, 0);
      get(M0); I32(4); op(0x6A); get(v); op(0xA7); Bswap32(); mem(0x36, 0);
      Else();
    }
    get(v); get(T0); call(FN_W64);
    if (UseMap()) End();
    End();
    if (UseL1()) End();
    End();
  }
  // Append to Dolphin's gather pipe buffer directly (big-endian, like the console); hand it to the
  // FIFO once s_gp_batch bytes (256) have collected; Dolphin then does its bookkeeping once for all
  // of them. The buffer holds 512 bytes, so the check after each write is enough; the CPU loop and
  // idle skips hand over the rest. kind: 0 u8, 1 u16, 3 u32; value in local v.
  void GpWrite(int kind, int v)
  {
    const u32 pp = addr(&s_ppc->gather_pipe_ptr), base = addr(&s_ppc->gather_pipe_base_ptr);
    const u32 size = kind == 0 ? 1 : kind == 3 ? 4 : 2;
    I32(pp); ld32(); tee(M0);
    get(v);
    if (kind == 0) mem(0x3A, 0);
    else if (kind == 3) { Bswap32(); mem(0x36, 0); }
    else { I32(0xFFFF); op(0x71); Bswap16(); mem(0x3B, 0); }
    A(pp); get(M0); I32(size); op(0x6A); tee(M0); st32();
    get(M0); A(base); ld32(); op(0x6B); I32(s_gp_batch); op(0x4F);  // count >= batch size
    If(); call(FN_GPCHECK); End();
  }
  // pushes 1 when T0 is a hardware register (0xCC00xxxx, data translation on, not the FIFO)
  void IoCheck()
  {
    get(T0); I32(0xFFFF0000u); op(0x71); I32(0xCC000000u); op(0x46);
    get(T0); I32(0xFFFFF000u); op(0x71); I32(0xCC008000u); op(0x47); op(0x71);
    A(addr(&s_ppc->msr)); ld32(); I32(4); op(0x76); I32(1); op(0x71); op(0x71);  // MSR.DR as 0/1
  }
  // pushes 1 when T0 is the graphics FIFO (with the standard 0xC0000000 mapping, data translation on)
  void GatherPipeCheck()
  {
    get(T0); I32(0xFFFFF000u); op(0x71); I32(0xCC008000u); op(0x46);
    A(addr(&s_ppc->msr)); ld32(); I32(4); op(0x76); I32(1); op(0x71); op(0x71);  // MSR.DR as 0/1
  }

  static u32 Mask(u32 mb, u32 me)
  {
    const u32 begin = 0xFFFFFFFFu >> mb, end = 0xFFFFFFFFu << (31 - me);
    return mb <= me ? (begin & end) : (begin | end);
  }

  // effective address -> T0
  void EA_D(u32 inst)
  {
    const u32 ra = (inst >> 16) & 31;
    const u32 d = static_cast<u32>(static_cast<s32>(static_cast<s16>(inst & 0xFFFF)));
    if (ra) { G(ra); I32(d); op(0x6A); } else I32(d);
    set(T0);
    direct = s_direct_abi && (ra == 1 || ra == 2 || ra == 13);
  }
  // EABI: r1 (stack), r2 and r13 (small data areas) always point into main RAM, so accesses based on
  // them skip the RAM check and address the RAM buffer directly (masked to its 32 MB allocation)
  bool direct = false;
  void DirectPtr() { get(T0); I32(s_ram_mask); op(0x71); }  // + s_ram_base via memb
  void EA_X(u32 inst)
  {
    direct = false;
    const u32 ra = (inst >> 16) & 31, rb = (inst >> 11) & 31;
    if (ra) { G(ra); G(rb); op(0x6A); } else G(rb);
    set(T0);
  }
  // kind: 0 u8, 1 u16, 2 s16, 3 u32
  void Load(const Op& o, bool indexed, int kind, bool update)
  {
    const u32 rd = (o.inst >> 21) & 31, ra = (o.inst >> 16) & 31;
    indexed ? EA_X(o.inst) : EA_D(o.inst);
    Read(kind);
    if (kind == 2) op(0xC1);
    set(T1);
    CheckExc(o);
    setG(rd, T1);
    if (update) setG(ra, T0);
  }
  void Store(const Op& o, bool indexed, int kind, bool update)  // kind: 0 u8, 1 u16, 3 u32
  {
    const u32 rs = (o.inst >> 21) & 31, ra = (o.inst >> 16) & 31;
    indexed ? EA_X(o.inst) : EA_D(o.inst);
    G(rs); set(M1); Write(kind, M1);
    CheckExc(o);
    if (update) setG(ra, T0);
  }
  void LoadF(const Op& o, bool indexed, bool dbl, bool update)
  {
    const u32 fd = (o.inst >> 21) & 31, ra = (o.inst >> 16) & 31;
    indexed ? EA_X(o.inst) : EA_D(o.inst);
    if (dbl)
    {
      Read64(); set(L0);
      CheckExc(o);
      get(L0); setFB(fd, 0);
    }
    else
    {
      Read(3); set(T1);
      CheckExc(o);
      get(T1); op(0xBE); op(0xBB); set(D0);
      get(D0); setF(fd, 0);
      get(D0); setF(fd, 8);
    }
    if (update) setG(ra, T0);
  }
  void StoreF(const Op& o, bool indexed, bool dbl, bool update)
  {
    const u32 fs = (o.inst >> 21) & 31, ra = (o.inst >> 16) & 31;
    indexed ? EA_X(o.inst) : EA_D(o.inst);
    if (dbl) { FB(fs, 0); set(L1); Write64(L1); }
    else { F(fs); op(0xB6); op(0xBC); set(M1); Write(3, M1); }
    CheckExc(o);
    if (update) setG(ra, T0);
  }

  // Paired-single quantized load/store. The block is specialised for the format (float, u8, u16, s8,
  // s16) and scale that the GQR register holds when the block is translated; a quick check at run time
  // sends any other GQR setting to the interpreter function, which is exact.
  void F32(float f)
  {
    u32 v;
    std::memcpy(&v, &f, 4);
    op(0x43); for (int k = 0; k < 4; k++) c.byte((v >> (8 * k)) & 0xFF);
  }
  static float QScale(u32 scale, bool store)  // 2^scale (store) / 2^-scale (load), scale = signed 6 bits
  {
    const int e = scale < 32 ? static_cast<int>(scale) : static_cast<int>(scale) - 64;
    return std::ldexp(1.0f, store ? e : -e);
  }
  // ps value (f64 on stack) -> quantized integer (i32 on stack), as Dolphin's ScaleAndClamp
  void Quantize(u32 type, float scale)
  {
    static const float lo[8] = {0, 0, 0, 0, 0, 0, -128, -32768}, hi[8] = {0, 0, 0, 0, 255, 65535, 127, 32767};
    op(0xB6); F32(scale); op(0x94); F32(hi[type]); op(0x96); F32(lo[type]); op(0x97);
    op(0xFC); c.uleb(0);  // i32.trunc_sat_f32_s
    I32(type == 4 || type == 6 ? 0xFF : 0xFFFF); op(0x71);
  }
  // integer (i32 on stack, zero-extended) -> f64 on stack, as Dolphin's dequantize
  void Dequantize(u32 type, float scale)
  {
    if (type == 6) op(0xC0);       // i32.extend8_s
    else if (type == 7) op(0xC1);  // i32.extend16_s
    op(0xB2); F32(scale); op(0x94); op(0xBB);
  }
  bool Psq(const Op& o, bool store, bool update)
  {
    const u32 inst = o.inst;
    const u32 rd = (inst >> 21) & 31, ra = (inst >> 16) & 31;
    const bool w = (inst >> 15) & 1;
    const u32 i = (inst >> 12) & 7;
    const u32 d = static_cast<u32>(static_cast<s32>(inst << 20) >> 20);
    const u32 gqr = s_ppc->spr[SPR_GQR0 + i];
    const u32 type = store ? (gqr & 7) : ((gqr >> 16) & 7);
    const u32 scale = store ? ((gqr >> 8) & 0x3F) : ((gqr >> 24) & 0x3F);
    if (type >= 1 && type <= 3)
      return false;
    const u32 mask = store ? 0x3F07u : 0x3F070000u;
    const float q = QScale(scale, store);
    const int size = type == 0 ? 4 : (type == 4 || type == 6) ? 1 : 2;  // bytes per value
    if (ra) { G(ra); I32(d); op(0x6A); } else I32(d);
    tee(T0); set(T3);
    direct = s_direct_abi && (ra == 1 || ra == 2 || ra == 13);
    A(spr(SPR_GQR0 + i)); ld32(); I32(mask); op(0x71); I32(gqr & mask); op(0x46);
    If();
    if (!store)
    {
      auto one = [&](int dst) {  // value at T0 -> f64 local dst
        if (type == 0) { Read(3); op(0xBE); op(0xBB); }
        else { Read(size == 1 ? 0 : 1); Dequantize(type, q); }
        set(dst);
      };
      one(D0);
      if (w) { op(0x44); for (int k = 0; k < 8; k++) c.byte(k == 7 ? 0x3F : k == 6 ? 0xF0 : 0); set(D1); }
      else { get(T3); I32(size); op(0x6A); set(T0); one(D1); }
      CheckExc(o);
      get(D0); setF(rd, 0);
      get(D1); setF(rd, 8);
    }
    else
    {
      auto conv = [&](u32 off) {  // ps slot -> i32 bits to store
        F(rd, off);
        if (type == 0) { op(0xB6); op(0xBC); }
        else Quantize(type, q);
      };
      const int kind = size == 1 ? 0 : size == 2 ? 1 : 3;
      if (w) { conv(0); set(M1); Write(kind, M1); }
      else if (size == 4) { conv(0); set(M1); Write(3, M1); get(T3); I32(4); op(0x6A); set(T0); conv(8); set(M1); Write(3, M1); }
      else
      {
        // a pair of 8/16-bit values is one 16/32-bit access, as on the console
        conv(0); I32(size * 8); op(0x74); conv(8); op(0x72); set(M1);
        Write(size == 1 ? 1 : 3, M1);
      }
      CheckExc(o);
    }
    if (update) setG(ra, T3);
    Else();
    Fallback(o);
    fallback_ops--;  // counted as translated: the expected format runs inline
    End();
    return true;
  }

  // lmw / stmw: unrolled word loads / stores; an unaligned address goes to the interpreter
  void Multiple(const Op& o, bool store)
  {
    const u32 rd = (o.inst >> 21) & 31;
    EA_D(o.inst);
    get(T0); set(T3);
    get(T3); I32(3); op(0x71); op(0x45);
    If();
    for (u32 r = rd; r <= 31; r++)
    {
      get(T3); I32((r - rd) * 4); op(0x6A); set(T0);
      if (store) { G(r); set(M1); Write(3, M1); CheckExc(o); }
      else { Read(3); set(T1); CheckExc(o); setG(r, T1); }
    }
    Else(); Fallback(o); fallback_ops--; End();
  }

  // crand / crandc / creqv / crnand / crnor / cror / crorc / crxor on Dolphin's CR format
  bool CrLogic(u32 inst, u32 sub)
  {
    if (!s_cache_cr) return false;
    const u32 d = (inst >> 21) & 31, a = (inst >> 16) & 31, b = (inst >> 11) & 31;
    CRBit(a); CRBit(b);
    switch (sub)
    {
    case 257: op(0x71); break;                                  // and
    case 129: I32(1); op(0x73); op(0x71); break;                // and not
    case 289: op(0x73); I32(1); op(0x73); break;                // eqv
    case 225: op(0x71); I32(1); op(0x73); break;                // nand
    case 33: op(0x72); I32(1); op(0x73); break;                 // nor
    case 449: op(0x72); break;                                  // or
    case 417: I32(1); op(0x73); op(0x72); break;                // or not
    default: op(0x73); break;                                   // xor
    }
    I32(1); op(0x71); set(T1);
    // rebuild the 4-bit field (LT GT EQ SO) with the new bit, then look up Dolphin's 64-bit value
    const u32 f = d >> 2, pos = d & 3;
    I32(0);
    for (u32 j = 0; j < 4; j++)
    {
      if (j == pos) get(T1); else CRBit(f * 4 + j);
      I32(3 - j); op(0x74); op(0x72);
    }
    I32(3); op(0x74); I32(addr(PowerPC::ConditionRegister::s_crTable.data())); op(0x6A); ld64();
    setCR(f);
    return true;
  }

  // dcbz on plain RAM: zero the 32-byte line directly; anything else goes to the interpreter
  void Dcbz(const Op& o)
  {
    EA_X(o.inst);
    get(T0); I32(~31u); op(0x71); set(T0);
    RamCheck();
    A(spr(SPR_HID0)); ld32(); I32(14); op(0x76); I32(1); op(0x71); op(0x71);  // HID0.DCE as 0/1
    If();
    RamPtr(); I32(s_ram_base); op(0x6A); I32(0); I32(32); op(0xFC); c.uleb(11); c.byte(0);  // memory.fill
    Else(); Fallback(o); fallback_ops--; End();
  }
  // dcbst / dcbi on plain RAM with the data cache not emulated do nothing
  void CacheNop(const Op& o, bool privileged)
  {
    EA_X(o.inst);
    RamCheck(); op(0x45);
    if (privileged) { A(addr(&s_ppc->msr)); ld32(); I32(1u << 14); op(0x71); op(0x72); }  // MSR.PR
    If(); Fallback(o); fallback_ops--; End();
  }

  // pushes the f64 result of an A-form arithmetic op on slot `off` (0 = ps0, 8 = ps1)
  bool FpExpr(u32 sub5, u32 a, u32 b, u32 cc, u32 off)
  {
    switch (sub5)
    {
    case 21: F(a, off); F(b, off); op(0xA0); return true;
    case 20: F(a, off); F(b, off); op(0xA1); return true;
    case 25: F(a, off); F(cc, off); op(0xA2); return true;
    case 18: F(a, off); F(b, off); op(0xA3); return true;
    case 29: F(a, off); F(cc, off); op(0xA2); F(b, off); op(0xA0); return true;
    case 28: F(a, off); F(cc, off); op(0xA2); F(b, off); op(0xA1); return true;
    case 31: F(a, off); F(cc, off); op(0xA2); F(b, off); op(0xA0); op(0x9A); return true;
    case 30: F(a, off); F(cc, off); op(0xA2); F(b, off); op(0xA1); op(0x9A); return true;
    default: return false;
    }
  }
  static bool IsFpArith(u32 sub5) { return sub5 == 18 || sub5 == 20 || sub5 == 21 || sub5 == 25 || (sub5 >= 28 && sub5 <= 31); }
  void RoundSingle() { op(0xB6); op(0xBB); }

  // Returns false when the instruction is not translated (caller emits the interpreter call).
  bool Inline(const Op& o, const Block& blk)
  {
    const u32 inst = o.inst;
    const u32 opcd = inst >> 26;
    const u32 rd = (inst >> 21) & 31, ra = (inst >> 16) & 31, rb = (inst >> 11) & 31;
    const u32 rs = rd;
    const u32 uimm = inst & 0xFFFF;
    const u32 simm = static_cast<u32>(static_cast<s32>(static_cast<s16>(uimm)));
    const bool rc = inst & 1;
    switch (opcd)
    {
    case 14:  // addi
      if (ra) { G(ra); I32(simm); op(0x6A); } else I32(simm);
      set(T0); setG(rd, T0); return true;
    case 15:  // addis
      if (ra) { G(ra); I32(uimm << 16); op(0x6A); } else I32(uimm << 16);
      set(T0); setG(rd, T0); return true;
    case 12: case 13:  // addic, addic.
      G(ra); set(T1); get(T1); I32(simm); op(0x6A); set(T0);
      get(T0); get(T1); op(0x49); set(T2); setCA(T2);
      setG(rd, T0); if (opcd == 13) CR0(T0); return true;
    case 8:  // subfic
      G(ra); set(T1); I32(simm); get(T1); op(0x6B); set(T0);
      get(T1); I32(simm); op(0x4D); set(T2); setCA(T2);
      setG(rd, T0); return true;
    case 7:  // mulli
      G(ra); I32(simm); op(0x6C); set(T0); setG(rd, T0); return true;
    case 24: G(rs); I32(uimm); op(0x72); set(T0); setG(ra, T0); return true;        // ori
    case 25: G(rs); I32(uimm << 16); op(0x72); set(T0); setG(ra, T0); return true;  // oris
    case 26: G(rs); I32(uimm); op(0x73); set(T0); setG(ra, T0); return true;        // xori
    case 27: G(rs); I32(uimm << 16); op(0x73); set(T0); setG(ra, T0); return true;  // xoris
    case 28: G(rs); I32(uimm); op(0x71); set(T0); setG(ra, T0); CR0(T0); return true;        // andi.
    case 29: G(rs); I32(uimm << 16); op(0x71); set(T0); setG(ra, T0); CR0(T0); return true;  // andis.
    case 21:  // rlwinm
    {
      const u32 sh = rb, m = Mask((inst >> 6) & 31, (inst >> 1) & 31);
      G(rs); if (sh) { I32(sh); op(0x77); } I32(m); op(0x71); set(T0); setG(ra, T0); if (rc) CR0(T0);
      return true;
    }
    case 20:  // rlwimi
    {
      const u32 sh = rb, m = Mask((inst >> 6) & 31, (inst >> 1) & 31);
      G(ra); I32(~m); op(0x71); G(rs); I32(sh); op(0x77); I32(m); op(0x71); op(0x72); set(T0);
      setG(ra, T0); if (rc) CR0(T0);
      return true;
    }
    case 23:  // rlwnm
    {
      const u32 m = Mask((inst >> 6) & 31, (inst >> 1) & 31);
      G(rs); G(rb); op(0x77); I32(m); op(0x71); set(T0); setG(ra, T0); if (rc) CR0(T0);
      return true;
    }
    case 11:  // cmpi
      G(ra); op(0xAC); I64(static_cast<s64>(static_cast<s32>(simm))); op(0x7D); FixSO(); setCR(rd >> 2);
      return true;
    case 10:  // cmpli
      G(ra); op(0xAD); I64(uimm); op(0x7D); FixSO(); setCR(rd >> 2);
      return true;
    case 18:  // b
    {
      u32 target = static_cast<u32>(static_cast<s32>(inst << 6) >> 6) & ~3u;
      if (!(inst & 2)) target += o.pc;
      if (!(o.flags & F_FOLLOW)) WriteNPC(target);
      if (inst & 1) { A(spr(SPR_LR)); I32(o.pc + 4); st32(); }
      return true;
    }
    case 16:  // bc
    case 19:  // bclr / bcctr
    {
      const u32 bo = rd, bi = ra;
      const u32 sub = (inst >> 1) & 0x3FF;
      if (opcd == 19 && (sub == 257 || sub == 129 || sub == 289 || sub == 225 || sub == 33 || sub == 449 ||
                         sub == 417 || sub == 193))
        return CrLogic(inst, sub);
      if (opcd == 19 && sub != 16 && sub != 528)
        return false;
      const bool is_ctr_target = opcd == 19 && sub == 528;
      if (o.flags & F_FOLLOW)  // unconditional bc the analyser followed
      {
        if (inst & 1) { A(spr(SPR_LR)); I32(o.pc + 4); st32(); }
        return true;
      }
      WriteNPC(o.pc + 4);
      if (!(bo & 4) && !is_ctr_target)
      {
        A(spr(SPR_CTR)); A(spr(SPR_CTR)); ld32(); I32(1); op(0x6B); st32();
      }
      // condition -> stack
      bool have = false;
      if (!(bo & 4) && !is_ctr_target)
      {
        A(spr(SPR_CTR)); ld32(); if (bo & 2) op(0x45); else { I32(0); op(0x47); }
        have = true;
      }
      if (!(bo & 16))
      {
        CRBit(bi);
        if (!(bo & 8)) op(0x45);
        if (have) op(0x71);
        have = true;
      }
      if (have) If();
      if (opcd == 16)
      {
        u32 target = simm & ~3u;
        if (!(inst & 2)) target += o.pc;
        WriteNPC(target);
      }
      else
      {
        A(addr(&s_ppc->npc)); A(spr(is_ctr_target ? SPR_CTR : SPR_LR)); ld32(); I32(~3u); op(0x71); st32();
      }
      if (have) End();
      if (inst & 1) { A(spr(SPR_LR)); I32(o.pc + 4); st32(); }  // LK sets LR whether or not taken
      return true;
    }
    case 32: Load(o, false, 3, false); return true;
    case 33: Load(o, false, 3, true); return true;
    case 34: Load(o, false, 0, false); return true;
    case 35: Load(o, false, 0, true); return true;
    case 40: Load(o, false, 1, false); return true;
    case 41: Load(o, false, 1, true); return true;
    case 42: Load(o, false, 2, false); return true;
    case 43: Load(o, false, 2, true); return true;
    case 36: Store(o, false, 3, false); return true;
    case 37: Store(o, false, 3, true); return true;
    case 38: Store(o, false, 0, false); return true;
    case 39: Store(o, false, 0, true); return true;
    case 44: Store(o, false, 1, false); return true;
    case 45: Store(o, false, 1, true); return true;
    case 56: case 57: case 60: case 61:  // psq_l, psq_lu, psq_st, psq_stu
      if (!s_fast_psq || (opcd & 1 && ra == 0)) return false;
      return Psq(o, opcd >= 60, opcd & 1);
    case 46:  // lmw
    case 47:  // stmw
      if (!s_fast_ram) return false;
      Multiple(o, opcd == 47); return true;
    case 48: LoadF(o, false, false, false); return true;
    case 49: LoadF(o, false, false, true); return true;
    case 50: LoadF(o, false, true, false); return true;
    case 51: LoadF(o, false, true, true); return true;
    case 52: StoreF(o, false, false, false); return true;
    case 53: StoreF(o, false, false, true); return true;
    case 54: StoreF(o, false, true, false); return true;
    case 55: StoreF(o, false, true, true); return true;
    case 31:
      return Inline31(o);
    case 59:  // single precision arithmetic
    {
      const u32 sub5 = (inst >> 1) & 31;
      if (!rc && !(o.flags & F_CHECK_EXC) && sub5 == 24)  // fres: Dolphin's estimate, both slots
      {
        F(rb); call(FN_FRES); set(D0); get(D0); setF(rd, 0); get(D0); setF(rd, 8);
        return true;
      }
      if (rc || (o.flags & F_CHECK_EXC) || !IsFpArith(sub5))
        return false;
      FpExpr(sub5, ra, rb, (inst >> 6) & 31, 0); RoundSingle(); set(D0);
      get(D0); setF(rd, 0); get(D0); setF(rd, 8);
      return true;
    }
    case 63:  // double precision
    {
      if (rc || (o.flags & F_CHECK_EXC))
        return false;
      const u32 sub5 = (inst >> 1) & 31, sub10 = (inst >> 1) & 0x3FF;
      if (IsFpArith(sub5))
      {
        FpExpr(sub5, ra, rb, (inst >> 6) & 31, 0); set(D0);
        get(D0); setF(rd, 0);
        return true;
      }
      if (sub5 == 23)  // fsel: a >= -0.0 ? c : b (NaN -> b)
      {
        F((inst >> 6) & 31); F(rb); F(ra); op(0x44); for (int k = 0; k < 8; k++) c.byte(k == 7 ? 0x80 : 0); op(0x66);
        op(0x1B); setF(rd, 0);
        return true;
      }
      if (sub5 == 26)  // frsqrte: Dolphin's bit-exact estimate (FPSCR not updated)
      {
        F(rb); call(FN_FRSQRTE); setF(rd, 0);
        return true;
      }
      switch (sub10)
      {
      case 12:  // frsp: round to single, both slots (as Dolphin's interpreter)
        F(rb); RoundSingle(); set(D0); get(D0); setF(rd, 0); get(D0); setF(rd, 8);
        return true;
      case 15:  // fctiwz (FPSCR flags not updated, as the other translated FP ops)
        F(rb); op(0xFC); c.uleb(2); set(T1);                                     // i32.trunc_sat_f64_s
        I32(0x80000000u); get(T1); F(rb); F(rb); op(0x62); op(0x1B); set(T1);   // NaN -> 0x80000000
        I64(0xFFF8000000000000ULL); get(T1); op(0xAD); op(0x84);
        // result 0 from a negative operand also sets bit 32, as Dolphin does
        I64(1ULL << 32); I64(0);
        get(T1); op(0x45); FB(rb, 0); I64(63); op(0x88); op(0xA7); op(0x71);
        op(0x1B); op(0x84); setFB(rd, 0);
        return true;
      case 72: FB(rb); setFB(rd, 0); return true;                                    // fmr
      case 40: FB(rb); I64(1ULL << 63); op(0x85); setFB(rd, 0); return true;         // fneg
      case 264: FB(rb); I64(~(1ULL << 63)); op(0x83); setFB(rd, 0); return true;     // fabs
      case 136: FB(rb); I64(1ULL << 63); op(0x84); setFB(rd, 0); return true;        // fnabs
      case 0: case 32:  // fcmpu / fcmpo
        I64(0xC000000100000001ULL); I64(0x0000000100000001ULL); I64(0x8000000100000000ULL); I64(0x8800000100000001ULL);
        F(ra); F(rb); op(0x61); op(0x1B);
        F(ra); F(rb); op(0x64); op(0x1B);
        F(ra); F(rb); op(0x63); op(0x1B);
        setCR(rd >> 2);
        return true;
      default: return false;
      }
    }
    case 4:  // paired singles
    {
      if (rc || (o.flags & F_CHECK_EXC))
        return false;
      const u32 sub5 = (inst >> 1) & 31, sub10 = (inst >> 1) & 0x3FF;
      if (IsFpArith(sub5))
      {
        const u32 fc = (inst >> 6) & 31;
        FpExpr(sub5, ra, rb, fc, 0); RoundSingle(); set(D0);
        FpExpr(sub5, ra, rb, fc, 8); RoundSingle(); set(D1);
        get(D0); setF(rd, 0); get(D1); setF(rd, 8);
        return true;
      }
      if (sub5 >= 10 && sub5 <= 15)
      {
        const u32 fc = (inst >> 6) & 31;
        auto out = [&](int slot, auto&& expr) { expr(); RoundSingle(); set(slot); };
        switch (sub5)
        {
        case 10:  // ps_sum0: ps0 = a0 + b1, ps1 = c1
          out(D0, [&] { F(ra, 0); F(rb, 8); op(0xA0); });
          F(fc, 8); set(D1); break;
        case 11:  // ps_sum1: ps0 = c0, ps1 = a0 + b1
          F(fc, 0); set(D0);
          out(D1, [&] { F(ra, 0); F(rb, 8); op(0xA0); }); break;
        case 12: case 13:  // ps_muls0 / ps_muls1
        {
          const u32 cs = sub5 == 12 ? 0 : 8;
          out(D0, [&] { F(ra, 0); F(fc, cs); op(0xA2); });
          out(D1, [&] { F(ra, 8); F(fc, cs); op(0xA2); }); break;
        }
        default:  // 14 / 15: ps_madds0 / ps_madds1
        {
          const u32 cs = sub5 == 14 ? 0 : 8;
          out(D0, [&] { F(ra, 0); F(fc, cs); op(0xA2); F(rb, 0); op(0xA0); });
          out(D1, [&] { F(ra, 8); F(fc, cs); op(0xA2); F(rb, 8); op(0xA0); }); break;
        }
        }
        get(D0); setF(rd, 0); get(D1); setF(rd, 8);
        return true;
      }
      u64 xor_mask = 0, and_mask = ~0ULL, or_mask = 0;
      switch (sub10)
      {
      case 72: break;                                // ps_mr
      case 40: xor_mask = 1ULL << 63; break;         // ps_neg
      case 264: and_mask = ~(1ULL << 63); break;     // ps_abs
      case 136: or_mask = 1ULL << 63; break;         // ps_nabs
      case 528: case 560: case 592: case 624:        // ps_merge00/01/10/11
      {
        const u32 offa = (sub10 == 592 || sub10 == 624) ? 8 : 0, offb = (sub10 == 560 || sub10 == 624) ? 8 : 0;
        FB(ra, offa); set(L0); FB(rb, offb); set(L1);
        get(L0); setFB(rd, 0); get(L1); setFB(rd, 8);
        return true;
      }
      default: return false;
      }
      for (u32 off = 0; off <= 8; off += 8)
      {
        FB(rb, off);
        if (xor_mask) { I64(xor_mask); op(0x85); }
        if (and_mask != ~0ULL) { I64(and_mask); op(0x83); }
        if (or_mask) { I64(or_mask); op(0x84); }
        set(off ? L1 : L0);
      }
      get(L0); setFB(rd, 0); get(L1); setFB(rd, 8);
      return true;
    }
    default:
      return false;
    }
  }

  bool Inline31(const Op& o)
  {
    const u32 inst = o.inst;
    const u32 rd = (inst >> 21) & 31, ra = (inst >> 16) & 31, rb = (inst >> 11) & 31;
    const u32 rs = rd;
    const bool rc = inst & 1;
    const u32 sub = (inst >> 1) & 0x3FF;
    auto logic = [&](u8 wop, bool not_b, bool not_result) {
      G(rs); G(rb); if (not_b) { I32(~0u); op(0x73); } op(wop); if (not_result) { I32(~0u); op(0x73); }
      set(T0); setG(ra, T0); if (rc) CR0(T0);
      return true;
    };
    auto dst = [&]() { setG(rd, T0); if (rc) CR0(T0); return true; };
    switch (sub)
    {
    case 86:  // dcbf: with the data cache not emulated Dolphin only invalidates translated code
      if (s_ppc->m_enable_dcache) return false;
      EA_X(inst); get(T0); call(FN_DCBF); return true;
    case 983:  // stfiwx: low word of ps0 as an integer
      EA_X(inst); FB(rs, 0); op(0xA7); set(M1); Write(3, M1); CheckExc(o); return true;
    case 146:  // mtmsr: fast when only MSR.EE changes and no interrupt is waiting to be taken
      A(addr(&s_ppc->msr)); ld32(); set(M0);
      G(rs); set(M1);
      get(M0); I32(1u << 14); op(0x71); op(0x45);                          // supervisor mode
      get(M0); get(M1); op(0x73); I32(~(1u << 15)); op(0x71); op(0x45); op(0x71);  // only EE differs
      get(M1); I32(1u << 15); op(0x71); op(0x45);
      A(addr(&s_ppc->Exceptions)); ld32(); op(0x45); op(0x72); op(0x71);   // EE off, or nothing pending
      If();
      A(addr(&s_ppc->msr)); get(M1); st32();
      WritePC(o.pc); WriteNPC(o.pc + 4);
      Else(); Fallback(o); fallback_ops--;
      End(); return true;
    case 83:  // mfmsr (privileged: user mode goes to the interpreter for the exception)
      A(addr(&s_ppc->msr)); ld32(); I32(1u << 14); op(0x71);
      If(); Fallback(o); fallback_ops--;
      Else(); A(addr(&s_ppc->msr)); ld32(); set(T1); setG(rd, T1);
      End(); return true;
    case 1014:  // dcbz
      if (!s_fast_ram || s_ppc->m_enable_dcache || Config::Get(Config::MAIN_LOW_DCBZ_HACK)) return false;
      Dcbz(o); return true;
    case 54:   // dcbst
    case 470:  // dcbi
      if (!s_fast_ram || s_ppc->m_enable_dcache) return false;
      CacheNop(o, sub == 470); return true;
    case 0:  // cmp
      G(ra); op(0xAC); G(rb); op(0xAC); op(0x7D); FixSO(); setCR(rd >> 2); return true;
    case 32:  // cmpl
      G(ra); op(0xAD); G(rb); op(0xAD); op(0x7D); FixSO(); setCR(rd >> 2); return true;
    case 266: G(ra); G(rb); op(0x6A); set(T0); return dst();   // add
    case 40: G(rb); G(ra); op(0x6B); set(T0); return dst();    // subf
    case 104: I32(0); G(ra); op(0x6B); set(T0); return dst();  // neg
    case 235: G(ra); G(rb); op(0x6C); set(T0); return dst();   // mullw
    case 75:  // mulhw
      G(ra); op(0xAC); G(rb); op(0xAC); op(0x7E); I64(32); op(0x88); op(0xA7); set(T0); return dst();
    case 11:  // mulhwu
      G(ra); op(0xAD); G(rb); op(0xAD); op(0x7E); I64(32); op(0x88); op(0xA7); set(T0); return dst();
    case 491:  // divw
      G(ra); set(T1); G(rb); set(T2);
      get(T2); op(0x45); get(T1); I32(0x80000000u); op(0x46); get(T2); I32(~0u); op(0x46); op(0x71); op(0x72);
      If(); get(T1); I32(31); op(0x75); set(T0); Else(); get(T1); get(T2); op(0x6D); set(T0); End();
      return dst();
    case 459:  // divwu
      G(ra); set(T1); G(rb); set(T2);
      get(T2); op(0x45); If(); I32(0); set(T0); Else(); get(T1); get(T2); op(0x6E); set(T0); End();
      return dst();
    case 10:  // addc
      G(ra); set(T1); get(T1); G(rb); op(0x6A); set(T0); get(T0); get(T1); op(0x49); set(T2); setCA(T2); return dst();
    case 8:  // subfc
      G(ra); set(T1); G(rb); set(T2); get(T2); get(T1); op(0x6B); set(T0);
      get(T1); get(T2); op(0x4D); set(T3); setCA(T3); return dst();
    case 138:  // adde
      G(ra); op(0xAD); G(rb); op(0xAD); op(0x7C); CA(); op(0xAD); op(0x7C); set(L0);
      get(L0); op(0xA7); set(T0); get(L0); I64(32); op(0x88); op(0xA7); set(T2); setCA(T2); return dst();
    case 136:  // subfe
      G(ra); I32(~0u); op(0x73); op(0xAD); G(rb); op(0xAD); op(0x7C); CA(); op(0xAD); op(0x7C); set(L0);
      get(L0); op(0xA7); set(T0); get(L0); I64(32); op(0x88); op(0xA7); set(T2); setCA(T2); return dst();
    case 202:  // addze
      G(ra); op(0xAD); CA(); op(0xAD); op(0x7C); set(L0);
      get(L0); op(0xA7); set(T0); get(L0); I64(32); op(0x88); op(0xA7); set(T2); setCA(T2); return dst();
    case 28: return logic(0x71, false, false);   // and
    case 444: return logic(0x72, false, false);  // or
    case 316: return logic(0x73, false, false);  // xor
    case 124: return logic(0x72, false, true);   // nor
    case 60: return logic(0x71, true, false);    // andc
    case 412: return logic(0x72, true, false);   // orc
    case 476: return logic(0x71, false, true);   // nand
    case 284: return logic(0x73, false, true);   // eqv
    case 24:  // slw
      G(rb); set(T1); I32(0); G(rs); get(T1); op(0x74); get(T1); I32(0x20); op(0x71); op(0x1B);
      set(T0); setG(ra, T0); if (rc) CR0(T0); return true;
    case 536:  // srw
      G(rb); set(T1); I32(0); G(rs); get(T1); op(0x76); get(T1); I32(0x20); op(0x71); op(0x1B);
      set(T0); setG(ra, T0); if (rc) CR0(T0); return true;
    case 792:  // sraw
      G(rb); I32(63); op(0x71); set(T1); G(rs); set(T2);
      get(T1); I32(0x20); op(0x71);
      If();
      get(T2); I32(31); op(0x75); set(T0); get(T2); I32(31); op(0x76); set(T3);
      Else();
      get(T2); get(T1); op(0x75); set(T0);
      get(T2); I32(0); op(0x48); get(T2); I32(1); get(T1); op(0x74); I32(1); op(0x6B); op(0x71); I32(0); op(0x47); op(0x71); set(T3);
      End();
      setCA(T3); setG(ra, T0); if (rc) CR0(T0); return true;
    case 824:  // srawi
    {
      const u32 sh = rb;
      G(rs); set(T2); get(T2); I32(sh); op(0x75); set(T0);
      if (sh) { get(T2); I32(0); op(0x48); get(T2); I32((1u << sh) - 1); op(0x71); I32(0); op(0x47); op(0x71); set(T3); }
      else { I32(0); set(T3); }
      setCA(T3); setG(ra, T0); if (rc) CR0(T0); return true;
    }
    case 954: G(rs); op(0xC0); set(T0); setG(ra, T0); if (rc) CR0(T0); return true;  // extsb
    case 922: G(rs); op(0xC1); set(T0); setG(ra, T0); if (rc) CR0(T0); return true;  // extsh
    case 26: G(rs); op(0x67); set(T0); setG(ra, T0); if (rc) CR0(T0); return true;   // cntlzw
    case 339:  // mfspr: registers that are plain storage in Dolphin
    case 467:  // mtspr: likewise
    {
      const u32 n = ((inst >> 16) & 31) | (((inst >> 11) & 31) << 5);
      const bool user_ok = n == SPR_LR || n == SPR_CTR;
      const bool plain = user_ok || (n >= SPR_GQR0 && n < SPR_GQR0 + 8) || (n >= SPR_SPRG0 && n <= SPR_SPRG0 + 3) ||
                         n == SPR_SRR0 || n == SPR_SRR1 || n == SPR_DAR || n == SPR_DSISR;
      if (!plain) return false;
      if (!user_ok)  // privileged: user mode takes the interpreter path (program exception)
      {
        A(addr(&s_ppc->msr)); ld32(); I32(1u << 14); op(0x71);
        If(); Fallback(o); fallback_ops--;
        Else();
      }
      if (sub == 339) { A(spr(n)); ld32(); set(T1); setG(rd, T1); }
      else { A(spr(n)); G(rs); st32(); }
      if (!user_ok) End();
      return true;
    }
    case 371:  // mftb
    {
      const u32 n = ((inst >> 16) & 31) | (((inst >> 11) & 31) << 5);
      if (n != SPR_TL && n != SPR_TU) return false;
      I32(n); call(FN_MFTB); set(T1); setG(rd, T1); return true;
    }
    case 23: Load(o, true, 3, false); return true;
    case 55: Load(o, true, 3, true); return true;
    case 87: Load(o, true, 0, false); return true;
    case 119: Load(o, true, 0, true); return true;
    case 279: Load(o, true, 1, false); return true;
    case 311: Load(o, true, 1, true); return true;
    case 343: Load(o, true, 2, false); return true;
    case 151: Store(o, true, 3, false); return true;
    case 183: Store(o, true, 3, true); return true;
    case 215: Store(o, true, 0, false); return true;
    case 247: Store(o, true, 0, true); return true;
    case 407: Store(o, true, 1, false); return true;
    case 439: Store(o, true, 1, true); return true;
    case 535: LoadF(o, true, false, false); return true;
    case 599: LoadF(o, true, true, false); return true;
    case 663: StoreF(o, true, false, false); return true;
    case 727: StoreF(o, true, true, false); return true;
    default:
      return false;
    }
  }

  // Whole function body for one block.
  // pc in T0: when time is left and nothing is pending, tail-call the next block if it exists
  void Chain()
  {
    if (s_chain_stats) { get(CONT); op(0x45);
    If(); A(addr(&gcw::g_shared.chain_stats[0])); A(addr(&gcw::g_shared.chain_stats[0])); ld32(); I32(1); op(0x6A); st32(); End(); }
    get(CONT);
    If();
    if (s_chain_stats) { A(addr(&gcw::g_shared.chain_stats[1])); A(addr(&gcw::g_shared.chain_stats[1])); ld32(); I32(1); op(0x6A); st32(); }  // attempts
    get(T0); I32(2); op(0x76); I32(JitBaseBlockCache::FAST_BLOCK_MAP_FALLBACK_MASK); op(0x71); I32(2); op(0x74);
    I32(s_fast_map); op(0x6A); ld32(); tee(M0);
    If();
    get(M0); I32(offsetof(JitBlockData, effectiveAddress)); op(0x6A); ld32(); get(T0); op(0x46);
    get(M0); I32(offsetof(JitBlockData, feature_flags)); op(0x6A); ld32();
    A(addr(&s_ppc->feature_flags)); ld32(); op(0x46); op(0x71);
    If();
    get(M0); I32(offsetof(JitBlockData, normalEntry)); op(0x6A); ld32(); tee(M1);  // Block*
    get(M1); ld32();                                                                    // Block::fn
    op(0x13); c.uleb(0); c.uleb(0);  // return_call_indirect (type 0, table 0)
    End(); End(); End();
  }

  // Block exit after op o; `depth` = number of open blocks/ifs between here and the loop.
  void Exit(const Op& o, const Block& blk, u32 depth)
  {
    // pc = npc; downcount -= cycles; performance counters when the game enabled them
    A(addr(&s_ppc->pc)); A(addr(&s_ppc->npc)); ld32(); tee(T0); st32();
    SubDowncount(o.downcount);
    if (blk.perfmon) { I32(o.downcount); I32(blk.num_load_stores); I32(blk.num_fp); call(FN_PERF); }
    // a block that jumps back to its own start keeps running while the time slice lasts
    // (a pending external or decrementer interrupt is only taken at the end of the time slice, in
    // CoreTiming::Advance, so it is no reason to stop chaining: before, every block returned to C++
    // while the game had such an interrupt masked)
    A(addr(&s_ppc->downcount)); ld32(); I32(0); op(0x4A);
    A(addr(&s_ppc->Exceptions)); ld32(); I32(s_chain_ext ? ~u32(EXCEPTION_EXTERNAL_INT | EXCEPTION_DECREMENTER) : ~0u); op(0x71);
    op(0x45); op(0x71); set(CONT);
    if (region.size() > 1)
    {
      // next block inside this function: jump there directly (registers stay in locals; with lazy
      // members they are written back first and the next member loads what it needs)
      if (lazy_members) Flush();
      u32 succ[2]; int ns = 0;
      Successors(o, succ, ns);
      for (int k = 0; k < ns; k++)
        for (const Member& m : region)
          if (m.start == succ[k])
          {
            get(T0); I32(m.start); op(0x46); get(CONT); op(0x71);
            If(); I32(m.idx); set(IDX); op(0x0C); c.uleb(depth + loop_off + 1); End();
          }
    }
    else
    {
      get(T0); I32(blk.start); op(0x46); get(CONT); op(0x71);
      if (lazy)
      {
        If(); Flush(); op(0x0C); c.uleb(depth + 1); End();  // registers are reloaded on the way round
      }
      else
      {
        op(0x0D); c.uleb(depth);  // br_if loop (registers stay in locals)
      }
    }
    if (!lazy_members) Flush();
    if (s_chain) Chain();
    op(0x0F);  // return
  }

  void Function(const Block& blk)
  {
    // pass 1: find the registers the block uses / writes (its code is thrown away)
    const u32 save_inline = inline_ops, save_fallback = fallback_ops;
    lazy = s_lazy_regs && !BranchesToStart(blk);
    pass2 = false;
    std::fill(std::begin(first_g), std::end(first_g), -1);
    std::fill(std::begin(first_f), std::end(first_f), -1);
    std::fill(std::begin(first_c), std::end(first_c), -1);
    std::memset(used, 0, sizeof(used)); std::memset(dirty, 0, sizeof(dirty));
    std::memset(f_used, 0, sizeof(f_used)); std::memset(f_dirty, 0, sizeof(f_dirty));
    std::memset(fused, 0, sizeof(fused)); std::memset(fdirty, 0, sizeof(fdirty));
    std::memset(ff_used, 0, sizeof(ff_used)); std::memset(ff_dirty, 0, sizeof(ff_dirty));
    std::memset(cused, 0, sizeof(cused)); std::memset(cdirty, 0, sizeof(cdirty));
    std::memset(fc_used, 0, sizeof(fc_used)); std::memset(fc_dirty, 0, sizeof(fc_dirty));
    Body(blk);
    inline_ops = save_inline; fallback_ops = save_fallback;
    std::memcpy(f_used, used, sizeof(used)); std::memcpy(f_dirty, dirty, sizeof(dirty));
    std::memcpy(ff_used, fused, sizeof(fused)); std::memcpy(ff_dirty, fdirty, sizeof(fdirty));
    std::memcpy(fc_used, cused, sizeof(cused)); std::memcpy(fc_dirty, cdirty, sizeof(cdirty));
    // pass 2: the real code (the used/dirty marks now track what has been touched so far)
    std::memset(used, 0, sizeof(used)); std::memset(dirty, 0, sizeof(dirty));
    std::memset(fused, 0, sizeof(fused)); std::memset(fdirty, 0, sizeof(fdirty));
    std::memset(cused, 0, sizeof(cused)); std::memset(cdirty, 0, sizeof(cdirty));
    pass2 = true;
    Body(blk);
  }
  void Region(const std::vector<const Block*>& blocks)
  {
    const u32 save_inline = inline_ops, save_fallback = fallback_ops;
    lazy = false;
    pass2 = false;
    std::memset(used, 0, sizeof(used)); std::memset(dirty, 0, sizeof(dirty));
    std::memset(f_used, 0, sizeof(f_used)); std::memset(f_dirty, 0, sizeof(f_dirty));
    std::memset(fused, 0, sizeof(fused)); std::memset(fdirty, 0, sizeof(fdirty));
    std::memset(ff_used, 0, sizeof(ff_used)); std::memset(ff_dirty, 0, sizeof(ff_dirty));
    std::memset(cused, 0, sizeof(cused)); std::memset(cdirty, 0, sizeof(cdirty));
    std::memset(fc_used, 0, sizeof(fc_used)); std::memset(fc_dirty, 0, sizeof(fc_dirty));
    RegionBody(blocks);
    inline_ops = save_inline; fallback_ops = save_fallback;
    std::memcpy(f_used, used, sizeof(used)); std::memcpy(f_dirty, dirty, sizeof(dirty));
    std::memcpy(ff_used, fused, sizeof(fused)); std::memcpy(ff_dirty, fdirty, sizeof(fdirty));
    std::memcpy(fc_used, cused, sizeof(cused)); std::memcpy(fc_dirty, cdirty, sizeof(cdirty));
    pass2 = true;
    RegionBody(blocks);
  }
  // Region whose members each work like a lazy plain block: registers are loaded before their first
  // use inside the member and written back when it is left, so entering the function does not load
  // everything every member might touch. Jumps between members stay inside the function.
  bool lazy_members = false;
  struct MemberInfo
  {
    int fg[32], ff[64], fc[8];
    bool u[32], d[32], fu[64], fd[64], cu[8], cd[8];
  };
  void RegionLazy(const std::vector<const Block*>& blocks)
  {
    const u32 save_inline = inline_ops, save_fallback = fallback_ops;
    const u32 n = static_cast<u32>(blocks.size());
    std::vector<MemberInfo> info(n);
    region.clear();
    for (u32 k = 0; k < n; k++) region.push_back({blocks[k]->start, k});
    lazy = true;
    lazy_members = true;
    for (u32 k = 0; k < n; k++)  // pass 1, one member at a time (code thrown away)
    {
      pass2 = false;
      std::fill(std::begin(first_g), std::end(first_g), -1);
      std::fill(std::begin(first_f), std::end(first_f), -1);
      std::fill(std::begin(first_c), std::end(first_c), -1);
      std::memset(used, 0, sizeof(used)); std::memset(dirty, 0, sizeof(dirty));
      std::memset(fused, 0, sizeof(fused)); std::memset(fdirty, 0, sizeof(fdirty));
      std::memset(cused, 0, sizeof(cused)); std::memset(cdirty, 0, sizeof(cdirty));
      c.b.clear();
      loop_off = 0;
      BodyOps(*blocks[k]);
      MemberInfo& m = info[k];
      std::memcpy(m.fg, first_g, sizeof(first_g)); std::memcpy(m.ff, first_f, sizeof(first_f)); std::memcpy(m.fc, first_c, sizeof(first_c));
      std::memcpy(m.u, used, sizeof(used)); std::memcpy(m.d, dirty, sizeof(dirty));
      std::memcpy(m.fu, fused, sizeof(fused)); std::memcpy(m.fd, fdirty, sizeof(fdirty));
      std::memcpy(m.cu, cused, sizeof(cused)); std::memcpy(m.cd, cdirty, sizeof(cdirty));
    }
    inline_ops = save_inline; fallback_ops = save_fallback;
    pass2 = true;
    c.b.clear();
    Locals();
    cur_op = 0;
    I32(0); set(IDX);
    op(0x03); op(0x40);                           // loop: dispatch
    for (u32 k = 0; k < n; k++) { op(0x02); op(0x40); }
    get(IDX); op(0x0E); c.uleb(n);
    for (u32 k = 0; k < n; k++) c.uleb(k);
    c.uleb(n - 1);
    for (u32 k = 0; k < n; k++)
    {
      End();
      loop_off = n - 1 - k;
      const MemberInfo& m = info[k];
      std::memcpy(first_g, m.fg, sizeof(first_g)); std::memcpy(first_f, m.ff, sizeof(first_f)); std::memcpy(first_c, m.fc, sizeof(first_c));
      std::memcpy(f_used, m.u, sizeof(f_used)); std::memcpy(f_dirty, m.d, sizeof(f_dirty));
      std::memcpy(ff_used, m.fu, sizeof(ff_used)); std::memcpy(ff_dirty, m.fd, sizeof(ff_dirty));
      std::memcpy(fc_used, m.cu, sizeof(fc_used)); std::memcpy(fc_dirty, m.cd, sizeof(fc_dirty));
      std::memset(used, 0, sizeof(used)); std::memset(dirty, 0, sizeof(dirty));
      std::memset(fused, 0, sizeof(fused)); std::memset(fdirty, 0, sizeof(fdirty));
      std::memset(cused, 0, sizeof(cused)); std::memset(cdirty, 0, sizeof(cdirty));
      BodyOps(*blocks[k]);
      op(0x00);
    }
    End();  // loop
    End();  // function
    lazy_members = false;
  }
  // lazy mode: load the registers whose first use is the current instruction
  void PreLoad()
  {
    for (u32 r = 0; r < 32; r++)
      if (first_g[r] == cur_op && f_used[r]) { I32(gpr(r)); ld32(); set(RL + r); }
    for (u32 k = 0; k < 64; k++)
      if (first_f[k] == cur_op && ff_used[k]) { I32(ps(k / 2, (k & 1) * 8)); ldf(); set(FL + k); }
    for (u32 f = 0; f < 8; f++)
      if (first_c[f] == cur_op && fc_used[f]) { I32(cr(f)); ld64(); set(CRL + f); }
  }
  // a direct branch back to the block's own start (blr / bctr not counted)
  static bool StaticSelfLoop(const Block& blk)
  {
    for (u32 i = 0; i < blk.nops; i++)
    {
      const Op& o = blk.ops[i];
      if (o.flags & (F_BROKEN | F_HLE)) continue;
      u32 succ[2]; int ns = 0;
      const u32 opcd = o.inst >> 26;
      if (opcd != 16 && opcd != 18) continue;
      Successors(o, succ, ns);
      if (succ[0] == blk.start) return true;
    }
    return false;
  }
  static bool BranchesToStart(const Block& blk)
  {
    for (u32 i = 0; i < blk.nops; i++)
    {
      const Op& o = blk.ops[i];
      const u32 inst = o.inst, opcd = inst >> 26;
      if (o.flags & (F_BROKEN | F_HLE)) continue;
      u32 target = 0;
      if (opcd == 18) target = (static_cast<u32>(static_cast<s32>(inst << 6) >> 6) & ~3u) + ((inst & 2) ? 0 : o.pc);
      else if (opcd == 16) target = (static_cast<u32>(static_cast<s32>(static_cast<s16>(inst & 0xFFFC)))) + ((inst & 2) ? 0 : o.pc);
      else if (opcd == 19) return true;  // blr / bctr: unknown target, assume it may loop
      else continue;
      if (target == blk.start) return true;
    }
    return false;
  }

  void Locals()
  {
    // locals: 4 x i32, 2 x i64, 3 x f64, 3 x i32 (memory / chaining scratch), 33 x i32 (GPRs, CONT),
    // 64 x f64 (FPRs), 8 x i64 (CR fields), 1 x i32 (region block index)
    c.uleb(8); c.uleb(4); c.byte(0x7F); c.uleb(2); c.byte(0x7E); c.uleb(3); c.byte(0x7C); c.uleb(3); c.byte(0x7F);
    c.uleb(33); c.byte(0x7F); c.uleb(64); c.byte(0x7C); c.uleb(8); c.byte(0x7E); c.uleb(1); c.byte(0x7F);
  }
  void Body(const Block& blk)
  {
    c.b.clear();
    Locals();
    cur_op = 0;
    if (!lazy) Reload();
    region.clear();
    region.push_back({blk.start, 0});
    loop_off = 0;
    op(0x03); op(0x40);  // loop
    BodyOps(blk);
    End();  // loop
    End();  // function
  }
  // ---- regions: several blocks in one function, connected by jumps inside it ----
  struct Member { u32 start, idx; };
  std::vector<Member> region;  // blocks of the function being generated (one entry for a plain block)
  u32 loop_off = 0;            // extra nesting between the current block's code and the dispatch loop
  void RegionBody(const std::vector<const Block*>& blocks)
  {
    c.b.clear();
    Locals();
    cur_op = 0;
    Reload();
    region.clear();
    for (u32 k = 0; k < blocks.size(); k++) region.push_back({blocks[k]->start, k});
    const u32 n = static_cast<u32>(blocks.size());
    I32(0); set(IDX);
    op(0x03); op(0x40);                           // loop: dispatch
    for (u32 k = 0; k < n; k++) { op(0x02); op(0x40); }  // one block label per member
    get(IDX); op(0x0E); c.uleb(n);                // br_table: member k -> end of label k
    for (u32 k = 0; k < n; k++) c.uleb(k);
    c.uleb(n - 1);
    for (u32 k = 0; k < n; k++)
    {
      End();                     // code of member k follows the end of its label
      loop_off = n - 1 - k;      // labels still open around it
      BodyOps(*blocks[k]);
      op(0x00);                  // unreachable: every member ends in an exit
    }
    End();  // loop
    End();  // function
  }
  // static successors of an exit after op o: where npc can point when it is not computed
  static void Successors(const Op& o, u32* out, int& n)
  {
    n = 0;
    const u32 inst = o.inst, opcd = inst >> 26;
    if (o.flags & F_BROKEN) { out[n++] = o.pc; return; }
    if (opcd == 18) { out[n++] = (static_cast<u32>(static_cast<s32>(inst << 6) >> 6) & ~3u) + ((inst & 2) ? 0 : o.pc); return; }
    if (opcd == 16)
    {
      out[n++] = static_cast<u32>(static_cast<s32>(static_cast<s16>(inst & 0xFFFC))) + ((inst & 2) ? 0 : o.pc);
      if (!(o.flags & F_CONDEXIT)) out[n++] = o.pc + 4;
      return;
    }
    out[n++] = o.pc + 4;  // conditional bclr/bcctr falling through, mtmsr, sc, ...
  }
  bool op_fb[4096] = {};  // profiling: which ops of the last block fell back to the interpreter
  void BodyOps(const Block& blk)
  {
    for (u32 i = 0; i < blk.nops; i++)
    {
      const Op& o = blk.ops[i];
      cur_op = static_cast<int>(i);
      if (lazy && pass2) PreLoad();
      if (o.flags & F_BROKEN)
      {
        WriteNPC(o.pc);
      }
      else
      {
        if (o.flags & F_CHECK_FPU)
        {
          A(addr(&s_ppc->msr)); ld32(); I32(1u << 13); op(0x71); op(0x45);
          If();
          A(addr(&s_ppc->Exceptions)); A(addr(&s_ppc->Exceptions)); ld32(); I32(EXCEPTION_FPU_UNAVAILABLE); op(0x72); st32();
          ExitWithException(o);
          End();
        }
        const size_t mark = c.b.size();
        direct = false;
        bool sd[32], sfd[64], scd[8];  // a failed attempt must not leave dirty marks behind
        std::memcpy(sd, dirty, sizeof(sd)); std::memcpy(sfd, fdirty, sizeof(sfd)); std::memcpy(scd, cdirty, sizeof(scd));
        const bool ok_inline = Inline(o, blk);
        direct = false;
        if (pass2 && i < 4096) op_fb[i] = !ok_inline;
        if (ok_inline)
          inline_ops++;
        else
        {
          c.b.resize(mark);
          std::memcpy(dirty, sd, sizeof(sd)); std::memcpy(fdirty, sfd, sizeof(sfd)); std::memcpy(cdirty, scd, sizeof(scd));
          Fallback(o);
        }
        if (o.flags & F_IDLE)
        {
          A(addr(&s_ppc->npc)); ld32(); I32(blk.start); op(0x46); If(); call(FN_IDLE); End();
        }
      }
      if (o.flags & F_CONDEXIT)
      {
        // taken (npc moved away from the next instruction): leave the block here
        A(addr(&s_ppc->npc)); ld32(); I32(o.pc + 4); op(0x47);
        If(); Exit(o, blk, 1); End();
      }
      if (o.flags & (F_END | F_BROKEN))
      {
        Exit(o, blk, 0);
        break;
      }
    }
  }
};

class WasmBlockCache final : public JitBaseBlockCache
{
public:
  explicit WasmBlockCache(JitBase& jit) : JitBaseBlockCache{jit} {}
  void DestroyBlock(JitBlock& block) override;

private:
  void WriteLinkBlock(const JitBlock::LinkData&, const JitBlock*) override {}
  void WriteDestroyBlock(const JitBlock&) override {}
};

class WasmJit final : public JitBase
{
public:
  explicit WasmJit(Core::System& system) : JitBase(system), m_block_cache(*this) {}
  ~WasmJit() override { FreeEverything(); s_jit = nullptr; }

  // translator features (?jitoff bits); read again on every cache clear, e.g. after a state load
  void ReadOptions()
  {
    s_chain = m_block_cache.GetEntryPoints() == nullptr &&  // only the fallback map layout is handled
              !(gcw::g_shared.jit_off & 2);
    s_fast_ram = !(gcw::g_shared.jit_off & 1);
    s_gp_batch = (gcw::g_shared.jit_off & 128) ? 32 : 256;
    s_chain_stats = (gcw::g_shared.jit_off & 256) != 0;
    s_prof_names = (gcw::g_shared.jit_off & 512) != 0;
    s_chain_ext = !(gcw::g_shared.jit_off & 4096);
    s_region_lazy = !(gcw::g_shared.jit_off & 8192);
    s_fast_l1 = !(gcw::g_shared.jit_off & 16384);
    s_fast_bat = !(gcw::g_shared.jit_off & 32768);
    MAX_REGION = (gcw::g_shared.jit_off & 1024) ? ((gcw::g_shared.jit_off & 2048) ? 32 : 8) : ((gcw::g_shared.jit_off & 2048) ? 16 : 4);
    s_fast_psq = !(gcw::g_shared.jit_off & 4);
    s_cache_cr = !(gcw::g_shared.jit_off & 8);
    s_lazy_regs = !(gcw::g_shared.jit_off & 16);
    s_regions = !(gcw::g_shared.jit_off & 32);  // regions: several blocks per function (?jitoff=32 turns them off)
    s_direct_abi = !(gcw::g_shared.jit_off & 64);
  }

  bool Init() override
  {
    if (!CheckValidity())
      return false;
    RefreshConfig();
    jo.enableBlocklink = false;
    // bigger blocks: follow unconditional branches / calls (and their returns) and continue past
    // conditional branches, as Dolphin's own JITs do (no instruction reordering options)
    analyzer.SetOption(PPCAnalyst::PPCAnalyzer::OPTION_BRANCH_FOLLOW);
    analyzer.SetOption(PPCAnalyst::PPCAnalyzer::OPTION_CONDITIONAL_CONTINUE);
    if (!m_block_cache.Init())
      return false;
    code_block.m_stats = &js.st;
    code_block.m_gpa = &js.gpa;
    code_block.m_fpa = &js.fpa;

    s_system = &m_system;
    s_ppc = &m_ppc_state;
    s_interp = &m_system.GetInterpreter();
    s_mmu = &m_system.GetMMU();
    s_power_pc = &m_system.GetPowerPC();
    s_core_timing = &m_system.GetCoreTiming();
    s_jit = this;
    s_ram_base = static_cast<u32>(reinterpret_cast<uintptr_t>(m_system.GetMemory().GetRAM()));
    s_l1_base = static_cast<u32>(reinterpret_cast<uintptr_t>(m_system.GetMemory().GetL1Cache()));
    s_l1_size = s_l1_base ? m_system.GetMemory().GetL1CacheSize() : 0;
    s_dbat = static_cast<u32>(reinterpret_cast<uintptr_t>(m_system.GetMMU().GetDBATTable().data()));
    s_vmem_base = static_cast<u32>(reinterpret_cast<uintptr_t>(m_system.GetMemory().GetFakeVMEM()));
    s_vmem_mask = s_vmem_base ? m_system.GetMemory().GetFakeVMemMask() : 0;
    s_ram_limit = m_system.GetMemory().GetRamSizeReal() - 8;
    s_ram_mask = m_system.GetMemory().GetRamMask();
    s_fast_map = static_cast<u32>(reinterpret_cast<uintptr_t>(m_block_cache.GetFastBlockMapFallback()));
    gcw::g_shared.dbg_pc_ptr = static_cast<u32>(reinterpret_cast<uintptr_t>(&m_ppc_state.pc));
    gcw::g_shared.dbg_ram_ptr = s_ram_base;
    ReadOptions();
    m_reset_table = true;
    gcw::g_shared.jit_blocks = 0;
    gcw::g_shared.jit_modules = 0;
    gcw::g_shared.jit_inline_ops = 0;
    gcw::g_shared.jit_fallback_ops = 0;
    return true;
  }
  void Shutdown() override { m_block_cache.Shutdown(); }
  bool HandleFault(uintptr_t, SContext*) override { return false; }

  void ClearCache() override
  {
    m_block_cache.Clear();
    RefreshConfig();
    ReadOptions();
    Host_JitCacheInvalidation();
  }

  void Run() override
  {
    auto& core_timing = m_system.GetCoreTiming();
    const CPU::State* state_ptr = m_system.GetCPU().GetStatePtr();
    while (*state_ptr == CPU::State::Running)
    {
      gcw::g_shared.ph_cpu = 2;
      m_system.GetGPFifo().FastCheckGatherPipe();  // hand over what the batched writes left behind
      core_timing.Advance();
      if (!m_pending.empty() && (m_pending.size() >= BATCH_BLOCKS || ++m_waited >= BATCH_SLICES))
      {
        gcw::g_shared.ph_cpu = 8;
        CompilePending();
      }
      gcw::g_shared.ph_cpu = 1;
      do
      {
        ExecuteOneBlock();
      } while (m_ppc_state.downcount > 0 && *state_ptr == CPU::State::Running);
    }
  }
  void SingleStep() override
  {
    m_system.GetCoreTiming().Advance();
    ExecuteOneBlock();
  }

  void Jit(u32 em_address) override
  {
    ReapDead();
    const u32 next_pc = analyzer.Analyze(em_address, &code_block, &m_code_buffer, m_code_buffer.size());
    if (code_block.m_memory_exception)
    {
      m_ppc_state.npc = next_pc;
      m_ppc_state.Exceptions |= EXCEPTION_ISI;
      m_system.GetPowerPC().CheckExceptions();
      return;
    }
    JitBlock* b = m_block_cache.AllocateBlock(em_address);
    Block* blk = Build(em_address, b, next_pc);
    b->normalEntry = b->near_begin = b->near_end = reinterpret_cast<u8*>(blk);
    b->far_begin = b->far_end = nullptr;
    m_block_cache.FinalizeBlock(*b, jo.enableBlocklink, code_block, m_code_buffer);
  }

  void EraseSingleBlock(const JitBlock& block) override { m_block_cache.EraseSingleBlock(block); }
  std::vector<MemoryStats> GetMemoryStats() const override { return {}; }
  std::size_t DisassembleNearCode(const JitBlock&, std::ostream&) const override { return 0; }
  std::size_t DisassembleFarCode(const JitBlock&, std::ostream&) const override { return 0; }
  JitBaseBlockCache* GetBlockCache() override { return &m_block_cache; }
  const char* GetName() const override { return "WebAssembly translator"; }
  const CommonAsmRoutinesBase* GetAsmRoutines() override { return nullptr; }

  // A block was invalidated. It may be the one running right now, so only remember it.
  void OnDestroy(Block* blk)
  {
    if (!blk)
      return;
    if (blk->state == 1)
      std::erase(m_pending, blk);
    // a region function that contains this block's code is stale now: send its entry block back to
    // tier 0 (it is translated again when it gets hot)
    if (auto it = m_users.find(blk); it != m_users.end())
    {
      const std::vector<Block*> entries = it->second;
      for (Block* e : entries)
        if (e != blk) Demote(e);
      m_users.erase(blk);
    }
    ForgetRegion(blk);
    m_dead.push_back(blk);
  }
  void ForgetRegion(Block* entry)
  {
    auto it = m_members.find(entry);
    if (it == m_members.end()) return;
    for (Block* m : it->second)
      if (auto u = m_users.find(m); u != m_users.end()) std::erase(u->second, entry);
    m_members.erase(it);
  }
  void Demote(Block* e)
  {
    ForgetRegion(e);
    if (e->table_index >= 0) { m_release.push_back(e->table_index); e->table_index = -1; }
    e->fn = &RunInterpreted;
    e->state = 0;
    e->hits = 0;
  }
  // Region: the block plus blocks reachable through known jumps that already exist (breadth first)
  std::vector<Block*> BuildRegion(Block* entry)
  {
    std::vector<Block*> out{entry};
    if (!s_regions) return out;
    for (size_t q = 0; q < out.size() && out.size() < MAX_REGION; q++)
    {
      const Block* b = out[q];
      for (u32 i = 0; i < b->nops && out.size() < MAX_REGION; i++)
      {
        const Op& o = b->ops[i];
        if (!(o.flags & (F_END | F_BROKEN | F_CONDEXIT))) continue;
        u32 succ[2]; int ns = 0;
        Gen::Successors(o, succ, ns);
        for (int k = 0; k < ns && out.size() < MAX_REGION; k++)
        {
          JitBlock* jb = m_block_cache.GetBlockFromStartAddress(succ[k], m_ppc_state.feature_flags);
          if (!jb) continue;
          Block* nb = reinterpret_cast<Block*>(jb->normalEntry);
          if (!nb || nb->state == 3 || nb->hits < HOT_THRESHOLD / 2 && nb->state == 0 ||
              std::find(out.begin(), out.end(), nb) != out.end()) continue;
          bool hle = false;
          for (u32 j = 0; j < nb->nops; j++) hle |= (nb->ops[j].flags & F_HLE) != 0;
          if (!hle) out.push_back(nb);
        }
      }
    }
    return out;
  }
  std::unordered_map<Block*, std::vector<Block*>> m_members;  // region entry -> blocks in its function
  std::unordered_map<Block*, std::vector<Block*>> m_users;    // block -> region entries containing it
  std::vector<int> m_release;                                  // table slots of demoted region functions
  void Queue(Block* blk)
  {
    blk->state = 1;
    if (m_pending.empty())
      m_waited = 0;
    m_pending.push_back(blk);
  }

private:
  void ExecuteOneBlock()
  {
    gcw::g_shared.ph_cpu = 0;
    const u8* entry = m_block_cache.Dispatch();
    gcw::g_shared.ph_cpu = 1;
    if (!entry)
    {
      Jit(m_ppc_state.pc);
      return;
    }
    Block* blk = reinterpret_cast<Block*>(const_cast<u8*>(entry));
    gcw::g_shared.jit_cnt[3]++;
    blk->fn(blk);
  }

  // Tier 0: run a block through Dolphin's interpreter functions.
  static void RunInterpreted(Block* blk)
  {
    gcw::g_shared.ph_cpu = 7;
    struct Back { ~Back() { gcw::g_shared.ph_cpu = 1; } } back;
    auto& ppc = *s_ppc;
    if (blk->state == 0 && ++blk->hits >= HOT_THRESHOLD)
      s_jit->Queue(blk);
    for (const Op* o = blk->ops;; ++o)
    {
      const u16 f = o->flags;
      if (f & F_BROKEN)
      {
        ppc.npc = o->pc;
      }
      else if (f & F_HLE)
      {
        ppc.pc = o->pc;
        HLE::Execute(Core::CPUThreadGuard{*s_system}, o->pc, o->inst);
      }
      else
      {
        if ((f & F_CHECK_FPU) && !ppc.msr.FP)
        {
          ppc.pc = o->pc;
          ppc.downcount -= o->downcount;
          ppc.Exceptions |= EXCEPTION_FPU_UNAVAILABLE;
          s_power_pc->CheckExceptions();
          return;
        }
        if (f & F_WRITE_PC)
        {
          ppc.pc = o->pc;
          ppc.npc = o->pc + 4;
        }
        if (f & F_FOLLOW)
        {
          if (o->inst & 1)  // bl / bcl that was followed: only LR changes
            ppc.spr[SPR_LR] = o->pc + 4;
          continue;
        }
        o->func(*s_interp, UGeckoInstruction(o->inst));
        if ((f & F_CONDEXIT) && ppc.npc != o->pc + 4)
        {
          ppc.pc = ppc.npc;
          ppc.downcount -= o->downcount;
          PowerPC::UpdatePerformanceMonitor(o->downcount, blk->num_load_stores, blk->num_fp, ppc);
          return;
        }
        if ((f & F_CHECK_EXC) && (ppc.Exceptions & (EXCEPTION_DSI | EXCEPTION_PROGRAM)) != 0)
        {
          ppc.pc = o->pc;
          ppc.downcount -= o->downcount;
          s_power_pc->CheckExceptions();
          return;
        }
        if ((f & F_IDLE) && ppc.npc == blk->start)
          s_core_timing->Idle();
      }
      if (f & (F_END | F_BROKEN))
      {
        ppc.pc = ppc.npc;
        ppc.downcount -= o->downcount;
        PowerPC::UpdatePerformanceMonitor(o->downcount, blk->num_load_stores, blk->num_fp, ppc);
        return;
      }
    }
  }

  static bool IsConditionalBranch(UGeckoInstruction inst)
  {
    const u32 opcd = inst.OPCD;
    return opcd == 16 || (opcd == 19 && (inst.SUBOP10 == 16 || inst.SUBOP10 == 528));
  }

  Block* Build(u32 em_address, JitBlock* b, u32 next_pc)
  {
    js.blockStart = em_address;
    js.firstFPInstructionFound = false;
    js.downcountAmount = 0;
    js.numLoadStoreInst = 0;
    js.numFloatingPointInst = 0;
    js.curBlock = b;

    std::vector<Op>& ops = m_build;
    ops.clear();
    // A small loop inside the block (conditional branch back over a few loads / integer ops) may be
    // the game waiting for an interrupt. Start a new block at the loop so Dolphin's idle-loop
    // detection (which only looks at loops that begin a block) sees it and skips the wait.
    u32 cut_at = 0, broken_pc = next_pc;
    for (u32 i = 1; i < code_block.m_num_instructions && !cut_at; i++)
    {
      const PPCAnalyst::CodeOp& br = m_code_buffer[i];
      if (br.inst.OPCD != 16 || br.branchAction == PPCAnalyst::BranchAction::Follow)
        continue;
      const u32 to = br.branchTo;
      if (to == em_address || to >= br.address || br.address - to > 6 * 4)
        continue;
      bool simple = false;
      for (u32 j = 0; j < i; j++)
      {
        const PPCAnalyst::CodeOp& op = m_code_buffer[j];
        if (op.address == to) simple = true;
        if (simple && op.address >= to &&
            op.opinfo->type != OpType::Integer && op.opinfo->type != OpType::Load)
        {
          simple = false;
          break;
        }
      }
      if (simple)
        cut_at = to;
    }
    bool has_hle = false, ended = false;
    for (u32 i = 0; i < code_block.m_num_instructions && !ended; i++)
    {
      PPCAnalyst::CodeOp& op = m_code_buffer[i];
      js.op = &op;
      js.compilerPC = op.address;
      js.downcountAmount += op.opinfo->num_cycles;
      if (op.opinfo->flags & FL_LOADSTORE)
        ++js.numLoadStoreInst;
      if (op.opinfo->flags & FL_USE_FPU)
        ++js.numFloatingPointInst;

      if (const auto hook = HLE::TryReplaceFunction(m_ppc_symbol_db, op.address, PowerPC::CoreMode::JIT))
      {
        has_hle = true;
        Op h{nullptr, hook.hook_index, op.address, 0, F_HLE};
        if (hook.type == HLE::HookType::Replace)
        {
          js.downcountAmount += js.st.numCycles;
          h.downcount = js.downcountAmount;
          h.flags |= F_END;
          ops.push_back(h);
          ended = true;
          break;
        }
        ops.push_back(h);
      }
      if (op.skip)
        continue;
      if (cut_at && op.address == cut_at && !ops.empty())
      {
        js.downcountAmount -= op.opinfo->num_cycles;  // this instruction runs in the next block
        broken_pc = cut_at;
        break;  // the loop gets its own block (see above); F_BROKEN below continues there
      }

      Op o{Interpreter::GetInterpreterOp(op.inst), op.inst.hex, op.address, js.downcountAmount, 0};
      if (!js.firstFPInstructionFound && (op.opinfo->flags & FL_USE_FPU) != 0)
      {
        o.flags |= F_CHECK_FPU;
        js.firstFPInstructionFound = true;
      }
      if ((jo.memcheck && (op.opinfo->flags & FL_LOADSTORE) != 0) ||
          (!op.canEndBlock && ShouldHandleFPExceptionForInstruction(&op)))
        o.flags |= F_CHECK_EXC;
      const bool last = i + 1 == code_block.m_num_instructions;
      if (op.branchAction == PPCAnalyst::BranchAction::Follow)
        o.flags |= F_FOLLOW;  // the next op is the branch target
      else if (op.canEndBlock && !last && IsConditionalBranch(op.inst))
        o.flags |= F_WRITE_PC | F_CONDEXIT;
      else if (op.canEndBlock)
        o.flags |= F_WRITE_PC | F_END;
      if (op.branchAction == PPCAnalyst::BranchAction::IdleLoop)
        o.flags |= F_IDLE;
      ops.push_back(o);
      if (o.flags & F_END)
        ended = true;
    }
    if (!ended)
      ops.push_back(Op{nullptr, 0, broken_pc, js.downcountAmount, F_BROKEN});

    Block* blk = static_cast<Block*>(std::malloc(sizeof(Block) + sizeof(Op) * ops.size()));
    blk->fn = &RunInterpreted;
    blk->start = em_address;
    blk->hits = 0;
    blk->nops = static_cast<u32>(ops.size());
    blk->num_load_stores = js.numLoadStoreInst;
    blk->num_fp = js.numFloatingPointInst;
    blk->table_index = -1;
    blk->perfmon = (m_ppc_state.feature_flags & FEATURE_FLAG_PERFMON) != 0;
    blk->state = has_hle ? 3 : 0;
    std::memcpy(blk->ops, ops.data(), sizeof(Op) * ops.size());
    return blk;
  }

  // Translate everything that is waiting into one module.
  void CompilePending()
  {
    ReapDead();
    std::vector<Block*> batch;
    batch.swap(m_pending);
    if (batch.empty())
      return;

    Gen gen;
    W code;  // code section body
    code.uleb(batch.size());
    std::vector<std::vector<Block*>> regions(batch.size());
    for (size_t bi = 0; bi < batch.size(); bi++)
    {
      Block* blk = batch[bi];
      regions[bi] = BuildRegion(blk);
      if (regions[bi].size() > 1)
      {
        std::vector<const Block*> members(regions[bi].begin(), regions[bi].end());
        bool loops = false;
        for (const Block* mb : members) loops |= Gen::StaticSelfLoop(*mb);
        if (s_region_lazy && !loops)
          gen.RegionLazy(members);
        else
          gen.Region(members);
      }
      else
      {
        gen.Function(*blk);
      }
      if (gcw::g_shared.dump_pc && blk->start == gcw::g_shared.dump_pc)  // debugging aid
      {
        static std::vector<u8> s_dump;
        s_dump = gen.c.b;
        gcw::g_shared.dbg_mod_ptr = static_cast<u32>(reinterpret_cast<uintptr_t>(s_dump.data()));
        gcw::g_shared.dbg_mod_len = static_cast<u32>(s_dump.size());
        gcw::g_shared.dump_pc = 0;
      }
      code.uleb(gen.c.b.size());
      code.append(gen.c);
      if (s_prof_names)
      {
        std::string line = fmt::format("{:08x} {}:", blk->start, blk->nops);
        for (u32 k = 0; k < blk->nops; k++)
          line += fmt::format(" {}{}", PPCTables::GetInstructionName(UGeckoInstruction{blk->ops[k].inst}, blk->ops[k].pc),
                              k < 4096 && gen.op_fb[k] ? "*" : "");
        if (FILE* f = std::fopen("/blocks.txt", "a")) { std::fprintf(f, "%s\n", line.c_str()); std::fclose(f); }
      }
    }

    W m;
    static const u8 header[] = {0, 'a', 's', 'm', 1, 0, 0, 0};
    m.b.assign(header, header + 8);
    {
      W t;  // types
      t.uleb(9);
      auto fn = [&](std::initializer_list<u8> params, std::initializer_list<u8> results) {
        t.byte(0x60);
        t.uleb(params.size());
        for (u8 p : params) t.byte(p);
        t.uleb(results.size());
        for (u8 r : results) t.byte(r);
      };
      fn({0x7F}, {});              // 0: block function
      fn({0x7F, 0x7F}, {});        // 1: interp / write
      fn({0x7F}, {0x7F});          // 2: read
      fn({}, {});                  // 3: checkexc / idle
      fn({0x7F, 0x7F, 0x7F}, {});  // 4: perf
      fn({0x7F}, {0x7E});          // 5: read64
      fn({0x7E, 0x7F}, {});        // 6: write64
      fn({0x7E}, {});              // 7: gather pipe write64
      fn({0x7C}, {0x7C});          // 8: f64 -> f64 (estimates)
      m.section(1, t);
    }
    {
      W im;  // imports: the program's (shared) memory and the helpers
      im.uleb(2 + FN_COUNT);
      im.str("e"); im.str("m"); im.byte(0x02); im.byte(0x03); im.uleb(1); im.uleb(65536);
      im.str("e"); im.str("t"); im.byte(0x01); im.byte(0x70); im.byte(0x00); im.uleb(0);
      static const struct { const char* name; u8 type; } fns[FN_COUNT] = {
          {"interp", 1}, {"r8", 2}, {"r16", 2}, {"r32", 2}, {"w8", 1}, {"w16", 1}, {"w32", 1},
          {"checkexc", 3}, {"idle", 3}, {"perf", 4}, {"r64", 5}, {"w64", 6},
          {"gp8", 0}, {"gp16", 0}, {"gp32", 0}, {"gp64", 7},
          {"io_r16", 2}, {"io_r32", 2}, {"io_w16", 1}, {"io_w32", 1}, {"gpcheck", 3},
          {"frsqrte", 8}, {"fres", 8}, {"dcbf", 0}, {"mftb", 2}};
      for (const auto& f : fns)
      {
        im.str("e"); im.str(f.name); im.byte(0x00); im.uleb(f.type);
      }
      m.section(2, im);
    }
    {
      W f;
      f.uleb(batch.size());
      for (size_t i = 0; i < batch.size(); i++) f.uleb(0);
      m.section(3, f);
    }
    {
      W ex;
      ex.uleb(batch.size());
      for (size_t i = 0; i < batch.size(); i++)
      {
        char name[16];
        std::snprintf(name, sizeof(name), "f%zu", i);
        ex.str(name); ex.byte(0x00); ex.uleb(FN_COUNT + i);
      }
      m.section(7, ex);
    }
    m.section(10, code);
    if (s_prof_names)
    {
      W nm;  // name section: function names b<pc> for profilers
      nm.uleb(batch.size());
      for (size_t i = 0; i < batch.size(); i++)
      {
        char name[16];
        std::snprintf(name, sizeof(name), "b%08x", batch[i]->start);
        nm.uleb(FN_COUNT + i); nm.str(name);
      }
      W body; body.str("name"); body.byte(1); body.uleb(nm.b.size()); body.append(nm);
      m.section(0, body);
    }

    std::vector<int> indices(batch.size());
    const bool ok = gcw_jit_instantiate(m.b.data(), static_cast<int>(m.b.size()),
                                        static_cast<int>(batch.size()), indices.data(), m_reset_table) != 0;
    m_reset_table = false;
    if (!ok && s_chain)
    {
      // probably no WebAssembly tail calls in this browser: translate again without chaining
      ERROR_LOG_FMT(DYNA_REC, "gc-webgpu translator: module rejected, retrying without block chaining");
      s_chain = false;
      m_pending.swap(batch);
      return;
    }
    for (size_t i = 0; i < batch.size(); i++)
    {
      Block* blk = batch[i];
      if (!ok)
      {
        blk->state = 3;
        continue;
      }
      blk->table_index = indices[i];
      blk->state = 2;
      if (regions[i].size() > 1)  // remember which blocks this function contains, for invalidation
      {
        m_members[blk] = regions[i];
        for (Block* m : regions[i]) m_users[m].push_back(blk);
      }
      blk->fn = reinterpret_cast<BlockFn>(static_cast<uintptr_t>(indices[i]));
    }
    if (ok)
    {
      gcw::g_shared.jit_blocks += static_cast<u32>(batch.size());
      gcw::g_shared.jit_modules += 1;
      gcw::g_shared.jit_inline_ops += gen.inline_ops;
      gcw::g_shared.jit_fallback_ops += gen.fallback_ops;
    }
    else
    {
      ERROR_LOG_FMT(DYNA_REC, "gc-webgpu translator: module rejected, {} blocks stay interpreted", batch.size());
    }
  }

  void ReapDead()
  {
    for (int idx : m_release) gcw_jit_release(idx);
    m_release.clear();
    for (Block* blk : m_dead)
    {
      if (blk->table_index >= 0)
        gcw_jit_release(blk->table_index);
      std::free(blk);
    }
    m_dead.clear();
  }
  void FreeEverything()
  {
    // Called when the core goes away (possibly on another thread): only C++ memory is released;
    // the function table slots are recycled by the next start (m_reset_table).
    for (Block* blk : m_dead)
      std::free(blk);
    m_dead.clear();
    m_pending.clear();
    m_members.clear();
    m_users.clear();
    m_release.clear();
  }

  WasmBlockCache m_block_cache;
  std::vector<Block*> m_pending;
  std::vector<Block*> m_dead;
  std::vector<Op> m_build;
  u32 m_waited = 0;
  bool m_reset_table = true;
};

void WasmBlockCache::DestroyBlock(JitBlock& block)
{
  JitBaseBlockCache::DestroyBlock(block);
  if (s_jit)
    s_jit->OnDestroy(reinterpret_cast<Block*>(block.normalEntry));
  block.normalEntry = nullptr;
}
}  // namespace

// Linker-wrapped JitInterface::InitJitCore(PowerPC::CPUCore): answer for our own core id.
extern "C" {
CPUCoreBase* __real__ZN12JitInterface11InitJitCoreEN7PowerPC7CPUCoreE(JitInterface* self, PowerPC::CPUCore core);
CPUCoreBase* __wrap__ZN12JitInterface11InitJitCoreEN7PowerPC7CPUCoreE(JitInterface* self, PowerPC::CPUCore core)
{
  if (static_cast<int>(core) == gcw::CPU_CORE_WASM_TRANSLATOR)
  {
    auto jit = std::make_unique<WasmJit>(Core::System::GetInstance());
    if (!jit->Init())
      return nullptr;
    self->SetJit(std::move(jit));
    return self->GetCore();
  }
  return __real__ZN12JitInterface11InitJitCoreEN7PowerPC7CPUCoreE(self, core);
}
}
