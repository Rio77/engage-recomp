"""Generate C for a whole NSO module.

Usage: gen.py <name> <nso> <base> <outdir> [--hle hle_symbols.txt] [--chunk N] [--simd asm|c]

--simd: FP/SIMD/CRC32 as AArch64 inline asm (default on arm64 hosts) or portable C (default elsewhere).
"""
import argparse
import bisect
import json
import multiprocessing
import os
import platform
import re
import struct
import sys
import time
from collections import Counter

import capstone
from capstone import arm64_const as ARM64
import unicorn as uc
from unicorn import arm64_const as A

from analyze import eh_frame_functions, read_encoded
from lifter import Insn, Lifter, Unsupported, bits, emit_asm_batch, hx, sext
from nso import Nso, R_AARCH64_RELATIVE

SCRATCH_MEM = 0x7300000000
GPR_ALIASES = tuple(
    frozenset((getattr(ARM64, f'ARM64_REG_X{i}'), getattr(ARM64, f'ARM64_REG_W{i}')))
    for i in range(31)
)


def sext26(w):
    v = w & 0x03FFFFFF
    return v - 0x04000000 if v & 0x02000000 else v


def fname(a):
    return f'f_{a:x}'


def sanitize(sym):
    return 'hle_' + re.sub(r'[^A-Za-z0-9_]', '_', sym)


# Operations of generated code that touch only the Cpu: exact names. Anything else in a loop (a call, an atomic, inline
# assembly, a helper given an address) keeps the loop's RT_LOOP.
REGISTER_ONLY = frozenset('''if uint8_t uint16_t uint32_t uint64_t int8_t int16_t int32_t int64_t int float double u128
    vf32 vf64 vu32 vs32 vu64 vs64 vu16 vs16 vu8 vs8
    adds32 adds64 subs32 subs64 logic32 logic64 adc32 adc64 sbc32 sbc64 adcs32 adcs64 sbcs32 sbcs64
    adds32_l adds64_l subs32_l subs64_l logic32_l logic64_l adc32_l adc64_l sbc32_l sbc64_l adcs32_l adcs64_l sbcs32_l sbcs64_l
    COND_EQ COND_NE COND_CS COND_CC COND_MI COND_PL COND_VS COND_VC COND_HI COND_LS COND_GE COND_LT COND_GT COND_LE
    COND_EQ_L COND_NE_L COND_CS_L COND_CC_L COND_MI_L COND_PL_L COND_VS_L COND_VC_L COND_HI_L COND_LS_L COND_GE_L COND_LT_L COND_GT_L COND_LE_L
    ROR32 ROR64 clz32 clz64 rbit32 rbit64 udiv32 udiv64 sdiv32 sdiv64 __builtin_bswap32 __builtin_bswap64
    VREG VQ VW VS8 VS16 VS32 VS64 VSF32 VSF64 VHI64 FP_SETS FP_SETD SHUF CVT
    cmp_s cmp_d vcmp_s vcmp_d fp_op_s fp_op_d fp_fma_s fp_fma_d op_s op_d vop_s vop_d
    toint_s toint_d vtoint_s vtoint_d fromint_s fromint_d vfromint_s vfromint_d
    frint_s frint_d vfrint_s vfrint_d recpe_s recpe_d rsqrte_s rsqrte_d recpx_s recpx_d
    vrecpe_s vrecpe_d vrsqrte_s vrsqrte_d simd_s2d simd_d2s simd_d2s_odd simd_s2h simd_d2h simd_dd2h simd_h2s simd_h2d
    SV_FOP_S SV_FOP_D __builtin_elementwise_max __builtin_elementwise_min'''.split())
_LOOP_JUMP = re.compile(r'RT_LOOP\(\); goto (L_[0-9a-f]+);')
_ACCESS = re.compile(r'\b(LD|ST)(8|16|32|64|128)\(')
_LEAVE = re.compile(r'__attribute__\(\(musttail\)\) return \w+\(c\);')
_CALLED = re.compile(r'\b([A-Za-z_]\w*)\s*\(')
_NZCV_USE = re.compile(r'c->nzcv|\b(?:adds32|adds64|subs32|subs64|logic32|logic64|adc32|adc64|sbc32|sbc64|adcs32|adcs64|sbcs32|sbcs64)\(c,|\bCOND_(?:EQ|NE|CS|CC|MI|PL|VS|VC|HI|LS|GE|LT|GT|LE)\(c\)')
_NZCV_WFN = re.compile(r'\b(adds32|adds64|subs32|subs64|logic32|logic64|adcs32|adcs64|sbcs32|sbcs64)\(c,')
_NZCV_RFN = re.compile(r'\b(adc32|adc64|sbc32|sbc64)\(c,')
_NZCV_COND = re.compile(r'\b(COND_(?:EQ|NE|CS|CC|MI|PL|VS|VC|HI|LS|GE|LT|GT|LE))\(c\)')


def localize_nzcv(out, start):
    """Keep NZCV in a local uint64_t _nzcv for a non-split function without inline asm / inline hooks / EH pads.
    Initialized from c->nzcv on entry (dead-eliminated by LLVM when written before read) and written back before any
    musttail jump outside the function (preserving live NZCV across outlined blocks), while letting LLVM eliminate
    all dead N,Z,C,V bit-packing before BL/BLR calls and returns (AAPCS64 caller-clobbered).
    A/B toggle: ENGAGE_LOCAL_NZCV=0 disables this pass."""
    if os.environ.get('ENGAGE_LOCAL_NZCV') == '0':
        return
    body = out[start:]
    if any('__asm__' in ln or 'skyline_inline_enter' in ln for ln in body):
        return
    if not any(_NZCV_USE.search(ln) for ln in body):
        return
    out.insert(start, '    uint64_t _nzcv = c->nzcv;')
    for i in range(start + 1, len(out)):
        ln = out[i]
        if 'c->nzcv' in ln:
            ln = ln.replace('c->nzcv', '_nzcv')
        if '(c,' in ln:
            ln = _NZCV_WFN.sub(r'\1_l(&_nzcv,', ln)
            ln = _NZCV_RFN.sub(r'\1_l(_nzcv,', ln)
        if 'COND_' in ln:
            ln = _NZCV_COND.sub(r'\1_L(_nzcv)', ln)
        if '__attribute__((musttail)) return ' in ln:
            ln = ln.replace('__attribute__((musttail)) return ', 'c->nzcv = _nzcv; __attribute__((musttail)) return ')
        out[i] = ln


def relax_loops(out, start):
    """In the function body out[start:] take RT_LOOP off the backward jumps whose instructions (from the label to the
    jump) are only register operations and plain loads and stores, and make those accesses volatile instead.

    Any cycle's instructions are covered by its backward jumps' spans, so each of them is either in a volatile span or
    the cycle passes an RT_LOOP. RT_LOOP keeps the compiler from sinking the Cpu's stores out of the loop, volatile loads
    do not."""
    labels, plain = {}, {}
    for i in range(start, len(out)):
        line = out[i]
        if line.startswith('L_') and line.endswith(':;'):
            labels[line[:-2]] = i
        plain[i] = '__asm__' not in line and 'switch' not in line and all(
            name in REGISTER_ONLY or _ACCESS.match(name + '(') or name == 'RT_LOOP'
            for name in _CALLED.findall(_LEAVE.sub('', line)))
    volatile = set()
    for i in range(start, len(out)):
        jumps = _LOOP_JUMP.findall(out[i])
        if len(jumps) != 1 or jumps[0] not in labels:
            continue
        span = range(labels[jumps[0]], i + 1)
        if all(plain[k] for k in span):
            out[i] = out[i].replace('RT_LOOP(); goto', 'goto')
            volatile.update(span)
    for i in volatile:
        out[i] = _ACCESS.sub(r'\1V\2(', out[i])


