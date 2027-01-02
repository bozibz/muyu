# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Memory reached by other types than its own: what clears, moves and pointers make of it."""
import struct
import unittest

import air
import lab

DECLARATIONS = ''.join(f'declare void @llvm.memset.p{n}.i64(ptr addrspace({n}), i8, i64, i1)\n' for n in (0, 1, 3)) + ''.join(
    f'declare void @llvm.{name}.p{to}.p{of}.i64(ptr addrspace({to}), ptr addrspace({of}), i64, i1)\n' for name in ('memcpy', 'memmove') for to, of in ((0, 0), (1, 1)))
MEMSET, MOVE = 'call void @llvm.memset.p{0}.i64(ptr addrspace({0}) align {1} {2}, i8 {3}, i64 {4}, i1 false)\n', 'call void @llvm.{0}.p{1}.p{1}.i64(ptr addrspace({1}) align {2} {3}, ptr addrspace({1}) align {2} {4}, i64 {5}, i1 false)\n'


def compile(body, declarations=''):
    return lab.compile(air.assemble(f'''{DECLARATIONS}{declarations}
define void @test(ptr addrspace(1) %b) {{
{body}ret void
}}
!air.kernel = !{{!0}}
!0 = !{{ptr @test, !{{}}, !{{!{{i32 0, !"air.buffer", !"air.location_index", i32 0, i32 1, !"air.read_write"}}}}}}
'''), lab.COMPUTE)


def run(body, words, declarations='', at=0):
    """What one thread makes of a buffer that holds these words, with %b the word it is bound at."""
    nir, header = compile(body, declarations)
    memory = lab.Buffer(struct.pack(f'<{len(words)}i', *words))
    lab.dispatch(nir, header, lab.record(header, lab.Heap(), {0: memory.address + 4 * at}), (1, 1, 1), (1, 1, 1))
    return list(struct.unpack(f'<{len(words)}i', memory.bytes()))


def private(whole, body, words):
    """The same of a private variable %x of that type, as large as the buffer."""
    each = ''.join(f'%o{n} = getelementptr i32, ptr addrspace(1) %b, i64 {n}\n%q{n} = getelementptr i32, ptr %x, i64 {n}\n' for n in range(words))
    fill = ''.join(f'%v{n} = load i32, ptr addrspace(1) %o{n}\nstore i32 %v{n}, ptr %q{n}\n' for n in range(words))
    return f'%x = alloca {whole}, align 16\n{each}{fill}{body}' + ''.join(f'%w{n} = load i32, ptr %q{n}\nstore i32 %w{n}, ptr addrspace(1) %o{n}\n' for n in range(words))


