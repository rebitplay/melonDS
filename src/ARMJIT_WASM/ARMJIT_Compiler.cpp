/*
    Rebit: a WebAssembly back end for melonDS's JIT. See ARMJIT_Compiler.h.
*/
#include "ARMJIT_Compiler.h"

#include <cstddef>
#include <cstdio>

#include <emscripten.h>

#include "../ARM.h"
#include "../ARMJIT.h"
#include "../ARMJIT_Global.h"
#include "../ARMInterpreter.h"
#include "../ARMInterpreter_Branch.h"
#include "../NDS.h"
#include "../Platform.h"
#include "ARMJIT_Locals.h"

// Compiles a block module and puts its function into the module's function table; returns the
// table index, or 0 if compilation/instantiation/table growth failed (the caller falls back to
// interpreting the block instead of crashing). `imports` are function pointers (table indices) of
// the C++ functions the block calls; the block imports them as e.f0, e.f1, ... and the memory as e.m.
//
// Every block is a module of its own, and browsers bound those: Firefox takes about 16k per process
// whatever their size (64 KB of code memory each), shared with its own JavaScript JIT, so a page that
// fills it fails anywhere ("out of memory" in plain JavaScript: the frame loop stops). `refs` counts
// the modules kept alive (by live blocks and cached exports), held under `limit`: cached exports go
// first, then the JIT drops every block (CompileBlock). Firefox's limit leaves room for garbage and
// its JIT; a browser that refuses a module gets a limit below what it held.
EM_JS(int, rebit_jit_install, (const uint8_t* bytes, int length, const uint32_t* imports, int importCount, uint32_t key), {
    if (!Module.rebitJit)
        Module.rebitJit = {
            free: [],
            used: new Set(),
            refs: new Map(),
            table: wasmExports["__indirect_function_table"],
            limit: typeof navigator !== "undefined" && navigator.userAgent.indexOf("Firefox") >= 0 ? 12000 : 0x7fffffff,
        };
    const jit = Module.rebitJit;
    const wasmTable = jit.table;
    const ref = (fn, delta) => {
        const n = (jit.refs.get(fn) || 0) + delta;
        if (n > 0) jit.refs.set(fn, n);
        else jit.refs.delete(fn);
    };
    const uncache = (k) => {
        ref(jit.cache.get(k).fn, -1);
        jit.cache.delete(k);
    };
    try {
        // State loads invalidate guest code, not the browser's compilation of identical wasm.
        // Always regenerate the block. The address only selects a candidate: compare every
        // byte and imported function before reusing a stateless export in this runtime.
        const cache = jit.cache || (jit.cache = new Map());
        while (cache.size && jit.refs.size >= jit.limit) uncache(cache.keys().next().value);
        const code = HEAPU8.subarray(bytes, bytes + length);
        const old = cache.get(key);
        let match = old && old.code.length === length && old.importCount === importCount;
        for (let i = 0; match && i < length; i++) match = old.code[i] === code[i];
        for (let i = 0; match && i < importCount; i++)
            match = old.env["f" + i] === wasmTable.get(HEAPU32[(imports >> 2) + i]);
        let fn;
        if (match) {
            fn = old.fn;
        } else {
            const module = new WebAssembly.Module(code);
            const env = { m: wasmMemory };
            for (let i = 0; i < importCount; i++) env["f" + i] = wasmTable.get(HEAPU32[(imports >> 2) + i]);
            fn = new WebAssembly.Instance(module, { e: env }).exports.f;
            if (old) uncache(key);
            // Bound both retained exports and byte copies; never keep a view of the heap.
            if (length <= 2048 && jit.refs.size + 1 < jit.limit) {
                if (cache.size >= 4096) uncache(cache.keys().next().value);
                cache.set(key, { code: code.slice(), importCount, env, fn });
                ref(fn, 1);
            }
        }
        let index = jit.free.pop();
        if (index === undefined) {
            const chunk = 256;
            const base = wasmTable.grow(chunk);
            for (let i = chunk - 1; i >= 1; i--) jit.free.push(base + i);
            index = base;
        }
        wasmTable.set(index, fn);
        jit.used.add(index);
        ref(fn, 1);
        return index;
    } catch (e) {
        // A retry after a memory/table failure must release cached exports too.
        jit.limit = Math.max(1024, Math.min(jit.limit, Math.floor(jit.refs.size * 0.75)));
        if (jit.cache) for (const k of [...jit.cache.keys()]) uncache(k);
        jit.cache = null;
        return 0;
    }
});

// How many live blocks the browser takes (see rebit_jit_install).
EM_JS(int, rebit_jit_limit, (), {
    return Module.rebitJit ? Module.rebitJit.limit : 0x7fffffff;
});

// Release the table slot independently of the bounded compilation cache.
EM_JS(int, rebit_jit_release, (int index), {
    const jit = Module.rebitJit;
    if (!jit || !jit.used.delete(index)) return 0;
    const fn = jit.table.get(index);
    const n = (jit.refs.get(fn) || 0) - 1;
    if (n > 0) jit.refs.set(fn, n);
    else jit.refs.delete(fn);
    jit.table.set(index, null);
    jit.free.push(index);
    return 1;
});

// Drops every block function; their table slots are reused.
EM_JS(void, rebit_jit_reset, (), {
    const jit = Module.rebitJit;
    if (!jit) return;
    const wasmTable = jit.table;
    for (const index of jit.used) {
        const fn = wasmTable.get(index);
        const n = (jit.refs.get(fn) || 0) - 1;
        if (n > 0) jit.refs.set(fn, n);
        else jit.refs.delete(fn);
        wasmTable.set(index, null);
        jit.free.push(index);
    }
    jit.used.clear();
});

extern "C" void ARM_Dispatch(melonDS::ARM* cpu, melonDS::JitBlockEntry entry)
{
    // Helpers can change Cycles, so read it only after the block returns.
    const int remaining = reinterpret_cast<int (*)(uint32_t)>(entry)(cpu->NDS.ARM9.MainRAMSpan);
    cpu->Cycles += remaining;
}

