"""Regression checks for local computed-branch dispatch in generated functions."""
from collections import Counter
from pathlib import Path
import struct
import tempfile
from types import SimpleNamespace
import unittest
from unittest.mock import patch

from gen import Insn, Lifter, Module
import reemit_main_functions as reemit


class LocalDispatchTests(unittest.TestCase):
    def setUp(self):
        self.entry = 0x7000001000
        self.end = self.entry + 16
        self.module = Module.__new__(Module)
        self.module.base = 0x7000000000
        self.module.lo = self.entry
        self.module.hi = self.end
        instructions = {
            self.entry: Insn('br', target='c->x[8]'),
            self.entry + 4: Insn('ret'),
            self.entry + 8: Insn('ret'),
            self.entry + 12: Insn('ret'),
        }
        self.module.lift = instructions.__getitem__

    def test_inferred_jump_table_keeps_all_local_fallback_targets(self):
        body = self.module.emit_function(
            self.entry, self.end, {self.entry}, {self.entry: [self.entry + 4]}, {}
        )
        dispatch = body[body.index('L_dispatch:') + 1]
        self.assertIn(f'case {self.entry + 8:#x}ull: goto L_{self.entry + 8:x};', dispatch)

    def test_landing_pad_only_dispatch_remains_exact(self):
        self.module.lift = lambda address: Insn('ret')
        body = self.module.emit_function(
            self.entry, self.end, {self.entry}, {}, {}, dispatch_targets={self.entry + 4}
        )
        dispatch = body[body.index('L_dispatch:') + 1]
        self.assertIn(f'case {self.entry + 4:#x}ull: goto L_{self.entry + 4:x};', dispatch)
        self.assertNotIn(f'case {self.entry + 8:#x}ull:', dispatch)


