# ARMv8.1 LSE atomics for dynarmic (run by dynarmic-ps5.py, with its sedit / rep / x64 / sys).
#
# Why: a game built with the NDK's "outline atomics" (every atomic add / swap / compare-and-swap a
# call to libgcc's __aarch64_ldadd4_acq_rel & co) takes the LDXR/STXR loop when the CPU has no LSE
# (getauxval(AT_HWCAP) & HWCAP_ATOMICS: 0 from us, as dynarmic had none). With the exact exclusive
# monitor (Genshin Impact's GC needs it) every STXR takes one lock shared by all threads and checks
# every thread's monitor: Genshin's data load had ~80% of all its ARM time in those loops (4-5
# threads at once on the same counters), 1 fps for minutes (ArmProf, 2026-11-29). With LSE each one
# is a single x86 locked instruction (lock xadd / xchg / lock cmpxchg / lock cmpxchg16b), no lock of
# ours, nothing to retry. Hydroid's getauxval then says HWCAP_ATOMICS (arm_imports.c).
#
# The x86 locked instructions are full barriers: the acquire / release forms (A, R, L bits) are all
# the same here. Guest addresses are host pointers (fastmem at 0), so the memory is used directly;
# a first touch of lazy memory is the title's fault handler's, as for any access.

LSE_DECODER = '''
// Hydroid: ARMv8.1 LSE atomics (all sizes; op = o3:opc - LDADD LDCLR LDEOR LDSET LDSMAX LDSMIN LDUMAX LDUMIN, SWP)
INST(DROID_LSE_RMW,          "LDADD/LDCLR/LDEOR/LDSET/LDSMAX/LDSMIN/LDUMAX/LDUMIN/SWP", "zz111000AR1sssssoooo00nnnnnttttt")
INST(DROID_LSE_CAS,          "CASB, CASH, CAS (all orders)",              "zz0010001L1sssssp11111nnnnnttttt")
INST(DROID_LSE_CASP,         "CASP (all orders)",                         "0z0010000L1sssssp11111nnnnnttttt")
'''

LSE_DECL = '''
    // Hydroid: ARMv8.1 LSE atomics
    bool DROID_LSE_RMW(Imm<2> size, bool A, bool R, Reg Rs, Imm<4> opc, Reg Rn, Reg Rt);
    bool DROID_LSE_CAS(Imm<2> size, bool L, Reg Rs, bool o0, Reg Rn, Reg Rt);
    bool DROID_LSE_CASP(Imm<1> sz, bool L, Reg Rs, bool o0, Reg Rn, Reg Rt);
'''