namespace melonDS
{

namespace ARMJIT_Global
{
// the WASM back end has no executable memory of its own: the browser owns the compiled code
void Init() {}
void DeInit() {}
}

using Platform::Log;
using Platform::LogLevel;
using namespace WasmLocals;
static_assert(LocalI64 < 32, "WasmCode tracks all locals with 32-bit masks");

// Guest registers get a local each, so the cache never has to evict one.
template <>
const int RegisterCache<Compiler, int>::NativeRegAllocOrder[] =
    {LocalR0, LocalR0 + 1, LocalR0 + 2, LocalR0 + 3, LocalR0 + 4, LocalR0 + 5, LocalR0 + 6, LocalR0 + 7,
     LocalR0 + 8, LocalR0 + 9, LocalR0 + 10, LocalR0 + 11, LocalR0 + 12, LocalR0 + 13, LocalR0 + 14, LocalR0 + 15};
template <>
const int RegisterCache<Compiler, int>::NativeRegsAvailable = 16;

// The native allocator ranks eviction candidates by rescanning the rest
// of the block at every instruction. All 16 guest registers fit in Wasm.
// Preserve its unload order, then load mandatory before optional operands.
template <>
void RegisterCache<Compiler, int>::Prepare(bool thumb, int i)
{
    const auto& op = Instrs[i];
    if (LoadedRegs & (1 << 15)) UnloadRegister(15);
    LiteralsLoaded &= ~op.Info.DstRegs;
    for (int reg : BitSet16(LoadedRegs & ~op.FutureRegs))
        UnloadRegister(reg);

    const u16 src = op.Info.SrcRegs;
    const u16 required = ((src & PCAllocatableAsSrc) | op.Info.DstRegs) & ~op.Info.NotStrictlyNeeded;
    const u16 optional = op.Info.NotStrictlyNeeded & op.FutureRegs;
    const u16 needValue = (thumb || op.Cond() >= 0xE) ? src : 0xFFFF;
    for (u16 mask : {required, optional})
        for (int reg : BitSet16(mask & ~LoadedRegs))
            LoadRegister(reg, needValue & (1 << reg));
    DirtyRegs |= LoadedRegs & op.Info.DstRegs & 0x7FFF;
}

// After this many blocks the cache is reset, as the native back ends do when their code memory
// runs low: each block keeps a compiled module alive.
static constexpr u32 MaxInstalledBlocks = 24 * 1024;

// Blocks with a live module (all compilers: the table is the module's); a deleted block releases its
// module, so a long session no longer keeps every block it ever compiled until the cache is reset.
static u32 LiveBlocks = 0;

JitBlock::~JitBlock()
{
    if (EntryPoint && rebit_jit_release(static_cast<int>(reinterpret_cast<uintptr_t>(EntryPoint))) && LiveBlocks)
        LiveBlocks--;
}

void WasmCode::U32(u32 v)
{
    do
    {
        u8 b = v & 0x7F;
        v >>= 7;
        if (v)
            b |= 0x80;
        Byte(b);
    } while (v);
}

void WasmCode::S32(s32 v)
{
    S64(v);
}

void WasmCode::S64(s64 v)
{
    bool more = true;
    while (more)
    {
        u8 b = v & 0x7F;
        v >>= 7;
        if ((v == 0 && !(b & 0x40)) || (v == -1 && (b & 0x40)))
            more = false;
        else
            b |= 0x80;
        Byte(b);
    }
}

namespace
{
void Section(std::vector<u8>& out, u8 id, const WasmCode& content)
{
    out.push_back(id);
    u32 v = content.Bytes.size();
    do
    {
        u8 b = v & 0x7F;
        v >>= 7;
        if (v)
            b |= 0x80;
        out.push_back(b);
    } while (v);
    out.insert(out.end(), content.Bytes.begin(), content.Bytes.end());
}

void Name(WasmCode& code, const char* name)
{
    u32 length = 0;
    while (name[length])
        length++;
    code.U32(length);
    for (u32 i = 0; i < length; i++)
        code.Byte(name[i]);
}

// The function types blocks use: params (all i32) and whether it returns an i32
struct FuncType
{
    u8 Params;
    bool Result;
};
const FuncType FuncTypes[] =
{
    {1, false}, // Type_Void1: interpreter handlers
    {2, true},  // Type_I32_2: SlowRead9(addr, cpu)
    {3, false}, // Type_Void3: SlowWrite9(addr, cpu, val), SlowBlockTransfer7(addr, data, num)
    {1, true},  // Type_I32_1: the block itself, SlowRead7(addr)
    {2, false}, // Type_Void2: SlowWrite7(addr, val)
    {4, false}, // Type_Void4: SlowBlockTransfer9(addr, data, num, cpu)
};
}

Compiler::Compiler(melonDS::NDS& nds) : NDS(nds)
{
}

Compiler::~Compiler()
{
    rebit_jit_reset();
    EM_ASM({
        if (!Module.rebitJit) return;
        Module.rebitJit.cache = null;
        Module.rebitJit.refs = new Map();
    });
}

void Compiler::Reset()
{
    rebit_jit_reset();
    InstalledBlocks = 0;
    LiveBlocks = 0;
}

// The CPU's address, as a constant: a block belongs to one CPU, whose object does not move while the
// block lives. V8 on Android has no trap handler for WebAssembly memory, so every load and store there
// carries an explicit bounds check, unless the address is a constant below the memory's declared
// minimum (CompileBlock declares the current size). Register, flag and cycle accesses are most of a
// block's memory traffic: about 10% of the emulation's time in Mario Kart DS with such checks.
void Compiler::PushCPU()
{
    Code.I32Const(static_cast<s32>(reinterpret_cast<uintptr_t>(CurCPU)));
}

void Compiler::LoadReg(int reg, int local)
{
    PushCPU();
    Code.I32Load(OffR + reg * 4);
    Code.LocalSet(local);
}

void Compiler::SaveReg(int reg, int local)
{
    PushCPU();
    Code.LocalGet(local);
    Code.I32Store(OffR + reg * 4);
}

void Compiler::LoadCPULocal(WasmCode& out, u32 local, u32 offset)
{
    out.I32Const(static_cast<s32>(reinterpret_cast<uintptr_t>(CurCPU)));
    out.I32Load(offset);
    out.LocalSet(local);
}

void Compiler::LoadCPSR()
{
    LoadCPULocal(Code, LocalCPSR, OffCPSR);
    CPSRDirty = false;
}

void Compiler::SaveCPSR()
{
    if (!CPSRDirty)
        return;
    PushCPU();
    Code.LocalGet(LocalCPSR);
    Code.I32Store(OffCPSR);
    CPSRDirty = false;
}

void Compiler::PushReg(int reg)
{
    if (reg == 15)
    {
        Code.I32Const(R15);
        return;
    }
    if (RegCache.Mapping[reg] == -1)
    {
        Log(LogLevel::Error, "WASM JIT bug: r%d is not loaded (%08x)\n", reg, CurInstr.Instr);
        abort();
    }
    Code.LocalGet(RegCache.Mapping[reg]);
}

void Compiler::SetReg(int reg)
{
    if (reg == 15 || RegCache.Mapping[reg] == -1)
    {
        Log(LogLevel::Error, "WASM JIT bug: writing r%d (%08x)\n", reg, CurInstr.Instr);
        abort();
    }
    Code.LocalSet(RegCache.Mapping[reg]);
}

void Compiler::PushCarry()
{
    Code.LocalGet(LocalCPSR);
    Code.I32Const(29);
    Code.Op(W_I32ShrU);
    Code.I32Const(1);
    Code.Op(W_I32And);
}

u32 Compiler::ImportFunc(u32 pointer, u8 type)
{
    for (u32 i = 0; i < Imports.size(); i++)
        if (Imports[i] == pointer)
            return i;
    Imports.push_back(pointer);
    ImportTypes.push_back(type);
    return Imports.size() - 1;
}

void Compiler::CallFunc(void (*func)(ARM*))
{
    EmitCall(ImportFunc(static_cast<u32>(reinterpret_cast<uintptr_t>(func)), Type_Void1));
}

// Count cycles locally. Flush before a C++ call that may read or change
// the CPU's cycles; return the final delta directly to the dispatcher.
void Compiler::FlushCycles()
{
    // A Wasm local starts at zero. Once written, stay conservative across
    // conditionals: a flush on one path need not execute on the other.
    if (!(Code.WrittenLocals & (1u << LocalCycles))) return;
    PushCPU();
    PushCPU();
    Code.I32Load(OffCycles);
    Code.LocalGet(LocalCycles);
    Code.Op(W_I32Add);
    Code.I32Store(OffCycles);
    Code.I32Const(0);
    Code.LocalSet(LocalCycles);
}

void Compiler::EmitCall(u32 import)
{
    // the call's arguments are already on the operand stack; the flush leaves them there
    FlushCycles();
    Code.Call(import);
}

void Compiler::PushExitCycles()
{
    if (!(Code.WrittenLocals & (1u << LocalCycles)))
    {
        Code.I32Const(ConstantCycles);
        return;
    }
    Code.LocalGet(LocalCycles);
    if (ConstantCycles)
    {
        Code.I32Const(ConstantCycles);
        Code.Op(W_I32Add);
    }
}

void Compiler::LoadTCM(WasmCode& out, u32 mask)
{
    if (Num != 0) return;
    if (mask & (1u << LocalITCMSize)) LoadCPULocal(out, LocalITCMSize, offsetof(ARMv5, ITCMSize));
    if (mask & (1u << LocalDTCMMask)) LoadCPULocal(out, LocalDTCMMask, offsetof(ARMv5, DTCMMask));
    if (mask & (1u << LocalDTCMBase)) LoadCPULocal(out, LocalDTCMBase, offsetof(ARMv5, DTCMBase));
}

void Compiler::Comp_CallInterpreter(void (*func)(ARM*))
{
    PushCPU();
    CallFunc(func);
    // the handler may have changed the CPSR (flags, mode, Thumb bit); a block exit right after
    // it (branch following) stores the local
    PushCPU();
    Code.I32Load(OffCPSR);
    Code.LocalSet(LocalCPSR);
    // and the TCM layout (only CP15 MCR can change ITCM/DTCM)
    if (!Thumb && CurInstr.Info.Kind == ARMInstrInfo::ak_MCR && Num == 0)
    {
        LoadTCM(Code, ~0u);
        LoadCPULocal(Code, LocalRAMSpan, offsetof(ARMv5, MainRAMSpan));
    }
}

void Compiler::Comp_Condition(u32 cond)
{
    // The common conditions test one CPSR bit. GE/LT compare N with V.
    // Avoid the variable shift of the condition table in tight polling loops.
    if (cond < 8)
    {
        static constexpr u8 shifts[] = {30, 29, 31, 28}; // Z C N V
        Code.LocalGet(LocalCPSR);
        Code.I32Const(shifts[cond >> 1]);
        Code.Op(W_I32ShrU);
        Code.I32Const(1);
        Code.Op(W_I32And);
        if (cond & 1) Code.Op(W_I32Eqz);
        return;
    }
    if (cond == 10 || cond == 11)
    {
        Code.LocalGet(LocalCPSR);
        Code.LocalGet(LocalCPSR);
        Code.I32Const(3);
        Code.Op(W_I32Shl);
        Code.Op(W_I32Xor);
        Code.I32Const(31);
        Code.Op(W_I32ShrU);
        if (cond == 10) Code.Op(W_I32Eqz);
        return;
    }
    // ARM::CheckCondition: (ConditionTable[cond] >> (CPSR >> 28)) & 1
    Code.I32Const(ARM::ConditionTable[cond]);
    Code.LocalGet(LocalCPSR);
    Code.I32Const(28);
    Code.Op(W_I32ShrU);
    Code.Op(W_I32ShrU);
    Code.I32Const(1);
    Code.Op(W_I32And);
}

void Compiler::Comp_AddCycles(u32 cycles)
{
    if (!cycles)
        return;
    Code.LocalGet(LocalCycles);
    Code.I32Const(cycles);
    Code.Op(W_I32Add);
    Code.LocalSet(LocalCycles);
}

void Compiler::Comp_AddCycles_C(bool forceNonConstant)
{
    const s32 cycles = Num
        ? NDS.ARM7MemTimings[CurInstr.CodeCycles][Thumb ? 1 : 3]
        : ((R15 & 0x2) ? 0 : CurInstr.CodeCycles);

    if ((!Thumb && CurInstr.Cond() < 0xE) || forceNonConstant)
        Comp_AddCycles(cycles);
    else
        ConstantCycles += cycles;
}

void Compiler::Comp_AddCycles_CI(u32 i)
{
    const s32 cycles = (Num
        ? NDS.ARM7MemTimings[CurInstr.CodeCycles][Thumb ? 0 : 2]
        : ((R15 & 0x2) ? 0 : CurInstr.CodeCycles)) + i;

    if (!Thumb && CurInstr.Cond() < 0xE)
        Comp_AddCycles(cycles);
    else
        ConstantCycles += cycles;
}

// Pushes 1 when every load of the idle loop this branch closes reads RAM (main RAM or WRAM,
// 0x02000000-0x03FFFFFF), 0 otherwise: waiting on memory only the CPU's own interrupt handlers or the
// other CPU (between slices) change is idle; a hardware register is not (IsIdleLoop).
void Compiler::Comp_IdleLoopReadsRAM()
{
    const u32 target = Thumb ? CurInstr.Addr + 4 + ((s32)(CurInstr.Instr << 24) >> 23)
                             : CurInstr.Addr + 8 + ((s32)(CurInstr.Instr << 8) >> 6);
    int start = InstrIndex;
    while (start > 0 && BlockInstrs[start].Addr != target)
        start--;
    if (BlockInstrs[start].Addr != target)
    {
        Code.I32Const(0);
        return;
    }
    Code.I32Const(1);
    for (int k = start; k < InstrIndex; k++)
    {
        if (BlockInstrs[k].Info.SpecialKind != ARMInstrInfo::special_LoadMem)
            continue;
        int base, index;
        s32 offset;
        if (!IdleLoopLoad(Thumb, BlockInstrs[k], base, index, offset))
        {
            Code.Op(W_Drop);
            Code.I32Const(0);
            return;
        }
        // a register is in a local while the cache holds it, in the CPU otherwise (after an interpreter call)
        auto pushReg = [this](int reg)
        {
            if (RegCache.Mapping[reg] != -1)
            {
                Code.LocalGet(RegCache.Mapping[reg]);
                return;
            }
            PushCPU();
            Code.I32Load(OffR + reg * 4);
        };
        pushReg(base);
        if (index >= 0)
        {
            pushReg(index);
            Code.Op(W_I32Add);
        }
        if (offset)
        {
            Code.I32Const(offset);
            Code.Op(W_I32Add);
        }
        Code.I32Const(25);
        Code.Op(W_I32ShrU);
        Code.I32Const(1);
        Code.Op(W_I32Eq);
        Code.Op(W_I32And);
    }
}

// What the front end's branch following asks of a branch (as the native back ends do): an idle
// loop flags itself, and a block that went on past a conditional branch leaves when the branch did
// not go the way it was followed.
void Compiler::Comp_SpecialBranchBehaviour(bool taken)
{
    extern u32 RebitJitNativeMask;
    if (taken && (CurInstr.BranchFlags & branch_IdleBranch) && (RebitJitNativeMask & 0x10000))
    {
        PushCPU();
        PushCPU();
        Code.I32Load8U(OffIdleLoop);
        Comp_IdleLoopReadsRAM();
        Code.Op(W_I32Or);
        Code.I32Store8(OffIdleLoop);
    }

    if ((CurInstr.BranchFlags & branch_FollowCondNotTaken && taken)
        || (CurInstr.BranchFlags & branch_FollowCondTaken && !taken))
    {
        RegCache.PrepareExit();
        // the CPSR local may be newer than memory on this path only; store it unconditionally
        PushCPU();
        Code.LocalGet(LocalCPSR);
        Code.I32Store(OffCPSR);
        PushExitCycles();
        Code.Return();
    }
}

// A branch to a known address, with the cycles of the pipeline refill worked out now (the x64
// back end's Comp_JumpTo(u32)).
void Compiler::Comp_JumpTo(u32 addr, bool forceNonConstantCycles)
{
    IrregularCycles = true;

    u32 newPC;
    u32 cycles = 0;

    if (addr & 0x1 && !Thumb)
    {
        CPSRDirty = true;
        Code.LocalGet(LocalCPSR);
        Code.I32Const(0x20);
        Code.Op(W_I32Or);
        Code.LocalSet(LocalCPSR);
    }
    else if (!(addr & 0x1) && Thumb)
    {
        CPSRDirty = true;
        Code.LocalGet(LocalCPSR);
        Code.I32Const(~0x20);
        Code.Op(W_I32And);
        Code.LocalSet(LocalCPSR);
    }

    if (Num == 0)
    {
        ARMv5* cpu9 = (ARMv5*)CurCPU;

        u32 regionCodeCycles = cpu9->MemTimings[addr >> 12][0];
        u32 compileTimeCodeCycles = cpu9->RegionCodeCycles;
        cpu9->RegionCodeCycles = regionCodeCycles;

        if (Exit)
        {
            PushCPU();
            Code.I32Const(regionCodeCycles);
            Code.I32Store(offsetof(ARMv5, RegionCodeCycles));
        }

        if (addr & 0x1)
        {
            addr &= ~0x1;
            newPC = addr + 2;

            // two-opcodes-at-once fetch
            if (addr & 0x2)
            {
                cpu9->CodeRead32(addr - 2, true);
                cycles += cpu9->CodeCycles;
                cpu9->CodeRead32(addr + 2, false);
                cycles += CurCPU->CodeCycles;
            }
            else
            {
                cpu9->CodeRead32(addr, true);
                cycles += cpu9->CodeCycles;
            }
        }
        else
        {
            addr &= ~0x3;
            newPC = addr + 4;

            cpu9->CodeRead32(addr, true);
            cycles += cpu9->CodeCycles;
            cpu9->CodeRead32(addr + 4, false);
            cycles += cpu9->CodeCycles;
        }

        cpu9->RegionCodeCycles = compileTimeCodeCycles;
    }
    else
    {
        ARMv4* cpu7 = (ARMv4*)CurCPU;

        u32 codeRegion = addr >> 24;
        u32 codeCycles = addr >> 15; // cheato

        cpu7->CodeRegion = codeRegion;
        cpu7->CodeCycles = codeCycles;

        if (Exit)
        {
            PushCPU();
            Code.I32Const(codeRegion);
            Code.I32Store(OffCodeRegion);
            PushCPU();
            Code.I32Const(codeCycles);
            Code.I32Store(OffCodeCycles);
        }

        if (addr & 0x1)
        {
            addr &= ~0x1;
            newPC = addr + 2;

            // this is necessary because ARM7 bios protection
            u32 compileTimePC = CurCPU->R[15];
            CurCPU->R[15] = newPC;

            cycles += NDS.ARM7MemTimings[codeCycles][0] + NDS.ARM7MemTimings[codeCycles][1];

            CurCPU->R[15] = compileTimePC;
        }
        else
        {
            addr &= ~0x3;
            newPC = addr + 4;

            u32 compileTimePC = CurCPU->R[15];
            CurCPU->R[15] = newPC;

            cycles += NDS.ARM7MemTimings[codeCycles][2] + NDS.ARM7MemTimings[codeCycles][3];

            CurCPU->R[15] = compileTimePC;
        }

        cpu7->CodeRegion = R15 >> 24;
        cpu7->CodeCycles = R15 >> 15;
    }

    if (Exit)
    {
        PushCPU();
        Code.I32Const(newPC);
        Code.I32Store(OffR + 15 * 4);
    }
    if ((Thumb || CurInstr.Cond() >= 0xE) && !forceNonConstantCycles)
        ConstantCycles += cycles;
    else
        Comp_AddCycles(cycles);
}

void Compiler::A_Comp_BranchImm()
{
    int op = (CurInstr.Instr >> 24) & 1;
    s32 offset = (s32)(CurInstr.Instr << 8) >> 6;
    u32 target = R15 + offset;
    bool link = op;

    if (CurInstr.Cond() == 0xF) // BLX_imm
    {
        target += (op << 1) + 1;
        link = true;
    }

    if (link)
    {
        Code.I32Const(R15 - 4);
        SetReg(14);
    }

    Comp_JumpTo(target);
}

void Compiler::T_Comp_BCOND()
{
    u32 cond = (CurInstr.Instr >> 8) & 0xF;
    Comp_Condition(cond);
    Code.If();

    s32 offset = (s32)(CurInstr.Instr << 24) >> 23;
    Comp_JumpTo(R15 + offset + 1, true);
    Comp_SpecialBranchBehaviour(true);

    Code.Else();
    Comp_SpecialBranchBehaviour(false);
    Comp_AddCycles_C(true);
    Code.End();
}

void Compiler::T_Comp_B()
{
    s32 offset = (s32)((CurInstr.Instr & 0x7FF) << 21) >> 20;
    Comp_JumpTo(R15 + offset + 1);
}

void Compiler::T_Comp_BL_Merged()
{
    Comp_AddCycles_C();

    R15 += 2;

    u32 upperPart = CurInstr.Instr >> 16;
    u32 target = (R15 - 2) + ((s32)((CurInstr.Instr & 0x7FF) << 21) >> 9);
    target += (upperPart & 0x7FF) << 1;

    if (Num == 1 || upperPart & (1 << 12))
        target |= 1;

    Code.I32Const((R15 - 2) | 1);
    SetReg(14);

    Comp_JumpTo(target);
}

// diagnostics: which groups of instructions get native code (melonds_jit_native)
u32 RebitJitNativeMask = ~0u;

Compiler::CompileFunc Compiler::GetCompileFunc() const
{
    CompileFunc func = GetCompileFuncUnmasked();
    if (!func)
        return nullptr;
    u32 group;
    if (func == &Compiler::A_Comp_BranchXchangeReg || func == &Compiler::T_Comp_BranchXchangeReg)
        group = 32;
    else if (func == &Compiler::A_Comp_MemWB || func == &Compiler::A_Comp_MemHalf || func == &Compiler::A_Comp_LDM_STM
        || func == &Compiler::T_Comp_MemReg || func == &Compiler::T_Comp_MemImm || func == &Compiler::T_Comp_MemRegHalf
        || func == &Compiler::T_Comp_MemImmHalf || func == &Compiler::T_Comp_LoadPCRel || func == &Compiler::T_Comp_MemSPRel
        || func == &Compiler::T_Comp_PUSH_POP || func == &Compiler::T_Comp_LDMIA_STMIA)
        group = 16;
    else if (Thumb)
        group = (func == &Compiler::T_Comp_BCOND || func == &Compiler::T_Comp_B || func == &Compiler::T_Comp_BL_Merged) ? 8 : 4;
    else
        group = func == &Compiler::A_Comp_BranchImm ? 2 : 1;
    // finer: bit 16 + kind for single kinds when the mask's top bit is set
    if (RebitJitNativeMask & 0x80000000)
        return (RebitJitNativeMask & group) ? func : nullptr;
    return (RebitJitNativeMask & group) ? func : nullptr;
}

Compiler::CompileFunc Compiler::GetCompileFuncUnmasked() const
{
    const u16 kind = CurInstr.Info.Kind;
    if (Thumb)
    {
        switch (kind)
        {
        case ARMInstrInfo::tk_LSL_IMM: case ARMInstrInfo::tk_LSR_IMM: case ARMInstrInfo::tk_ASR_IMM:
            return &Compiler::T_Comp_ShiftImm;
        case ARMInstrInfo::tk_ADD_REG_: case ARMInstrInfo::tk_SUB_REG_:
        case ARMInstrInfo::tk_ADD_IMM_: case ARMInstrInfo::tk_SUB_IMM_:
            return &Compiler::T_Comp_AddSub_;
        case ARMInstrInfo::tk_MOV_IMM: case ARMInstrInfo::tk_CMP_IMM:
        case ARMInstrInfo::tk_ADD_IMM: case ARMInstrInfo::tk_SUB_IMM:
            return &Compiler::T_Comp_ALU_Imm8;
        case ARMInstrInfo::tk_AND_REG: case ARMInstrInfo::tk_EOR_REG: case ARMInstrInfo::tk_LSL_REG:
        case ARMInstrInfo::tk_LSR_REG: case ARMInstrInfo::tk_ASR_REG: case ARMInstrInfo::tk_ADC_REG:
        case ARMInstrInfo::tk_SBC_REG: case ARMInstrInfo::tk_ROR_REG: case ARMInstrInfo::tk_TST_REG:
        case ARMInstrInfo::tk_NEG_REG: case ARMInstrInfo::tk_CMP_REG: case ARMInstrInfo::tk_CMN_REG:
        case ARMInstrInfo::tk_ORR_REG: case ARMInstrInfo::tk_BIC_REG: case ARMInstrInfo::tk_MVN_REG:
            return &Compiler::T_Comp_ALU;
        case ARMInstrInfo::tk_ADD_HIREG: case ARMInstrInfo::tk_MOV_HIREG:
        {
            const u32 rd = (CurInstr.Instr & 0x7) | ((CurInstr.Instr >> 4) & 0x8);
            if (rd == 15)
                return nullptr;
            // the nocash debug print hook (mov r12, r12) stays with the interpreter
            if ((CurInstr.Instr & 0xFFFF) == 0x46E4)
                return nullptr;
            return &Compiler::T_Comp_ALU_HiReg;
        }
        case ARMInstrInfo::tk_CMP_HIREG:
            return &Compiler::T_Comp_ALU_HiReg;
        case ARMInstrInfo::tk_ADD_PCREL: case ARMInstrInfo::tk_ADD_SPREL:
            return &Compiler::T_Comp_RelAddr;
        case ARMInstrInfo::tk_ADD_SP:
            return &Compiler::T_Comp_AddSP;
        case ARMInstrInfo::tk_LDR_PCREL:
            return &Compiler::T_Comp_LoadPCRel;
        case ARMInstrInfo::tk_STR_REG: case ARMInstrInfo::tk_STRB_REG:
        case ARMInstrInfo::tk_LDR_REG: case ARMInstrInfo::tk_LDRB_REG:
            return &Compiler::T_Comp_MemReg;
        case ARMInstrInfo::tk_STRH_REG: case ARMInstrInfo::tk_LDRSB_REG:
        case ARMInstrInfo::tk_LDRH_REG: case ARMInstrInfo::tk_LDRSH_REG:
            return &Compiler::T_Comp_MemRegHalf;
        case ARMInstrInfo::tk_STR_IMM: case ARMInstrInfo::tk_LDR_IMM:
        case ARMInstrInfo::tk_STRB_IMM: case ARMInstrInfo::tk_LDRB_IMM:
            return &Compiler::T_Comp_MemImm;
        case ARMInstrInfo::tk_STRH_IMM: case ARMInstrInfo::tk_LDRH_IMM:
            return &Compiler::T_Comp_MemImmHalf;
        case ARMInstrInfo::tk_STR_SPREL: case ARMInstrInfo::tk_LDR_SPREL:
            return &Compiler::T_Comp_MemSPRel;
        case ARMInstrInfo::tk_PUSH: case ARMInstrInfo::tk_POP:
            return &Compiler::T_Comp_PUSH_POP;
        case ARMInstrInfo::tk_LDMIA: case ARMInstrInfo::tk_STMIA:
            return &Compiler::T_Comp_LDMIA_STMIA;
        case ARMInstrInfo::tk_BX:
            return &Compiler::T_Comp_BranchXchangeReg;
        case ARMInstrInfo::tk_BLX_REG:
            return Num == 0 ? &Compiler::T_Comp_BranchXchangeReg : nullptr;
        case ARMInstrInfo::tk_BCOND:
            return &Compiler::T_Comp_BCOND;
        case ARMInstrInfo::tk_B:
            return &Compiler::T_Comp_B;
        case ARMInstrInfo::tk_BL_LONG:
            return &Compiler::T_Comp_BL_Merged;
        case ARMInstrInfo::tk_MUL_REG:
            return &Compiler::T_Comp_MUL;
        default:
            return nullptr;
        }
    }

    if (kind <= ARMInstrInfo::ak_CMN_IMM)
    {
        const bool test = kind >= ARMInstrInfo::ak_TST_REG_LSL_IMM;
        // a write to the PC jumps (Comp_ALUOp)
        return &Compiler::A_Comp_ALU;
    }
    const u32 instr = CurInstr.Instr;
    const u32 rd = (instr >> 12) & 0xF;
    const u32 rn = (instr >> 16) & 0xF;
    if (kind >= ARMInstrInfo::ak_STR_REG_LSL && kind <= ARMInstrInfo::ak_LDRB_POST_IMM)
    {
        // the PC as data or base with writeback stays with the interpreter, except LDR pc from a
        // pre-indexed address without writeback (a jump, Comp_MemAccess)
        const bool loadPC = rd == 15 && (instr & (1 << 20)) && !(instr & (1 << 22))
            && (instr & (1 << 24)) && !(instr & (1 << 21));
        if ((rd == 15 && !loadPC) || (rn == 15 && (!(instr & (1 << 24)) || (instr & (1 << 21)))))
            return nullptr;
        return &Compiler::A_Comp_MemWB;
    }
    if ((kind >= ARMInstrInfo::ak_STRH_REG && kind <= ARMInstrInfo::ak_STRH_POST_IMM)
        || (kind >= ARMInstrInfo::ak_LDRH_REG && kind <= ARMInstrInfo::ak_LDRSH_POST_IMM))
    {
        if (rd == 15 || (rn == 15 && (!(instr & (1 << 24)) || (instr & (1 << 21)))))
            return nullptr;
        return &Compiler::A_Comp_MemHalf;
    }
    switch (kind)
    {
    case ARMInstrInfo::ak_CLZ:
        return Num == 0 && (instr & 0xF) != 15 && rd != 15 ? &Compiler::A_Comp_CLZ : nullptr;
    case ARMInstrInfo::ak_MCR:
    {
        // MCR p15, 0, Rd, c7, cm, op2 to a cache operation CP15Write ignores
        const u32 cp = (instr >> 8) & 0xF, cn = (instr >> 16) & 0xF;
        const u32 id = (cn << 8) | ((instr & 0xF) << 4) | ((instr >> 5) & 0x7);
        if (Num != 0 || cp != 15 || cn != 7 || id == 0x704 || id == 0x782 || id == 0x750 || id == 0x751 || id == 0x752)
            return nullptr;
        return &Compiler::A_Comp_MCR;
    }
    case ARMInstrInfo::ak_MRS:
        // the CPSR; an SPSR (by mode) stays with the interpreter
        return (instr & (1 << 22)) || rd == 15 ? nullptr : &Compiler::A_Comp_MRS;
    case ARMInstrInfo::ak_MSR_IMM: case ARMInstrInfo::ak_MSR_REG:
        if ((instr & (1 << 22)) || (kind == ARMInstrInfo::ak_MSR_REG && (instr & 0xF) == 15))
            return nullptr;
        return &Compiler::A_Comp_MSR;
    case ARMInstrInfo::ak_MUL: case ARMInstrInfo::ak_MLA:
    case ARMInstrInfo::ak_UMULL: case ARMInstrInfo::ak_UMLAL:
    case ARMInstrInfo::ak_SMULL: case ARMInstrInfo::ak_SMLAL:
        // the PC as an operand is unpredictable: the interpreter's reading of it stays
        if ((instr & 0xF) == 15 || ((instr >> 8) & 0xF) == 15 || rd == 15 || rn == 15)
            return nullptr;
        return &Compiler::A_Comp_MUL;
    case ARMInstrInfo::ak_B: case ARMInstrInfo::ak_BL: case ARMInstrInfo::ak_BLX_IMM:
        return &Compiler::A_Comp_BranchImm;
    case ARMInstrInfo::ak_LDM: case ARMInstrInfo::ak_STM:
    {
        const bool load = instr & (1 << 20);
        if (rn == 15)
            return nullptr; // the PC as base
        if (instr & (1 << 22))
        {
            // the user mode registers (thread contexts), not an exception return
            if (load && (instr & (1 << 15)))
                return nullptr;
            return &Compiler::A_Comp_LDM_STM;
        }
        if ((instr & (1 << 15)) && !load)
            return nullptr; // storing the PC
        return &Compiler::A_Comp_LDM_STM;
    }
    case ARMInstrInfo::ak_BX: case ARMInstrInfo::ak_BLX_REG:
        return &Compiler::A_Comp_BranchXchangeReg;
    default:
        return nullptr;
    }
}

// An ARM instruction whose native code flushes the register cache (a jump through a register, the
// user mode block transfers)
bool Compiler::FlushesRegisters() const
{
    const u16 kind = CurInstr.Info.Kind;
    const u32 instr = CurInstr.Instr;
    const u32 rd = (instr >> 12) & 0xF;
    if (kind == ARMInstrInfo::ak_BX || kind == ARMInstrInfo::ak_BLX_REG)
        return true;
    if (kind == ARMInstrInfo::ak_LDM || kind == ARMInstrInfo::ak_STM)
        return (instr & (1 << 22)) || ((instr & (1 << 20)) && (instr & (1 << 15)));
    if (kind <= ARMInstrInfo::ak_CMN_IMM)
        return kind < ARMInstrInfo::ak_TST_REG_LSL_IMM && rd == 15;
    if (kind >= ARMInstrInfo::ak_STR_REG_LSL && kind <= ARMInstrInfo::ak_LDRB_POST_IMM)
        return rd == 15;
    return false;
}

bool Compiler::CanCompile(bool thumb, u16 kind) const
{
    // what the front end asks before it knows the operands; GetCompileFunc decides per
    // instruction (an instruction it turns down is interpreted, which reads and writes the
    // flags it should, so the front end's flag analysis stays right)
    if (thumb)
        return kind <= ARMInstrInfo::tk_BLX_REG || kind == ARMInstrInfo::tk_B || kind == ARMInstrInfo::tk_BL_LONG;
    return kind <= ARMInstrInfo::ak_CMN_IMM
        || (kind >= ARMInstrInfo::ak_MUL && kind <= ARMInstrInfo::ak_SMLAL)
        || kind == ARMInstrInfo::ak_MRS || kind == ARMInstrInfo::ak_MSR_IMM || kind == ARMInstrInfo::ak_MSR_REG
        || kind == ARMInstrInfo::ak_CLZ || kind == ARMInstrInfo::ak_MCR
        || (kind >= ARMInstrInfo::ak_STR_REG_LSL && kind <= ARMInstrInfo::ak_STRH_POST_IMM)
        || (kind >= ARMInstrInfo::ak_LDRH_REG && kind <= ARMInstrInfo::ak_LDRSH_POST_IMM)
        || kind == ARMInstrInfo::ak_LDM || kind == ARMInstrInfo::ak_STM
        || kind == ARMInstrInfo::ak_B || kind == ARMInstrInfo::ak_BL || kind == ARMInstrInfo::ak_BLX_IMM
        || kind == ARMInstrInfo::ak_BX || kind == ARMInstrInfo::ak_BLX_REG;
}

JitBlockEntry Compiler::CompileBlock(ARM* cpu, bool thumb, FetchedInstr instrs[], int instrsCount, bool hasMemoryInstr)
{
    if (LiveBlocks >= MaxInstalledBlocks || LiveBlocks + 1 >= static_cast<u32>(rebit_jit_limit()))
    {
        Log(LogLevel::Debug, "WASM JIT: %u live blocks, resetting the block cache\n", LiveBlocks);
        NDS.JIT.ResetBlockCache();
    }

    Code.Bytes.clear();
    Code.ReadLocals = Code.WrittenLocals = 0;
    Imports.clear();
    ImportTypes.clear();
    ConstantCycles = 0;
    Thumb = thumb;
    Num = cpu->Num;
    CurCPU = cpu;
    CodeRegion = instrs[0].Addr >> 24;

    RegCache = RegisterCache<Compiler, int>(this, instrs, instrsCount);

    CPSRDirty = false;

    for (int i = 0; i < instrsCount; i++)
    {
        CurInstr = instrs[i];
        BlockInstrs = instrs;
        InstrIndex = i;
        R15 = CurInstr.Addr + (Thumb ? 4 : 8);
        CodeRegion = R15 >> 24;

        Exit = i == instrsCount - 1 || (CurInstr.BranchFlags & branch_FollowCondNotTaken);

        CompileFunc comp = GetCompileFunc();

        bool isConditional = Thumb ? CurInstr.Info.Kind == ARMInstrInfo::tk_BCOND : CurInstr.Cond() < 0xE;
        if (comp == nullptr || (CurInstr.BranchFlags & branch_FollowCondTaken)
            || (i == instrsCount - 1 && (!CurInstr.Info.Branches() || isConditional)))
        {
            PushCPU();
            Code.I32Const(R15);
            Code.I32Store(OffR + 15 * 4);
            if (comp == nullptr)
            {
                // what the interpreter's handler reads: the instruction and its fetch timing
                PushCPU();
                Code.I32Const(CurInstr.CodeCycles);
                Code.I32Store(OffCodeCycles);
                PushCPU();
                Code.I32Const(CurInstr.Instr);
                Code.I32Store(OffCurInstr);

                SaveCPSR();
            }
        }

        if (comp != nullptr)
            RegCache.Prepare(Thumb, i);
        else
            RegCache.Flush();

        if (Thumb)
        {
            if (comp != nullptr)
            {
                (this->*comp)();
            }
            else if (CurInstr.Info.Kind == ARMInstrInfo::tk_BL_LONG)
            {
                // the front end merged BL's two halves into one instruction; the interpreter runs
                // them one at a time, each with its own half in CurInstr and its own PC
                PushCPU();
                Code.I32Const(CurInstr.Instr & 0xFFFF);
                Code.I32Store(OffCurInstr);
                Comp_CallInterpreter(ARMInterpreter::T_BL_LONG_1);
                PushCPU();
                Code.I32Const(R15 + 2);
                Code.I32Store(OffR + 15 * 4);
                PushCPU();
                Code.I32Const(CurInstr.Instr >> 16);
                Code.I32Store(OffCurInstr);
                Comp_CallInterpreter(ARMInterpreter::T_BL_LONG_2);
                Comp_SpecialBranchBehaviour(true);
            }
            else if (CurInstr.Info.Kind == ARMInstrInfo::tk_BCOND)
            {
                // the handler checks the condition itself; the block needs to know too
                Comp_Condition((CurInstr.Instr >> 8) & 0xF);
                Code.LocalSet(LocalCond);
                Comp_CallInterpreter(InterpretTHUMB[CurInstr.Info.Kind]);
                Code.LocalGet(LocalCond);
                Code.If();
                Comp_SpecialBranchBehaviour(true);
                Code.Else();
                Comp_SpecialBranchBehaviour(false);
                Code.End();
            }
            else
            {
                Comp_CallInterpreter(InterpretTHUMB[CurInstr.Info.Kind]);
                Comp_SpecialBranchBehaviour(true);
            }
        }
        else
        {
            const u32 cond = CurInstr.Cond();
            if (CurInstr.Info.Kind == ARMInstrInfo::ak_BLX_IMM)
            {
                if (comp != nullptr)
                    (this->*comp)();
                else
                    Comp_CallInterpreter(ARMInterpreter::A_BLX_IMM);
            }
            else if (cond == 0xF)
            {
                Comp_AddCycles_C();
            }
            else
            {
                IrregularCycles = comp == nullptr;

                if (cond < 0xE && comp != nullptr && FlushesRegisters())
                {
                    // a conditional jump through a register hands the registers and the CPSR back
                    // to memory inside the condition: do it before, so both ways agree, and load
                    // this instruction's operands again
                    RegCache.Flush();
                    SaveCPSR();
                    RegCache.Prepare(Thumb, i);
                }

                if (cond < 0xE)
                {
                    Comp_Condition(cond);
                    Code.If();
                }

                if (comp == nullptr)
                    Comp_CallInterpreter(InterpretARM[CurInstr.Info.Kind]);
                else
                    (this->*comp)();

                Comp_SpecialBranchBehaviour(true);

                if (cond < 0xE)
                {
                    // a skipped instruction still takes its fetch
                    Code.Else();
                    Comp_AddCycles_C(true);
                    Comp_SpecialBranchBehaviour(false);
                    Code.End();
                }
            }
        }

    }

    RegCache.Flush();
    SaveCPSR();
    PushExitCycles();
    Code.End();

    // the module: the function types, the memory and the called functions as imports, the
    // block as the exported function f
    static const u8 wasmMagic[8] = {0x00, 0x61, 0x73, 0x6D, 0x01, 0x00, 0x00, 0x00};
    auto& module = ScratchModule;
    module.assign(wasmMagic, wasmMagic + 8);

    // All blocks share the same type section.
    if (ScratchTypes.Bytes.empty())
    {
        ScratchTypes.U32(sizeof(FuncTypes) / sizeof(FuncTypes[0]));
        for (const FuncType& type : FuncTypes)
        {
            ScratchTypes.Byte(0x60);
            ScratchTypes.U32(type.Params);
            for (u32 i = 0; i < type.Params; i++)
                ScratchTypes.Byte(0x7F);
            ScratchTypes.U32(type.Result ? 1 : 0);
            if (type.Result)
                ScratchTypes.Byte(0x7F);
        }
    }
    Section(module, 1, ScratchTypes);

    auto& imports = ScratchImports;
    imports.Bytes.clear();
    imports.U32(1 + Imports.size());
    Name(imports, "e");
    Name(imports, "m");
    imports.Byte(0x02); // memory
    imports.Byte(0x00); // no maximum
    // the memory's size now as the minimum (it only grows): constant addresses below it need no
    // bounds check where the engine checks explicitly (PushCPU)
    imports.U32(static_cast<u32>(__builtin_wasm_memory_size(0)));
    for (u32 i = 0; i < Imports.size(); i++)
    {
        Name(imports, "e");
        if (i < 10)
        {
            imports.Byte(2);
            imports.Byte('f');
            imports.Byte('0' + i);
        }
        else
        {
            char name[12];
            snprintf(name, sizeof(name), "f%u", i);
            Name(imports, name);
        }
        imports.Byte(0x00); // function
        imports.U32(ImportTypes[i]);
    }
    Section(module, 2, imports);

    auto& functions = ScratchFunctions;
    functions.Bytes.clear();
    functions.U32(1);
    functions.U32(Type_I32_1);
    Section(module, 3, functions);

    auto& exports = ScratchExports;
    exports.Bytes.clear();
    exports.U32(1);
    Name(exports, "f");
    exports.Byte(0x00);
    exports.U32(Imports.size());
    Section(module, 7, exports);

    auto& body = ScratchBody;
    body.Bytes.clear();
    body.U32(2); // the locals: LocalCount i32, then one i64 (LocalI64)
    body.U32(LocalCount);
    body.Byte(0x7F);
    body.U32(1);
    body.Byte(0x7E);
    // Generate the prologue last. A literal or I/O access may not read
    // any TCM locals, and some blocks never touch the status register.
    if (Code.ReadLocals & (1u << LocalCPSR)) LoadCPULocal(body, LocalCPSR, OffCPSR);
    LoadTCM(body, Code.ReadLocals);
    body.Bytes.insert(body.Bytes.end(), Code.Bytes.begin(), Code.Bytes.end());
    auto& code = ScratchCode;
    code.Bytes.clear();
    code.U32(1);
    code.U32(body.Bytes.size());
    code.Bytes.insert(code.Bytes.end(), body.Bytes.begin(), body.Bytes.end());
    Section(module, 10, code);
#ifdef REBIT_JIT_BLOCK_NAMES
    {
        // profiles name the block by its CPU and guest address
        char blockName[24];
        snprintf(blockName, sizeof(blockName), "jit%u%s_%08X", Num == 0 ? 9 : 7, Thumb ? "t" : "", BlockInstrs[0].Addr);
        WasmCode names;
        names.U32(1);
        names.U32(Imports.size());
        Name(names, blockName);
        WasmCode custom;
        Name(custom, "name");
        custom.Byte(1);
        custom.U32(names.Bytes.size());
        custom.Bytes.insert(custom.Bytes.end(), names.Bytes.begin(), names.Bytes.end());
        Section(module, 0, custom);
    }
#endif

    const u64 started = Platform::GetUSCount();
    const u32 cacheKey = BlockInstrs[0].Addr | Num;
    int index = rebit_jit_install(module.data(), module.size(), Imports.data(), Imports.size(), cacheKey);
    // refused: the failure dropped the cached exports, which may be enough room
    if (index == 0)
        index = rebit_jit_install(module.data(), module.size(), Imports.data(), Imports.size(), cacheKey);
    if (index == 0 && LiveBlocks > 0)
    {
        Log(LogLevel::Warn, "WASM JIT: install failed with %u live blocks, resetting block cache\n", LiveBlocks);
        NDS.JIT.ResetBlockCache();
        index = rebit_jit_install(module.data(), module.size(), Imports.data(), Imports.size(), cacheKey);
    }
    CompileMicroseconds += Platform::GetUSCount() - started;
    if (index == 0)
        return nullptr;
    InstalledBlocks++;
    LiveBlocks++;
    BlocksCompiled++;
    BytesEmitted += module.size();
    return AddEntryOffset(index);
}

}