class Module:
    def __init__(self, name, path, base, simd='asm'):
        self.name = name
        self.nso = Nso(path)
        self.base = base
        n = self.nso
        self.lo = base + n.text[0]
        self.hi = base + n.text[0] + n.text[1]
        self.words = struct.unpack(f'<{n.text[1] // 4}I', bytes(n.image[n.text[0]:n.text[0] + n.text[1]]))
        self.lifter = Lifter(base, simd)
        self.cache = {}
        self.stats = Counter()
        self.mu = None

    def in_text(self, a):
        return self.lo <= a < self.hi and a % 4 == 0

    def word(self, a):
        return self.words[(a - self.lo) // 4]

    def lift(self, a):
        ins = self.cache.get(a)
        if ins is None:
            try:
                ins = self.lifter.lift(self.word(a), a)
            except Unsupported as e:
                self.stats['unsupported'] += 1
                ins = Insn('trap', f'rt_udf(c, {hx(a)}); /* {e} */')
            self.cache[a] = ins
        return ins

    def boundaries(self):
        n, b = self.nso, self.base
        starts = set()
        for a in eh_frame_functions(n):
            starts.add(b + a)
        for name, info, shndx, value, size in n.syms:
            if shndx and (info & 0xF) == 2:
                starts.add(b + value)
        for off, typ, sym, add in n.relocs:
            if typ == R_AARCH64_RELATIVE:
                starts.add(b + add)
        starts = sorted(a for a in starts if self.in_text(a))
        return starts

    # ------------------------------------------------------------ jump tables

    def emu(self):
        if self.mu is None:
            mu = uc.Uc(uc.UC_ARCH_ARM64, uc.UC_MODE_ARM)
            n = self.nso
            mu.mem_map(self.base, len(n.image))
            mu.mem_write(self.base, bytes(n.image))
            mu.mem_map(SCRATCH_MEM, 0x100000)
            mu.reg_write(A.UC_ARM64_REG_CPACR_EL1, 0x300000)
            self.mu = mu
        return self.mu

    def jump_table(self, br_pc, entry, end):
        """Resolve `br xN` targets from a bounds-checked jump table, or None."""
        r = self._jump_table_fallthrough(br_pc, entry, end)
        if r is None:
            r = self._jump_table_taken(br_pc, entry, end)
        return r

    def _index_regs(self, start, at, idx):
        """The index register plus registers holding the same value in start..at: sources it was
        copied/masked from, and copies of those (the table lookup sometimes recomputes the index
        from another copy after the bounds check)."""
        def copy_src(w):
            if (w & 0x7F800000) == 0x12000000:  # AND (imm)
                return bits(w, 5, 5)
            if (w & 0x7FE0FFE0) == 0x2A0003E0:  # MOV (ORR with zr)
                return bits(w, 16, 5)
            if (w & 0x7F800000) in (0x53000000, 0x13000000):  # UBFM/SBFM (uxtb, uxth, sxtw...)
                return bits(w, 5, 5)
            return None
        regs = {idx}
        changed = True
        while changed:
            changed = False
            for a in range(start, at, 4):
                w = self.word(a)
                rd, src = w & 31, copy_src(w)
                if src is None or src >= 31 or rd >= 31:
                    continue
                for x, y in ((rd, src), (src, rd)):
                    if x in regs and y not in regs:
                        regs.add(y)
                        changed = True
        return sorted(regs)

    def _set_index(self, mu, regs, i):
        for r in regs:
            mu.reg_write(A.UC_ARM64_REG_X0 + r if r < 29 else A.UC_ARM64_REG_X29, i)

    def _emulate_table(self, br_pc, entry, end, start, idx, count, set_at):
        """Run start..br for each index value (set at address set_at), collect targets."""
        mu = self.emu()
        rn = bits(self.word(br_pc), 5, 5)

        def step_to(frm, to):
            pc = frm
            for _ in range(64):
                if pc == to:
                    return True
                mu.emu_start(pc, 0, count=1)
                pc = mu.reg_read(A.UC_ARM64_REG_PC)
            return False

        targets = []
        try:
            for i in range(count):
                for r in range(29):
                    mu.reg_write(A.UC_ARM64_REG_X0 + r, SCRATCH_MEM + 0x80000)
                mu.reg_write(A.UC_ARM64_REG_SP, SCRATCH_MEM + 0x80000)
                a2 = entry
                while a2 < start:
                    w2 = self.word(a2)
                    if (w2 & 0x1F000000) == 0x10000000 or (w2 & 0xFF800000) == 0x91000000:
                        mu.emu_start(a2, 0, count=1)
                    a2 += 4
                if set_at != start and not step_to(start, set_at):
                    return None
                self._set_index(mu, [idx], i)
                if not step_to(set_at, br_pc):
                    return None
                t = mu.reg_read(A.UC_ARM64_REG_X0 + rn if rn < 29 else
                                (A.UC_ARM64_REG_X29 if rn == 29 else A.UC_ARM64_REG_X30))
                if not (entry <= t < end) or t % 4:
                    return None
                targets.append(t)
        except uc.UcError:
            return None
        return sorted(set(targets))

    def _jump_table_taken(self, br_pc, entry, end):
        """Form: cmp idx, #N ; b.ls/b.lo table ... table: <address math> ; br"""
        # start of the block holding the br
        s = br_pc
        while s - 4 >= entry and br_pc - (s - 4) <= 4 * 12 and self.lift(s - 4).kind in ('op', 'asm'):
            s -= 4
        for g in range(entry, end, 4):
            w = self.word(g)
            if (w & 0xFF000010) != 0x54000000 or bits(w, 0, 4) not in (9, 3):
                continue
            t = g + sext(bits(w, 5, 19), 19) * 4
            if t != s:
                continue
            cw = self.word(g - 4) if g - 4 >= entry else 0
            if (cw & 0x7F80001F) != 0x7100001F or bits(cw, 22, 1):
                continue
            limit = bits(cw, 10, 12)
            count = limit + 1 if bits(w, 0, 4) == 9 else limit
            if count <= 0 or count > 4096:
                continue
            return self._emulate_table(br_pc, entry, end, s, bits(cw, 5, 5), count, s)
        return None

    def _jump_table_fallthrough(self, br_pc, entry, end):
        rn = bits(self.word(br_pc), 5, 5)
        # find the guarding b.hi / b.hs and its cmp, scanning backwards
        a = br_pc - 4
        guard = cmp = None
        while a >= entry and br_pc - a <= 4 * 16:
            w = self.word(a)
            if (w & 0xFF000010) == 0x54000000 and bits(w, 0, 4) in (8, 2):
                guard = a
                break
            if self.lift(a).kind in ('b', 'bl', 'blr', 'br', 'ret', 'trap'):
                return None
            a -= 4
        if guard is None:
            return None
        a = guard - 4
        while a >= entry and guard - a <= 4 * 8:
            w = self.word(a)
            # SUBS (imm) with Rd = zr, i.e. CMP #imm
            if (w & 0x7F80001F) == 0x7100001F:
                cmp = a
                break
            if self.lift(a).kind != 'op':
                return None
            a -= 4
        if cmp is None:
            return None
        w = self.word(cmp)
        if bits(w, 22, 1):
            return None
        limit = bits(w, 10, 12)
        count = limit + 1 if bits(self.word(guard), 0, 4) == 8 else limit
        if count <= 0 or count > 4096:
            return None
        idx = bits(w, 5, 5)
        # window start: back from cmp to the first control-flow instruction
        start = cmp
        while start - 4 >= entry and cmp - (start - 4) <= 4 * 12 and self.lift(start - 4).kind in ('op', 'asm'):
            start -= 4
        idx_regs = self._index_regs(start, cmp, idx)
        mu = self.emu()
        targets = []

        def step_to(frm, to):
            # single-step: Unicorn's `until` is unreliable mid translation-block
            pc = frm
            for _ in range(64):
                if pc == to:
                    return True
                mu.emu_start(pc, 0, count=1)
                pc = mu.reg_read(A.UC_ARM64_REG_PC)
            return False

        try:
            for i in range(count):
                for r in range(29):
                    mu.reg_write(A.UC_ARM64_REG_X0 + r, SCRATCH_MEM + 0x80000)
                mu.reg_write(A.UC_ARM64_REG_SP, SCRATCH_MEM + 0x80000)
                # replay address materialization (ADRP/ADR/ADD-imm) from the function entry, so table
                # bases computed before loops or branches are known
                a2 = entry
                while a2 < start:
                    w2 = self.word(a2)
                    if (w2 & 0x1F000000) == 0x10000000 or (w2 & 0xFF800000) == 0x91000000:
                        mu.emu_start(a2, 0, count=1)
                    a2 += 4
                if not step_to(start, cmp):
                    return None
                self._set_index(mu, idx_regs, i)
                if not step_to(cmp, br_pc):
                    return None
                t = mu.reg_read(A.UC_ARM64_REG_X0 + rn if rn < 29 else
                                (A.UC_ARM64_REG_X29 if rn == 29 else A.UC_ARM64_REG_X30))
                if not (entry <= t < end) or t % 4:
                    return None
                targets.append(t)
        except uc.UcError:
            return None
        return sorted(set(targets))

    # ------------------------------------------------------------ functions

    def computed_target(self, br_pc, entry):
        """True if the br register comes from address arithmetic (a table) rather than a load."""
        rn = bits(self.word(br_pc), 5, 5)
        if rn == 31:
            return False
        decoder = getattr(self, '_branch_decoder', None)
        if decoder is None:
            decoder = self._branch_decoder = capstone.Cs(capstone.CS_ARCH_ARM64, capstone.CS_MODE_ARM)
            decoder.detail = True
        a = br_pc - 4
        while a >= entry and br_pc - a <= 4 * 16:
            w = self.word(a)
            if self.lift(a).kind not in ('op', 'asm'):
                return False
            # Operand bits alone also name sources, SIMD registers and secondary
            # destinations. Stop only at an actual write to the branch register.
            insn = next(decoder.disasm(struct.pack('<I', w), a), None)
            if insn is None:
                return False
            if GPR_ALIASES[rn].intersection(insn.regs_access()[1]):
                if (w & 0x1F000000) == 0x0B000000:  # ADD/SUB (shifted or extended register)
                    return True
                if (w & 0x9F000000) == 0x10000000:  # ADR
                    return True
                return False
            a -= 4
        return False

    def scan(self, entry, end):
        """Collect labels and external entries referenced by a function."""
        labels, ext, tables = {entry}, set(), {}
        terminated = False
        for a in range(entry, end, 4):
            ins = self.lift(a)
            if ins.kind in ('b', 'bcond'):
                t = ins.target
                if entry <= t < end:
                    labels.add(t)
                elif self.in_text(t):
                    ext.add(t)
            elif ins.kind == 'bl':
                if self.in_text(ins.target):
                    ext.add(ins.target)
            elif ins.kind == 'br':
                jt = self.jump_table(a, entry, end)
                if jt:
                    tables[a] = jt
                    labels.update(jt)
                    self.stats['jumptables'] += 1
                elif self.computed_target(a, entry):
                    # unresolved table jump: allow jumping to any instruction of the function
                    tables[a] = 'all'
                    self.stats['br_all_labels'] += 1
                else:
                    self.stats['br_dispatch'] += 1
            terminated = ins.kind in ('b', 'br', 'ret', 'trap')
            if a - self.base in VARIANTS:  # (a patch may branch elsewhere: a code mod's new code, back to its caller)
                for w in VARIANTS[a - self.base][1]:
                    v = self.lifter.lift(w, a)
                    t = getattr(v, 'target', None)
                    if v.kind in ('b', 'bcond', 'bl') and isinstance(t, int) and self.in_text(t):
                        if v.kind != 'bl' and entry <= t < end:
                            labels.add(t)
                        else:
                            ext.add(t)
        if not terminated and end < self.hi:
            ext.add(end)
        return labels, ext, tables

    def render_single(self, ins, a, jump, refs):
        """C for one lifted instruction (no batching); used for patch variants."""
        k = ins.kind
        if k == 'asm':
            return [emit_asm_batch([ins.asm])]
        if k in ('op', 'trap'):
            return [ins.code]
        if k == 'b':
            return [jump(ins.target)]
        if k == 'bcond':
            return [f'if ({ins.cond}) {{ {jump(ins.target)} }}']
        if k == 'bl':
            t = ins.target
            if self.in_text(t):
                refs.add(t)
                return [f'c->x[30] = {hx(a + 4)}; {fname(t)}(c);']
            return [f'c->x[30] = {hx(a + 4)}; c->pc = {hx(t)}; rt_dispatch(c);']
        if k == 'blr':
            return [f'c->pc = {ins.target}; c->x[30] = {hx(a + 4)}; rt_dispatch(c);']
        if k == 'br':
            return [f'c->pc = {ins.target}; __attribute__((musttail)) return rt_dispatch(c);']
        if k == 'ret':
            return ['return;']
        raise Unsupported(k)

    # A function this long (guest bytes) is emitted as parts of SPLIT_PART bytes, each a C function of its own (in
    # files of their own: they compile in parallel). One function of megabytes of C compiled for 15 minutes on one
    # core at the end of the start screen's build; as parts, a few minutes on all of them. A branch into another
    # part sets c->pc and tail-calls that part, which starts with a switch on c->pc to the right label.
    SPLIT_AT = 0x4000
    SPLIT_PART = 0x2000
    SPLIT_ALL_LABELS_AT = 0x800
    SPLIT_ALL_LABELS_PART = 0x400

    def emit_function(self, entry, end, labels, tables, hle, dispatch_targets=None):
        self._parts = []
        if entry in hle:
            out = [f'void {fname(entry)}(CPU_ARG) {{']
            out.append(f'    {sanitize(hle[entry])}(c);')
            out.append('}')
            return out
        refs = set()
        # Inferred jump-table entries are fast paths. Emulation can miss targets
        # that depend on runtime register state, so keep the local fallback.
        all_labels = bool(tables)
        resolved_targets = set(dispatch_targets or ())
        need_dispatch = all_labels or bool(resolved_targets)
        if all_labels:
            labels = set(range(entry, end, 4))
            for site, targets in tables.items():
                if targets == 'all':
                    continue
                for target in targets:
                    if target not in labels:
                        raise ValueError(f'{self.name}: switch {site:#x} in [{entry:#x}, {end:#x}) '
                                         f'has no local label for {target:#x}')
        elif resolved_targets:
            labels = set(labels) | {t for t in resolved_targets if entry <= t < end}
        rando_here = [a for a in range(entry, end, 4) if a - self.base in VARIANTS]
        if rando_here:
            labels = set(labels)
            for a in rando_here:
                for w in VARIANTS[a - self.base][1]:
                    v = self.lifter.lift(w, a)
                    if v.kind in ('b', 'bcond') and isinstance(v.target, int) and entry <= v.target < end:
                        labels.add(v.target)

        def fn_attr(lo, hi):
            return ''

        def outside(t):
            if not self.in_text(t):
                return f'c->pc = {hx(t)}; __attribute__((musttail)) return rt_dispatch(c);'
            refs.add(t)
            return f'__attribute__((musttail)) return {fname(t)}(c);'

        def finish(last, lo, hi, jump, out, router):
            if last not in ('b', 'br', 'ret', 'trap'):
                out.append('    ' + jump(hi) if hi < self.hi else f'    rt_udf(c, {hx(hi)});')
            if need_dispatch:
                out.append('L_dispatch:')
                dtargets = range(lo, hi, 4) if all_labels else sorted(t for t in resolved_targets if lo <= t < hi)
                cases = ' '.join(f'case {hx(t)}: goto L_{t:x};' for t in dtargets)
                out.append(f'    RT_LOOP(); switch (c->pc) {{ {cases} default: break; }}')
                out.append(f'    __attribute__((musttail)) return {router}(c);')
            out.append('}')

        split_at = self.SPLIT_ALL_LABELS_AT if (all_labels and self.SPLIT_ALL_LABELS_AT) else self.SPLIT_AT
        split_part = self.SPLIT_ALL_LABELS_PART if (all_labels and self.SPLIT_ALL_LABELS_AT) else self.SPLIT_PART
        if end - entry < split_at:
            out = [f'void{fn_attr(entry, end)} {fname(entry)}(CPU_ARG) {{']
            if entry - self.base in HOOK_POINTS:
                out.append(f'    {{ uint64_t _h = skyline_enter({hx(entry)}); if (__builtin_expect(_h != 0, 0)) {{ c->pc = _h; __attribute__((musttail)) return rt_dispatch(c); }} }}')
            out.append(f'    FN_ENTER({hx(entry)});')
            body_start = len(out)

            def jump(t):
                return f'goto L_{t:x};' if entry <= t < end else outside(t)
            last = self.emit_body(entry, end, labels, tables, jump, refs, out)
            finish(last, entry, end, jump, out, 'rt_dispatch')
            if not resolved_targets:
                localize_nzcv(out, body_start)
            self._refs = refs
            return out

        out = [f'void {fname(entry)}(CPU_ARG) {{']
        bounds = list(range(entry, end, split_part)) + [end]
        if end - bounds[-2] < split_part // 4 and len(bounds) > 2:  # (no small last part)
            del bounds[-2]
        nparts = len(bounds) - 1
        pname = lambda k: f'{fname(entry)}_p{k}'
        rname = f'{fname(entry)}_r'
        part_of = lambda t: next(k for k in range(nparts) if bounds[k] <= t < bounds[k + 1])
        decls = [f'void {pname(k)}(CPU_REF);' for k in range(nparts)] + [f'void {rname}(CPU_REF);']
        out = decls + out
        if entry - self.base in HOOK_POINTS:
            out.append(f'    {{ uint64_t _h = skyline_enter({hx(entry)}); if (__builtin_expect(_h != 0, 0)) {{ c->pc = _h; __attribute__((musttail)) return rt_dispatch(c); }} }}')
        out.append(f'    FN_ENTER({hx(entry)});')
        out.append(f'    c->pc = {hx(entry)}; __attribute__((musttail)) return {pname(0)}(c);')
        out.append('}')
        # the router: a dispatch (jump table) to any instruction of the function, to its part
        out.append(f'void {rname}(CPU_ARG) {{')
        for k in range(nparts):
            out.append(f'    if (c->pc >= {hx(bounds[k])} && c->pc < {hx(bounds[k + 1])}) {{ __attribute__((musttail)) return {pname(k)}(c); }}')
        out.append('    __attribute__((musttail)) return rt_dispatch(c);')
        out.append('}')
        for k in range(nparts):
            lo, hi = bounds[k], bounds[k + 1]
            prefs = set()

            def jump(t, lo=lo, hi=hi, prefs=prefs):
                if lo <= t < hi:
                    return f'goto L_{t:x};'
                if entry <= t < end:
                    return f'c->pc = {hx(t)}; __attribute__((musttail)) return {pname(part_of(t))}(c);'
                r = outside(t)
                prefs.update(refs)
                refs.clear()
                return r
            plabels = {t for t in labels if lo <= t < hi} | {lo}
            body = list(decls) + [f'void{fn_attr(lo, hi)} {pname(k)}(CPU_ARG) {{']
            cases = ' '.join(f'case {hx(t)}: goto L_{t:x};' for t in sorted(plabels))
            body.append(f'    switch (c->pc) {{ {cases} default: break; }}')
            body.append('    __attribute__((musttail)) return rt_dispatch(c);')
            last = self.emit_body(lo, hi, plabels, tables, jump, prefs, body)
            if hi == end:
                finish(last, lo, hi, jump, body, rname)
            else:
                if last not in ('b', 'br', 'ret', 'trap'):
                    body.append('    ' + jump(hi))
                if need_dispatch:
                    body.append('L_dispatch:')
                    dtargets = range(lo, hi, 4) if all_labels else sorted(t for t in resolved_targets if lo <= t < hi)
                    cases = ' '.join(f'case {hx(t)}: goto L_{t:x};' for t in dtargets)
                    body.append(f'    RT_LOOP(); switch (c->pc) {{ {cases} default: break; }}')
                    body.append(f'    __attribute__((musttail)) return {rname}(c);')
                body.append('}')
            prefs.update(refs)
            refs.clear()
            self._parts.append((body, prefs))
        self._refs = set()
        return out

    def emit_body(self, lo, hi, labels, tables, jump_to, refs, out):
        batch = []
        start = len(out)

        def jump(t):  # (backward: guest memory is read again, runtime/cpu.h RT_LOOP; every loop has one, also tail calls)
            return ('RT_LOOP(); ' if t <= a else '') + jump_to(t)

        def flush():
            if batch:
                out.append('    ' + emit_asm_batch(batch))
                batch.clear()

        last = None
        for a in range(lo, hi, 4):
            ins = self.lift(a)
            if a in labels:
                flush()
                out.append(f'L_{a:x}:;')
            if a - self.base in INLINE_HOOKS:
                flush()
                out.append(f'    skyline_inline_enter(c, {hx(a)});')
            if a - self.base in VARIANTS:  # patch site (a randomizer seed or a cheat picks the instruction at run time)
                flush()
                fn, words = VARIANTS[a - self.base]
                out.append(f'    {{ extern uint32_t {fn}(uint64_t); uint32_t rw = {fn}({hx(a)});')
                first = True
                for w in words:
                    v = self.lifter.lift(w, a)
                    out.append(f'    {"if" if first else "else if"} (rw == {hx(w)}) {{ ' + ' '.join(self.render_single(v, a, jump, refs)) + ' }')
                    first = False
                out.append('    else { ' + ' '.join(self.render_single(ins, a, jump, refs)) + ' } }')
                last = 'op'
                continue
            if a in PATCHES:  # hand-written replacement for one instruction (tools/patches.py)
                flush()
                out.append('    ' + PATCHES[a](self, a))
                last = 'op'
                continue
            k = ins.kind
            if k == 'asm':
                if len(batch) >= 24:
                    flush()
                batch.append(ins.asm)
                try:
                    emit_asm_batch(batch)
                except Unsupported:
                    batch.pop()
                    flush()
                    batch.append(ins.asm)
                last = k
                continue
            flush()
            if k == 'op' or k == 'trap':
                out.append('    ' + ins.code)
            elif k == 'b':
                out.append('    ' + jump(ins.target))
            elif k == 'bcond':
                out.append(f'    if ({ins.cond}) {{ {jump(ins.target)} }}')
            elif k == 'bl':
                t = ins.target
                if self.in_text(t):
                    refs.add(t)
                    out.append(f'    c->x[30] = {hx(a + 4)}; {fname(t)}(c);')
                else:
                    out.append(f'    c->x[30] = {hx(a + 4)}; c->pc = {hx(t)}; rt_dispatch(c);')
            elif k == 'blr':
                out.append(f'    c->pc = {ins.target}; c->x[30] = {hx(a + 4)}; rt_dispatch(c);')
            elif k == 'br':
                jt = tables.get(a)
                if jt == 'all':
                    out.append(f'    c->pc = {ins.target}; goto L_dispatch;')
                    continue
                if jt:
                    cases = ' '.join(f'case {hx(t)}: {jump(t)}' for t in jt)
                    out.append(f'    switch ({ins.target}) {{ {cases} default: break; }}')
                    out.append(f'    c->pc = {ins.target}; goto L_dispatch;')
                    continue
                out.append(f'    c->pc = {ins.target}; __attribute__((musttail)) return rt_dispatch(c);')
            elif k == 'ret':
                out.append('    return;')
            last = k
        flush()
        relax_loops(out, start)
        return last


from patches import PATCHES

import json as _json
import os as _os
_rv = _os.path.join(_os.path.dirname(_os.path.abspath(__file__)), 'rando', 'patch_variants.json')
RANDO_CODE = {}
if False:  # LA randomizer patches: off for FE3H
    for _a, _ws in _json.load(open(_rv))['code'].items():
        RANDO_CODE[int(_a, 16)] = [int(_w, 16) for _w in _ws]
# Instruction variants compiled in beside the original, picked at run time: offset from the module's base ->
# (the runtime function that names the active word, 0 = original; [words]). Randomizer patches (rando_word) and the
# code patches of the cheats in cheats.txt (main only: tools/cheats.py, cheat_word in runtime/hle/cheatvm.c).
VARIANTS = {a: ('rando_word', ws) for a, ws in RANDO_CODE.items()}
# Module offsets whose entry checks skyline_enter(pc) so direct calls can be hooked (Cobalt / plugins).
HOOK_POINTS = set()
# Module instruction offsets with an A64InlineHook callback invoked right before the instruction.
INLINE_HOOKS = set()


def read_hook_points_file(path):
    """Read hex module offsets (one per line, optional # comments) into a set of ints.

    Lines prefixed with 'indirect ' record verified indirect-only hooks for the runtime
    and are not compiled as direct-call entry checks.
    """
    out = set()
    if not path or not os.path.exists(path):
        return out
    with open(path) as f:
        for raw in f:
            tok = raw.split('#', 1)[0].strip()
            if not tok or tok.startswith('indirect '):
                continue
            out.add(int(tok, 16))
    return out


def format_hook_points_file(direct_hooks, indirect_hooks=()):
    lines = [f'{off:x}\n' for off in sorted(direct_hooks)]
    lines += [f'indirect {off:x}\n' for off in sorted(set(indirect_hooks) - set(direct_hooks))]
    return ''.join(lines)


def main_variants(m, cheats_path, mods_dir=None, cobalt_needs=None):
    """{offset: [words]} for main: the cheats' code patches (tools/cheats.py), the code mods' (tools/modpatch.py,
    <data root>/mods), and Cobalt/plugin sky_memcpy patches (cobalt-needs.txt)."""
    import cheats
    import modpatch
    out = {off: list(ws) for off, ws in cheats.code_variants(cheats_path, lambda off: m.in_text(m.base + off)).items()}
    for off, ws in modpatch.code_variants(mods_dir, m.nso).items():
        cur = out.setdefault(off, [])
        cur += [w for w in ws if w not in cur]
    if cobalt_needs is None:
        cobalt_needs = os.environ.get('LARECOMP_COBALT_NEEDS') or None
    if cobalt_needs and os.path.exists(cobalt_needs):
        import modlib_gen
        _, _, cpatches = modlib_gen.parse_cobalt_needs(cobalt_needs)
        for off, ws in cpatches.items():
            if m.in_text(m.base + off):
                cur = out.setdefault(off, [])
                cur += [w for w in ws if w not in cur]
    return out


def _cobalt_hook_sets(m, mods_dir=None, hooks_path=None, inline_hooks_path=None, cobalt_needs=None):
    """Collect (direct_hooks, indirect_hooks, inline_hooks) for main."""
    from pathlib import Path
    import modlib_gen

    direct = {off for off in read_hook_points_file(hooks_path) if m.in_text(m.base + off)}
    inlines = {off for off in read_hook_points_file(inline_hooks_path) if m.in_text(m.base + off)}
    indirect = set()

    if cobalt_needs is None:
        cobalt_needs = os.environ.get('LARECOMP_COBALT_NEEDS') or None
    cobalt_present = bool(mods_dir and modlib_gen.find_cobalt_nso(Path(mods_dir)))
    req_hooks, req_inlines, _ = modlib_gen.parse_cobalt_needs(cobalt_needs)
    if cobalt_present or req_hooks:
        d, ind = modlib_gen.partition_main_hooks(m.nso, req_hooks, cobalt_present)
        direct |= d
        indirect |= ind
    for off in req_inlines:
        if m.in_text(m.base + off):
            inlines.add(off)
    return direct, indirect - direct, inlines


_FORK_SCAN_MOD = None
_FORK_EMIT_STATE = None


def _fork_scan_worker(batch):
    m = _FORK_SCAN_MOD
    res = []
    for a, end in batch:
        res.append((a, end, m.scan(a, end)))
    return res, dict(m.stats)


def _fork_emit_worker(batch):
    m, entries, hle = _FORK_EMIT_STATE
    out = []
    for a in batch:
        end, labels, tables = entries[a]
        lines = m.emit_function(a, end, labels, tables, hle)
        r = getattr(m, '_refs', set())
        m._refs = set()
        parts = [('\n'.join(b), pr) for b, pr in m._parts]
        m._parts = []
        out.append((a, '\n'.join(lines), r, parts))
    return out


def _parallel_scan_emit_enabled():
    return hasattr(os, 'fork') and os.environ.get('ENGAGE_GEN_SERIAL', '0') not in ('1', 'true', 'yes')


def write_if_changed(path, text):
    """Leaves unchanged chunks untouched so make only recompiles what a patch affected."""
    try:
        with open(path) as f:
            if f.read() == text:
                return
    except FileNotFoundError:
        pass
    with open(path, 'w') as f:
        f.write(text)


def parse_hle_file(path, syms, base):
    """Parse an --hle file into {guest_addr: hle_name}.

    Lines may name an exported symbol ('A64HookFunction') or an explicit module
    offset and HLE name ('0x248040 exl_hook_func' or '0x248040=exl_hook_func').
    """
    hle = {}
    if not path or not os.path.exists(path):
        return hle
    want = set()
    with open(path) as f:
        for raw in f:
            line = raw.split('#', 1)[0].strip()
            if not line:
                continue
            parts = line.replace('=', ' ').split()
            if len(parts) == 2 and parts[0].lower().startswith('0x'):
                hle[base + int(parts[0], 16)] = parts[1]
            else:
                want.add(line)
    for name, info, shndx, value, size in syms:
        if shndx and name in want:
            hle[base + value] = name
    return hle


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('name')
    ap.add_argument('nso')
    ap.add_argument('base', type=lambda s: int(s, 0))
    ap.add_argument('outdir')
    ap.add_argument('--hle')
    ap.add_argument('--chunk', type=int, default=1500)  # functions per file at most
    ap.add_argument('--chunk-bytes', type=int, default=1500000)  # and about this much C (even compile times)
    ap.add_argument('--big-fn', type=int, default=100000)  # bytes of C from which a function gets its own file
    ap.add_argument('--limit', type=int, default=0)
    ap.add_argument('--simd', choices=('asm', 'c'),
                    default='asm' if platform.machine().lower() in ('arm64', 'aarch64') else 'c')
    args = ap.parse_args()

    t0 = time.time()
    VARIANTS.clear()
    VARIANTS.update((a, ('rando_word', ws)) for a, ws in RANDO_CODE.items())
    HOOK_POINTS.clear()
    INLINE_HOOKS.clear()
    m = Module(args.name, args.nso, args.base, args.simd)
    if args.name == 'main':
        path = os.environ.get('LARECOMP_CHEATS', '../cheats.txt')  # (make gen runs in tools/: the project folder's)
        mods = os.environ.get('LARECOMP_MODS') or None
        cobalt_needs = os.environ.get('LARECOMP_COBALT_NEEDS') or None
        cv = main_variants(m, path, mods, cobalt_needs=cobalt_needs)
        for off, ws in cv.items():
            VARIANTS[off] = ('cheat_word', ws)
        if cv:
            print(f'[gen] {path}, mods {mods}: {len(cv)} instruction(s) with cheat / mod variants', file=sys.stderr)
        hooks_path = os.environ.get('LARECOMP_HOOKS') or None
        inline_path = os.environ.get('LARECOMP_INLINE_HOOKS') or None
        direct_hooks, indirect_hooks, inlines = _cobalt_hook_sets(
            m, mods_dir=mods, hooks_path=hooks_path, inline_hooks_path=inline_path, cobalt_needs=cobalt_needs
        )
        HOOK_POINTS.update(direct_hooks)
        INLINE_HOOKS.update(inlines)
        # what got compiled in, for the runtime (a cheat added since needs rebuild: the menu says so)
        os.makedirs(args.outdir, exist_ok=True)
        write_if_changed(os.path.join(args.outdir, 'cheat_variants.txt'),
                         ''.join(f'{off:x} {w:08x}\n' for off, ws in sorted(cv.items()) for w in ws))
        write_if_changed(os.path.join(args.outdir, 'hook_points.txt'),
                         format_hook_points_file(HOOK_POINTS, indirect_hooks))
        write_if_changed(os.path.join(args.outdir, 'inline_hooks.txt'),
                         ''.join(f'{off:x}\n' for off in sorted(INLINE_HOOKS)))
    starts = m.boundaries()
    hle = parse_hle_file(args.hle, m.nso.syms, args.base)

    # Partition text into functions; any branch/call target outside its function becomes a new
    # boundary (splitting the containing function) until a fixpoint is reached.
    start_set = set(starts)
    start_set.update(a for a in hle if m.in_text(a))
    for i, w in enumerate(m.words):
        if (w & 0xFC000000) == 0x94000000:
            t = m.lo + i * 4 + sext26(w) * 4
            if m.in_text(t):
                start_set.add(t)
    # Code addresses materialized in registers (callbacks, vtables built at runtime): ADR, or
    # ADRP followed shortly by ADD on the same register.
    # Only the verified Engage SDK uses this diagnostic rule. Decode its
    # standard zR unwind records to distinguish real functions from labels.
    unwind_extents = {}
    if args.name == "sdk" and m.nso.build_id == "56ec24747ec9e7f19b3efb062483a19d1da091a8":
        image, header = m.nso.image, m.nso.eh_start
        _, pointer_encoding, count_encoding, table_encoding = image[header:header + 4]
        cursor = header + 4
        cursor += read_encoded(image, cursor, pointer_encoding, header)[1]
        count, width = read_encoded(image, cursor, count_encoding, header)
        cursor += width
        for _ in range(count):
            start, width = read_encoded(image, cursor, table_encoding, header)
            cursor += width
            frame, width = read_encoded(image, cursor, table_encoding, header)
            cursor += width
            cie = frame + 4 - struct.unpack_from("<I", image, frame + 4)[0]
            if image[cie + 8:cie + 17] != bytes.fromhex("017a5200017c1e011b"):
                continue
            displacement, length = struct.unpack_from("<iI", image, frame + 8)
            if frame + 8 + displacement == start and length:
                unwind_extents[m.base + start] = m.base + start + length
        if not all(m.base + a in unwind_extents for a in (0x536c50, 0x537c90)):
            raise ValueError("Missing SDK printf unwind records")
    unwind_starts = sorted(unwind_extents)

    def local_code_label(pc, target):
        index = bisect.bisect_right(unwind_starts, pc) - 1
        if index < 0:
            return False
        begin = unwind_starts[index]
        end = unwind_extents[begin]
        return pc < end and begin < target < end

    def is_jump_table_adr(idx, rd):
        """True if ADR rd, label at words[idx] feeds a nearby ADD+BR jump table (LLVM/rustc idiom)."""
        if args.name in ('main', 'sdk', 'subsdk0'):
            return False
        regs = {rd}
        hi = min(len(m.words), idx + 13)
        for j in range(idx + 1, hi):
            wj = m.words[j]
            if (wj & 0xFFFFFC1F) == 0xD61F0000 and ((wj >> 5) & 31) in regs:  # BR Xn
                return True
            if (wj & 0x7F200000) == 0x0B000000:  # ADD (shifted/extended reg)
                rn, rm, rdest = (wj >> 5) & 31, (wj >> 16) & 31, wj & 31
                if rn in regs or rm in regs:
                    regs.add(rdest)
        return False

    adrp_regs = {}
    for i, w in enumerate(m.words):
        pc = m.lo + i * 4
        if (w & 0x9F000000) == 0x10000000:  # ADR
            imm = ((w >> 5) & 0x7FFFF) << 2 | ((w >> 29) & 3)
            if imm & (1 << 20):
                imm -= 1 << 21
            if m.in_text(pc + imm) and not local_code_label(pc, pc + imm) and not is_jump_table_adr(i, w & 31):
                start_set.add(pc + imm)
        elif (w & 0x9F000000) == 0x90000000:  # ADRP
            imm = ((w >> 5) & 0x7FFFF) << 2 | ((w >> 29) & 3)
            if imm & (1 << 20):
                imm -= 1 << 21
            adrp_regs[w & 31] = ((pc & ~0xFFF) + (imm << 12), i)
        elif (w & 0xFFC00000) == 0x91000000:  # ADD (imm, 64-bit, no shift)
            rn, rd = (w >> 5) & 31, w & 31
            if rn in adrp_regs and i - adrp_regs[rn][1] <= 8:
                t = adrp_regs[rn][0] + ((w >> 10) & 0xFFF)
                if m.in_text(t) and not local_code_label(pc, t):
                    start_set.add(t)
    scanned = {}
    rounds = 0
    nworkers = min(8, os.cpu_count() or 1)
    while True:
        rounds += 1
        order = sorted(start_set)
        todo = []
        for i, a in enumerate(order):
            end = order[i + 1] if i + 1 < len(order) else m.hi
            key = (a, end)
            if key not in scanned:
                todo.append(key)
        new = set()
        if _parallel_scan_emit_enabled() and nworkers > 1 and len(todo) >= 1024:
            global _FORK_SCAN_MOD
            _FORK_SCAN_MOD = m
            bsize = max(256, len(todo) // (nworkers * 4))
            batches = [todo[j:j + bsize] for j in range(0, len(todo), bsize)]
            with multiprocessing.get_context('fork').Pool(processes=nworkers) as pool:
                for res, st in pool.map(_fork_scan_worker, batches):
                    for k, v in st.items():
                        m.stats[k] += v
                    for a, end, val in res:
                        scanned[(a, end)] = val
                        new |= val[1] - start_set
            _FORK_SCAN_MOD = None
        else:
            for key in todo:
                val = m.scan(key[0], key[1])
                scanned[key] = val
                new |= val[1] - start_set
        if not new:
            break
        start_set |= new
    entries = {}
    for i, a in enumerate(order):
        end = order[i + 1] if i + 1 < len(order) else m.hi
        labels, ext, tables = scanned[(a, end)]
        entries[a] = (end, labels, tables)
    print(f'{args.name}: {len(starts)} boundaries, {len(entries)} functions, {rounds} rounds, {dict(m.stats)}, '
          f'{time.time() - t0:.0f}s', file=sys.stderr)

    os.makedirs(args.outdir, exist_ok=True)
    order = sorted(entries)
    if args.limit:
        order = order[:args.limit]
    nchunks = 0
    ci = 0
    pending = None  # (address, lines, refs) of a big function that starts the next file
    # The biggest functions first (by guest code size): a function of megabytes of C compiles for minutes on one
    # core, and written last (by address) it was compiled alone at the end of the start screen's build. The table
    # below keeps the address order; only the order the files are written in changes.
    BIG = 0x4000  # bytes of guest code (4096 instructions)
    big = sorted((a for a in order if entries[a][0] - a >= BIG), key=lambda a: a - entries[a][0])
    small = [a for a in order if entries[a][0] - a < BIG]
    seq = big + small
    parts = []  # (code_str, refs, owner_addr, part_idx) of a split BIG function
    emit_pool = None
    emit_iter = None
    if _parallel_scan_emit_enabled() and nworkers > 1 and len(seq) >= 256:
        global _FORK_EMIT_STATE
        _FORK_EMIT_STATE = (m, entries, hle)
        ebatches = ([big[j:j + 4] for j in range(0, len(big), 4)]
                    + [small[j:j + 128] for j in range(0, len(small), 128)])
        emit_pool = multiprocessing.get_context('fork').Pool(processes=nworkers)
        emit_iter = (item for sub in emit_pool.imap(_fork_emit_worker, ebatches) for item in sub)

    def next_emitted():
        if emit_iter is not None:
            return next(emit_iter)
        a = seq[ci]
        end, labels, tables = entries[a]
        lines = m.emit_function(a, end, labels, tables, hle)
        r = getattr(m, '_refs', set())
        m._refs = set()
        pts = [('\n'.join(b), pr) for b, pr in m._parts]
        m._parts = []
        return a, '\n'.join(lines), r, pts

    chunk_records = []
    try:
        while ci < len(seq) or pending or parts:
            body, refs, size, fns, chunk_items = [], set(), 0, [], []
            while (pending or parts or ci < len(seq)) and len(fns) < args.chunk and size < args.chunk_bytes:
                if pending:
                    a, code_str, r, item_kind, owner_a, part_idx = pending
                    pending = None
                elif parts:
                    code_str, r, owner_a, part_idx = parts.pop(0)
                    a = None
                    item_kind = 'part'
                else:
                    a, code_str, r, pts = next_emitted()
                    ci += 1
                    owner_a, part_idx = a, None
                    if pts and entries[a][0] - a < BIG:
                        # Keep small split functions and their parts in the same chunk so post-passes
                        # (reemit / exception landings) never leave orphaned _p* definitions behind.
                        for p_str, p_refs in pts:
                            code_str += '\n' + p_str
                            r = r | p_refs
                        item_kind = 'whole'
                    else:
                        for idx_p, (p_str, p_refs) in enumerate(pts):
                            parts.append((p_str, p_refs, a, idx_p))
                        item_kind = 'main' if pts else 'whole'
                n = len(code_str) + 1
                if n > args.big_fn and fns:  # (a big function gets a file of its own: they compile in parallel)
                    pending = (a, code_str, r, item_kind, owner_a, part_idx)
                    break
                body.append(code_str)
                size += n
                fns.append(a)
                refs |= r
                chunk_items.append([item_kind, f'{owner_a:#x}', part_idx])
                if n > args.big_fn:
                    break
            chunk_name = f'{args.name}_{nchunks:03d}.c'
            path = os.path.join(args.outdir, chunk_name)
            text = ['#include "cpu.h"\n' + ('#include "simd.h"\n' if m.lifter.sc else '')]
            if any(a is not None and a - m.base in HOOK_POINTS for a in fns):
                text.append('uint64_t skyline_enter(uint64_t pc);\n')
            if any('skyline_inline_enter(' in b for b in body):
                text.append('void skyline_inline_enter(CPU_REF, uint64_t pc);\n')
            text += [f'void {fname(r)}(CPU_REF);\n' for r in sorted(refs)]
            text += [f'void {sanitize(hle[a])}(CPU_REF);\n' for a in sorted(set(hle) & set(fns))]
            text += ['\n'.join(body), '\n']
            write_if_changed(path, ''.join(text))
            if args.name == 'main':
                chunk_records.append({'file': chunk_name, 'items': chunk_items})
            nchunks += 1
            # (the start screen's setup reads these for its progress bar: runtime/gamebuild.c)
            print(f'{args.name}: progress {ci}/{len(order)} files {nchunks}', file=sys.stderr, flush=True)
    finally:
        if emit_pool is not None:
            emit_pool.close()
            emit_pool.join()
        _FORK_EMIT_STATE = None
    for fn in os.listdir(args.outdir):  # an earlier run's extra chunks
        mm = re.fullmatch(re.escape(args.name) + r'_(\d{3})\.c', fn)
        if mm and int(mm.group(1)) >= nchunks:
            os.remove(os.path.join(args.outdir, fn))
    if args.name == 'main':
        chunks_meta = {
            'format': 1,
            'build_id': m.nso.build_id,
            'simd': args.simd,
            'big_threshold': BIG,
            'entries': {f'{a:#x}': f'{entries[a][0]:#x}' for a in order},
            'hle': {f'{a:#x}': sym for a, sym in sorted(hle.items())},
            'chunks': chunk_records,
        }
        write_if_changed(os.path.join(args.outdir, 'main_chunks.json'), json.dumps(chunks_meta))
    import io
    with io.StringIO() as f:
        f.write('#include "cpu.h"\n')
        for a in order:
            f.write(f'void {fname(a)}(CPU_REF);\n')
        f.write(f'const uint64_t {args.name}_fn_addrs[] = {{\n')
        f.write(',\n'.join(hx(a) for a in order))
        f.write('};\n')
        f.write(f'const GuestFn {args.name}_fn_ptrs[] = {{\n')
        f.write(',\n'.join(fname(a) for a in order))
        f.write('};\n')
        f.write(f'const uint64_t {args.name}_fn_count = {len(order)};\n')
        write_if_changed(os.path.join(args.outdir, f'{args.name}_table.c'), f.getvalue())
    print(f'{args.name}: wrote {nchunks} chunks, {time.time() - t0:.0f}s total', file=sys.stderr)


def _read_variants_file(path):
    variants = {}
    try:
        with open(path) as f:
            for line in f:
                parts = line.split()
                if len(parts) == 2:
                    off = int(parts[0], 16)
                    word = int(parts[1], 16)
                    variants.setdefault(off, []).append(word)
    except FileNotFoundError:
        return None
    return variants


def update_main_chunks(nso_path, outdir, cheats_path, simd='c', mods_dir=None, hooks_path=None,
                       inline_hooks_path=None, cobalt_needs=None):
    """Incrementally re-emit only the main_*.c chunks affected by changes in cheats.txt, code mods, and hook points.

    Returns the list of regenerated chunk filenames (e.g. ['main_042.c']), or None if a
    full generation is required (missing/incompatible metadata). Keeps VARIANTS, HOOK_POINTS,
    and INLINE_HOOKS populated for subsequent main post-passes (reemit, exception landings, timing).
    """
    meta_path = os.path.join(outdir, 'main_chunks.json')
    if not os.path.isfile(meta_path):
        return None
    old_cv = _read_variants_file(os.path.join(outdir, 'cheat_variants.txt'))
    if old_cv is None:
        return None
    old_hooks = read_hook_points_file(os.path.join(outdir, 'hook_points.txt'))
    old_inline = read_hook_points_file(os.path.join(outdir, 'inline_hooks.txt'))
    with open(meta_path) as f:
        meta = json.load(f)
    if meta.get('format') != 1 or meta.get('simd') != simd:
        return None

    base = 0x7000000000
    m = Module('main', nso_path, base, simd)
    if m.nso.build_id != meta.get('build_id'):
        return None

    VARIANTS.clear()
    VARIANTS.update((a, ('rando_word', ws)) for a, ws in RANDO_CODE.items())
    new_cv = main_variants(m, cheats_path, mods_dir, cobalt_needs=cobalt_needs)
    for off, ws in new_cv.items():
        VARIANTS[off] = ('cheat_word', ws)

    HOOK_POINTS.clear()
    INLINE_HOOKS.clear()
    if hooks_path is None:
        hooks_path = os.environ.get('LARECOMP_HOOKS') or None
    if inline_hooks_path is None:
        inline_hooks_path = os.environ.get('LARECOMP_INLINE_HOOKS') or None
    new_hooks, new_indirect, new_inline = _cobalt_hook_sets(
        m, mods_dir=mods_dir, hooks_path=hooks_path, inline_hooks_path=inline_hooks_path, cobalt_needs=cobalt_needs
    )
    HOOK_POINTS.update(new_hooks)
    INLINE_HOOKS.update(new_inline)

    dirty_offs = [off for off in (set(old_cv) | set(new_cv)) if old_cv.get(off) != new_cv.get(off)]
    dirty_hooks = sorted(old_hooks ^ new_hooks)
    dirty_inline = sorted(old_inline ^ new_inline)
    variants_text = ''.join(f'{off:x} {w:08x}\n' for off, ws in sorted(new_cv.items()) for w in ws)
    hooks_text = format_hook_points_file(new_hooks, new_indirect)
    inline_text = ''.join(f'{off:x}\n' for off in sorted(new_inline))
    if not dirty_offs and not dirty_hooks and not dirty_inline:
        write_if_changed(os.path.join(outdir, 'cheat_variants.txt'), variants_text)
        write_if_changed(os.path.join(outdir, 'hook_points.txt'), hooks_text)
        write_if_changed(os.path.join(outdir, 'inline_hooks.txt'), inline_text)
        return []

    entries = {int(k, 16): int(v, 16) for k, v in meta['entries'].items()}
    hle = {int(k, 16): sym for k, sym in meta['hle'].items()}
    sorted_begins = sorted(entries)
    big_threshold = int(meta.get('big_threshold', 0x4000))

    dirty_owners = set()
    for off in dirty_hooks:
        addr = base + off
        if addr not in entries:
            return None
        dirty_owners.add(addr)
    for off in dirty_inline:
        addr = base + off
        idx = bisect.bisect_right(sorted_begins, addr) - 1
        if idx < 0 or addr >= entries[sorted_begins[idx]]:
            return None
        dirty_owners.add(sorted_begins[idx])
    for off in dirty_offs:
        addr = base + off
        idx = bisect.bisect_right(sorted_begins, addr) - 1
        if idx < 0:
            return None
        begin = sorted_begins[idx]
        if addr >= entries[begin]:
            return None
        dirty_owners.add(begin)
        # a branch out of its function to an instruction that doesn't begin one (a code mod's new code, or back
        # into the middle of a function): the functions are split there, which only a full generation does
        for w in new_cv.get(off, []):
            v = m.lifter.lift(w, addr)
            t = getattr(v, 'target', None)
            if (v.kind in ('b', 'bcond', 'bl') and isinstance(t, int) and m.in_text(t) and t not in entries
                    and (v.kind == 'bl' or not begin <= t < entries[begin])):
                return None

    dirty_chunks = [c for c in meta['chunks'] if any(int(item[1], 16) in dirty_owners for item in c['items'])]
    emitted = {}
    for c in dirty_chunks:
        for _, owner_hex, _ in c['items']:
            owner_a = int(owner_hex, 16)
            if owner_a in emitted:
                continue
            end = entries[owner_a]
            labels, _, tables = m.scan(owner_a, end)
            lines = m.emit_function(owner_a, end, labels, tables, hle)
            r = getattr(m, '_refs', set())
            m._refs = set()
            pts = [('\n'.join(b), pr) for b, pr in m._parts]
            m._parts = []
            code_str = '\n'.join(lines)
            if pts and end - owner_a < big_threshold:
                for p_str, p_refs in pts:
                    code_str += '\n' + p_str
                    r = r | p_refs
                pts = []
            emitted[owner_a] = (code_str, r, pts)

    written = []
    for c in dirty_chunks:
        body, refs, fns = [], set(), []
        for item_kind, owner_hex, part_idx in c['items']:
            owner_a = int(owner_hex, 16)
            code_str, r, pts = emitted[owner_a]
            if item_kind == 'part':
                if part_idx is None or part_idx >= len(pts):
                    return None
                p_str, p_refs = pts[part_idx]
                body.append(p_str)
                refs |= p_refs
            else:
                body.append(code_str)
                refs |= r
                fns.append(owner_a)
        text = ['#include "cpu.h"\n' + ('#include "simd.h"\n' if m.lifter.sc else '')]
        if any(a is not None and a - m.base in HOOK_POINTS for a in fns):
            text.append('uint64_t skyline_enter(uint64_t pc);\n')
        if any('skyline_inline_enter(' in b for b in body):
            text.append('void skyline_inline_enter(CPU_REF, uint64_t pc);\n')
        text += [f'void {fname(r)}(CPU_REF);\n' for r in sorted(refs)]
        text += [f'void {sanitize(hle[a])}(CPU_REF);\n' for a in sorted(set(hle) & set(fns))]
        text += ['\n'.join(body), '\n']
        write_if_changed(os.path.join(outdir, c['file']), ''.join(text))
        written.append(c['file'])

    write_if_changed(os.path.join(outdir, 'cheat_variants.txt'), variants_text)
    write_if_changed(os.path.join(outdir, 'hook_points.txt'), hooks_text)
    write_if_changed(os.path.join(outdir, 'inline_hooks.txt'), inline_text)
    print(f'[gen] updated {len(written)} main chunk(s) for cheats/hooks: {", ".join(written)}', file=sys.stderr)
    return written


if __name__ == '__main__':
    main()
