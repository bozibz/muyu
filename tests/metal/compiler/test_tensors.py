# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Tensors that the application binds, and those a function makes of a pointer or of a part of another."""
import itertools
import struct
import unittest

import air
import lab

FLOAT, INT4 = (4, 0), (1, 1)                           # groupBytes, groupLog2
HANDLE = '!"air.tensor", !"air.location_index", i32 3, i32 1, !"air.read_write"'


def tensor(address, group, extent, stride):
    """shader::Tensor. The type's bytes for a stride come from the group."""
    rows = [extent, stride, [s * group[0] >> group[1] for s in stride]]
    return lab.Buffer(struct.pack('<Q2I', address, *group) + b''.join(struct.pack('<16I', *row, *[0] * (16 - len(row))) for row in rows))


def indices(*values):
    """An array of private memory with those, at %at."""
    n = len(values)
    return '\n'.join([f'%at = alloca [{n} x i32], align 4'] + [
        f'%at{d} = getelementptr [{n} x i32], ptr %at, i64 0, i64 {d}\nstore i32 {v}, ptr %at{d}, align 4' for d, v in enumerate(values)])


SIZE = """declare i16 @air.get_descriptor_size_tensor(i16, i16)
define internal i64 @rank() { ret i64 3 }
define internal i64 @size() {
%r = call i64 @rank()
%t = trunc i64 %r to i16
%n = call i16 @air.get_descriptor_size_tensor(i16 %t, i16 4)
%z = zext i16 %n to i64
ret i64 %z
}
"""


