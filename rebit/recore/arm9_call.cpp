// Rebit: calling a function of the running game from the host, between frames (Recore's `arm9`
// extension, used by The World).
//
// The host asks between two frames, never while the emulator runs. The call only goes ahead while the
// ARM9 waits for an interrupt (Halted == 1): the game has finished its frame and idles in its
// wait-for-interrupt, so no game code is half-way through anything (the main thread is suspended, its
// context saved). Then:
//
// - the whole ARM9 register state is saved;
// - interrupts are masked, r0-r3 (and the host's stack for more arguments) set, lr points at a sentinel
//   (0x02000000 in ARM state: executable, never called, never run) and the function runs on the
//   interpreter, one instruction at a time, until it returns to the sentinel;
// - the divider and square root finish at once (the scheduler does not run during the call, and game
//   code spins on their busy bits);
// - the saved state is restored exactly, so to the game no time passed and nothing ran; only memory
//   holds what the function did.
//
// The stack is the host's to choose (free memory it knows the game does not use while idle, such as the
// space below a suspended thread's saved stack pointer, in main RAM or DTCM): the thread that idles has
// a tiny stack of its own. A function that halts, takes too long or faults is cut off:
// the state is restored and the host told; what it wrote stays written.
#include "NDS.h"
#include "ARM.h"
#include "ARMInterpreter.h"

