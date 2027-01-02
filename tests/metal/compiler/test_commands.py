# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Indirect command buffers: the commands that functions write, and the functions that commands draw with."""
import struct
import unittest

import air
import lab
from test_stages import Target, SIZE

WRITER = '''declare void @air.reset_render_command(ptr addrspace(1), i32)
declare void @air.set_pipeline_state_render_command(ptr addrspace(1), i32, ptr addrspace(1))
declare void @air.set_vertex_buffer_render_command.p1i8(ptr addrspace(1), i32, ptr addrspace(1), i64, i32)
declare void @air.set_fragment_buffer_render_command.p2i8(ptr addrspace(1), i32, ptr addrspace(2), i32)
declare void @air.draw_primitives_render_command(ptr addrspace(1), i32, i32, i32, i32, i32, i32)
declare void @air.draw_indexed_primitives_render_command.p1i16(ptr addrspace(1), i32, i32, i32, ptr addrspace(1), i32, i32, i32)
declare void @air.draw_indexed_primitives_render_command.p1i32(ptr addrspace(1), i32, i32, i32, ptr addrspace(1), i32, i32, i32)
declare void @air.draw_patches_render_command(ptr addrspace(1), i32, i32, i32, i32, ptr addrspace(1), i32, i32, ptr addrspace(1), i32)
declare void @air.draw_indexed_patches_render_command(ptr addrspace(1), i32, i32, i32, i32, ptr addrspace(1), ptr addrspace(1), i32, i32, ptr addrspace(1), i32)
define void @write(ptr addrspace(1) %argument, ptr addrspace(1) %data) {{
%commands = load ptr addrspace(1), ptr addrspace(1) %argument
%type = load i32, ptr addrspace(1) %data
%constant = addrspacecast ptr addrspace(1) %data to ptr addrspace(2)
{body}
ret void
}}
!air.kernel = !{{!0}}
!0 = !{{ptr @write, !{{}}, !{{!{{i32 0, !"air.indirect_buffer", !"air.location_index", i32 0, i32 1, !"air.read_write"}},
!{{i32 1, !"air.buffer", !"air.location_index", i32 1, i32 1, !"air.read_write"}}}}}}
'''
NOTHING = 0x70108000
RESTART, DRAW = (0x409b0181, 0x40930f01, 0x409b1501), 0x70380007


def header(count, stride, copied, work, work_words, vertex=0, fragment=0, kernel=0, threadgroup=0, fragment_table=0, kernel_table=0, strides=0,
           draw=0, patches=0):
    return struct.pack('<16I', count, stride, copied, work, work_words, vertex, fragment, kernel, threadgroup, fragment_table, kernel_table,
                       0, strides, draw, patches, NOTHING)


def layout(vertex, fragment, inherits=False, pipelines=False, strides=False, patches=False):
    table = 24 + 16 * vertex
    work = 0 if inherits else table + 16 * fragment
    own = work + 32 * pipelines
    draw = own + 8 * vertex * strides
    words = (draw - work) // 4 + (66 if patches else 20)
    stride = work + 4 * words + 8
    if inherits: return header(4, stride, 0, work, words, strides=own, draw=draw, patches=patches), stride, draw
    return header(4, stride, 20, work, words, vertex, fragment, fragment_table=table, strides=own, draw=draw, patches=patches), stride, draw