class Clears(unittest.TestCase):
    def test_from_inside_a_variable(self):
        words = list(range(1, 17))
        for whole, start, size, first in (
                ('[16 x i32]', 'getelementptr [16 x i32], ptr %x, i64 0, i64 1', 60, 1), ('[16 x i32]', 'getelementptr i8, ptr %x, i64 8', 20, 2),
                ('[16 x i32]', 'getelementptr i32, ptr %q6, i64 -2', 12, 4), ('[16 x i32]', 'getelementptr [16 x i32], ptr %x, i32 0, i32 %v2', 8, 3),
                ('{ <4 x i32>, <4 x i32>, [2 x <4 x i32>] }', 'getelementptr { <4 x i32>, <4 x i32>, [2 x <4 x i32>] }, ptr %x, i32 0, i32 1', 32, 4),
                ('[4 x <4 x float>]', 'getelementptr [4 x <4 x float>], ptr %x, i32 0, i32 1, i32 2', 24, 6)):
            with self.subTest(f'{start}, {size} bytes'):
                got = run(private(whole, f'%p = {start}\n' + MEMSET.format(0, 4, '%p', 0, size), 16), words)
                self.assertEqual([0 if first <= n < first + size // 4 else w for n, w in enumerate(words)], got)

    def test_of_much_memory(self):
        """A loop: the back end's time grows with the square of the instructions."""
        self.assertLess(len(compile(MEMSET.format(1, 4, '%b', 0, 1 << 15))[0]), 1 << 14)
        words = list(range(1, 301))
        for size in (256, 1000, 1028):
            for byte in (0, 0x5a):
                with self.subTest(f'{size} bytes of {byte}'):
                    want = [0x01010101 * byte] * (size // 4) + words[size // 4:]
                    self.assertEqual(want, run(MEMSET.format(1, 4, '%b', byte, size), words))
                    self.assertEqual(want, run(private('[300 x i32]', MEMSET.format(0, 4, '%x', byte, size), 300), words))

    def test_of_padding_byte_by_byte_cost_nothing(self):
        """How Metal's front end writes the initializer of a structure with padding: a loop with a pointer for its counter."""
        loop = '''%begin = getelementptr { i32, [12 x i8], <4 x i32> }, ptr %x, i32 0, i32 1, i32 0
%end = getelementptr i8, ptr %begin, i64 12
br label %each
each:
%at = phi ptr [ %begin, %0 ], [ %next, %each ]
store i8 0, ptr %at
%next = getelementptr i8, ptr %at, i64 1
%done = icmp eq ptr %next, %end
br i1 %done, label %after, label %each
after:
'''
        body = '''%x = alloca {{ i32, [12 x i8], <4 x i32> }}, align 16
{}%o = getelementptr i32, ptr addrspace(1) %b, i64 4
%v = load <4 x i32>, ptr addrspace(1) %o
%p = getelementptr {{ i32, [12 x i8], <4 x i32> }}, ptr %x, i32 0, i32 2
store <4 x i32> %v, ptr %p
%i = load i32, ptr addrspace(1) %b
store i32 %i, ptr %x
%m = load i32, ptr %x
%w = load <4 x i32>, ptr %p
%n = insertelement <4 x i32> %w, i32 %m, i32 0
store <4 x i32> %n, ptr addrspace(1) %b
'''
        self.assertEqual(*(list(compile(body.format(clear))[1].codeBytes) for clear in ('', loop)))
        self.assertEqual([1, 6, 7, 8, 5, 6, 7, 8], run(body.format(loop), list(range(1, 9))))


class Moves(unittest.TestCase):
    def test_onto_themselves(self):
        for count in (9, 300):
            words = list(range(1, count + 1))
            for to, of in ((1, 0), (0, 1), (5, 0), (0, 5)):
                size = 4 * (count - max(to, of))
                want = list(words)
                want[to:to + size // 4] = words[of:of + size // 4]
                pointers = f'%to = getelementptr i32, ptr addrspace(%) %, i64 {to}\n%of = getelementptr i32, ptr addrspace(%) %, i64 {of}\n'
                with self.subTest(f'{size} bytes from {of} to {to}'):
                    move = pointers.replace('addrspace(%) %', 'addrspace(1) %b') + MOVE.format('memmove', 1, 4, '%to', '%of', size)
                    self.assertEqual(want, run(move, words))
                    if count < 100:
                        move = pointers.replace('addrspace(%) %', '%x') + MOVE.format('memmove', 0, 4, '%to', '%of', size)
                        self.assertEqual(want, run(private(f'[{count} x i32]', move, count), words))

    def test_of_much_memory(self):
        source = '%of = getelementptr i32, ptr addrspace(1) %b, i64 300\n' + MOVE.format('memcpy', 1, 4, '%b', '%of', '{}')
        self.assertLess(len(compile(source.format(1 << 15))[0]), 1 << 14)
        words = list(range(600))
        self.assertEqual(words[300:557] + words[257:], run(source.format(4 * 257), words))

    def test_as_much_as_the_program_says(self):
        """The buffer's first word is the size in bytes, which need not end with a word."""
        size = '%w = load i32, ptr addrspace(1) %b\n%size = zext i32 %w to i64\n'
        for name, to, of in (('memcpy', 4, 40), ('memmove', 4, 5), ('memmove', 5, 4)):
            pointers = f'%to = getelementptr i8, ptr addrspace(1) %b, i64 {to}\n%of = getelementptr i8, ptr addrspace(1) %b, i64 {of}\n'
            for count in (0, 1, 7, 32):
                with self.subTest(f'{name} of {count} bytes from {of} to {to}'):
                    held = struct.pack('<i', count) + bytes(range(4, 80))
                    want = bytearray(held)
                    want[to:to + count] = held[of:of + count]
                    words = run(size + pointers + MOVE.format(name, 1, 1, '%to', '%of', '%size'), list(struct.unpack('<20i', held)))
                    self.assertEqual(bytes(want), struct.pack('<20i', *words))


class Accesses(unittest.TestCase):
    """The loads and stores that Apple's own libraries ask of the GPU."""

    def test_elements_that_are_left_out(self):
        """llvm.agx3.load.with.emask and store.with.emask: a thread for every mask, of which the empty one has no memory."""
        for element, lanes in (('i8', 4), ('i16', 4), ('i32', 4), ('i32', 1)):
            with self.subTest(element=element, lanes=lanes):
                vector, name, full = f'<{lanes} x {element}>', f'emask.global.v{lanes}{element}', (1 << lanes) - 1
                text = air.kernel(f'''%mask = trunc i32 %i to i16
%none = icmp eq i32 %i, 0
%from = select i1 %none, ptr addrspace(1) null, ptr addrspace(1) %p0
%to = select i1 %none, ptr addrspace(1) null, ptr addrspace(1) %p1
%x = call {vector} @llvm.agx3.load.with.{name}(ptr addrspace(1) %from, i16 %mask, i16 {full}, i16 {air.stride(element)})
call void @llvm.agx3.store.with.{name}(ptr addrspace(1) %to, {vector} %x0, i16 %mask, i16 {full}, i16 {air.stride(element)})
store {vector} %x, ptr addrspace(1) %p2''', [vector] * 3, [], f'''declare {vector} @llvm.agx3.load.with.{name}(ptr addrspace(1), i16, i16, i16)
declare void @llvm.agx3.store.with.{name}(ptr addrspace(1), {vector}, i16, i16, i16)
''')
                given = list(range(1, (full + 1) * lanes + 1))
                nir, header = lab.compile(air.assemble(text), lab.COMPUTE)
                source, kept, read = (lab.Buffer(air.pack(element, x)) for x in (given, [77] * len(given), [77] * len(given)))
                lab.dispatch(nir, header, lab.record(header, lab.Heap(), {0: source.address, 1: kept.address, 2: read.address}), (1, 1, 1), (full + 1, 1, 1))
                there = [mask >> n & 1 for mask in range(full + 1) for n in range(lanes)]
                self.assertEqual([x * t for x, t in zip(given, there)], air.unpack(element, read.bytes()))
                self.assertEqual([x if t else 77 for x, t in zip(given, there)], air.unpack(element, kept.bytes()))


    def test_a_hint_to_the_caches(self):
        name = '@llvm.agx2.device.load.cachectl.v4i16'
        body = f'''%at = getelementptr i16, ptr addrspace(1) %b, i64 3
%x = call <4 x i16> {name}(ptr addrspace(1) %at, i16 19, i1 false)
store <4 x i16> %x, ptr addrspace(1) %b, align 2
'''
        self.assertEqual([4 | 5 << 16, 6 | 7 << 16, 5 | 6 << 16, 7 | 8 << 16], run(body, [n | n + 1 << 16 for n in (1, 3, 5, 7)], f'declare <4 x i16> {name}(ptr addrspace(1), i16, i1)\n'))


class Pointers(unittest.TestCase):
    def test_past_the_end_of_a_vector(self):
        """OpenGL's shaders name every float of a uniform block as an element of the vector that the block begins with."""
        body = '''%i = load i32, ptr addrspace(1) %b
%n = zext i32 %i to i64
%p = getelementptr <4 x i32>, ptr addrspace(1) %b, i64 0, i64 9
%q = getelementptr <4 x i32>, ptr addrspace(1) %b, i64 0, i64 %n
%r = getelementptr <4 x i32>, ptr addrspace(1) %b, i64 0, i64 2
%v = load i32, ptr addrspace(1) %p
%w = load i32, ptr addrspace(1) %q
%x = load i32, ptr addrspace(1) %r
%s = getelementptr <4 x i32>, ptr addrspace(1) %b, i64 1, i64 1
%t = getelementptr <4 x i32>, ptr addrspace(1) %b, i64 1, i64 6
store i32 %v, ptr addrspace(1) %b
store i32 %w, ptr addrspace(1) %s
store i32 %x, ptr addrspace(1) %t
'''
        self.assertEqual([109, 101, 102, 103, 104, 111, 106, 107, 108, 109, 102, 111], run(body, [11, *range(101, 112)]))

    def test_that_start_before_the_buffer(self):
        """A window over padded data begins ahead of them; only what lies inside is read."""
        body = '''%i = load i32, ptr addrspace(1) %b
%d = sext i32 %i to i64
%before = getelementptr i32, ptr addrspace(1) %b, i64 %d
%near = getelementptr i32, ptr addrspace(1) %before, i64 4
%v = load i32, ptr addrspace(1) %near
br label %loop
loop:
%n = phi i32 [ 0, %0 ], [ %m, %next ]
%p = phi ptr addrspace(1) [ %before, %0 ], [ %q, %next ]
%sum = phi i32 [ %v, %0 ], [ %total, %next ]
%inside = icmp sgt i32 %n, 2
br i1 %inside, label %read, label %next
read:
%x = load i32, ptr addrspace(1) %p
br label %next
next:
%w = phi i32 [ 0, %loop ], [ %x, %read ]
%total = add i32 %sum, %w
%q = getelementptr i32, ptr addrspace(1) %p, i64 1
%m = add i32 %n, 1
%more = icmp slt i32 %m, 6
br i1 %more, label %loop, label %done
done:
%o = getelementptr i32, ptr addrspace(1) %b, i64 5
store i32 %total, ptr addrspace(1) %o
'''
        self.assertEqual([-2, 10, 200, 3000, 0, 3410], run(body, [-2, 10, 200, 3000, 0, 0]))

    def test_back_from_where_the_buffer_is_bound(self):
        body = '''%i = load i32, ptr addrspace(1) %b
%d = sext i32 %i to i64
%p = getelementptr i32, ptr addrspace(1) %b, i64 %d
%v = load i32, ptr addrspace(1) %p
%q = getelementptr i32, ptr addrspace(1) %b, i64 -1
store i32 %v, ptr addrspace(1) %q
'''
        self.assertEqual([40, 50, 40, -3], run(body, [40, 50, 60, -3], at=3))

    def test_back_by_records_of_three_words(self):
        body = '''%i = load i32, ptr addrspace(1) %b
%d = sext i32 %i to i64
%p = getelementptr %three, ptr addrspace(1) %b, i64 %d, i32 1
%v = load i32, ptr addrspace(1) %p
store i32 %v, ptr addrspace(1) %b
'''
        self.assertEqual([11, 12, 13, 14, 15, 16, 12], run(body, [11, 12, 13, 14, 15, 16, -2], '%three = type { i32, i32, i32 }\n', at=6))

    def test_to_a_constant_table_or_to_a_buffer(self):
        """%p leads to a table for the first three threads and to a buffer for the others, and each reads another word there."""
        declarations = '''@table = internal addrspace(2) constant [3 x i32] [i32 5, i32 6, i32 7]
@tables = internal addrspace(2) constant [2 x ptr addrspace(2)] [ptr addrspace(2) @table, ptr addrspace(2) null]
declare void @llvm.memcpy.p0.p2.i64(ptr, ptr addrspace(2), i64, i1)
define internal { ptr addrspace(2), i32 } @choose(i1 %one, ptr addrspace(2) %a) {
br i1 %one, label %fixed, label %bound
fixed:
ret { ptr addrspace(2), i32 } { ptr addrspace(2) @table, i32 0 }
bound:
%x = insertvalue { ptr addrspace(2), i32 } undef, ptr addrspace(2) %a, 0
%y = insertvalue { ptr addrspace(2), i32 } %x, i32 0, 1
ret { ptr addrspace(2), i32 } %y
}
'''
        start = '''%x = alloca [2 x ptr addrspace(2)]
%which = udiv i32 %i, 3
%n = urem i32 %i, 3
%fixed = icmp eq i32 %which, 0
%xi = getelementptr [2 x ptr addrspace(2)], ptr %x, i32 0, i32 %which
'''
        read = '''%e = getelementptr i32, ptr addrspace(2) %p, i32 %n
%r0 = load i32, ptr addrspace(2) %e'''
        walk = '''%turn = add i32 %n, 1
br label %each
each:
%p = phi ptr addrspace(2) [ @table, %0 ], [ %next, %each ]
%sum = phi i32 [ 0, %0 ], [ %r0, %each ]
%k = phi i32 [ 0, %0 ], [ %after, %each ]
%v = load i32, ptr addrspace(2) %p
%r0 = add i32 %sum, %v
%after = add i32 %k, 1
%turns = icmp eq i32 %after, %turn
%step = getelementptr i32, ptr addrspace(2) %p, i64 1
%next = select i1 %turns, ptr addrspace(2) %c, ptr addrspace(2) %step
%end = icmp eq i32 %after, 4
br i1 %end, label %done, label %each
done:'''
        each = [5, 6, 7, 21, 22, 23]
        for name, body, want in (
                ('selected', '%p = select i1 %fixed, ptr addrspace(2) @table, ptr addrspace(2) %c\n' + read, each),
                ('returned', '''%s = call { ptr addrspace(2), i32 } @choose(i1 %fixed, ptr addrspace(2) %c)
%p = extractvalue { ptr addrspace(2), i32 } %s, 0
''' + read, each),
                ('kept in memory', '''store ptr addrspace(2) @table, ptr %x
%x1 = getelementptr [2 x ptr addrspace(2)], ptr %x, i32 0, i32 1
store ptr addrspace(2) %c, ptr %x1
%p = load ptr addrspace(2), ptr %xi
''' + read, each),
                ('from the copy of a table', '''call void @llvm.memcpy.p0.p2.i64(ptr align 8 %x, ptr addrspace(2) align 8 @tables, i64 16, i1 false)
%q = load ptr addrspace(2), ptr %xi
%none = icmp eq ptr addrspace(2) %q, null
%p = select i1 %none, ptr addrspace(2) %c, ptr addrspace(2) %q
''' + read, each),
                ('one after the other', walk, [sum(each[:n + 1] + each[3:6 - n]) for n in (0, 1, 2)] * 2)):
            with self.subTest(name):
                text = air.kernel(start + body, [], ['i32'], declarations, extra=[('ptr addrspace(2) %c', '!"air.buffer", !"air.location_index", i32 1, i32 1, !"air.read"')])
                nir, header = lab.compile(air.assemble(text), lab.COMPUTE)
                buffer, results = lab.Buffer(air.pack('i32', [21, 22, 23])), lab.Buffer(bytes(24))
                lab.dispatch(nir, header, lab.record(header, lab.Heap(), {0: results.address, 1: buffer.address}), (1, 1, 1), (6, 1, 1))
                self.assertEqual(want, air.unpack('i32', results.bytes()))

    def test_to_variable_arguments(self):
        """They lie in memory as in a structure. @sum adds the 32-bit words at offsets that depend on how many there are."""
        declarations = """declare void @llvm.va_start.p0(ptr)
declare void @llvm.va_end.p0(ptr)
define internal i32 @sum(i32 %count, ...) {
%list = alloca ptr
call void @llvm.va_start.p0(ptr %list)
%first = load ptr, ptr %list
%none = icmp eq i32 %count, 0
br i1 %none, label %done, label %each
each:
%p = phi ptr [ %first, %0 ], [ %next, %each ]
%n = phi i32 [ 0, %0 ], [ %m, %each ]
%s = phi i32 [ 0, %0 ], [ %t, %each ]
%w = load i32, ptr %p
%next = getelementptr i8, ptr %p, i64 8
%a = mul i32 %s, 10
%t = add i32 %a, %w
%m = add i32 %n, 1
%end = icmp eq i32 %m, %count
br i1 %end, label %done, label %each
done:
%r = phi i32 [ 9, %0 ], [ %t, %each ]
call void @llvm.va_end.p0(ptr %list)
ret i32 %r
}
"""
        body = """%i = load i32, ptr addrspace(1) %b
%wide = sext i32 %i to i64
%v0 = insertelement <2 x i32> undef, i32 %i, i32 0
%v = insertelement <2 x i32> %v0, i32 8, i32 1
%x = call i32 (i32, ...) @sum(i32 4, i32 3, i64 %wide, i32 5, <2 x i32> %v)
%y = call i32 (i32, ...) @sum(i32 0)
%z = add i32 %x, %y
store i32 %z, ptr addrspace(1) %b
"""
        self.assertEqual([3454 + 9], run(body, [4], declarations))

    def test_to_what_only_a_condition_makes_readable(self):
        """A reference promises its memory where the function is called, and not in front of the condition, where the GPU reads constants."""
        compile("""%i = load i32, ptr addrspace(1) %b
%some = icmp eq i32 %i, 7
br i1 %some, label %call, label %done
call:
%v = call <4 x i32> @gain(ptr addrspace(2) null)
store <4 x i32> %v, ptr addrspace(1) %b
br label %done
done:
""", """define internal <4 x i32> @gain(ptr addrspace(2) align 16 dereferenceable(1024) %options) {
%at = getelementptr <4 x i32>, ptr addrspace(2) %options, i64 32
%v = load <4 x i32>, ptr addrspace(2) %at, align 16
ret <4 x i32> %v
}
""")

    def test_in_a_constant_table(self):
        """Shapes that name their points, one of which names the next: reached with an index that only the GPU knows."""
        tables = '''%shape = type { i32, ptr addrspace(2), ptr addrspace(2) }
@line = internal addrspace(2) constant [2 x i32] [i32 5, i32 6]
@square = internal addrspace(2) constant [4 x i32] [i32 11, i32 12, i32 13, i32 14]
@shapes = internal addrspace(2) constant [3 x %shape] [
%shape { i32 2, ptr addrspace(2) @line, ptr addrspace(2) getelementptr ([3 x %shape], ptr addrspace(2) @shapes, i64 0, i64 1) },
%shape { i32 3, ptr addrspace(2) getelementptr ([4 x i32], ptr addrspace(2) @square, i64 0, i64 1), ptr addrspace(2) null }, %shape zeroinitializer]
'''
        source = '''%i = load i32, ptr addrspace(1) %b
%o = getelementptr i32, ptr addrspace(1) %b, i64 1
%n = load i32, ptr addrspace(1) %o
%s = getelementptr [3 x %shape], ptr addrspace(2) @shapes, i32 0, i32 %i
%nextAt = getelementptr %shape, ptr addrspace(2) %s, i32 0, i32 2
%next = load ptr addrspace(2), ptr addrspace(2) %nextAt
%last = icmp eq ptr addrspace(2) %next, null
%t = select i1 %last, ptr addrspace(2) %s, ptr addrspace(2) %next
%whole = load %shape, ptr addrspace(2) %t
%points = extractvalue %shape %whole, 1
%none = icmp eq ptr addrspace(2) %points, null
br i1 %none, label %store, label %read
read:
%p = getelementptr i32, ptr addrspace(2) %points, i32 %n
%v = load i32, ptr addrspace(2) %p
br label %store
store:
%r = phi i32 [ 0, %0 ], [ %v, %read ]
store i32 %r, ptr addrspace(1) %b
'''
        for i, n, want in ((0, 0, 12), (0, 2, 14), (1, 1, 13), (2, 0, 0)):
            self.assertEqual([want, n], run(source, [i, n], tables))
        first = '''%s = getelementptr [3 x %shape], ptr addrspace(2) @shapes, i32 0, i32 0, i32 1
%points = load ptr addrspace(2), ptr addrspace(2) %s
%p = getelementptr i32, ptr addrspace(2) %points, i32 1
%v = load i32, ptr addrspace(2) %p
store i32 %v, ptr addrspace(1) %b
'''
        self.assertEqual([6], run(first, [0], tables))
        with self.assertRaisesRegex(lab.Refused, 'address of callee'):
            compile('''%f = load ptr, ptr addrspace(2) @functions
store i32 1, ptr addrspace(1) %b
''', 'declare void @callee()\n@functions = internal addrspace(2) constant [1 x ptr] [ptr @callee]\n')

    def test_to_a_constant_table_is_not_null(self):
        source = '''%i = load i32, ptr addrspace(1) %b
%first = icmp eq i32 %i, 0
%p = select i1 %first, ptr addrspace(2) @table, ptr addrspace(2) null
%none = icmp eq ptr addrspace(2) %p, null
%r = select i1 %none, i32 2, i32 1
store i32 %r, ptr addrspace(1) %b
'''
        self.assertEqual([[1], [2]], [run(source, [i], '@table = internal addrspace(2) constant [2 x i32] [i32 5, i32 6]\n') for i in (0, 1)])

    def test_of_a_variable_is_not_null(self):
        source = '''%x = alloca i32
store i32 1, ptr %x
call void @seven(ptr %x)
%v = load i32, ptr %x
store i32 %v, ptr addrspace(1) %b
'''
        self.assertEqual([7], run(source, [0], '''define internal void @seven(ptr %p) noinline {
%none = icmp eq ptr %p, null
br i1 %none, label %end, label %write
write:
store i32 7, ptr %p
br label %end
end:
ret void
}
'''))

    def test_to_floats_written_as_integers(self):
        body = '''%x = alloca [4 x float]
br label %fill
fill:
%i = phi i32 [0, %0], [%n, %fill]
%from = getelementptr i32, ptr addrspace(1) %b, i32 %i
%v = load i32, ptr addrspace(1) %from
%to = getelementptr [4 x float], ptr %x, i32 0, i32 %i
store i32 %v, ptr %to
%n = add i32 %i, 1
%more = icmp ult i32 %n, 4
br i1 %more, label %fill, label %sum, !llvm.loop !90
sum:
%last = getelementptr [4 x float], ptr %x, i32 0, i32 3
%f = load float, ptr %last
%twice = fadd float %f, %f
store float %twice, ptr addrspace(1) %b
'''
        self.assertEqual([0x41000000, 0, 0, 0x40800000], run(body, [0, 0, 0, 0x40800000], '!90 = distinct !{!90, !{!"llvm.loop.unroll.full"}}\n'))

    def test_by_lanes_counted_through_an_array_of_vectors(self):
        body = '''%x = alloca [2 x <2 x float>]
%first = load <2 x float>, ptr addrspace(1) %b
store <2 x float> %first, ptr %x
%rest = getelementptr <2 x float>, ptr addrspace(1) %b, i32 1
%second = load <2 x float>, ptr addrspace(1) %rest
%upper = getelementptr [2 x <2 x float>], ptr %x, i32 0, i32 1
store <2 x float> %second, ptr %upper
br label %each
each:
%i = phi i32 [0, %0], [%n, %each]
%lane = getelementptr [2 x <2 x float>], ptr %x, i32 0, i32 0, i32 %i
%v = load float, ptr %lane
%more = fadd float %v, 1.0
store float %more, ptr %lane
%n = add i32 %i, 1
%again = icmp ult i32 %n, 4
br i1 %again, label %each, label %done
done:
%low = load <2 x float>, ptr %x
%high = load <2 x float>, ptr %upper
%last = getelementptr [2 x <2 x float>], ptr %x, i32 0, i32 0, i32 3
%l = load float, ptr %last
%sum = insertelement <2 x float> %high, float %l, i32 0
store <2 x float> %low, ptr addrspace(1) %b
store <2 x float> %sum, ptr addrspace(1) %rest
'''
        floats = lambda *x: list(struct.unpack(f'<{len(x)}I', struct.pack(f'<{len(x)}f', *x)))
        self.assertEqual(floats(2, 3, 5, 5), run(body, floats(1, 2, 3, 4)))

    def test_into_variables_make_the_same_code_every_time(self):
        source = '%i = load i32, ptr addrspace(1) %b\n' + ''.join(f'''%x{n} = alloca [{n + 2} x i32]
%p{n} = getelementptr i8, ptr %x{n}, i32 %i
store i32 {n}, ptr %p{n}
%v{n} = load i32, ptr %x{n}
%o{n} = getelementptr i32, ptr addrspace(1) %b, i32 {n}
store i32 %v{n}, ptr addrspace(1) %o{n}
''' for n in range(8))
        self.assertEqual(1, len({compile(source)[0] for _ in range(8)}))


class ThreadLocals(unittest.TestCase):
    def test_belong_to_one_thread_of_one_dispatch(self):
        """Every thread finds the initializer, and later, in another function, what it wrote itself."""
        nir, header = lab.compile(air.assemble('''@own = internal thread_local global [2 x i32] [i32 7, i32 9], align 4
declare void @air.wg.barrier(i32, i32) convergent
define internal i32 @last() noinline {
%p = getelementptr [2 x i32], ptr @own, i32 0, i32 1
%v = load i32, ptr %p
ret i32 %v
}
define void @test(ptr addrspace(1) %b, i32 %i) {
%n = shl i32 %i, 1
%first = getelementptr i32, ptr addrspace(1) %b, i32 %n
%second = getelementptr i32, ptr addrspace(1) %first, i32 1
%was = call i32 @last()
store i32 %was, ptr addrspace(1) %first
%own = getelementptr [2 x i32], ptr @own, i32 0, i32 1
store i32 %i, ptr %own
call void @air.wg.barrier(i32 1, i32 1)
%is = call i32 @last()
store i32 %is, ptr addrspace(1) %second
ret void
}
!air.kernel = !{!0}
!0 = !{ptr @test, !{}, !1}
!1 = !{!{i32 0, !"air.buffer", !"air.location_index", i32 0, i32 1, !"air.read_write"}, !{i32 1, !"air.thread_position_in_grid"}}
'''), lab.COMPUTE)
        for _ in range(2):
            memory = lab.Buffer(bytes(8 * 64))
            lab.dispatch(nir, header, lab.record(header, lab.Heap(), {0: memory.address}), (2, 1, 1), (32, 1, 1))
            self.assertEqual([(9, i) for i in range(64)], list(struct.iter_unpack('<2i', memory.bytes())))


if __name__ == '__main__':
    unittest.main()
