/*
    Rebit WASM JIT: loads, stores, block transfers and branches to a register.

    Without fastmem (it needs memory mapping) the x64 back end calls melonDS's slow memory
    functions for every access. Here the common cases are inline: the ARM9's DTCM and main RAM,
    the ARM7's main RAM and WRAM, each with the JIT's check for code in the written bytes; the
    rest calls the same slow functions (SlowRead9 etc. in ARMJIT.cpp). Timing as the x64 back end.
*/
#include "ARMJIT_Compiler.h"

#include <cstring>

#include "../ARM.h"
#include "../ARMJIT.h"
#include "../ARMJIT_Memory.h"
#include "../NDS.h"
#include "ARMJIT_Locals.h"

namespace melonDS
{
using namespace WasmLocals;
using namespace ARMInstrInfo;

namespace
{
enum
{
    memop_Writeback = 1 << 0,
    memop_Post = 1 << 1,
    memop_SignExtend = 1 << 2,
    memop_Store = 1 << 3,
    memop_SubtractOffset = 1 << 4,
};

// A_LDM / A_STM with the S bit and no loaded PC: the user mode registers (the SDK's thread context
// save and load), in the interpreter's order of mode switches and writebacks, through the JIT's slow
// memory functions; the block adds the cycles as for any block transfer.
template <bool Store, int Num>
void UserBlockTransfer(ARM* cpu, u32 instr)
{
    const u32 baseid = (instr >> 16) & 0xF;
    u32 base = cpu->R[baseid];
    const u32 oldbase = base;
    u32 wbbase = 0;
    bool preinc = instr & (1 << 24);
    auto read = [cpu](u32 addr) -> u32
    {
        return Num == 0 ? SlowRead9<u32, 0>(addr, (ARMv5*)cpu) : SlowRead7<u32, 0>(addr);
    };
    auto write = [cpu](u32 addr, u32 val)
    {
        if (Num == 0)
            SlowWrite9<u32, 0>(addr, (ARMv5*)cpu, val);
        else
            SlowWrite7<u32, 0>(addr, val);
    };

    if (!(instr & (1 << 23)))
    {
        base -= 4 * __builtin_popcount(instr & 0xFFFF);
        if (instr & (1 << 21))
        {
            if (Store)
                cpu->R[baseid] = base;
            else
                wbbase = base;
        }
        preinc = !preinc;
    }

    if (Store)
    {
        bool isbanked = false;
        const u32 mode = cpu->CPSR & 0x1F;
        if (mode == 0x11)
            isbanked = baseid >= 8 && baseid < 15;
        else if (mode != 0x10 && mode != 0x1F)
            isbanked = baseid >= 13 && baseid < 15;

        cpu->UpdateMode(cpu->CPSR, (cpu->CPSR & ~0x1F) | 0x10, true);
        for (u32 i = 0; i < 16; i++)
        {
            if (!(instr & (1 << i)))
                continue;
            if (preinc)
                base += 4;
            if (i == baseid && !isbanked)
                write(base, (Num == 0 || !(instr & ((1 << i) - 1))) ? oldbase : base);
            else
                write(base, cpu->R[i]);
            if (!preinc)
                base += 4;
        }
        cpu->UpdateMode((cpu->CPSR & ~0x1F) | 0x10, cpu->CPSR, true);
        if ((instr & (1 << 23)) && (instr & (1 << 21)))
            cpu->R[baseid] = base;
        return;
    }

    cpu->UpdateMode(cpu->CPSR, (cpu->CPSR & ~0x1F) | 0x10, true);
    // A thread restore loads the whole user bank. Copy only when all 15
    // aligned words share one main-RAM page, away from both TCM overlays.
    if constexpr (Num == 0)
    {
        auto* cpu9 = static_cast<ARMv5*>(cpu);
        const u32 addr = (base + (preinc ? 4 : 0)) & ~3u;
        constexpr u32 bytes = 15 * sizeof(u32);
        if ((instr & 0xFFFF) == 0x7FFF && !(instr & (1 << 21)) && (addr >> 24) == 2
            && (addr & 0xFFF) <= 4096 - bytes && addr >= cpu9->ITCMSize
            && (addr & cpu9->DTCMMask) != cpu9->DTCMBase)
        {
            std::memcpy(cpu->R, cpu->NDS.MainRAM + (addr & cpu->NDS.MainRAMMask), bytes);
            cpu->UpdateMode((cpu->CPSR & ~0x1F) | 0x10, cpu->CPSR, true);
            return;
        }
    }
    for (int i = 0; i < 15; i++)
    {
        if (!(instr & (1 << i)))
            continue;
        if (preinc)
            base += 4;
        cpu->R[i] = read(base);
        if (!preinc)
            base += 4;
    }
    if (instr & (1 << 21))
    {
        if (instr & (1 << 23))
            wbbase = base;
        if (instr & (1 << baseid))
        {
            if (Num == 0)
            {
                const u32 rlist = instr & 0xFFFF;
                if ((!(rlist & ~(1 << baseid))) || (rlist & ~((2 << baseid) - 1)))
                    cpu->R[baseid] = wbbase;
            }
        }
        else
            cpu->R[baseid] = wbbase;
    }
    cpu->UpdateMode((cpu->CPSR & ~0x1F) | 0x10, cpu->CPSR, true);
}

// A_LDM's cycles with the PC loaded, as the interpreter: the data timing of its reads (DataRead32,
// then DataRead32S, at the transfer's addresses: the front end's DataCycles may come from a run that
// skipped the instruction) and AddCycles_CDI after the jump, with the new code timing.
template <int Num>
void AddLoadCyclesAfterJump(ARM* cpu, u32 first, u32 count)
{
    if (Num == 0)
    {
        ARMv5* cpu9 = (ARMv5*)cpu;
        cpu->DataRegion = first;
        for (u32 i = 0; i < count; i++)
        {
            const u32 addr = (first & ~3) + i * 4;
            const s32 cycles = (addr < cpu9->ITCMSize || (addr & cpu9->DTCMMask) == cpu9->DTCMBase)
                ? 1 : cpu9->MemTimings[addr >> 12][i == 0 ? 2 : 3];
            cpu->DataCycles = i == 0 ? cycles : cpu->DataCycles + cycles;
        }
    }
    else
    {
        cpu->DataRegion = first & ~3;
        for (u32 i = 0; i < count; i++)
        {
            const u32 addr = (first & ~3) + i * 4;
            const s32 cycles = cpu->NDS.ARM7MemTimings[addr >> 15][i == 0 ? 2 : 3];
            cpu->DataCycles = i == 0 ? cycles : cpu->DataCycles + cycles;
        }
    }
    cpu->AddCycles_CDI();
}

void JumpTo9(ARMv5* cpu, u32 addr, u32 restoreCPSR)
{
    cpu->JumpToJIT(addr, restoreCPSR);
}

void JumpTo7(ARMv4* cpu, u32 addr, u32 restoreCPSR)
{
    cpu->JumpToJIT(addr, restoreCPSR);
}

template <typename F>
u32 Pointer(F* func)
{
    return static_cast<u32>(reinterpret_cast<uintptr_t>(func));
}

u32 Pointer(const void* ptr)
{
    return static_cast<u32>(reinterpret_cast<uintptr_t>(ptr));
}
}

void Compiler::Comp_AddCycles_CDI()
{
    if (Num == 0)
        Comp_AddCycles_CD();
    else
    {
        IrregularCycles = true;

        s32 cycles;

        s32 numC = NDS.ARM7MemTimings[CurInstr.CodeCycles][Thumb ? 0 : 2];
        s32 numD = CurInstr.DataCycles;

        if ((CurInstr.DataRegion >> 24) == 0x02) // mainRAM
        {
            if (CodeRegion == 0x02)
                cycles = numC + numD;
            else
            {
                numC++;
                cycles = std::max(numC + numD - 3, std::max(numC, numD));
            }
        }
        else if (CodeRegion == 0x02)
        {
            numD++;
            cycles = std::max(numC + numD - 3, std::max(numC, numD));
        }
        else
        {
            cycles = numC + numD + 1;
        }

        if (!Thumb && CurInstr.Cond() < 0xE)
            Comp_AddCycles(cycles);
        else
            ConstantCycles += cycles;
    }
}

void Compiler::Comp_AddCycles_CD()
{
    u32 cycles = 0;
    if (Num == 0)
    {
        s32 numC = (R15 & 0x2) ? 0 : CurInstr.CodeCycles;
        s32 numD = CurInstr.DataCycles;

        cycles = std::max(numC + numD - 6, std::max(numC, numD));

        IrregularCycles = cycles != numC;
    }
    else
    {
        s32 numC = NDS.ARM7MemTimings[CurInstr.CodeCycles][Thumb ? 0 : 2];
        s32 numD = CurInstr.DataCycles;

        if ((CurInstr.DataRegion >> 4) == 0x02)
        {
            if (CodeRegion == 0x02)
                cycles += numC + numD;
            else
                cycles += std::max(numC + numD - 3, std::max(numC, numD));
        }
        else if (CodeRegion == 0x02)
        {
            cycles += std::max(numC + numD - 3, std::max(numC, numD));
        }
        else
        {
            cycles += numC + numD;
        }

        IrregularCycles = true;
    }

    if (!Thumb && CurInstr.Cond() < 0xE)
        Comp_AddCycles(cycles);
    else
        ConstantCycles += cycles;
}

// A load from the code's own literal pool, read now (the x64 back end's Comp_MemLoadLiteral):
// the front end invalidates the block if the literal is ever written.
bool Compiler::Comp_MemLoadLiteral(int size, bool signExtend, int rd, u32 addr)
{
    u32 localAddr = NDS.JIT.LocaliseCodeAddress(Num, addr);

    int invalidLiteralIdx = NDS.JIT.InvalidLiterals.Find(localAddr);
    if (invalidLiteralIdx != -1)
        return false;

    Comp_AddCycles_CDI();

    u32 val;
    // make sure arm7 bios is accessible
    u32 tmpR15 = CurCPU->R[15];
    CurCPU->R[15] = R15;
    if (size == 32)
    {
        CurCPU->DataRead32(addr & ~0x3, &val);
        val = melonDS::ROR(val, (addr & 0x3) << 3);
    }
    else if (size == 16)
    {
        CurCPU->DataRead16(addr & ~0x1, &val);
        if (signExtend)
            val = ((s32)val << 16) >> 16;
    }
    else
    {
        CurCPU->DataRead8(addr, &val);
        if (signExtend)
            val = ((s32)val << 24) >> 24;
    }
    CurCPU->R[15] = tmpR15;

    Code.I32Const(val);
    SetReg(rd);
    return true;
}

namespace
{
// Fold the constant host base into the wasm memory operand. Only the
// aligned, masked guest offset needs to be computed at runtime.
void GuestOffset(WasmCode& code, u32 mask, int size)
{
    code.LocalGet(LocalT);
    code.I32Const(mask & ~(size / 8 - 1));
    code.Op(W_I32And);
}

void LoadSized(WasmCode& code, u32 base, u32 mask, int size, bool signExtend)
{
    GuestOffset(code, mask, size);
    if (size == 32)
    {
        code.I32Load(base);
        // rotr already masks the rotation count to five bits.
        code.LocalGet(LocalT);
        code.I32Const(3);
        code.Op(W_I32Shl);
        code.Op(W_I32Rotr);
    }
    else if (size == 16)
    {
        if (signExtend)
            code.I32Load16S(base);
        else
            code.I32Load16U(base);
    }
    else
    {
        if (signExtend)
            code.I32Load8S(base);
        else
            code.I32Load8U(base);
    }
}

void StoreSized(WasmCode& code, u32 base, u32 mask, int size)
{
    GuestOffset(code, mask, size);
    code.LocalGet(LocalT2);
    if (size == 32)
        code.I32Store(base);
    else if (size == 16)
        code.I32Store16(base);
    else
        code.I32Store8(base);
}

// pushes 1 when the JIT has code in the 16 bytes at (addr & mask) of a region's code index
void HasCode(WasmCode& code, const AddressRange* index, u32 mask)
{
    code.LocalGet(LocalT);
    code.I32Const(mask);
    code.Op(W_I32And);
    code.I32Const(9);
    code.Op(W_I32ShrU);
    code.I32Const(sizeof(AddressRange));
    code.Op(W_I32Mul);
    code.I32Load(Pointer(index) + offsetof(AddressRange, Code));
    code.LocalGet(LocalT);
    code.I32Const(4);
    code.Op(W_I32ShrU); // shift counts are taken mod 32: bit (addr & 0x1FF) / 16
    code.Op(W_I32ShrU);
    code.I32Const(1);
    code.Op(W_I32And);
}

// Specialize a site for the memory seen while decoding. Only the guard is
// selected at compile time. A remap or a different runtime address still
// takes the full bus path, including code invalidation for every store.
template <typename F>
void Access9(WasmCode& code, ARMv5& cpu, u32 hint, int size, bool store, bool signExtend, F slow)
{
    u32 base, mask;
    const bool dtcm = (hint & cpu.DTCMMask) == cpu.DTCMBase;
    if (hint < cpu.ITCMSize && !store)
    {
        code.LocalGet(LocalT);
        code.LocalGet(LocalITCMSize);
        code.Op(W_I32LtU);
        base = Pointer(cpu.ITCM);
        mask = ITCMPhysicalSize - 1;
    }
    else if (dtcm || (hint >> 24) == 2)
    {
        code.LocalGet(LocalT);
        code.LocalGet(LocalITCMSize);
        code.Op(W_I32GeU);
        code.LocalGet(LocalT);
        code.LocalGet(LocalDTCMMask);
        code.Op(W_I32And);
        code.LocalGet(LocalDTCMBase);
        code.Op(dtcm ? W_I32Eq : W_I32Ne);
        code.Op(W_I32And);
        if (!dtcm)
        {
            code.LocalGet(LocalT);
            code.I32Const(24);
            code.Op(W_I32ShrU);
            code.I32Const(2);
            code.Op(W_I32Eq);
            code.Op(W_I32And);
            if (store)
            {
                HasCode(code, cpu.NDS.JIT.CodeIndexMainRAM, cpu.NDS.MainRAMMask);
                code.Op(W_I32Eqz);
                code.Op(W_I32And);
            }
        }
        base = dtcm ? Pointer(cpu.DTCM) : Pointer(cpu.NDS.MainRAM);
        mask = dtcm ? DTCMPhysicalSize - 1 : cpu.NDS.MainRAMMask;
    }
    else
    {
        slow();
        return;
    }
    if (store)
    {
        code.If();
        StoreSized(code, base, mask, size);
    }
    else
    {
        code.IfI32();
        LoadSized(code, base, mask, size, signExtend);
    }
    code.Else();
    slow();
    code.End();
}
}

void Compiler::Comp_MemRead(int size, bool signExtend)
{
    const int sizeIndex = size == 32 ? 0 : size == 16 ? 1 : 2;
    auto slow = [&]() {
        if (Num == 0)
        {
            static const u32 funcs[3] = {Pointer(&SlowRead9<u32, 0>), Pointer(&SlowRead9<u16, 0>), Pointer(&SlowRead9<u8, 0>)};
            Code.LocalGet(LocalT);
            PushCPU();
            EmitCall(ImportFunc(funcs[sizeIndex], Type_I32_2));
        }
        else
        {
            static const u32 funcs[3] = {Pointer(&SlowRead7<u32, 0>), Pointer(&SlowRead7<u16, 0>), Pointer(&SlowRead7<u8, 0>)};
            Code.LocalGet(LocalT);
            EmitCall(ImportFunc(funcs[sizeIndex], Type_I32_1));
        }
        if (signExtend && size < 32)
        {
            Code.I32Const(32 - size);
            Code.Op(W_I32Shl);
            Code.I32Const(32 - size);
            Code.Op(W_I32ShrS);
        }
    };

    if (Num == 0)
    {
        Access9(Code, *static_cast<ARMv5*>(CurCPU), CurInstr.DataRegion, size, false, signExtend, slow);
    }
    else
    {
        // main RAM (both halves of 0x02), then the ARM7's own WRAM (0x038)
        Code.LocalGet(LocalT);
        Code.I32Const(24);
        Code.Op(W_I32ShrU);
        Code.I32Const(0x02);
        Code.Op(W_I32Eq);
        Code.IfI32();
        LoadSized(Code, Pointer(NDS.MainRAM), NDS.MainRAMMask, size, signExtend);
        Code.Else();
        Code.LocalGet(LocalT);
        Code.I32Const(0xFF800000);
        Code.Op(W_I32And);
        Code.I32Const(0x03800000);
        Code.Op(W_I32Eq);
        Code.IfI32();
        LoadSized(Code, Pointer(NDS.ARM7WRAM), ARM7WRAMSize - 1, size, signExtend);
        Code.Else();
        slow();
        Code.End();
        Code.End();
    }
}

void Compiler::Comp_MemWrite(int size)
{
    const int sizeIndex = size == 32 ? 0 : size == 16 ? 1 : 2;
    auto slow = [&]() {
        if (Num == 0)
        {
            static const u32 funcs[3] = {Pointer(&SlowWrite9<u32, 0>), Pointer(&SlowWrite9<u16, 0>), Pointer(&SlowWrite9<u8, 0>)};
            Code.LocalGet(LocalT);
            PushCPU();
            Code.LocalGet(LocalT2);
            EmitCall(ImportFunc(funcs[sizeIndex], Type_Void3));
        }
        else
        {
            static const u32 funcs[3] = {Pointer(&SlowWrite7<u32, 0>), Pointer(&SlowWrite7<u16, 0>), Pointer(&SlowWrite7<u8, 0>)};
            Code.LocalGet(LocalT);
            Code.LocalGet(LocalT2);
            EmitCall(ImportFunc(funcs[sizeIndex], Type_Void2));
        }
    };

    if (Num == 0)
    {
        Access9(Code, *static_cast<ARMv5*>(CurCPU), CurInstr.DataRegion, size, true, false, slow);
    }
    else
    {
        Code.LocalGet(LocalT);
        Code.I32Const(24);
        Code.Op(W_I32ShrU);
        Code.I32Const(0x02);
        Code.Op(W_I32Eq);
        HasCode(Code, NDS.JIT.CodeIndexMainRAM, NDS.MainRAMMask);
        Code.Op(W_I32Eqz);
        Code.Op(W_I32And);
        Code.If();
        StoreSized(Code, Pointer(NDS.MainRAM), NDS.MainRAMMask, size);
        Code.Else();
        Code.LocalGet(LocalT);
        Code.I32Const(0xFF800000);
        Code.Op(W_I32And);
        Code.I32Const(0x03800000);
        Code.Op(W_I32Eq);
        HasCode(Code, NDS.JIT.CodeIndexARM7WRAM, ARM7WRAMSize - 1);
        Code.Op(W_I32Eqz);
        Code.Op(W_I32And);
        Code.If();
        StoreSized(Code, Pointer(NDS.ARM7WRAM), ARM7WRAMSize - 1, size);
        Code.Else();
        slow();
        Code.End();
        Code.End();
    }
}

void Compiler::Comp_MemAccess(int rd, int rn, const MemOffset& offset, int size, int flags)
{
    // only the loads the front end tracks as literals (ARMJIT.cpp DecodeLiteral: LDR, LDRB, LDRH): a
    // literal read now must be one a write invalidates; LDRSB and LDRSH from the PC read at run time
    if (NDS.JIT.LiteralOptimizationsEnabled() && rn == 15 && rd != 15 && offset.Imm
        && !(flags & (memop_Post | memop_Store | memop_Writeback | memop_SignExtend)))
    {
        // the PC as Thumb reads it is word aligned (as the load below and T_Comp_LoadPCRel take it): without
        // that, a Thumb literal the front end no longer trusts (written since, InvalidLiterals) came back here
        // half a word off, outside InvalidLiterals, and was read as a rotated word (Pokemon White 2: a jump to
        // 0xa5fd0203 for 0x0203a5fd once the field's overlay was loaded again after an in-game trade)
        u32 base = Thumb ? (R15 & ~0x2) : R15;
        u32 addr = base + offset.Value * ((flags & memop_SubtractOffset) ? -1 : 1);
        if (Comp_MemLoadLiteral(size, flags & memop_SignExtend, rd, addr))
            return;
    }

    if (flags & memop_Store)
        Comp_AddCycles_CD();
    else
        Comp_AddCycles_CDI();

    // the value to store, before any writeback changes rn
    if (flags & memop_Store)
    {
        PushReg(rd);
        Code.LocalSet(LocalT2);
    }

    // base
    if (Thumb && rn == 15)
        Code.I32Const(R15 & ~0x2);
    else
        PushReg(rn);
    Code.LocalSet(LocalA);

    // offset into LocalB
    if (offset.Imm)
    {
        Code.I32Const(offset.Value);
        Code.LocalSet(LocalB);
    }
    else
    {
        PushReg(offset.Reg);
        Code.LocalSet(LocalB);
        Comp_ShiftImm(offset.Op, offset.Amount, false);
    }

    // the address in LocalT; writeback
    if (flags & memop_Post)
    {
        Code.LocalGet(LocalA);
        Code.LocalSet(LocalT);
        Code.LocalGet(LocalA);
        Code.LocalGet(LocalB);
        Code.Op((flags & memop_SubtractOffset) ? W_I32Sub : W_I32Add);
        SetReg(rn);
    }
    else
    {
        Code.LocalGet(LocalA);
        Code.LocalGet(LocalB);
        Code.Op((flags & memop_SubtractOffset) ? W_I32Sub : W_I32Add);
        Code.LocalSet(LocalT);
        if (flags & memop_Writeback)
        {
            Code.LocalGet(LocalT);
            SetReg(rn);
        }
    }

    if (flags & memop_Store)
    {
        Comp_MemWrite(size);
    }
    else
    {
        Comp_MemRead(size, flags & memop_SignExtend);
        if (rd == 15)
        {
            // LDR pc (an IRQ handler's address, a far jump): the ARM9 interworks, the ARM7 stays in ARM
            if (Num == 1)
            {
                Code.I32Const(~1);
                Code.Op(W_I32And);
            }
            Comp_JumpToReg(false);
        }
        else
            SetReg(rd);
    }
}

// The guest registers in `regs` to or from memory at rn (+/- before/after) through the slow block
// transfer functions; returns how far rn moves.
s32 Compiler::Comp_MemAccessBlock(int rn, u16 regs, bool store, bool preinc, bool decrement, bool skipLoadingRn)
{
    int regsCount = __builtin_popcount(regs);
    if (regsCount == 0)
        return 0; // actually not the right behaviour TODO: fix me (as the x64 back end)

    s32 offset = (regsCount * 4) * (decrement ? -1 : 1);

    // (A_Comp_LDM_STM adds a conditional LDM pc's after the jump)
    if (!LoadCyclesAfterJump)
    {
        if (!store)
            Comp_AddCycles_CDI();
        else
            Comp_AddCycles_CD();
    }

    // the first address
    PushReg(rn);
    if (decrement)
        Code.I32Const(-regsCount * 4 + (preinc ? 0 : 4));
    else
        Code.I32Const(preinc ? 4 : 0);
    Code.Op(W_I32Add);
    Code.LocalSet(LocalT);
    if (LoadCyclesAfterJump)
    {
        Code.LocalGet(LocalT);
        Code.LocalSet(LocalCond);
    }

    // Inline only within one mapping. Stores to executable memory must also
    // fit within one 512-byte code-index page with no compiled instructions.
    struct Region
    {
        u32 Base, Mask;
        const AddressRange* CodeIndex;  // nullptr: code never runs from it (DTCM)
        int Kind;                       // 0 DTCM (ARM9), 1 main RAM, 2 ARM7 WRAM
    };
    Region regions[2];
    int regionCount = 0;
    if (Num == 0)
    {
        // ARM9 LDM/STM sites usually stay in one region. Avoid emitting
        // a full copy of a long transfer for every possible mapping. The
        // observed address only selects a guard, never the actual mapping.
        const auto* cpu9 = static_cast<const ARMv5*>(CurCPU);
        if ((CurInstr.DataRegion & cpu9->DTCMMask) == cpu9->DTCMBase)
            regions[regionCount++] = {Pointer(cpu9->DTCM), DTCMPhysicalSize - 1, nullptr, 0};
        else if ((CurInstr.DataRegion >> 24) == 2)
            regions[regionCount++] = {Pointer(NDS.MainRAM), NDS.MainRAMMask, NDS.JIT.CodeIndexMainRAM, 1};
    }
    else
    {
        regions[regionCount++] = {Pointer(NDS.MainRAM), NDS.MainRAMMask, NDS.JIT.CodeIndexMainRAM, 1};
        regions[regionCount++] = {Pointer(NDS.ARM7WRAM), ARM7WRAMSize - 1, NDS.JIT.CodeIndexARM7WRAM, 2};
    }
    const u32 span = (regsCount - 1) * 4;

    if (regionCount)
    {
        // the first word's address, aligned
        Code.LocalGet(LocalT);
        Code.I32Const(~3);
        Code.Op(W_I32And);
        Code.LocalSet(LocalT3);
    }

    auto inRegion = [&](const Region& region) {
        // the first word in the region, and the transfer not wrapping past its end
        switch (region.Kind)
        {
        case 0:
            Code.LocalGet(LocalT3);
            Code.LocalGet(LocalITCMSize);
            Code.Op(W_I32GeU);
            Code.LocalGet(LocalT3);
            Code.LocalGet(LocalDTCMMask);
            Code.Op(W_I32And);
            Code.LocalGet(LocalDTCMBase);
            Code.Op(W_I32Eq);
            Code.Op(W_I32And);
            break;
        case 1:
            Code.LocalGet(LocalT3);
            Code.I32Const(24);
            Code.Op(W_I32ShrU);
            Code.I32Const(0x02);
            Code.Op(W_I32Eq);
            if (Num == 0)
            {
                Code.LocalGet(LocalT3);
                Code.LocalGet(LocalITCMSize);
                Code.Op(W_I32GeU);
                Code.Op(W_I32And);
                // not in the DTCM (which may sit over main RAM)
                Code.LocalGet(LocalT3);
                Code.LocalGet(LocalDTCMMask);
                Code.Op(W_I32And);
                Code.LocalGet(LocalDTCMBase);
                Code.Op(W_I32Ne);
                Code.Op(W_I32And);
            }
            break;
        case 2:
            Code.LocalGet(LocalT3);
            Code.I32Const(0xFF800000);
            Code.Op(W_I32And);
            Code.I32Const(0x03800000);
            Code.Op(W_I32Eq);
            break;
        }
        // DTCM can be mapped in units as small as 4 KiB. A single page
        // guard covers all words, even when CP15 changes after compilation.
        const bool checkCode = store && region.CodeIndex;
        if (span)
        {
            const u32 pageMask = checkCode ? 0x1FF : (Num == 0 ? 0xFFF : region.Mask);
            Code.LocalGet(LocalT3);
            Code.I32Const(pageMask);
            Code.Op(W_I32And);
            Code.I32Const(pageMask - span);
            Code.Op(W_I32LeU);
            Code.Op(W_I32And);
        }
        if (checkCode)
        {
            Code.LocalGet(LocalT3);
            Code.I32Const(region.Mask);
            Code.Op(W_I32And);
            Code.I32Const(9);
            Code.Op(W_I32ShrU);
            Code.I32Const(sizeof(AddressRange));
            Code.Op(W_I32Mul);
            Code.I32Load(Pointer(region.CodeIndex) + offsetof(AddressRange, Code));
            Code.Op(W_I32Eqz);
            Code.Op(W_I32And);
        }
    };

    auto fastTransfer = [&](const Region& region) {
        Code.LocalGet(LocalT3);
        Code.I32Const(region.Mask);
        Code.Op(W_I32And);
        Code.LocalSet(LocalT2);
        int i = 0;
        for (int reg = 0; reg < 16; reg++)
        {
            if (!(regs & (1 << reg)))
                continue;
            if (store)
            {
                Code.LocalGet(LocalT2);
                PushReg(reg);
                Code.I32Store(region.Base + i * 4);
            }
            else if (reg == 15)
            {
                // the PC goes where the jump code reads it
                Code.I32Const(Pointer(BlockTransferData) + i * 8);
                Code.LocalGet(LocalT2);
                Code.I32Load(region.Base + i * 4);
                Code.I32Store(0);
            }
            else if (!(reg == rn && skipLoadingRn))
            {
                Code.LocalGet(LocalT2);
                Code.I32Load(region.Base + i * 4);
                SetReg(reg);
            }
            i++;
        }
    };

    for (int r = 0; r < regionCount; r++)
    {
        inRegion(regions[r]);
        Code.If();
        fastTransfer(regions[r]);
        Code.Else();
    }

    const u32 data = Pointer(BlockTransferData);
    if (store)
    {
        int i = 0;
        for (int reg = 0; reg < 16; reg++)
        {
            if (!(regs & (1 << reg)))
                continue;
            Code.I32Const(data + i * 8);
            PushReg(reg);
            Code.I32Store(0);
            i++;
        }
    }

    Code.LocalGet(LocalT);
    Code.I32Const(data);
    Code.I32Const(regsCount);
    if (Num == 0)
    {
        PushCPU();
        EmitCall(ImportFunc(store ? Pointer(&SlowBlockTransfer9<true, 0>) : Pointer(&SlowBlockTransfer9<false, 0>), Type_Void4));
    }
    else
    {
        EmitCall(ImportFunc(store ? Pointer(&SlowBlockTransfer7<true, 0>) : Pointer(&SlowBlockTransfer7<false, 0>), Type_Void3));
    }

    if (!store)
    {
        int i = 0;
        for (int reg = 0; reg < 16; reg++)
        {
            if (!(regs & (1 << reg)))
                continue;
            if (reg != 15 && !(reg == rn && skipLoadingRn))
            {
                Code.I32Const(data + i * 8);
                Code.I32Load(0);
                SetReg(reg);
            }
            i++;
        }
    }

    for (int r = 0; r < regionCount; r++)
        Code.End();

    return offset;
}

// A branch to the address on the stack. It hands the registers back to memory, as ARM::JumpTo may
// switch modes; for a conditional one CompileBlock does that before the condition
// (FlushesRegisters), so both ways leave the cache the same.
void Compiler::Comp_JumpToReg(bool restoreCPSR)
{
    IrregularCycles = true;
    Code.LocalSet(LocalA);
    SaveCPSR();
    RegCache.Flush();
    // the common branch (no mode change; on the ARM9 within the code region, executable, the game
    // running) inline: JumpToJIT's state and cycles without a call
    const bool inlineJump = !restoreCPSR && (Num == 1 || NDS.IsRunningGame());
    if (inlineJump)
        Comp_JumpToRegInline();
    else
    {
        PushCPU();
        Code.LocalGet(LocalA);
        Code.I32Const(restoreCPSR ? 1 : 0);
        EmitCall(ImportFunc(Num == 0 ? Pointer(&JumpTo9) : Pointer(&JumpTo7), Type_Void3));
    }
    LoadCPSR();
}

// LocalA: the target (bit 0 Thumb). LocalT: Thumb, LocalT2: the aligned address, LocalT3: cycles.
void Compiler::Comp_JumpToRegInline()
{
    Code.LocalGet(LocalA);
    Code.I32Const(1);
    Code.Op(W_I32And);
    Code.LocalSet(LocalT);
    // aligned: & ~1 for Thumb, & ~3 for ARM
    Code.LocalGet(LocalA);
    Code.I32Const(~3);
    Code.LocalGet(LocalT);
    Code.I32Const(1);
    Code.Op(W_I32Shl);
    Code.Op(W_I32Or);
    Code.Op(W_I32And);
    Code.LocalSet(LocalT2);

    auto setPCAndMode = [this]()
    {
        // R15 = aligned + 4 (ARM) or + 2 (Thumb); the CPSR's T bit
        PushCPU();
        Code.LocalGet(LocalT2);
        Code.I32Const(4);
        Code.Op(W_I32Add);
        Code.LocalGet(LocalT);
        Code.I32Const(1);
        Code.Op(W_I32Shl);
        Code.Op(W_I32Sub);
        Code.I32Store(OffR + 15 * 4);
        PushCPU();
        PushCPU();
        Code.I32Load(OffCPSR);
        Code.I32Const(~0x20);
        Code.Op(W_I32And);
        Code.LocalGet(LocalT);
        Code.I32Const(5);
        Code.Op(W_I32Shl);
        Code.Op(W_I32Or);
        Code.I32Store(OffCPSR);
    };

    if (Num == 1)
    {
        // ARMv4::JumpToJIT: CodeRegion and CodeCycles from the address, the cycles from the table
        PushCPU();
        Code.LocalGet(LocalA);
        Code.I32Const(24);
        Code.Op(W_I32ShrU);
        Code.I32Store(OffCodeRegion);
        PushCPU();
        Code.LocalGet(LocalA);
        Code.I32Const(15);
        Code.Op(W_I32ShrU);
        Code.I32Store(OffCodeCycles);
        // &ARM7MemTimings[addr >> 15][thumb ? 0 : 2]
        Code.LocalGet(LocalA);
        Code.I32Const(13);
        Code.Op(W_I32ShrU);
        Code.I32Const(~3);
        Code.Op(W_I32And);
        Code.I32Const(Pointer(&NDS.ARM7MemTimings[0][0]) + 2);
        Code.Op(W_I32Add);
        Code.LocalGet(LocalT);
        Code.I32Const(1);
        Code.Op(W_I32Shl);
        Code.Op(W_I32Sub);
        Code.LocalSet(LocalT3);
        Code.LocalGet(LocalCycles);
        Code.LocalGet(LocalT3);
        Code.I32Load8U(0);
        Code.Op(W_I32Add);
        Code.LocalGet(LocalT3);
        Code.I32Load8U(1);
        Code.Op(W_I32Add);
        Code.LocalSet(LocalCycles);
        setPCAndMode();
        return;
    }

    // ARMv5::JumpToJIT inline when the code region stays and the PU lets it execute
    Code.LocalGet(LocalT2);
    Code.I32Const(24);
    Code.Op(W_I32ShrU);
    PushCPU();
    Code.I32Load(OffR + 15 * 4);
    Code.I32Const(24);
    Code.Op(W_I32ShrU);
    Code.Op(W_I32Eq);
    PushCPU();
    Code.I32Load(offsetof(ARMv5, PU_Map));
    Code.LocalGet(LocalT2);
    Code.I32Const(12);
    Code.Op(W_I32ShrU);
    Code.Op(W_I32Add);
    Code.I32Load8U(0);
    Code.I32Const(2);
    Code.Op(W_I32ShrU);
    Code.I32Const(1);
    Code.Op(W_I32And);
    Code.Op(W_I32And);
    Code.If();
    {
        // RegionCodeCycles = MemTimings[addr >> 12][0], kept in LocalT3
        PushCPU();
        PushCPU();
        Code.LocalGet(LocalT2);
        Code.I32Const(10);
        Code.Op(W_I32ShrU);
        Code.I32Const(~3);
        Code.Op(W_I32And);
        Code.Op(W_I32Add);
        Code.I32Load8U(offsetof(ARMv5, MemTimings));
        Code.LocalTee(LocalT3);
        Code.I32Store(offsetof(ARMv5, RegionCodeCycles));

        // a fetch's cycles (CodeRead32): 1 from the ITCM; cached memory (0xFF) kCodeCacheTiming (3)
        // for a branch or a new 32-byte line, else 1; otherwise the region's
        auto fetchCycles = [this](auto pushAddr, bool branch)
        {
            pushAddr();
            Code.LocalGet(LocalITCMSize);
            Code.Op(W_I32LtU);
            Code.IfI32();
            Code.I32Const(1);
            Code.Else();
            Code.LocalGet(LocalT3);
            Code.I32Const(0xFF);
            Code.Op(W_I32Eq);
            Code.IfI32();
            if (branch)
                Code.I32Const(3);
            else
            {
                Code.I32Const(3);
                Code.I32Const(1);
                pushAddr();
                Code.I32Const(0x1F);
                Code.Op(W_I32And);
                Code.Op(W_I32Eqz);
                Code.Op(W_Select);
            }
            Code.Else();
            Code.LocalGet(LocalT3);
            Code.End();
            Code.End();
        };
        // the first fetch: aligned - 2 for a Thumb target at 2 mod 4, else aligned
        auto first = [this]()
        {
            Code.LocalGet(LocalT2);
            Code.LocalGet(LocalT);
            Code.LocalGet(LocalT2);
            Code.I32Const(1);
            Code.Op(W_I32ShrU);
            Code.Op(W_I32And);
            Code.I32Const(1);
            Code.Op(W_I32Shl);
            Code.Op(W_I32Sub);
        };
        // the second: the new R15 (aligned + 4 for ARM, + 2 for Thumb), only for ARM or Thumb at 2 mod 4
        auto second = [this]()
        {
            Code.LocalGet(LocalT2);
            Code.I32Const(4);
            Code.Op(W_I32Add);
            Code.LocalGet(LocalT);
            Code.I32Const(1);
            Code.Op(W_I32Shl);
            Code.Op(W_I32Sub);
        };
        fetchCycles(first, true);
        Code.LocalSet(LocalB);
        // two fetches unless Thumb at a word boundary
        Code.LocalGet(LocalT);
        Code.Op(W_I32Eqz);
        Code.LocalGet(LocalT2);
        Code.I32Const(1);
        Code.Op(W_I32ShrU);
        Code.I32Const(1);
        Code.Op(W_I32And);
        Code.Op(W_I32Or);
        Code.IfI32();
        {
            fetchCycles(second, false);
            Code.LocalTee(LocalRes);
            Code.LocalGet(LocalB);
            Code.Op(W_I32Add);
            // CodeCycles: the last fetch's
            PushCPU();
            Code.LocalGet(LocalRes);
            Code.I32Store(OffCodeCycles);
        }
        Code.Else();
        {
            PushCPU();
            Code.LocalGet(LocalB);
            Code.I32Store(OffCodeCycles);
            Code.LocalGet(LocalB);
        }
        Code.End();
        Code.LocalGet(LocalCycles);
        Code.Op(W_I32Add);
        Code.LocalSet(LocalCycles);
        setPCAndMode();
    }
    Code.Else();
    {
        PushCPU();
        Code.LocalGet(LocalA);
        Code.I32Const(0);
        EmitCall(ImportFunc(Pointer(&JumpTo9), Type_Void3));
    }
    Code.End();
}

void Compiler::A_Comp_MemWB()
{
    bool load = CurInstr.Instr & (1 << 20);
    bool byte = CurInstr.Instr & (1 << 22);
    int size = byte ? 8 : 32;

    int flags = 0;
    if (!load)
        flags |= memop_Store;
    if (!(CurInstr.Instr & (1 << 24)))
        flags |= memop_Post;
    if (CurInstr.Instr & (1 << 21))
        flags |= memop_Writeback;
    if (!(CurInstr.Instr & (1 << 23)))
        flags |= memop_SubtractOffset;

    MemOffset offset {};
    if (!(CurInstr.Instr & (1 << 25)))
    {
        offset.Imm = true;
        offset.Value = CurInstr.Instr & 0xFFF;
    }
    else
    {
        offset.Op = (CurInstr.Instr >> 5) & 0x3;
        offset.Amount = (CurInstr.Instr >> 7) & 0x1F;
        offset.Reg = CurInstr.A_Reg(0);
    }

    Comp_MemAccess(CurInstr.A_Reg(12), CurInstr.A_Reg(16), offset, size, flags);
}

void Compiler::A_Comp_MemHalf()
{
    MemOffset offset {};
    if (CurInstr.Instr & (1 << 22))
    {
        offset.Imm = true;
        offset.Value = (CurInstr.Instr & 0xF) | ((CurInstr.Instr >> 4) & 0xF0);
    }
    else
    {
        offset.Reg = CurInstr.A_Reg(0);
    }

    int op = (CurInstr.Instr >> 5) & 0x3;
    bool load = CurInstr.Instr & (1 << 20);

    bool signExtend = false;
    int size = 16;
    if (load)
    {
        size = op == 2 ? 8 : 16;
        signExtend = op > 1;
    }

    int flags = 0;
    if (signExtend)
        flags |= memop_SignExtend;
    if (!load)
        flags |= memop_Store;
    if (!(CurInstr.Instr & (1 << 24)))
        flags |= memop_Post;
    if (!(CurInstr.Instr & (1 << 23)))
        flags |= memop_SubtractOffset;
    if (CurInstr.Instr & (1 << 21))
        flags |= memop_Writeback;

    Comp_MemAccess(CurInstr.A_Reg(12), CurInstr.A_Reg(16), offset, size, flags);
}

void Compiler::A_Comp_LDM_STM()
{
    u16 regs = CurInstr.Instr & 0xFFFF;

    if (CurInstr.Instr & (1 << 22))
    {
        // the user mode registers (GetCompileFuncUnmasked: no loaded PC; a conditional one comes
        // with the registers already flushed, CompileBlock)
        const bool store = !(CurInstr.Instr & (1 << 20));
        if (store)
            Comp_AddCycles_CD();
        else
            Comp_AddCycles_CDI();
        SaveCPSR();
        RegCache.Flush();
        if (store && (regs & (1 << 15)))
        {
            PushCPU();
            Code.I32Const(R15);
            Code.I32Store(OffR + 15 * 4);
        }
        PushCPU();
        Code.I32Const(CurInstr.Instr);
        void (*helper)(ARM*, u32) = Num == 0 ? (store ? &UserBlockTransfer<true, 0> : &UserBlockTransfer<false, 0>)
                                             : (store ? &UserBlockTransfer<true, 1> : &UserBlockTransfer<false, 1>);
        EmitCall(ImportFunc(Pointer(helper), Type_Void2));
        return;
    }

    bool load = CurInstr.Instr & (1 << 20);
    bool pre = CurInstr.Instr & (1 << 24);
    bool add = CurInstr.Instr & (1 << 23);
    bool writeback = CurInstr.Instr & (1 << 21);
    int rn = CurInstr.A_Reg(16);

    if (load && writeback && (regs & (1 << rn)))
        writeback = (Num == 0 && !(regs & ~(1 << rn))) || (regs & ~((2 << rn) - 1));

    // a conditional LDM pc (interpreted until build 8) takes the interpreter's cycles: after the jump
    LoadCyclesAfterJump = load && (regs & (1 << 15)) && CurInstr.Cond() < 0xE;
    s32 offset = Comp_MemAccessBlock(rn, regs, !load, pre, !add, load && writeback);

    if (writeback && offset)
    {
        PushReg(rn);
        Code.I32Const(offset);
        Code.Op(W_I32Add);
        SetReg(rn);
    }

    if (load && (regs & (1 << 15)))
    {
        // the loaded PC: the last word of the transfer
        const int count = __builtin_popcount(regs);
        Code.I32Const(Pointer(BlockTransferData) + (count - 1) * 8);
        Code.I32Load(0);
        if (Num == 1)
        {
            Code.I32Const(~1);
            Code.Op(W_I32And);
        }
        Comp_JumpToReg(false);
        if (LoadCyclesAfterJump)
        {
            PushCPU();
            Code.LocalGet(LocalCond); // the first address (Comp_MemAccessBlock)
            Code.I32Const(__builtin_popcount(regs));
            EmitCall(ImportFunc(Num == 0 ? Pointer(&AddLoadCyclesAfterJump<0>) : Pointer(&AddLoadCyclesAfterJump<1>), Type_Void3));
        }
    }
    LoadCyclesAfterJump = false;
}

void Compiler::A_Comp_BranchXchangeReg()
{
    PushReg(CurInstr.A_Reg(0));
    Code.LocalSet(LocalT);
    if ((CurInstr.Instr & 0xF0) == 0x30) // BLX_reg
    {
        Code.I32Const(R15 - 4);
        SetReg(14);
    }
    Code.LocalGet(LocalT);
    Comp_JumpToReg(false);
}

void Compiler::T_Comp_MemReg()
{
    int op = (CurInstr.Instr >> 10) & 0x3;
    bool load = op & 0x2;
    bool byte = op & 0x1;

    MemOffset offset {};
    offset.Reg = CurInstr.T_Reg(6);
    Comp_MemAccess(CurInstr.T_Reg(0), CurInstr.T_Reg(3), offset, byte ? 8 : 32, load ? 0 : memop_Store);
}

void Compiler::T_Comp_MemImm()
{
    int op = (CurInstr.Instr >> 11) & 0x3;
    bool load = op & 0x1;
    bool byte = op & 0x2;

    MemOffset offset {};
    offset.Imm = true;
    offset.Value = ((CurInstr.Instr >> 6) & 0x1F) * (byte ? 1 : 4);
    Comp_MemAccess(CurInstr.T_Reg(0), CurInstr.T_Reg(3), offset, byte ? 8 : 32, load ? 0 : memop_Store);
}

void Compiler::T_Comp_MemRegHalf()
{
    int op = (CurInstr.Instr >> 10) & 0x3;
    bool load = op != 0;
    int size = op != 1 ? 16 : 8;
    bool signExtend = op & 1;

    int flags = 0;
    if (signExtend)
        flags |= memop_SignExtend;
    if (!load)
        flags |= memop_Store;

    MemOffset offset {};
    offset.Reg = CurInstr.T_Reg(6);
    Comp_MemAccess(CurInstr.T_Reg(0), CurInstr.T_Reg(3), offset, size, flags);
}

void Compiler::T_Comp_MemImmHalf()
{
    bool load = CurInstr.Instr & (1 << 11);
    MemOffset offset {};
    offset.Imm = true;
    offset.Value = (CurInstr.Instr >> 5) & 0x3E;
    Comp_MemAccess(CurInstr.T_Reg(0), CurInstr.T_Reg(3), offset, 16, load ? 0 : memop_Store);
}

void Compiler::T_Comp_LoadPCRel()
{
    u32 imm = (CurInstr.Instr & 0xFF) << 2;
    u32 addr = (R15 & ~0x2) + imm;
    if (!NDS.JIT.LiteralOptimizationsEnabled() || !Comp_MemLoadLiteral(32, false, CurInstr.T_Reg(8), addr))
    {
        MemOffset offset {};
        offset.Imm = true;
        offset.Value = imm;
        Comp_MemAccess(CurInstr.T_Reg(8), 15, offset, 32, 0);
    }
}

void Compiler::T_Comp_MemSPRel()
{
    bool load = CurInstr.Instr & (1 << 11);
    MemOffset offset {};
    offset.Imm = true;
    offset.Value = (CurInstr.Instr & 0xFF) * 4;
    Comp_MemAccess(CurInstr.T_Reg(8), 13, offset, 32, load ? 0 : memop_Store);
}

void Compiler::T_Comp_PUSH_POP()
{
    bool load = CurInstr.Instr & (1 << 11);
    u16 regs = CurInstr.Instr & 0xFF;
    if (CurInstr.Instr & (1 << 8))
    {
        if (load)
            regs |= 1 << 15;
        else
            regs |= 1 << 14;
    }

    s32 offset = Comp_MemAccessBlock(13, regs, !load, !load, !load, false);

    if (offset)
    {
        PushReg(13);
        Code.I32Const(offset);
        Code.Op(W_I32Add);
        SetReg(13);
    }

    if (load && (regs & (1 << 15)))
    {
        const int count = __builtin_popcount(regs);
        Code.I32Const(Pointer(BlockTransferData) + (count - 1) * 8);
        Code.I32Load(0);
        if (Num == 1)
        {
            Code.I32Const(1);
            Code.Op(W_I32Or);
        }
        Comp_JumpToReg(false);
    }
}

void Compiler::T_Comp_LDMIA_STMIA()
{
    u16 regs = CurInstr.Instr & 0xFF;
    int rb = CurInstr.T_Reg(8);
    bool load = CurInstr.Instr & (1 << 11);

    bool writeback = !load || !(regs & (1 << rb));

    s32 offset = Comp_MemAccessBlock(rb, regs, !load, false, false, load && writeback);

    if (writeback && offset)
    {
        PushReg(rb);
        Code.I32Const(offset);
        Code.Op(W_I32Add);
        SetReg(rb);
    }
}

void Compiler::T_Comp_BranchXchangeReg()
{
    bool link = CurInstr.Instr & (1 << 7);
    PushReg(CurInstr.A_Reg(3));
    Code.LocalSet(LocalT);
    if (link)
    {
        Code.I32Const(R15 - 1);
        SetReg(14);
    }
    Code.LocalGet(LocalT);
    Comp_JumpToReg(false);
}

}