class Written(unittest.TestCase):
    def run_(self, body, data=0, inherits=False, pipelines=False, strides=False, patches=False):
        """The words of the command after the function wrote it: four commands of two vertex buffers and one of the fragment function."""
        header, stride, draw = layout(2, 1, inherits, pipelines, strides, patches)
        self.before = bytes(range(1, 256)) * 10
        commands = lab.Buffer(header + self.before[:4 * stride])
        values, argument = lab.Buffer(struct.pack('<8I', *range(data, data + 8))), lab.Buffer(struct.pack('<Q', commands.address))
        nir, compiled = lab.compile(air.assemble(WRITER.format(body=body)), lab.COMPUTE)
        lab.dispatch(nir, compiled, lab.record(compiled, lab.Heap(), {0: argument.address, 1: values.address}), (1, 1, 1), (1, 1, 1))
        after, expected = commands.bytes(), header + self.before[:4 * stride]
        self.assertEqual(expected[:64 + 2 * stride] + expected[64 + 3 * stride:], after[:64 + 2 * stride] + after[64 + 3 * stride:])
        command, old = after[64 + 2 * stride:64 + 3 * stride], expected[64 + 2 * stride:64 + 3 * stride]
        return command, old, draw, values.address

    def test_reset(self):
        command, old, draw, _ = self.run_('call void @air.reset_render_command(ptr addrspace(1) %commands, i32 2)')
        self.assertEqual(old[:draw] + struct.pack('<20I', *(NOTHING,) * 20) + old[draw + 80:], command)

    def test_pipeline(self):
        """Its eight words lie before the draw, and a reset takes them back. A command that inherits the encoder's keeps to that."""
        choose = 'call void @air.set_pipeline_state_render_command(ptr addrspace(1) %commands, i32 2, ptr addrspace(1) %data)\n'
        for inherits in (False, True):
            command, old, draw, _ = self.run_(choose, 100, inherits, pipelines=True)
            self.assertEqual(old[:draw - 32] + struct.pack('<8I', *range(100, 108)) + old[draw:], command)
            command, old, draw, _ = self.run_(choose + 'call void @air.reset_render_command(ptr addrspace(1) %commands, i32 2)', 100, inherits, pipelines=True)
            skip = struct.pack('<8I', packet7(0x10, 7), 0, 0, *range(103, 108))
            self.assertEqual(old[:draw - 32] + skip + struct.pack('<20I', *(NOTHING,) * 20) + old[draw + 80:], command)
            command, old, _, _ = self.run_(choose, 100, inherits)
            self.assertEqual(old, command)

    def test_copy(self):
        """All but the addresses of its tables. In place of the pipeline that the CPU chose, whose address is there, come its packets."""
        source = WRITER.replace('define void', 'declare void @air.copy_render_command(ptr addrspace(1), i32, ptr addrspace(1), i32)\ndefine void')
        source = source.format(body='call void @air.copy_render_command(ptr addrspace(1) %commands, i32 2, ptr addrspace(1) %commands, i32 0)')
        nir, compiled = lab.compile(air.assemble(source), lab.COMPUTE)
        self.assertTrue(compiled.copiesDraws)
        chosen = lab.Buffer(struct.pack('<8I', *range(8)))
        for inherits, pipelines, strides, patches in ((True, False, False, False), (False, True, True, True), (True, True, False, False)):
            head, stride, draw = layout(2, 1, inherits, pipelines, strides, patches)
            work = struct.unpack_from('<I', head, 12)[0]
            for offered in (None, 0, chosen.address):
                old = bytearray((bytes(range(1, 256)) * 10)[:4 * stride])
                if offered is not None: struct.pack_into('<IQ', old, work, packet7(0x10, 7), offered)
                commands = lab.Buffer(head + old)
                argument = lab.Buffer(struct.pack('<Q', commands.address))
                lab.dispatch(nir, compiled, lab.record(compiled, lab.Heap(), {0: argument.address, 1: argument.address}), (1, 1, 1), (1, 1, 1))
                copy = bytearray(old[:stride])
                if offered and pipelines: copy[work:work + 32] = chosen.bytes()
                if not inherits: copy[:20] = old[2 * stride:2 * stride + 20]
                self.assertEqual(bytes(head + old[:2 * stride] + copy + old[3 * stride:]), commands.bytes())
        refused = source.replace('air.kernel', 'air.vertex')
        with self.assertRaisesRegex(lab.Refused, 'is not in a kernel'): lab.compile(air.assemble(refused), lab.VERTEX)

    def test_buffers(self):
        command, old, _, address = self.run_('''call void @air.set_vertex_buffer_render_command.p1i8(ptr addrspace(1) %commands, i32 2, ptr addrspace(1) %data, i64 -1, i32 1)
call void @air.set_vertex_buffer_render_command.p1i8(ptr addrspace(1) %commands, i32 2, ptr addrspace(1) null, i64 -1, i32 0)
call void @air.set_vertex_buffer_render_command.p1i8(ptr addrspace(1) %commands, i32 2, ptr addrspace(1) %data, i64 -1, i32 2)
call void @air.set_fragment_buffer_render_command.p2i8(ptr addrspace(1) %commands, i32 2, ptr addrspace(2) %constant, i32 0)
call void @air.set_fragment_buffer_render_command.p2i8(ptr addrspace(1) %commands, i32 2, ptr addrspace(2) %constant, i32 1)''')
        expected = bytearray(old)
        struct.pack_into('<QI', expected, 24, 0, 0)
        struct.pack_into('<QI', expected, 40, address, 0xffffffff)
        struct.pack_into('<Q', expected, 56, address)
        self.assertEqual(bytes(expected), command)

    def test_strides(self):
        """Of both vertex buffers behind the pipeline: a register's packet or nothing, in commands that may set them."""
        both = '''call void @air.set_vertex_buffer_render_command.p1i8(ptr addrspace(1) %commands, i32 2, ptr addrspace(1) %data, i64 24, i32 {})
call void @air.set_vertex_buffer_render_command.p1i8(ptr addrspace(1) %commands, i32 2, ptr addrspace(1) %data, i64 -1, i32 {})
'''
        reset = 'call void @air.reset_render_command(ptr addrspace(1) %commands, i32 2)'
        for given in (0, 1):
            command, old, draw, _ = self.run_(both.format(given, 1 - given), pipelines=True, strides=True)
            entries = [(NOTHING, NOTHING)] * 2
            entries[given] = packet4(0xa013 + 4 * given, 1), 24
            self.assertEqual(old[72:draw - 16] + struct.pack('<4I', *entries[0], *entries[1]) + old[draw:], command[72:])
            command, old, draw, _ = self.run_(both.format(given, 1 - given) + reset, pipelines=True, strides=True)
            self.assertEqual(struct.pack('<24I', *(NOTHING,) * 24) + old[draw + 80:], command[draw - 16:])
            command, old, draw, _ = self.run_(both.format(given, 1 - given), pipelines=True)
            self.assertEqual(old[56:], command[56:])

    def test_draw(self):
        for inherits, pipelines in ((False, False), (True, False), (False, True)):
            for number, hardware in enumerate((9, 2, 3, 4, 6)):
                command, old, draw, _ = self.run_('call void @air.draw_primitives_render_command(ptr addrspace(1) %commands, i32 2, i32 %type, i32 5, i32 7, i32 11, i32 13)', number, inherits, pipelines)
                words = struct.unpack_from('<20I', command, draw)
                self.assertEqual((0, 0, 5, 13, 5, 13), tuple(words[i] for i in (1, 3, 7, 8, 10, 11)))
                self.assertEqual((0x70388003, 1 << 8 | 2 << 6 | hardware, 11, 7, 0x70108003), words[12:17])
                self.assertEqual((old[:draw], old[draw + 80:]), (command[:draw], command[draw + 80:]))

    def test_indexed_draw(self):
        for bits, size, most in ((16, 1, 0xffff), (32, 2, 0xffffffff)):
            for number, restarts in enumerate((0, 0, 1, 0, 1)):
                command, _, draw, address = self.run_(f'''%at = getelementptr i{bits}, ptr addrspace(1) %data, i64 1
call void @air.draw_indexed_primitives_render_command.p1i{bits}(ptr addrspace(1) %commands, i32 2, i32 %type, i32 7, ptr addrspace(1) %at, i32 11, i32 -5, i32 13)''', number)
                words = struct.unpack_from('<20I', command, draw)
                self.assertEqual((restarts, restarts, most, 2**32 - 5, 13, 2**32 - 5, 13), tuple(words[i] for i in (1, 3, 5, 7, 8, 10, 11)))
                at = address + bits // 8
                self.assertEqual((0x70380007, 1 << 8 | size << 10 | (9, 2, 3, 4, 6)[number], 11, 7, 0, at & 0xffffffff, at >> 32, 7), words[12:20])

    def test_patches(self):
        """Constants and then a draw of triangles and one of quads, each behind its condition. A command without room for them is left as it is."""
        listed = ('call void @air.draw_{}patches_render_command(ptr addrspace(1) %commands, i32 2, i32 4, i32 3, i32 5, ptr addrspace(1) {}, '
                  'i32 7, i32 9, ptr addrspace(1) %data, i32 24)')
        points = '%points = getelementptr i16, ptr addrspace(1) %data, i64 5\n'
        halves = lambda address: (address & 0xffffffff, address >> 32)
        for call, names, controls in ((listed.format('', 'null'), False, False), (listed.format('', '%data'), True, False),
                                      (points + listed.format('indexed_', '%data, ptr addrspace(1) %points'), True, True)):
            command, old, draw, address = self.run_(call, patches=True)
            words = struct.unpack_from('<66I', command, draw)
            constants = *halves(address), *halves(address + 10 if controls else 0), 24, 0
            # A735 shared graphics constants start at 0xab40. Patch data begins at byte 40.
            self.assertEqual((packet4(0xab40 + 40 // 4, 6),) + constants + (NOTHING,) * 13, words[:20])
            for at, bit, domain in ((20, 10, 1), (43, 11, 0)):
                self.assertEqual((packet7(0x47, 2), 1 << 28 | 1 << 23 | bit << 18, 20), words[at:at + 3])
                one, first = words[at + 3:at + 23], 0 if names else 3
                self.assertEqual((0, 0, first, 9, first, 9), tuple(one[i] for i in (1, 3, 7, 8, 10, 11)))
                initiator = 1 << 17 | domain << 12 | 1 << 8 | 32
                if names: self.assertEqual((0x70380007, initiator | 2 << 10, 7, 5, 0, *halves(address + 12), 5), one[12:20])
                else: self.assertEqual((0x70388003, initiator | 2 << 6, 7, 5, 0x70108003), one[12:17])
            self.assertEqual((old[:draw], old[draw + 264:]), (command[:draw], command[draw + 264:]))
            command, old, _, _ = self.run_(call)
            self.assertEqual(old, command)
        command, old, draw, _ = self.run_('call void @air.reset_render_command(ptr addrspace(1) %commands, i32 2)', patches=True)
        words = struct.unpack_from('<66I', command, draw)
        self.assertEqual((NOTHING,) * 20 + (packet7(0x10, 45),), words[:21])
        self.assertEqual((old[:draw], old[draw + 84:]), (command[:draw], command[draw + 84:]))


DISPATCH_WRITER = '''declare void @air.reset_compute_command(ptr addrspace(1), i32)
declare void @air.set_pipeline_state_compute_command(ptr addrspace(1), i32, ptr addrspace(1))
declare void @air.set_kernel_buffer_compute_command.p1i8(ptr addrspace(1), i32, ptr addrspace(1), i64, i32)
declare void @air.set_threadgroup_memory_length_compute_command(ptr addrspace(1), i32, i32, i32)
declare void @air.set_barrier_compute_command(ptr addrspace(1), i32)
declare void @air.clear_barrier_compute_command(ptr addrspace(1), i32)
declare void @air.set_stage_in_region_compute_command(ptr addrspace(1), i32, <3 x i32>, <3 x i32>)
declare void @air.concurrent_dispatch_threadgroups_compute_command(ptr addrspace(1), i32, <3 x i32>, <3 x i32>)
declare void @air.concurrent_dispatch_threads_compute_command(ptr addrspace(1), i32, <3 x i32>, <3 x i32>)
declare i32 @air.get_size_command_buffer(ptr addrspace(1))
declare void @air.copy_compute_command(ptr addrspace(1), i32, ptr addrspace(1), i32)
''' + WRITER[WRITER.index('define'):]


def packet4(register, count):
    return 4 << 28 | (register.bit_count() + 1 & 1) << 27 | register << 8 | (count.bit_count() + 1 & 1) << 7 | count


def packet7(opcode, count):
    return 7 << 28 | (opcode.bit_count() + 1 & 1) << 23 | opcode << 16 | (count.bit_count() + 1 & 1) << 15 | count


def three(*numbers):
    return '<3 x i32> <' + ', '.join(f'i32 {n}' for n in numbers) + '>'


class WrittenDispatches(unittest.TestCase):
    """A command's words: 0 constants, 5 barrier, 8 pipeline, 12 memory register, 14 dispatch, 29 what follows, 30 its grid: threads, origin and
    size of the region, size and number of threadgroups, bytes bound, pipeline's memory; 47 the lengths and then the table of buffers."""
    LENGTHS, BUFFERS = 2, 3
    TABLE = 52                                         # with one word left over, in sixteens of bytes

    def run_(self, *calls, empty=True, data=b''):
        """The words before and after the function wrote command 2 of 4."""
        stride = 4 * self.TABLE + 16 * self.BUFFERS
        head = header(4, stride, 20, 20, (4 * self.TABLE - 20) // 4, kernel=self.BUFFERS, threadgroup=self.LENGTHS, kernel_table=4 * self.TABLE)
        old = bytes(4 * stride) if empty else (bytes(range(1, 256)) * 8)[:4 * stride]
        commands, values = lab.Buffer(head + old), lab.Buffer(data.ljust(32, b'\0'))
        argument = lab.Buffer(struct.pack('<Q', commands.address))
        nir, compiled = lab.compile(air.assemble(DISPATCH_WRITER.format(body='\n'.join(calls))), lab.COMPUTE)
        lab.dispatch(nir, compiled, lab.record(compiled, lab.Heap(), {0: argument.address, 1: values.address}), (1, 1, 1), (1, 1, 1))
        after = commands.bytes()
        self.assertEqual((head + old[:2 * stride], old[3 * stride:]), (after[:64 + 2 * stride], after[64 + 3 * stride:]))
        return (struct.unpack(f'<{stride // 4}I', x) for x in (old[2 * stride:3 * stride], after[64 + 2 * stride:64 + 3 * stride]))

    @staticmethod
    def call(name, *arguments, overload=''):
        return f'call void @air.{name}_compute_command{overload}(' + ', '.join(('ptr addrspace(1) %commands', 'i32 2', *arguments)) + ')'

    def pipeline(self):
        return self.call('set_pipeline_state', 'ptr addrspace(1) %data')

    def length(self, bytes_, index):
        return self.call('set_threadgroup_memory_length', f'i32 {bytes_}', f'i32 {index}')

    def test_reset(self):
        old, new = self.run_(self.call('reset'), empty=False)
        self.assertEqual(old[:5] + (NOTHING,) * 24 + old[29:30] + (0,) * 19 + old[49:], new)

    def test_buffers(self):
        old, new = self.run_(*(self.call('set_kernel_buffer', 'ptr addrspace(1) %data', 'i64 12', f'i32 {n}', overload='.p1i8') for n in (2, 3)),
                             empty=False)
        address = new[self.TABLE + 8:self.TABLE + 10]
        self.assertNotEqual((0, 0), address)
        self.assertEqual(old[:self.TABLE + 8] + address + (12,) + old[self.TABLE + 11:], new)

    def test_barrier(self):
        waits = (packet7(0x26, 0), packet7(0x3a, 0), packet7(0x13, 0))
        for calls, expected in (('set_barrier',), waits), (('set_barrier', 'clear_barrier'), (NOTHING,) * 3):
            old, new = self.run_(*map(self.call, calls), empty=False)
            self.assertEqual(old[:5] + expected + old[8:], new)

    def test_region(self):
        old, new = self.run_(self.call('set_stage_in_region', three(1, 2, 3), three(4, 5, 6)), empty=False)
        self.assertEqual(old[:33] + (1, 2, 3, 4, 5, 6) + old[39:], new)

    def test_pipeline_and_threadgroup_memory_in_any_order(self):
        """A pipeline that declares 1008 bytes itself, for commands with buffers of 100 and 3000: 4 KB and a bit, and the register says how many
        after the first."""
        jump, memory = (packet7(0x3f, 3), 0x11223340, 0x55, 99), 1 | 2 << 5 | 63 << 7
        data = struct.pack('<5I', *jump, memory)
        orders = ((self.pipeline(), self.length(100, 1), self.length(3000, 0)), (self.length(3000, 0), self.length(100, 1), self.pipeline()),
                  (self.length(9, 0), self.pipeline(), self.length(100, 1), self.length(3000, 0), self.length(5, 2)))
        for calls in orders:
            _, new = self.run_(*calls, data=data)
            self.assertEqual((*jump, packet4(0xa9b1, 1), 2 << 5 | 4), new[8:14])
            self.assertEqual((3008 + 112, memory, 3000, 100), new[45:49])
        # Without a pipeline of its own the command leaves the register alone.
        _, new = self.run_(self.length(100, 1))
        self.assertEqual((0, 0, 0, 0, NOTHING, NOTHING), new[8:14])
        # The least is 2 KB.
        _, new = self.run_(self.pipeline(), data=struct.pack('<5I', *jump, 1))
        self.assertEqual(1, new[13])

    def check(self, call, threads, size, groups):
        old, new = self.run_(call, empty=False)
        field = [n - 1 for n in size]
        last = [(t - 1) % s for t, s in zip(threads, size)]
        words = (packet4(0xa9d4, 7), 3 | field[0] << 2 | field[1] << 12 | field[2] << 22, threads[0], 0, threads[1], 0, threads[2], 0,
                 packet4(0xa9df, 1), last[0] << 2 | last[1] << 12 | last[2] << 22, packet7(0x33, 4), 0, *groups)
        self.assertEqual(old[:14] + words + old[29:30] + threads + old[33:39] + size + groups + old[45:], new)

    def test_dispatches(self):
        self.check(self.call('concurrent_dispatch_threadgroups', three(5, 6, 7), three(16, 4, 2)), (80, 24, 14), (16, 4, 2), (5, 6, 7))
        self.check(self.call('concurrent_dispatch_threads', three(81, 24, 1), three(16, 5, 2)), (81, 24, 1), (16, 5, 2), (6, 5, 1))
        self.check(self.call('concurrent_dispatch_threads', three(1024, 1, 1), three(1024, 1, 1)), (1024, 1, 1), (1024, 1, 1), (1, 1, 1))
        for none in (three(0, 1, 1), three(1, 0, 1), three(1, 1, 0)):
            _, new = self.run_(self.call('concurrent_dispatch_threads', none, three(8, 1, 1)), empty=False)
            self.assertEqual((NOTHING,) * 15, new[14:29])

    def test_copy(self):
        copy = 'call void @air.copy_compute_command(ptr addrspace(1) %commands, i32 2, ptr addrspace(1) %commands, i32 1)'
        stride = 4 * self.TABLE + 16 * self.BUFFERS
        old, new = self.run_(copy, empty=False)
        source = struct.unpack(f'<{stride // 4}I', (bytes(range(1, 256)) * 8)[stride:2 * stride])
        self.assertEqual(old[:5] + source[5:], new)

    def test_the_number_of_commands(self):
        _, new = self.run_('%n = call i32 @air.get_size_command_buffer(ptr addrspace(1) %commands)',
                           '%many = insertelement <3 x i32> zeroinitializer, i32 %n, i32 1',
                           self.call('set_stage_in_region', three(0, 0, 0), '<3 x i32> %many'))
        self.assertEqual((0, 4, 0), new[36:39])


class DispatchedWith(unittest.TestCase):
    def test_a_kernel_finds_its_dispatch_in_the_command(self):
        """7 by 3 threads by 4 by 2: all that a kernel can ask about them, its buffers, and threadgroup memory behind its own."""
        names = ('threads_per_grid', 'threadgroups_per_grid', 'dispatch_threads_per_threadgroup', 'stage_in_grid_origin', 'stage_in_grid_size')
        body = 'store <3 x i32> %at, ptr addrspace(1) %b5\n'
        body += ''.join(f'store <3 x i32> %v{n}, ptr addrspace(1) %b{n}\n' for n in range(5)) + """%x = extractelement <3 x i32> %in, i32 0
%y = extractelement <3 x i32> %in, i32 1
%row = mul i32 %y, 4
%n = add i32 %row, %x
%own = getelementptr [5 x i32], ptr addrspace(3) @own, i32 0, i32 1
store i32 55, ptr addrspace(3) %own
%lo = ptrtoint ptr addrspace(3) %low to i32
%hi = ptrtoint ptr addrspace(3) %high to i32
%places = insertelement <2 x i32> undef, i32 %lo, i32 0
%both = insertelement <2 x i32> %places, i32 %hi, i32 1
%kept = load i32, ptr addrspace(3) %own
%good = icmp eq i32 %kept, 55
%shown = select i1 %good, <2 x i32> %both, <2 x i32> zeroinitializer
store <2 x i32> %shown, ptr addrspace(1) %b6
"""
        parameters = [f'ptr addrspace(1) %b{n}' for n in range(7)] + ['<3 x i32> %at', '<3 x i32> %in']
        parameters += ['ptr addrspace(3) %low', 'ptr addrspace(3) %high'] + [f'<3 x i32> %v{n}' for n in range(5)]
        items = [f'!{{i32 {n}, !"air.buffer", !"air.location_index", i32 {2 * n}, i32 1, !"air.read_write"}}' for n in range(7)]
        items += ['!{i32 7, !"air.thread_position_in_grid"}', '!{i32 8, !"air.thread_position_in_threadgroup"}']
        items += [f'!{{i32 {9 + n}, !"air.buffer", !"air.location_index", i32 {index}, i32 1, !"air.read_write"}}' for n, index in enumerate((1, 3))]
        items += [f'!{{i32 {11 + n}, !"air.{name}"}}' for n, name in enumerate(names)]
        source = f'@own = internal addrspace(3) global [5 x i32] undef\ndefine void @test({", ".join(parameters)}) {{\n{body}ret void\n}}\n'
        source += f'!air.kernel = !{{!0}}\n!0 = !{{ptr @test, !{{}}, !{{{", ".join(items)}}}}}\n'
        nir, compiled = lab.compile(air.assemble(source), lab.COMPUTE, takes_commands=True)
        self.assertEqual(32, compiled.threadgroupBytes)
        self.assertTrue(compiled.codeBytes[0] and compiled.codeBytes[1])
        out = [lab.Buffer(bytes(16)) for _ in range(7)]
        table = lab.Buffer(b''.join(struct.pack('<4Q', o.address, 0, 0, 0) for o in out))
        grid = lab.Buffer(struct.pack('<17I4I', 7, 3, 1, 1, 2, 3, 4, 5, 6, 4, 2, 1, 2, 2, 1, 0, 0, 20, 100, 1, 64))
        lab.dispatch(nir, compiled, (lab.Buffer(bytes(8)), 512), (1, 1, 1), (4, 2, 1), more=(grid.address, table.address))
        found = [struct.unpack_from('<3I', o.bytes()) for o in out[:5]]
        self.assertEqual([(7, 3, 1), (2, 2, 1), (4, 2, 1), (1, 2, 3), (4, 5, 6)], found)
        self.assertEqual((32 + 32, 32 + 32 + 112 + 16), struct.unpack_from('<2I', out[6].bytes()))

    def test_a_kernel_finds_the_strides_of_buffers(self):
        """With the addresses in its record, or in the table beside them."""
        parameters = 'ptr addrspace(1) %out, ptr addrspace(1) %in, i32 %one, i32 %other'
        items = '!{i32 0, !"air.buffer", !"air.location_index", i32 1, i32 1, !"air.read_write"}, ' \
            '!{i32 1, !"air.buffer", !"air.location_index", i32 4, i32 1, !"air.read"}, ' \
            '!{i32 2, !"air.buffer_stride", !"air.location_index", i32 4, i32 1}, !{i32 3, !"air.buffer_stride", !"air.location_index", i32 1, i32 1}'
        body = '''%a = load i32, ptr addrspace(1) %in
%b = insertelement <3 x i32> undef, i32 %a, i32 0
%c = insertelement <3 x i32> %b, i32 %one, i32 1
%d = insertelement <3 x i32> %c, i32 %other, i32 2
store <3 x i32> %d, ptr addrspace(1) %out
'''
        source = f'define void @test({parameters}) {{\n{body}ret void\n}}\n!air.kernel = !{{!0}}\n!0 = !{{ptr @test, !{{}}, !{{{items}}}}}\n'
        out, given = lab.Buffer(bytes(16)), lab.Buffer(struct.pack('<I', 77))
        for apart in (False, True):
            nir, compiled = lab.compile(air.assemble(source), lab.COMPUTE, takes_commands=apart)
            self.assertEqual(1 << 4 | 1 << 1, compiled.arguments.strides)
            table = lab.Buffer(struct.pack('<10Q', 0, 0, out.address, 20, 0, 0, 0, 0, given.address, 44))
            grid = lab.Buffer(struct.pack('<17I4I', *(1,) * 17, 0, 0, 0, 0))
            arguments = lab.record(compiled, lab.Heap(), {1: out.address, 4: given.address}, strides={1: 20, 4: 44})
            lab.dispatch(nir, compiled, arguments, (1, 1, 1), (1, 1, 1), more=(grid.address, table.address) if apart else ())
            self.assertEqual((77, 44, 20), struct.unpack_from('<3I', out.bytes()))
            lab.c.memset(out.address, 0, 16)


VERTEX = '''define <{ <4 x float>, i32 }> @corners(i32 %id, i32 %instance, i32 %first, i32 %base, ptr addrspace(2) %places, ptr addrspace(1) %seen) {
%at = getelementptr <2 x float>, ptr addrspace(2) %places, i32 %id
%place = load <2 x float>, ptr addrspace(2) %at
%p = shufflevector <2 x float> %place, <2 x float> <float 0.0, float 1.0>, <4 x i32> <i32 0, i32 1, i32 2, i32 3>
%a = mul i32 %instance, 10000
%b = mul i32 %first, 100
%c = add i32 %a, %b
%d = add i32 %c, %base
store i32 %d, ptr addrspace(1) %seen
%r0 = insertvalue <{ <4 x float>, i32 }> undef, <4 x float> %p, 0
%r1 = insertvalue <{ <4 x float>, i32 }> %r0, i32 %d, 1
ret <{ <4 x float>, i32 }> %r1
}
!air.vertex = !{!0}
!0 = !{ptr @corners, !{!{!"air.position"}, !{!"air.vertex_output", !"tag", !"air.location", i32 0}}, !{!{i32 0, !"air.vertex_id"}, !{i32 1, !"air.instance_id"},
!{i32 2, !"air.base_vertex"}, !{i32 3, !"air.base_instance"}, !{i32 4, !"air.buffer", !"air.location_index", i32 2, i32 1, !"air.read"},
!{i32 5, !"air.buffer", !"air.location_index", i32 0, i32 1, !"air.read_write"}}}
'''
FRAGMENT = '''define <4 x float> @shade(i32 %tag, ptr addrspace(2) %colour) {
%c = load <4 x float>, ptr addrspace(2) %colour
%t = sitofp i32 %tag to float
%r = insertelement <4 x float> %c, float %t, i32 0
ret <4 x float> %r
}
!air.fragment = !{!0}
!0 = !{ptr @shade, !{!{!"air.render_target", i32 0, i32 0}}, !{!{i32 0, !"air.fragment_input", !"tag", !"air.flat", !"air.location", i32 0},
!{i32 1, !"air.buffer", !"air.location_index", i32 1, i32 1, !"air.read"}}}
'''


class DrawnWith(unittest.TestCase):
    def test_buffers_and_numbers_are_the_commands(self):
        heap = lab.Heap()
        target = Target(heap)
        shade, shade_header = lab.compile(air.assemble(FRAGMENT), lab.FRAGMENT, takes_commands=True)
        vertex, vertex_header = lab.compile(air.assemble(VERTEX), lab.VERTEX, varyings=shade_header.varyings, takes_commands=True)
        self.assertEqual((0, 0), (len(lab.record(vertex_header, heap)[0].bytes()) - 8, len(lab.record(shade_header, heap)[0].bytes()) - 8))
        places, seen, colour = lab.Buffer(struct.pack('<6f', -1, -1, 3, -1, -1, 3)), lab.Buffer(bytes(4)), lab.Buffer(struct.pack('<4f', 0, 2, 3, 4))
        vertices = lab.Buffer(struct.pack('<QQQQQQ', seen.address, 0, 0, 0, places.address, 0))
        fragments = lab.Buffer(struct.pack('<QQQ', 0, 0, colour.address))
        d = lab.Draw(vertices=3, instances=1, topology=3, width=SIZE, height=SIZE, layers=1, samples=1, depth=-1)
        d.colours[:] = [target.slot] + [-1] * 7
        d.constants[:] = [0, 0, fragments.address, vertices.address, 7 | 3 << 32, 0, 0, 0]
        lab.gpu().gpu_draw(vertex, len(vertex), shade, len(shade), d)
        # The instance is the hardware's, which counts from the base that a command's packets tell it. This draw has none.
        self.assertEqual({(703.0, 2.0, 3.0, 4.0)}, set(target.pixels()))
        self.assertEqual(703, struct.unpack('<I', seen.bytes())[0])


if __name__ == "__main__":
    unittest.main()
