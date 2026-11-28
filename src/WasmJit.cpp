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

#include <cstddef>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <vector>

#include <emscripten.h>

#include "Common/CommonTypes.h"
#include "Common/Logging/Log.h"
#include "Core/Core.h"
#include "Core/CoreTiming.h"
#include "Core/HLE/HLE.h"
#include "Core/HW/CPU.h"
#include "Core/Host.h"
#include "Core/PowerPC/Gekko.h"
#include "Core/PowerPC/Interpreter/Interpreter.h"
#include "Core/PowerPC/JitCommon/JitBase.h"
#include "Core/PowerPC/JitCommon/JitCache.h"
#include "Core/PowerPC/JitInterface.h"
#include "Core/PowerPC/MMU.h"
#include "Core/PowerPC/PPCAnalyst.h"
#include "Core/PowerPC/PPCTables.h"
#include "Core/PowerPC/PowerPC.h"
#include "Core/System.h"

#include "shared.h"

namespace
{
using InterpFn = void (*)(Interpreter&, UGeckoInstruction);

enum : u8
{
  F_WRITE_PC = 1,    // set pc/npc before the instruction (it may end the block)
  F_CHECK_EXC = 2,   // may raise a DSI / program exception: check afterwards
  F_CHECK_FPU = 4,   // first floating point instruction: FP must be enabled in MSR
  F_IDLE = 8,        // ends an idle loop
  F_END = 16,        // block ends after this instruction
  F_HLE = 32,        // call a high-level replacement function instead of an instruction
  F_BROKEN = 64,     // synthetic end of a block the analyser cut short: npc = pc field
};

struct Op
{
  InterpFn func;
  u32 inst;       // instruction word (or HLE hook index)
  u32 pc;
  u32 downcount;  // cycles of the block up to and including this instruction
  u8 flags;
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
  u8 state;         // 0 cold, 1 queued, 2 translated, 3 never translate
  Op ops[1];
};

constexpr u32 HOT_THRESHOLD = 24;   // runs before a block is queued for translation
constexpr size_t BATCH_BLOCKS = 32; // translate at once when this many are waiting
constexpr u32 BATCH_SLICES = 12;    // ... or when the oldest has waited this many time slices

PowerPC::PowerPCState* s_ppc;
Interpreter* s_interp;
PowerPC::MMU* s_mmu;
PowerPC::PowerPCManager* s_power_pc;
CoreTiming::CoreTimingManager* s_core_timing;
Core::System* s_system;
class WasmJit;
WasmJit* s_jit;
}  // namespace