LSE_TRANSLATE = '''
// ---- Hydroid: ARMv8.1 LSE atomics (one IR op each; x86 locked instructions, see a64_emit_x64_memory.cpp) ----
bool TranslatorVisitor::DROID_LSE_RMW(Imm<2> size, bool A, bool R, Reg Rs, Imm<4> opc, Reg Rn, Reg Rt) {
    (void)A;
    (void)R;
    const u8 o = opc.ZeroExtend<u8>();
    if (o > 8) {
        return UnallocatedEncoding();  // (LDAPR and the v8.7 ones: not here)
    }
    const size_t datasize = size_t(8) << size.ZeroExtend<size_t>();
    const IR::U64 address = Rn == Reg::SP ? IR::U64{SP(64)} : IR::U64{X(64, Rn)};
    switch (datasize) {
    case 8:
        X(32, Rt, ir.ZeroExtendByteToWord(ir.DroidAtomicRmw8(address, ir.LeastSignificantByte(X(32, Rs)), o)));
        break;
    case 16:
        X(32, Rt, ir.ZeroExtendHalfToWord(ir.DroidAtomicRmw16(address, ir.LeastSignificantHalf(X(32, Rs)), o)));
        break;
    case 32:
        X(32, Rt, ir.DroidAtomicRmw32(address, IR::U32{X(32, Rs)}, o));
        break;
    default:
        X(64, Rt, ir.DroidAtomicRmw64(address, IR::U64{X(64, Rs)}, o));
        break;
    }
    return true;
}

bool TranslatorVisitor::DROID_LSE_CAS(Imm<2> size, bool L, Reg Rs, bool o0, Reg Rn, Reg Rt) {
    (void)L;
    (void)o0;
    const size_t datasize = size_t(8) << size.ZeroExtend<size_t>();
    const IR::U64 address = Rn == Reg::SP ? IR::U64{SP(64)} : IR::U64{X(64, Rn)};
    switch (datasize) {
    case 8:
        X(32, Rs, ir.ZeroExtendByteToWord(ir.DroidAtomicCas8(address, ir.LeastSignificantByte(X(32, Rs)), ir.LeastSignificantByte(X(32, Rt)))));
        break;
    case 16:
        X(32, Rs, ir.ZeroExtendHalfToWord(ir.DroidAtomicCas16(address, ir.LeastSignificantHalf(X(32, Rs)), ir.LeastSignificantHalf(X(32, Rt)))));
        break;
    case 32:
        X(32, Rs, ir.DroidAtomicCas32(address, IR::U32{X(32, Rs)}, IR::U32{X(32, Rt)}));
        break;
    default:
        X(64, Rs, ir.DroidAtomicCas64(address, IR::U64{X(64, Rs)}, IR::U64{X(64, Rt)}));
        break;
    }
    return true;
}

bool TranslatorVisitor::DROID_LSE_CASP(Imm<1> sz, bool L, Reg Rs, bool o0, Reg Rn, Reg Rt) {
    (void)L;
    (void)o0;
    if ((static_cast<size_t>(Rs) & 1) != 0 || (static_cast<size_t>(Rt) & 1) != 0) {
        return UnallocatedEncoding();
    }
    const IR::U64 address = Rn == Reg::SP ? IR::U64{SP(64)} : IR::U64{X(64, Rn)};
    if (sz == 0) {  // two words: one 64-bit compare-and-swap (the first register at the lower address)
        const IR::U64 expected = ir.Pack2x32To1x64(IR::U32{X(32, Rs)}, IR::U32{X(32, Rs + 1)});
        const IR::U64 desired = ir.Pack2x32To1x64(IR::U32{X(32, Rt)}, IR::U32{X(32, Rt + 1)});
        const IR::U64 old = ir.DroidAtomicCas64(address, expected, desired);
        X(32, Rs, ir.LeastSignificantWord(old));
        X(32, Rs + 1, ir.MostSignificantWord(old).result);
    } else {  // two doublewords: lock cmpxchg16b
        const IR::U128 expected = ir.Pack2x64To1x128(IR::U64{X(64, Rs)}, IR::U64{X(64, Rs + 1)});
        const IR::U128 desired = ir.Pack2x64To1x128(IR::U64{X(64, Rt)}, IR::U64{X(64, Rt + 1)});
        const IR::U128 old = ir.DroidAtomicCas128(address, expected, desired);
        X(64, Rs, IR::U64{ir.VectorGetElement(64, old, 0)});
        X(64, Rs + 1, IR::U64{ir.VectorGetElement(64, old, 1)});
    }
    return true;
}
'''

LSE_IR_DECL = '''
    // Hydroid: ARMv8.1 LSE atomics (the old value back); op: 0 add 1 clr 2 eor 3 set 4 smax 5 smin 6 umax 7 umin 8 swp
    IR::U8 DroidAtomicRmw8(const IR::U64& vaddr, const IR::U8& value, u8 op);
    IR::U16 DroidAtomicRmw16(const IR::U64& vaddr, const IR::U16& value, u8 op);
    IR::U32 DroidAtomicRmw32(const IR::U64& vaddr, const IR::U32& value, u8 op);
    IR::U64 DroidAtomicRmw64(const IR::U64& vaddr, const IR::U64& value, u8 op);
    IR::U8 DroidAtomicCas8(const IR::U64& vaddr, const IR::U8& expected, const IR::U8& desired);
    IR::U16 DroidAtomicCas16(const IR::U64& vaddr, const IR::U16& expected, const IR::U16& desired);
    IR::U32 DroidAtomicCas32(const IR::U64& vaddr, const IR::U32& expected, const IR::U32& desired);
    IR::U64 DroidAtomicCas64(const IR::U64& vaddr, const IR::U64& expected, const IR::U64& desired);
    IR::U128 DroidAtomicCas128(const IR::U64& vaddr, const IR::U128& expected, const IR::U128& desired);
'''