class Tensors(unittest.TestCase):
    def run_kernel(self, body, outputs, declarations, bound, threads, extra=HANDLE, inputs=()):
        source = air.kernel(body, ['i32'] * len(inputs), outputs, declarations, extra=[('ptr addrspace(1) %t', extra)])
        nir, header = lab.compile(air.assemble(source), lab.COMPUTE)
        given = [lab.Buffer(air.pack('i32', v)) for v in inputs]
        results = [lab.Buffer(bytes(air.stride(t) * threads)) for t in outputs]
        buffers = {n: b.address for n, b in enumerate(given + results)} | {3: bound}
        lab.dispatch(nir, header, lab.record(header, lab.Heap(), buffers), (threads, 1, 1), (1, 1, 1))
        return [air.unpack(t, r.bytes()) for t, r in zip(outputs, results)]

    def test_shape_and_elements_of_a_bound_one(self):
        """Three dimensions of 3, 2 and 4 with room after every row and every plane."""
        extent, stride = (3, 2, 4), (1, 5, 13)
        data = [n + 0.25 for n in range(64)]
        memory = lab.Buffer(struct.pack('<64f', *data))
        bound = tensor(memory.address + 8, FLOAT, extent, stride)
        shape = lambda name, d: f'call i32 @air.get_{name}_global_tensor.i32(ptr addrspace(1) %t, i16 3, i16 {d})'
        reads = [('extent', d) for d in range(3)] + [('stride', d) for d in range(3)]
        body = '\n'.join(f'%s{n} = {shape(*read)}' for n, read in enumerate(reads)) + """
%row = insertelement <3 x i32> undef, i32 %s0, i32 0
%lanes = insertelement <3 x i32> %row, i32 %s1, i32 1
%r1 = insertelement <3 x i32> %lanes, i32 %s2, i32 2
%step0 = insertelement <3 x i32> undef, i32 %s3, i32 0
%step1 = insertelement <3 x i32> %step0, i32 %s4, i32 1
%r2 = insertelement <3 x i32> %step1, i32 %s5, i32 2
%x = urem i32 %i, 3
%i3 = udiv i32 %i, 3
%y = urem i32 %i3, 2
%z = udiv i32 %i3, 2
""" + indices('%x', '%y', '%z') + """
%p = call ptr addrspace(1) @air.get_data_pointer_global_tensor.s.i32.global(ptr addrspace(1) %t, i16 3, ptr %at, i8 0, i16 0)
%r0 = load float, ptr addrspace(1) %p, align 4
%twice = fmul float %r0, 2.0
store float %twice, ptr addrspace(1) %p, align 4"""
        declarations = '\n'.join(f'declare i32 @air.get_{n}_global_tensor.i32(ptr addrspace(1), i16, i16)' for n in ('extent', 'stride')) + \
            '\ndeclare ptr addrspace(1) @air.get_data_pointer_global_tensor.s.i32.global(ptr addrspace(1), i16, ptr, i8, i16)'
        values, extents, strides = self.run_kernel(body, ['float', '<3 x i32>', '<3 x i32>'], declarations, bound.address, 24)
        self.assertEqual(([extent] * 24, [stride] * 24), (extents, strides))
        places = [2 + x + 5 * y + 13 * z for z, y, x in itertools.product(range(4), range(2), range(3))]
        self.assertEqual([data[at] for at in places], values)
        self.assertEqual([x * 2 if at in places else x for at, x in enumerate(data)], air.unpack('float', memory.bytes()))

    def test_strides_in_bytes(self):
        body = '\n'.join(f'%r{d} = call i64 @air.get_stride_bytes_global_tensor.i64(ptr addrspace(1) %t, i16 2, i16 {d})' for d in range(2))
        bound = tensor(0, FLOAT, (3, 2), (1, 5))
        self.assertEqual([[4], [20]], self.run_kernel(body, ['i64', 'i64'], 'declare i64 @air.get_stride_bytes_global_tensor.i64(ptr addrspace(1), i16, i16)', bound.address, 1))

    def test_null(self):
        body = """%n = call i1 @air.is_null_global_tensor(ptr addrspace(1) %t)
%r0 = zext i1 %n to i32"""
        declaration = 'declare i1 @air.is_null_global_tensor(ptr addrspace(1))'
        self.assertEqual([[1]], self.run_kernel(body, ['i32'], declaration, 0, 1))
        self.assertEqual([[0]], self.run_kernel(body, ['i32'], declaration, lab.Buffer(bytes(16)).address, 1))

    def test_two_elements_to_a_byte(self):
        """The byte that a pair of int4 is in."""
        memory = lab.Buffer(bytes(range(200)))
        bound = tensor(memory.address, INT4, (6, 2), (1, 256))
        body = """%x = urem i32 %i, 6
%y = udiv i32 %i, 6
""" + indices('%x', '%y') + """
%p = call ptr addrspace(1) @air.get_data_pointer_global_tensor.u.i32.global(ptr addrspace(1) %t, i16 2, ptr %at)
%b = load i8, ptr addrspace(1) %p, align 1
%r0 = zext i8 %b to i32"""
        self.assertEqual([[128 * y + x // 2 for y in range(2) for x in range(6)]], self.run_kernel(
            body, ['i32'], 'declare ptr addrspace(1) @air.get_data_pointer_global_tensor.u.i32.global(ptr addrspace(1), i16, ptr)', bound.address, 12))

    def test_made_of_a_pointer_and_sliced(self):
        """The third argument of the kernel is plain memory here, which the function sees as 4 by 3 by 2."""
        data = [float(n) for n in range(64)]
        memory = lab.Buffer(struct.pack('<64f', *data))
        array = lambda name, values: '\n'.join([f'%{name} = alloca [3 x i32], align 4'] + [
            f'%{name}{d} = getelementptr [3 x i32], ptr %{name}, i64 0, i64 {d}\nstore i32 {v}, ptr %{name}{d}, align 4' for d, v in enumerate(values)])
        body = f"""%size = call i64 @size()
%whole = alloca i8, i64 %size, align 8
%part = alloca i8, i64 %size, align 8
%last = alloca i8, i64 %size, align 8
{array('extents', (4, 3, 2))}
{array('strides', (1, 6, 20))}
{array('from', (1, 1, '%i'))}
{array('taken', (2, 2, 1))}
{indices('%i', 1, 0)}
call void @air.init_strided_private_tensor.i32.global(ptr %whole, i16 3, ptr addrspace(1) %t, ptr %extents, ptr %strides, i8 0, ptr addrspace(1) null, i32 0, i8 -1)
call void @air.slice_private_tensor_private_tensor.s.i32(ptr %part, ptr %whole, i16 3, ptr %from, ptr %taken)
call void @air.slice_private_tensor_private_tensor.s.i32(ptr %last, ptr %whole, i16 3, ptr %from, ptr null)
%p = call ptr addrspace(1) @air.get_data_pointer_private_tensor.s.i32.global(ptr %part, i16 3, ptr %at, i8 0, i16 0)
%r0 = load float, ptr addrspace(1) %p, align 4
%r1 = call i32 @air.get_extent_private_tensor.i32(ptr %part, i16 3, i16 0, i16 0)
%r2 = call i32 @air.get_extent_private_tensor.i32(ptr %last, i16 3, i16 2, i16 0)"""
        declarations = SIZE + """declare void @air.init_strided_private_tensor.i32.global(ptr, i16, ptr addrspace(1), ptr, ptr, i8, ptr addrspace(1), i32, i8)
declare void @air.slice_private_tensor_private_tensor.s.i32(ptr, ptr, i16, ptr, ptr)
declare ptr addrspace(1) @air.get_data_pointer_private_tensor.s.i32.global(ptr, i16, ptr, i8, i16)
declare i32 @air.get_extent_private_tensor.i32(ptr, i16, i16, i16)"""
        got = self.run_kernel(body, ['float', 'i32', 'i32'], declarations, memory.address, 2, HANDLE.replace('air.tensor', 'air.buffer'))
        self.assertEqual([[data[(1 + i) + 2 * 6 + i * 20] for i in range(2)], [2, 2], [2, 1]], got)

    def test_what_is_refused(self):
        plane = """%p = call ptr addrspace(1) @air.get_data_pointer_global_tensor.s.i32.global(ptr addrspace(1) %t, i16 1, ptr null, i8 7, i16 1)
%r0 = load i32, ptr addrspace(1) %p"""
        with self.assertRaisesRegex(lab.Refused, 'plane'):
            self.run_kernel(plane, ['i32'], 'declare ptr addrspace(1) @air.get_data_pointer_global_tensor.s.i32.global(ptr addrspace(1), i16, ptr, i8, i16)', 0, 1)
        with self.assertRaisesRegex(lab.Refused, 'variable size'):
            self.run_kernel('%m = alloca i8, i32 %i\nstore i8 0, ptr %m\n%b = load i8, ptr %m\n%r0 = zext i8 %b to i32', ['i32'], '', 0, 1)


if __name__ == '__main__':
    unittest.main()