// ---- helpers the generated WebAssembly imports (plain C names, kept alive for the page) ----------
extern "C" {
EMSCRIPTEN_KEEPALIVE void gcw_j_interp(InterpFn fn, u32 inst)
{
  fn(*s_interp, UGeckoInstruction(inst));
}
EMSCRIPTEN_KEEPALIVE u32 gcw_j_r8(u32 a) { return s_mmu->Read<u8>(a); }
EMSCRIPTEN_KEEPALIVE u32 gcw_j_r16(u32 a) { return s_mmu->Read<u16>(a); }
EMSCRIPTEN_KEEPALIVE u32 gcw_j_r32(u32 a) { return s_mmu->Read<u32>(a); }
EMSCRIPTEN_KEEPALIVE u64 gcw_j_r64(u32 a) { return s_mmu->Read<u64>(a); }
EMSCRIPTEN_KEEPALIVE void gcw_j_w8(u32 v, u32 a) { s_mmu->Write<u8>(v & 0xFF, a); }
EMSCRIPTEN_KEEPALIVE void gcw_j_w16(u32 v, u32 a) { s_mmu->Write<u16>(v & 0xFFFF, a); }
EMSCRIPTEN_KEEPALIVE void gcw_j_w32(u32 v, u32 a) { s_mmu->Write<u32>(v, a); }
EMSCRIPTEN_KEEPALIVE void gcw_j_w64(u64 v, u32 a) { s_mmu->Write<u64>(v, a); }
EMSCRIPTEN_KEEPALIVE void gcw_j_checkexc() { s_power_pc->CheckExceptions(); }
EMSCRIPTEN_KEEPALIVE void gcw_j_idle() { s_core_timing->Idle(); }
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
      var names = ['interp', 'r8', 'r16', 'r32', 'w8', 'w16', 'w32', 'checkexc', 'idle', 'perf', 'r64', 'w64'];
      var e = { m: wasmMemory };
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
enum { T0 = 1, T1 = 2, T2 = 3, T3 = 4, L0 = 5, L1 = 6, D0 = 7, D1 = 8, D2 = 9 };
// Imported helper function indices (order of the import section).
enum { FN_INTERP, FN_R8, FN_R16, FN_R32, FN_W8, FN_W16, FN_W32, FN_CHECKEXC, FN_IDLE, FN_PERF, FN_R64, FN_W64, FN_COUNT };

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

  void G(u32 r) { I32(gpr(r)); ld32(); }              // push gpr
  void A(u32 a) { I32(a); }                           // push address (before the value of a store)
  void setG(u32 r, int local) { A(gpr(r)); get(local); st32(); }
  void F(u32 r, u32 off = 0) { I32(ps(r, off)); ldf(); }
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
    A(cr(0)); get(local); op(0xAC); FixSO(); st64();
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
    WritePC(o.pc); SubDowncount(o.downcount); call(FN_CHECKEXC); op(0x0F);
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
    A(cr(bi >> 2)); ld64();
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
    I32(addr(reinterpret_cast<void*>(o.func))); I32(o.inst); call(FN_INTERP);
    CheckExc(o);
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
  }
  void EA_X(u32 inst)
  {
    const u32 ra = (inst >> 16) & 31, rb = (inst >> 11) & 31;
    if (ra) { G(ra); G(rb); op(0x6A); } else G(rb);
    set(T0);
  }
  // kind: 0 u8, 1 u16, 2 s16, 3 u32
  void Load(const Op& o, bool indexed, int kind, bool update)
  {
    const u32 rd = (o.inst >> 21) & 31, ra = (o.inst >> 16) & 31;
    indexed ? EA_X(o.inst) : EA_D(o.inst);
    get(T0); call(kind == 0 ? FN_R8 : kind == 3 ? FN_R32 : FN_R16);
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
    G(rs); get(T0); call(kind == 0 ? FN_W8 : kind == 3 ? FN_W32 : FN_W16);
    CheckExc(o);
    if (update) setG(ra, T0);
  }
  void LoadF(const Op& o, bool indexed, bool dbl, bool update)
  {
    const u32 fd = (o.inst >> 21) & 31, ra = (o.inst >> 16) & 31;
    indexed ? EA_X(o.inst) : EA_D(o.inst);
    if (dbl)
    {
      get(T0); call(FN_R64); set(L0);
      CheckExc(o);
      A(ps(fd)); get(L0); st64();
    }
    else
    {
      get(T0); call(FN_R32); set(T1);
      CheckExc(o);
      get(T1); op(0xBE); op(0xBB); set(D0);
      A(ps(fd)); get(D0); stf();
      A(ps(fd, 8)); get(D0); stf();
    }
    if (update) setG(ra, T0);
  }
  void StoreF(const Op& o, bool indexed, bool dbl, bool update)
  {
    const u32 fs = (o.inst >> 21) & 31, ra = (o.inst >> 16) & 31;
    indexed ? EA_X(o.inst) : EA_D(o.inst);
    if (dbl) { A(ps(fs)); ld64(); get(T0); call(FN_W64); }
    else { F(fs); op(0xB6); op(0xBC); get(T0); call(FN_W32); }
    CheckExc(o);
    if (update) setG(ra, T0);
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
      A(cr(rd >> 2)); G(ra); op(0xAC); I64(static_cast<s64>(static_cast<s32>(simm))); op(0x7D); FixSO(); st64();
      return true;
    case 10:  // cmpli
      A(cr(rd >> 2)); G(ra); op(0xAD); I64(uimm); op(0x7D); FixSO(); st64();
      return true;
    case 18:  // b
    {
      u32 target = static_cast<u32>(static_cast<s32>(inst << 6) >> 6) & ~3u;
      if (!(inst & 2)) target += o.pc;
      WriteNPC(target);
      if (inst & 1) { A(spr(SPR_LR)); I32(o.pc + 4); st32(); }
      return true;
    }
    case 16:  // bc
    case 19:  // bclr / bcctr
    {
      const u32 bo = rd, bi = ra;
      const u32 sub = (inst >> 1) & 0x3FF;
      if (opcd == 19 && sub != 16 && sub != 528)
        return false;
      const bool is_ctr_target = opcd == 19 && sub == 528;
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
      if (inst & 1) { A(spr(SPR_LR)); I32(o.pc + 4); st32(); }
      if (have) End();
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
      if (rc || (o.flags & F_CHECK_EXC) || !IsFpArith(sub5))
        return false;
      FpExpr(sub5, ra, rb, (inst >> 6) & 31, 0); RoundSingle(); set(D0);
      A(ps(rd)); get(D0); stf(); A(ps(rd, 8)); get(D0); stf();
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
        A(ps(rd)); get(D0); stf();
        return true;
      }
      switch (sub10)
      {
      case 72: A(ps(rd)); I32(ps(rb)); ld64(); st64(); return true;                                    // fmr
      case 40: A(ps(rd)); I32(ps(rb)); ld64(); I64(1ULL << 63); op(0x85); st64(); return true;         // fneg
      case 264: A(ps(rd)); I32(ps(rb)); ld64(); I64(~(1ULL << 63)); op(0x83); st64(); return true;     // fabs
      case 136: A(ps(rd)); I32(ps(rb)); ld64(); I64(1ULL << 63); op(0x84); st64(); return true;        // fnabs
      case 0: case 32:  // fcmpu / fcmpo
        A(cr(rd >> 2));
        I64(0xC000000100000001ULL); I64(0x0000000100000001ULL); I64(0x8000000100000000ULL); I64(0x8800000100000001ULL);
        F(ra); F(rb); op(0x61); op(0x1B);
        F(ra); F(rb); op(0x64); op(0x1B);
        F(ra); F(rb); op(0x63); op(0x1B);
        st64();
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
        A(ps(rd)); get(D0); stf(); A(ps(rd, 8)); get(D1); stf();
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
        I32(ps(ra, offa)); ld64(); set(L0); I32(ps(rb, offb)); ld64(); set(L1);
        A(ps(rd)); get(L0); st64(); A(ps(rd, 8)); get(L1); st64();
        return true;
      }
      default: return false;
      }
      for (u32 off = 0; off <= 8; off += 8)
      {
        I32(ps(rb, off)); ld64();
        if (xor_mask) { I64(xor_mask); op(0x85); }
        if (and_mask != ~0ULL) { I64(and_mask); op(0x83); }
        if (or_mask) { I64(or_mask); op(0x84); }
        set(off ? L1 : L0);
      }
      A(ps(rd)); get(L0); st64(); A(ps(rd, 8)); get(L1); st64();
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
    case 0:  // cmp
      A(cr(rd >> 2)); G(ra); op(0xAC); G(rb); op(0xAC); op(0x7D); FixSO(); st64(); return true;
    case 32:  // cmpl
      A(cr(rd >> 2)); G(ra); op(0xAD); G(rb); op(0xAD); op(0x7D); FixSO(); st64(); return true;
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
    case 339:  // mfspr (LR, CTR only)
    {
      const u32 n = ((inst >> 16) & 31) | (((inst >> 11) & 31) << 5);
      if (n != SPR_LR && n != SPR_CTR) return false;
      A(gpr(rd)); A(spr(n)); ld32(); st32(); return true;
    }
    case 467:  // mtspr (LR, CTR only)
    {
      const u32 n = ((inst >> 16) & 31) | (((inst >> 11) & 31) << 5);
      if (n != SPR_LR && n != SPR_CTR) return false;
      A(spr(n)); G(rs); st32(); return true;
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
  void Function(const Block& blk)
  {
    c.b.clear();
    // locals: 4 x i32, 2 x i64, 3 x f64
    c.uleb(3); c.uleb(4); c.byte(0x7F); c.uleb(2); c.byte(0x7E); c.uleb(3); c.byte(0x7C);
    op(0x03); op(0x40);  // loop
    for (u32 i = 0; i < blk.nops; i++)
    {
      const Op& o = blk.ops[i];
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
        if (Inline(o, blk))
          inline_ops++;
        else
        {
          c.b.resize(mark);
          Fallback(o);
        }
        if (o.flags & F_IDLE)
        {
          A(addr(&s_ppc->npc)); ld32(); I32(blk.start); op(0x46); If(); call(FN_IDLE); End();
        }
      }
      if (o.flags & (F_END | F_BROKEN))
      {
        // pc = npc; downcount -= cycles; performance counters when the game enabled them
        A(addr(&s_ppc->pc)); A(addr(&s_ppc->npc)); ld32(); tee(T0); st32();
        SubDowncount(o.downcount);
        A(spr(SPR_MMCR0)); ld32(); A(spr(SPR_MMCR1)); ld32(); op(0x72);
        If(); I32(o.downcount); I32(blk.num_load_stores); I32(blk.num_fp); call(FN_PERF); End();
        // a block that jumps back to its own start keeps running while the time slice lasts
        get(T0); I32(blk.start); op(0x46);
        A(addr(&s_ppc->downcount)); ld32(); I32(0); op(0x4A); op(0x71);
        A(addr(&s_ppc->Exceptions)); ld32(); op(0x45); op(0x71);
        op(0x0D); c.uleb(0);  // br_if loop
        op(0x0F);             // return
        break;
      }
    }
    End();  // loop
    End();  // function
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

  bool Init() override
  {
    if (!CheckValidity())
      return false;
    RefreshConfig();
    jo.enableBlocklink = false;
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
    Host_JitCacheInvalidation();
  }

  void Run() override
  {
    auto& core_timing = m_system.GetCoreTiming();
    const CPU::State* state_ptr = m_system.GetCPU().GetStatePtr();
    while (*state_ptr == CPU::State::Running)
    {
      core_timing.Advance();
      if (!m_pending.empty() && (m_pending.size() >= BATCH_BLOCKS || ++m_waited >= BATCH_SLICES))
        CompilePending();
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
    m_dead.push_back(blk);
  }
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
    const u8* entry = m_block_cache.Dispatch();
    if (!entry)
    {
      Jit(m_ppc_state.pc);
      return;
    }
    Block* blk = reinterpret_cast<Block*>(const_cast<u8*>(entry));
    blk->fn(blk);
  }

  // Tier 0: run a block through Dolphin's interpreter functions.
  static void RunInterpreted(Block* blk)
  {
    auto& ppc = *s_ppc;
    if (blk->state == 0 && ++blk->hits >= HOT_THRESHOLD)
      s_jit->Queue(blk);
    for (const Op* o = blk->ops;; ++o)
    {
      const u8 f = o->flags;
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
        o->func(*s_interp, UGeckoInstruction(o->inst));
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

      Op o{Interpreter::GetInterpreterOp(op.inst), op.inst.hex, op.address, js.downcountAmount, 0};
      if (!js.firstFPInstructionFound && (op.opinfo->flags & FL_USE_FPU) != 0)
      {
        o.flags |= F_CHECK_FPU;
        js.firstFPInstructionFound = true;
      }
      if ((jo.memcheck && (op.opinfo->flags & FL_LOADSTORE) != 0) ||
          (!op.canEndBlock && ShouldHandleFPExceptionForInstruction(&op)))
        o.flags |= F_CHECK_EXC;
      if (op.canEndBlock)
        o.flags |= F_WRITE_PC | F_END;
      if (op.branchAction == PPCAnalyst::BranchAction::IdleLoop)
        o.flags |= F_IDLE;
      ops.push_back(o);
      if (op.canEndBlock)
        ended = true;
    }
    if (!ended)
      ops.push_back(Op{nullptr, 0, next_pc, js.downcountAmount, F_BROKEN});

    Block* blk = static_cast<Block*>(std::malloc(sizeof(Block) + sizeof(Op) * ops.size()));
    blk->fn = &RunInterpreted;
    blk->start = em_address;
    blk->hits = 0;
    blk->nops = static_cast<u32>(ops.size());
    blk->num_load_stores = js.numLoadStoreInst;
    blk->num_fp = js.numFloatingPointInst;
    blk->table_index = -1;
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
    for (Block* blk : batch)
    {
      gen.Function(*blk);
      code.uleb(gen.c.b.size());
      code.append(gen.c);
    }

    W m;
    static const u8 header[] = {0, 'a', 's', 'm', 1, 0, 0, 0};
    m.b.assign(header, header + 8);
    {
      W t;  // types
      t.uleb(8);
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
      fn({}, {});                  // 7: spare
      m.section(1, t);
    }
    {
      W im;  // imports: the program's (shared) memory and the helpers
      im.uleb(1 + FN_COUNT);
      im.str("e"); im.str("m"); im.byte(0x02); im.byte(0x03); im.uleb(1); im.uleb(65536);
      static const struct { const char* name; u8 type; } fns[FN_COUNT] = {
          {"interp", 1}, {"r8", 2}, {"r16", 2}, {"r32", 2}, {"w8", 1}, {"w16", 1}, {"w32", 1},
          {"checkexc", 3}, {"idle", 3}, {"perf", 4}, {"r64", 5}, {"w64", 6}};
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

    std::vector<int> indices(batch.size());
    const bool ok = gcw_jit_instantiate(m.b.data(), static_cast<int>(m.b.size()),
                                        static_cast<int>(batch.size()), indices.data(), m_reset_table) != 0;
    m_reset_table = false;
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