LSE_IR_DEF = '''
// Hydroid: ARMv8.1 LSE atomics
IR::U8 IREmitter::DroidAtomicRmw8(const IR::U64& vaddr, const IR::U8& value, u8 op) {
    return Inst<IR::U8>(Opcode::A64DroidAtomicRmw8, ImmCurrentLocationDescriptor(), vaddr, value, IR::Value{op});
}
IR::U16 IREmitter::DroidAtomicRmw16(const IR::U64& vaddr, const IR::U16& value, u8 op) {
    return Inst<IR::U16>(Opcode::A64DroidAtomicRmw16, ImmCurrentLocationDescriptor(), vaddr, value, IR::Value{op});
}
IR::U32 IREmitter::DroidAtomicRmw32(const IR::U64& vaddr, const IR::U32& value, u8 op) {
    return Inst<IR::U32>(Opcode::A64DroidAtomicRmw32, ImmCurrentLocationDescriptor(), vaddr, value, IR::Value{op});
}
IR::U64 IREmitter::DroidAtomicRmw64(const IR::U64& vaddr, const IR::U64& value, u8 op) {
    return Inst<IR::U64>(Opcode::A64DroidAtomicRmw64, ImmCurrentLocationDescriptor(), vaddr, value, IR::Value{op});
}
IR::U8 IREmitter::DroidAtomicCas8(const IR::U64& vaddr, const IR::U8& expected, const IR::U8& desired) {
    return Inst<IR::U8>(Opcode::A64DroidAtomicCas8, ImmCurrentLocationDescriptor(), vaddr, expected, desired);
}
IR::U16 IREmitter::DroidAtomicCas16(const IR::U64& vaddr, const IR::U16& expected, const IR::U16& desired) {
    return Inst<IR::U16>(Opcode::A64DroidAtomicCas16, ImmCurrentLocationDescriptor(), vaddr, expected, desired);
}
IR::U32 IREmitter::DroidAtomicCas32(const IR::U64& vaddr, const IR::U32& expected, const IR::U32& desired) {
    return Inst<IR::U32>(Opcode::A64DroidAtomicCas32, ImmCurrentLocationDescriptor(), vaddr, expected, desired);
}
IR::U64 IREmitter::DroidAtomicCas64(const IR::U64& vaddr, const IR::U64& expected, const IR::U64& desired) {
    return Inst<IR::U64>(Opcode::A64DroidAtomicCas64, ImmCurrentLocationDescriptor(), vaddr, expected, desired);
}
IR::U128 IREmitter::DroidAtomicCas128(const IR::U64& vaddr, const IR::U128& expected, const IR::U128& desired) {
    return Inst<IR::U128>(Opcode::A64DroidAtomicCas128, ImmCurrentLocationDescriptor(), vaddr, expected, desired);
}
'''

LSE_OPCODES = '''
// Hydroid: ARMv8.1 LSE atomics (location, vaddr, value / expected, op / desired)
A64OPC(DroidAtomicRmw8,                                     U8,             U64,            U64,            U8,             U8              )
A64OPC(DroidAtomicRmw16,                                    U16,            U64,            U64,            U16,            U8              )
A64OPC(DroidAtomicRmw32,                                    U32,            U64,            U64,            U32,            U8              )
A64OPC(DroidAtomicRmw64,                                    U64,            U64,            U64,            U64,            U8              )
A64OPC(DroidAtomicCas8,                                     U8,             U64,            U64,            U8,             U8              )
A64OPC(DroidAtomicCas16,                                    U16,            U64,            U64,            U16,            U16             )
A64OPC(DroidAtomicCas32,                                    U32,            U64,            U64,            U32,            U32             )
A64OPC(DroidAtomicCas64,                                    U64,            U64,            U64,            U64,            U64             )
A64OPC(DroidAtomicCas128,                                   U128,           U64,            U64,            U128,           U128            )
'''

LSE_CASES = '''    case Opcode::A64DroidAtomicRmw8:
    case Opcode::A64DroidAtomicRmw16:
    case Opcode::A64DroidAtomicRmw32:
    case Opcode::A64DroidAtomicRmw64:
    case Opcode::A64DroidAtomicCas8:
    case Opcode::A64DroidAtomicCas16:
    case Opcode::A64DroidAtomicCas32:
    case Opcode::A64DroidAtomicCas64:
    case Opcode::A64DroidAtomicCas128:
'''