class ComputedBranchTests(unittest.TestCase):
    def setUp(self):
        self.entry = 0x7000001000
        self.module = Module.__new__(Module)
        self.module.base = 0x7000000000
        self.module.lo = self.entry
        self.module.lifter = Lifter(self.module.base, 'c')
        self.module.cache = {}
        self.module.stats = Counter()

    def load_words(self, *words):
        self.module.words = words
        self.module.hi = self.entry + len(words) * 4
        return self.module.hi - 4

    def test_vector_store_does_not_hide_jump_table_address(self):
        br = self.load_words(
            0x8B0B094A,  # add x10, x10, x11, lsl #2
            0x2D0137EA,  # stp s10, s13, [sp, #8]
            0x2D002FEE,  # stp s14, s11, [sp]
            0xD61F0140,  # br x10
        )
        self.assertTrue(self.module.computed_target(br, self.entry))

    def test_integer_pair_load_second_destination_clobbers_address(self):
        br = self.load_words(
            0x8B0B094A,  # add x10, x10, x11, lsl #2
            0xA9402BE0,  # ldp x0, x10, [sp]
            0xD61F0140,  # br x10
        )
        self.assertFalse(self.module.computed_target(br, self.entry))

    def test_pair_store_writeback_clobbers_address(self):
        br = self.load_words(
            0x8B0B094A,  # add x10, x10, x11, lsl #2
            0xA9810540,  # stp x0, x1, [x10, #16]!
            0xD61F0140,  # br x10
        )
        self.assertFalse(self.module.computed_target(br, self.entry))

    def test_table_target_routes_to_a_later_split_part(self):
        self.load_words(0xD61F0140, *(0xD65F03C0,) * 7)  # br x10, then seven returns
        br = self.entry
        self.module.SPLIT_ALL_LABELS_AT = 16
        self.module.SPLIT_ALL_LABELS_PART = 16
        target = self.entry + 24
        self.module.emit_function(self.entry, self.module.hi, {self.entry}, {br: [target]}, {})
        first, second = ('\n'.join(lines) for lines, _ in self.module._parts)
        self.assertIn('case 0x7000001018ull: c->pc = 0x7000001018ull;', first)
        self.assertIn('return f_7000001000_p1(c);', first)
        self.assertIn('case 0x7000001018ull: goto L_7000001018;', second)
        self.assertIn('L_7000001018:;', second)

    def test_large_extent_recovers_table_targets_beyond_the_primary_slice(self):
        self.load_words(
            0x7100051F,  # cmp w8, #1
            0x540000E8,  # b.hi 0x1020
            0x10007FC9,  # adr x9, 0x2000
            0x1000012A,  # adr x10, 0x1030
            0x7868792B,  # ldrh w11, [x9, x8, lsl #1]
            0x8B0B094A,  # add x10, x10, x11, lsl #2
            0xD61F0140,  # br x10
            *(0xD65F03C0,) * 25,
        )
        self.module.SPLIT_AT = 0x40
        self.module.SPLIT_ALL_LABELS_AT = 0x30
        current_slice_end = self.entry + 0x20
        image = bytearray(0x3000)
        struct.pack_into('<32I', image, 0x1000, *self.module.words)
        struct.pack_into('<2H', image, 0x2000, 0, 16)
        self.module.nso = SimpleNamespace(image=image)
        self.module.mu = None

        with tempfile.TemporaryDirectory() as tmp:
            generated = Path(tmp)
            (generated / 'main_table.c').write_text(
                f'void f_{self.entry:x}(CPU_REF);\nvoid f_{current_slice_end:x}(CPU_REF);\n')
            with patch.multiple(reemit, KNOWN_EXTENTS={}, EXPLICIT_EXTENTS={}), \
                    patch.object(reemit, 'unwind_extents', return_value={0x1000: 0x1080}):
                switches, _ = reemit.split_switches(self.module, generated)

        self.assertEqual(switches, {self.entry: self.module.hi})
        _, _, tables = self.module.scan(self.entry, switches[self.entry])
        self.assertEqual(tables[self.entry + 0x18], [self.entry + 0x30, self.entry + 0x70])

    def emit(self, *words):
        self.load_words(*words)
        labels, _, tables = self.module.scan(self.entry, self.module.hi)
        return self.module.emit_function(self.entry, self.module.hi, labels, tables, {})

    def test_loop_without_calls_accesses_guest_memory_with_volatile(self):
        body = self.emit(
            0xB9400008,  # 0x1000: ldr w8, [x0]
            0xB9000009,  # 0x1004: str w9, [x0]
            0x35FFFFC8,  # 0x1008: cbnz w8, 0x1000
            0xB9400408,  # 0x100c: ldr w8, [x0, #4]   (outside the loop)
            0xD65F03C0,  # 0x1010: ret
        )
        text = '\n'.join(body)
        loop, rest = text.split('goto L_7000001000;')
        self.assertIn('LDV32(', loop)
        self.assertIn('STV32(', loop)
        self.assertNotIn('RT_LOOP', loop)
        self.assertIn(' LD32(', rest)
        self.assertNotIn('LDV', rest)

    def test_loop_with_a_call_keeps_the_barrier(self):
        body = self.emit(
            0xB9400008,  # 0x1000: ldr w8, [x0]
            0x94000003,  # 0x1004: bl 0x1010
            0x35FFFFC8,  # 0x1008: cbnz w8, 0x1000
            0xD65F03C0,  # 0x100c: ret
            0xD65F03C0,  # 0x1010: ret
        )
        text = '\n'.join(body)
        self.assertIn('RT_LOOP(); goto L_7000001000;', text)
        self.assertNotIn('LDV', text)

    def test_loop_with_an_operation_of_unknown_effect_keeps_the_barrier(self):
        body = self.emit(
            0x885FFC08,  # 0x1000: ldaxr w8, [x0]   (a helper that reads guest memory, not a plain load)
            0x35FFFFE8,  # 0x1004: cbnz w8, 0x1000
            0xD65F03C0,  # 0x1008: ret
        )
        self.assertIn('RT_LOOP(); goto L_7000001000;', '\n'.join(body))

    def test_jump_to_itself_and_overlapping_loops(self):
        body = self.emit(
            0xB9400008,  # 0x1000: ldr w8, [x0]
            0xB940040A,  # 0x1004: ldr w10, [x0, #4]
            0x35FFFFEA,  # 0x1008: cbnz w10, 0x1004  (inner, no call)
            0x94000003,  # 0x100c: bl 0x1018
            0x35FFFF88,  # 0x1010: cbnz w8, 0x1000   (outer, has a call)
            0xD65F03C0,  # 0x1014: ret
            0xD65F03C0,  # 0x1018: ret
        )
        text = '\n'.join(body)
        self.assertIn('{ goto L_7000001004; }', text)
        self.assertIn('RT_LOOP(); goto L_7000001000;', text)
        self.assertEqual(text.count('LDV32('), 1)

    def test_backward_tail_jump_keeps_the_barrier(self):
        self.load_words(0xD503201F, 0xD65F03C0, 0xB9400008, 0x17FFFFFD)  # nop; ret; ldr w8, [x0]; b 0x1000
        self.module.hi = self.entry + 16
        body = self.module.emit_function(self.entry + 8, self.module.hi, {self.entry + 8}, {}, {})
        self.assertIn('RT_LOOP(); __attribute__((musttail)) return f_7000001000(c);', '\n'.join(body))

    def test_emitter_rejects_table_target_outside_function(self):
        br = self.load_words(0xD61F0140)
        with self.assertRaisesRegex(ValueError, 'main.*0x7000001000.*0x7000001004'):
            self.module.name = 'main'
            self.module.emit_function(self.entry, self.module.hi, {self.entry},
                                      {br: [self.module.hi]}, {})

    def test_parse_hle_file_supports_symbols_and_offsets(self):
        import os, tempfile
        from gen import parse_hle_file
        with tempfile.NamedTemporaryFile('w', delete=False) as tf:
            tf.write('# comment\nA64HookFunction\n0x248040 exl_hook_func # inline\n0x248080=sky_memcpy\n')
            path = tf.name
        try:
            syms = [('A64HookFunction', 0, 1, 0x181da0, 0x24), ('undef', 0, 0, 0, 0)]
            base = 0x7018000000
            hle = parse_hle_file(path, syms, base)
            self.assertEqual(hle, {
                base + 0x181da0: 'A64HookFunction',
                base + 0x248040: 'exl_hook_func',
                base + 0x248080: 'sky_memcpy',
            })
        finally:
            os.unlink(path)

    def test_hook_point_emits_skyline_enter_at_function_entry(self):
        import gen
        self.load_words(0xD65F03C0)  # ret
        gen.HOOK_POINTS.add(self.entry - self.module.base)
        try:
            body = '\n'.join(self.module.emit_function(self.entry, self.module.hi, {self.entry}, {}, {}))
            self.assertIn(f'skyline_enter(0x{self.entry:x}ull)', body)
            self.assertIn('__attribute__((musttail)) return rt_dispatch(c);', body)
            self.assertLess(body.index('skyline_enter'), body.index('FN_ENTER'))
        finally:
            gen.HOOK_POINTS.discard(self.entry - self.module.base)

    def test_inline_hook_emits_skyline_inline_enter_before_instruction(self):
        import gen
        self.load_words(0xD503201F, 0xD65F03C0)  # nop; ret
        site = self.entry + 4
        gen.INLINE_HOOKS.add(site - self.module.base)
        try:
            body = '\n'.join(self.module.emit_function(self.entry, self.module.hi, {self.entry}, {}, {}))
            self.assertIn(f'skyline_inline_enter(c, 0x{site:x}ull);', body)
            self.assertLess(body.index('skyline_inline_enter'), body.index('return;'))
        finally:
            gen.INLINE_HOOKS.discard(site - self.module.base)

    def test_hook_points_file_roundtrip_separates_direct_and_indirect(self):
        import os, tempfile
        from gen import format_hook_points_file, read_hook_points_file
        text = format_hook_points_file({0x40bc00, 0x1000}, {0x2000, 0x40bc00})
        self.assertIn('1000\n', text)
        self.assertIn('40bc00\n', text)
        self.assertIn('indirect 2000\n', text)
        self.assertNotIn('indirect 40bc00\n', text)
        with tempfile.NamedTemporaryFile('w', delete=False) as tf:
            tf.write(text)
            path = tf.name
        try:
            self.assertEqual(read_hook_points_file(path), {0x1000, 0x40bc00})
        finally:
            os.unlink(path)


if __name__ == '__main__':
    unittest.main()