namespace melonDS
{

enum RebitCallResult
{
    RebitCall_Ok = 0,
    RebitCall_NotIdle = 1,   // the ARM9 is not waiting for an interrupt: ask again after a frame
    RebitCall_Arguments = 2, // bad stack or argument count
    RebitCall_Halted = 3,    // the function waited for an interrupt (it cannot get one here)
    RebitCall_Timeout = 4,   // it did not return within maxSteps instructions
};

namespace
{
struct SavedARM9
{
    s32 Cycles;
    u32 StopExecution;
    u32 CodeRegion;
    s32 CodeCycles;
    u32 DataRegion;
    s32 DataCycles;
    u32 R[16];
    u32 CPSR;
    u32 R_FIQ[8];
    u32 R_SVC[3];
    u32 R_ABT[3];
    u32 R_IRQ[3];
    u32 R_UND[3];
    u32 CurInstr;
    u32 NextInstr[2];
    MemRegion CodeMem;
    s32 RegionCodeCycles;
    u8* CurICacheLine;
};

void Save(ARMv5& cpu, SavedARM9& s)
{
    s.Cycles = cpu.Cycles;
    s.StopExecution = cpu.StopExecution;
    s.CodeRegion = cpu.CodeRegion;
    s.CodeCycles = cpu.CodeCycles;
    s.DataRegion = cpu.DataRegion;
    s.DataCycles = cpu.DataCycles;
    memcpy(s.R, cpu.R, sizeof(s.R));
    s.CPSR = cpu.CPSR;
    memcpy(s.R_FIQ, cpu.R_FIQ, sizeof(s.R_FIQ));
    memcpy(s.R_SVC, cpu.R_SVC, sizeof(s.R_SVC));
    memcpy(s.R_ABT, cpu.R_ABT, sizeof(s.R_ABT));
    memcpy(s.R_IRQ, cpu.R_IRQ, sizeof(s.R_IRQ));
    memcpy(s.R_UND, cpu.R_UND, sizeof(s.R_UND));
    s.CurInstr = cpu.CurInstr;
    s.NextInstr[0] = cpu.NextInstr[0];
    s.NextInstr[1] = cpu.NextInstr[1];
    s.CodeMem = cpu.CodeMem;
    s.RegionCodeCycles = cpu.RegionCodeCycles;
    s.CurICacheLine = cpu.CurICacheLine;
}

void Restore(ARMv5& cpu, const SavedARM9& s)
{
    cpu.Cycles = s.Cycles;
    cpu.StopExecution = s.StopExecution;
    cpu.CodeRegion = s.CodeRegion;
    cpu.CodeCycles = s.CodeCycles;
    cpu.DataRegion = s.DataRegion;
    cpu.DataCycles = s.DataCycles;
    memcpy(cpu.R, s.R, sizeof(s.R));
    cpu.CPSR = s.CPSR;
    memcpy(cpu.R_FIQ, s.R_FIQ, sizeof(s.R_FIQ));
    memcpy(cpu.R_SVC, s.R_SVC, sizeof(s.R_SVC));
    memcpy(cpu.R_ABT, s.R_ABT, sizeof(s.R_ABT));
    memcpy(cpu.R_IRQ, s.R_IRQ, sizeof(s.R_IRQ));
    memcpy(cpu.R_UND, s.R_UND, sizeof(s.R_UND));
    cpu.CurInstr = s.CurInstr;
    cpu.NextInstr[0] = s.NextInstr[0];
    cpu.NextInstr[1] = s.NextInstr[1];
    cpu.CodeMem = s.CodeMem;
    cpu.RegionCodeCycles = s.RegionCodeCycles;
    cpu.CurICacheLine = s.CurICacheLine;
}

// One instruction on the interpreter, as ARMv5::Execute<Interpreter> runs it.
void Step(ARMv5& cpu)
{
    if (cpu.CPSR & 0x20) // THUMB
    {
        cpu.R[15] += 2;
        cpu.CurInstr = cpu.NextInstr[0];
        cpu.NextInstr[0] = cpu.NextInstr[1];
        if (cpu.R[15] & 0x2) { cpu.NextInstr[1] >>= 16; cpu.CodeCycles = 0; }
        else cpu.NextInstr[1] = cpu.CodeRead32(cpu.R[15], false);
        u32 icode = (cpu.CurInstr >> 6) & 0x3FF;
        ARMInterpreter::THUMBInstrTable[icode](&cpu);
    }
    else
    {
        cpu.R[15] += 4;
        cpu.CurInstr = cpu.NextInstr[0];
        cpu.NextInstr[0] = cpu.NextInstr[1];
        cpu.NextInstr[1] = cpu.CodeRead32(cpu.R[15], false);
        if (cpu.CheckCondition(cpu.CurInstr >> 28))
        {
            u32 icode = ((cpu.CurInstr >> 4) & 0xF) | ((cpu.CurInstr >> 16) & 0xFF0);
            ARMInterpreter::ARMInstrTable[icode](&cpu);
        }
        else if ((cpu.CurInstr & 0xFE000000) == 0xFA000000)
            ARMInterpreter::A_BLX_IMM(&cpu);
        else
            cpu.AddCycles_C();
    }
    cpu.Cycles = 0;
}
}

int NDS::RebitCallARM9(u32 func, const u32* args, u32 count, u32 stackTop, u32 maxSteps, u32* result)
{
    ARMv5& cpu = ARM9;
    if (cpu.Halted != 1) return RebitCall_NotIdle;
    if (count > 16 || (count && !args) || stackTop < 0x100) return RebitCall_Arguments;

    SavedARM9 saved;
    Save(cpu, saved);

    // the return address: the first word of main RAM, ARM state. It is executable (a stack in DTCM is
    // not: returning there would raise a prefetch abort), the game never calls it, and the CPU stops
    // before running it. The arguments past r3 go on the host's stack.
    const u32 sentinel = 0x02000000;
    if (!(cpu.PU_Map[sentinel >> 12] & 0x04)) return RebitCall_Arguments;
    const u32 stackArgs = count > 4 ? count - 4 : 0;
    const u32 sp = ((stackTop & ~7u) - stackArgs * 4) & ~7u;
    // through the CPU's own data path: the stack may be in DTCM (a suspended thread's stack)
    for (u32 i = 4; i < count; i++) cpu.DataWrite32(sp + (i - 4) * 4, args[i]);

    cpu.Halted = 0;
    cpu.IRQ = 0;
    cpu.IdleLoop = 0;
    cpu.CPSR |= 0x80; // no interrupt during the call; the saved CPSR brings them back as they were
    for (u32 i = 0; i < 4; i++) cpu.R[i] = i < count ? args[i] : 0;
    cpu.R[13] = sp;
    cpu.R[14] = sentinel;
    cpu.JumpTo(func);

    int status = RebitCall_Timeout;
    for (u32 n = 0; n < maxSteps; n++)
    {
        const u32 pc = cpu.R[15] - ((cpu.CPSR & 0x20) ? 2 : 4);
        if (pc == sentinel && !(cpu.CPSR & 0x20))
        {
            status = RebitCall_Ok;
            if (result) *result = cpu.R[0];
            break;
        }
        Step(cpu);
        if (DivCnt & 0x8000)
        {
            CancelEvent(Event_Div);
            DivDone(0);
        }
        if (SqrtCnt & 0x8000)
        {
            CancelEvent(Event_Sqrt);
            SqrtDone(0);
        }
        if (cpu.Halted)
        {
            status = RebitCall_Halted;
            break;
        }
    }

    // where it stopped, for the host's diagnostics
    if (status != RebitCall_Ok && result) *result = cpu.R[15] - ((cpu.CPSR & 0x20) ? 2 : 4);
    Restore(cpu, saved);
    return status;
}

}