LSE_EMIT = '''
// ---- Hydroid: ARMv8.1 LSE atomics as x86 locked instructions (guest address == host pointer) ----
namespace {

template<size_t bitsize>
Xbyak::Address DroidMem(BlockOfCode& code, const Xbyak::Reg64& vaddr) {
    if constexpr (bitsize == 8) {
        return code.byte[vaddr];
    } else if constexpr (bitsize == 16) {
        return code.word[vaddr];
    } else if constexpr (bitsize == 32) {
        return code.dword[vaddr];
    } else {
        return code.qword[vaddr];
    }
}

template<size_t bitsize>
Xbyak::Reg DroidSized(const Xbyak::Reg64& r) {
    if constexpr (bitsize == 8) {
        return r.cvt8();
    } else if constexpr (bitsize == 16) {
        return r.cvt16();
    } else if constexpr (bitsize == 32) {
        return r.cvt32();
    } else {
        return r;
    }
}

// the low bitsize bits of from, sign- or zero-extended to 64 (min / max compare)
template<size_t bitsize>
void DroidExtend(BlockOfCode& code, const Xbyak::Reg64& to, const Xbyak::Reg64& from, bool is_signed) {
    if constexpr (bitsize == 8) {
        if (is_signed) code.movsx(to, from.cvt8()); else code.movzx(to.cvt32(), from.cvt8());
    } else if constexpr (bitsize == 16) {
        if (is_signed) code.movsx(to, from.cvt16()); else code.movzx(to.cvt32(), from.cvt16());
    } else if constexpr (bitsize == 32) {
        if (is_signed) code.movsxd(to, from.cvt32()); else code.mov(to.cvt32(), from.cvt32());
    } else {
        code.mov(to, from);
    }
}

// the result zero-extended in its register (the IR's narrow values)
template<size_t bitsize>
void DroidZeroExtend(BlockOfCode& code, const Xbyak::Reg64& r) {
    if constexpr (bitsize == 8) {
        code.movzx(r.cvt32(), r.cvt8());
    } else if constexpr (bitsize == 16) {
        code.movzx(r.cvt32(), r.cvt16());
    } else if constexpr (bitsize == 32) {
        code.mov(r.cvt32(), r.cvt32());
    }
}

template<size_t bitsize>
void DroidEmitAtomicRmw(BlockOfCode& code, A64EmitContext& ctx, IR::Inst* inst) {
    auto args = ctx.reg_alloc.GetArgumentInfo(inst);
    const u8 op = args[3].GetImmediateU8();
    if (op == 0 || op == 8) {  // add: lock xadd; swp: xchg (locked by itself)
        const Xbyak::Reg64 vaddr = ctx.reg_alloc.UseGpr(args[1]);
        const Xbyak::Reg64 value = ctx.reg_alloc.UseScratchGpr(args[2]);
        if (op == 0) {
            code.lock();
            code.xadd(DroidMem<bitsize>(code, vaddr), DroidSized<bitsize>(value));
        } else {
            code.xchg(DroidMem<bitsize>(code, vaddr), DroidSized<bitsize>(value));
        }
        DroidZeroExtend<bitsize>(code, value);
        ctx.reg_alloc.DefineValue(inst, value);
        return;
    }
    const Xbyak::Reg64 old = ctx.reg_alloc.ScratchGpr(HostLoc::RAX);
    const Xbyak::Reg64 vaddr = ctx.reg_alloc.UseGpr(args[1]);
    const Xbyak::Reg64 value = ctx.reg_alloc.UseGpr(args[2]);
    const Xbyak::Reg64 next = ctx.reg_alloc.ScratchGpr();
    const bool minmax = op >= 4;
    const Xbyak::Reg64 a = minmax ? ctx.reg_alloc.ScratchGpr() : next;
    const Xbyak::Reg64 b = minmax ? ctx.reg_alloc.ScratchGpr() : next;
    if (minmax) {
        DroidExtend<bitsize>(code, b, value, op == 4 || op == 5);
    }
    if constexpr (bitsize == 8) {
        code.movzx(old.cvt32(), code.byte[vaddr]);
    } else if constexpr (bitsize == 16) {
        code.movzx(old.cvt32(), code.word[vaddr]);
    } else if constexpr (bitsize == 32) {
        code.mov(old.cvt32(), code.dword[vaddr]);
    } else {
        code.mov(old, code.qword[vaddr]);
    }
    Xbyak::Label again;
    code.L(again);
    switch (op) {
    case 1:  // clr: old & ~value
        code.mov(next, value);
        code.not_(next);
        code.and_(next, old);
        break;
    case 2:  // eor
        code.mov(next, old);
        code.xor_(next, value);
        break;
    case 3:  // set
        code.mov(next, old);
        code.or_(next, value);
        break;
    default:  // smax smin umax umin: the value where it wins, else the old one
        DroidExtend<bitsize>(code, a, old, op == 4 || op == 5);
        code.mov(next, old);
        code.cmp(a, b);
        switch (op) {
        case 4: code.cmovl(next, value); break;
        case 5: code.cmovg(next, value); break;
        case 6: code.cmovb(next, value); break;
        default: code.cmova(next, value); break;
        }
        break;
    }
    code.lock();
    code.cmpxchg(DroidMem<bitsize>(code, vaddr), DroidSized<bitsize>(next));
    code.jnz(again);
    DroidZeroExtend<bitsize>(code, old);
    ctx.reg_alloc.DefineValue(inst, old);
}

template<size_t bitsize>
void DroidEmitAtomicCas(BlockOfCode& code, A64EmitContext& ctx, IR::Inst* inst) {
    auto args = ctx.reg_alloc.GetArgumentInfo(inst);
    if constexpr (bitsize == 128) {
        ctx.reg_alloc.ScratchGpr(HostLoc::RAX);
        ctx.reg_alloc.ScratchGpr(HostLoc::RBX);
        ctx.reg_alloc.ScratchGpr(HostLoc::RCX);
        ctx.reg_alloc.ScratchGpr(HostLoc::RDX);
        const Xbyak::Xmm expected = ctx.reg_alloc.UseXmm(args[2]);
        const Xbyak::Xmm desired = ctx.reg_alloc.UseXmm(args[3]);
        const Xbyak::Reg64 vaddr = ctx.reg_alloc.UseGpr(args[1]);
        const Xbyak::Xmm result = ctx.reg_alloc.ScratchXmm();
        code.movq(rax, expected);
        code.pextrq(rdx, expected, 1);
        code.movq(rbx, desired);
        code.pextrq(rcx, desired, 1);
        code.lock();
        code.cmpxchg16b(code.ptr[vaddr]);
        code.movq(result, rax);
        code.pinsrq(result, rdx, 1);
        ctx.reg_alloc.DefineValue(inst, result);
    } else {
        ctx.reg_alloc.UseScratch(args[2], HostLoc::RAX);
        const Xbyak::Reg64 desired = ctx.reg_alloc.UseGpr(args[3]);
        const Xbyak::Reg64 vaddr = ctx.reg_alloc.UseGpr(args[1]);
        code.lock();
        code.cmpxchg(DroidMem<bitsize>(code, vaddr), DroidSized<bitsize>(desired));
        DroidZeroExtend<bitsize>(code, rax);
        ctx.reg_alloc.DefineValue(inst, rax);
    }
}

}  // namespace

void A64EmitX64::EmitA64DroidAtomicRmw8(A64EmitContext& ctx, IR::Inst* inst) { DroidEmitAtomicRmw<8>(code, ctx, inst); }
void A64EmitX64::EmitA64DroidAtomicRmw16(A64EmitContext& ctx, IR::Inst* inst) { DroidEmitAtomicRmw<16>(code, ctx, inst); }
void A64EmitX64::EmitA64DroidAtomicRmw32(A64EmitContext& ctx, IR::Inst* inst) { DroidEmitAtomicRmw<32>(code, ctx, inst); }
void A64EmitX64::EmitA64DroidAtomicRmw64(A64EmitContext& ctx, IR::Inst* inst) { DroidEmitAtomicRmw<64>(code, ctx, inst); }
void A64EmitX64::EmitA64DroidAtomicCas8(A64EmitContext& ctx, IR::Inst* inst) { DroidEmitAtomicCas<8>(code, ctx, inst); }
void A64EmitX64::EmitA64DroidAtomicCas16(A64EmitContext& ctx, IR::Inst* inst) { DroidEmitAtomicCas<16>(code, ctx, inst); }
void A64EmitX64::EmitA64DroidAtomicCas32(A64EmitContext& ctx, IR::Inst* inst) { DroidEmitAtomicCas<32>(code, ctx, inst); }
void A64EmitX64::EmitA64DroidAtomicCas64(A64EmitContext& ctx, IR::Inst* inst) { DroidEmitAtomicCas<64>(code, ctx, inst); }
void A64EmitX64::EmitA64DroidAtomicCas128(A64EmitContext& ctx, IR::Inst* inst) { DroidEmitAtomicCas<128>(code, ctx, inst); }
'''

A64_DIR = sys.argv[1] + '/src/dynarmic/frontend/A64/'
IR_DIR = sys.argv[1] + '/src/dynarmic/ir/'


def lse_decoder(s):
    if 'DROID_LSE_RMW' in s:
        return s
    a = '//INST(ST64BV0,                "ST64BV0",                                   "11111000001sssss101000nnnnnttttt") // v8.7\n'
    return rep(s, a, a + LSE_DECODER)


def lse_decl(s):
    if 'DROID_LSE_RMW' in s:
        return s
    a = '    bool LDXR(Imm<2> size, Reg Rn, Reg Rt);\n'
    return rep(s, a, a + LSE_DECL)


def lse_translate(s):
    if 'DROID_LSE_RMW' in s:
        return s
    end = '}  // namespace Dynarmic::A64'
    i = s.rindex(end)
    return s[:i] + LSE_TRANSLATE.lstrip('\n') + '\n' + s[i:]


def lse_ir_decl(s):
    if 'DroidAtomicRmw8' in s:
        return s
    a = '    IR::U32 ExclusiveWriteMemory32(const IR::U64& vaddr, const IR::U32& value, IR::AccType acc_type);\n'
    return rep(s, a, a + LSE_IR_DECL)


def lse_ir_def(s):
    if 'DroidAtomicRmw8' in s:
        return s
    end = '}  // namespace Dynarmic::A64'
    i = s.rindex(end)
    return s[:i] + LSE_IR_DEF.lstrip('\n') + '\n' + s[i:]


def lse_opcodes(s):
    if 'DroidAtomicRmw8' in s:
        return s
    a = None
    for line in s.splitlines(True):
        if line.startswith('A64OPC(ExclusiveWriteMemory128,'):
            a = line
    assert a, 'ExclusiveWriteMemory128 opcode line'
    return rep(s, a, a + LSE_OPCODES)


def lse_cases(s):
    if 'A64DroidAtomicRmw8' in s:
        return s
    s = rep(s, '    case Opcode::A64ReadMemory128:\n', '    case Opcode::A64ReadMemory128:\n' + LSE_CASES)
    s = rep(s, '    case Opcode::A64WriteMemory128:\n', '    case Opcode::A64WriteMemory128:\n' + LSE_CASES)
    return s


def lse_emit(s):
    if 'DroidEmitAtomicRmw' in s:
        return s
    end = '}  // namespace Dynarmic::Backend::X64'
    i = s.rindex(end)
    return s[:i] + LSE_EMIT.lstrip('\n') + '\n' + s[i:]


sedit(A64_DIR + 'decoder/a64.inc', lse_decoder)
sedit(A64_DIR + 'translate/impl/impl.h', lse_decl)
sedit(A64_DIR + 'translate/impl/load_store_exclusive.cpp', lse_translate)
sedit(A64_DIR + 'a64_ir_emitter.h', lse_ir_decl)
sedit(A64_DIR + 'a64_ir_emitter.cpp', lse_ir_def)
sedit(IR_DIR + 'opcodes.inc', lse_opcodes)
sedit(IR_DIR + 'microinstruction.cpp', lse_cases)
sedit(x64 + 'a64_emit_x64_memory.cpp', lse_emit)
print('dynarmic: ARMv8.1 LSE atomics applied')
