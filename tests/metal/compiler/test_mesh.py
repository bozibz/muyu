# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Object and mesh functions, with what the driver and the backend do between them: see shader::MeshDraw."""
import itertools
import struct
import unittest

import air
import lab
from test_stages import SIZE, Target, fragment, varying

UNIT = 16
# Of a DrawCommand: its words, where it has some of them, and the packet that passes over all.
COMMAND_WORDS, RESTARTS, VERTEX_ADDED, INITIATOR, COUNT, INDICES, NOTHING = 20, (1, 3), 10, 13, 15, 17, 0x70100013
PER_DRAW = 256                                         # meshlets
DECLARATIONS = '''%struct.properties = type opaque
%struct.mesh = type opaque
declare void @air.set_threadgroups_per_grid_mesh_properties(ptr addrspace(3), <3 x i32>)
declare void @air.set_primitive_count_mesh(ptr addrspace(7), i32)
declare void @air.set_index_mesh(ptr addrspace(7), i32, i8)
declare void @air.set_indices_mesh.v4i8(ptr addrspace(7), i32, <4 x i8>)
declare void @air.set_position_mesh.v4f32(ptr addrspace(7), i32, <4 x float>)
declare void @air.set_point_size_mesh.f32(ptr addrspace(7), i32, float)
declare void @air.set_clip_distance_mesh.f32(ptr addrspace(7), i32, i32, float)
declare void @air.set_vertex_data_mesh.v4f32(ptr addrspace(7), i32, i32, <4 x float>)
declare void @air.set_vertex_data_mesh.f16(ptr addrspace(7), i32, i32, half)
declare void @air.set_primitive_data_mesh.v4f32(ptr addrspace(7), i32, i32, <4 x float>)
declare void @air.set_primitive_data_mesh.i32(ptr addrspace(7), i32, i32, i32)
declare void @air.set_primitive_culled_mesh(ptr addrspace(7), i32, i1)
declare void @air.set_primitive_id_mesh(ptr addrspace(7), i32, i32)
declare void @air.set_render_target_array_index_mesh(ptr addrspace(7), i32, i32)
declare void @air.wg.barrier(i32, i32)
'''
POSITION = '!{!"air.position"}'


def vertex_data(at, name):
    return f'!{{!"air.mesh_vertex_data", i32 {at}, !"{name}"}}'


def primitive_data(at, name):
    return f'!{{!"air.mesh_primitive_data", i32 {at}, !"{name}"}}'


def function(stage, body, inputs, extra=''):
    parameters = ', '.join(p for p, _ in inputs)
    metadata = ', '.join(f'!{{i32 {n}, {m}}}' for n, (_, m) in enumerate(inputs))
    return f'''{DECLARATIONS}{extra}
define void @{stage}({parameters}) {{
{body}
ret void
}}
!air.{stage} = !{{!0}}
!0 = !{{ptr @{stage}, !{{}}, !{{{metadata}}}}}
'''


def mesh(body, vertex, primitive=(), vertices=4, primitives=2, topology='triangle', inputs=(), extra=''):
    kind = f'!{{!"air.mesh_type_info", !{{{", ".join(vertex)}}}, !{{{", ".join(primitive)}}}, i32 {vertices}, i32 {primitives}, !"air.{topology}"}}'
    return function('mesh', body, [('ptr addrspace(7) %mesh', '!"air.mesh", ' + kind), *inputs], extra)


GRID = ('<3 x i32> %at', '!"air.threadgroup_position_in_grid"')
# A rectangle of the target, from cell (%cx, %cy) of 4 by 4 pixels, as the vertices 0 to 3 and two triangles.
CELL = '''%fx = uitofp i32 %cx to float
%fy = uitofp i32 %cy to float
%left0 = fmul float %fx, 0.5
%left = fadd float %left0, -1.0
%right = fadd float %left, 0.5
%bottom0 = fmul float %fy, 0.5
%bottom = fadd float %bottom0, -1.0
%top = fadd float %bottom, 0.5
''' + '\n'.join(f'''%p{n}a = insertelement <4 x float> <float 0.0, float 0.0, float 0.0, float 1.0>, float {x}, i32 0
%p{n} = insertelement <4 x float> %p{n}a, float {y}, i32 1
call void @air.set_position_mesh.v4f32(ptr addrspace(7) %mesh, i32 {n}, <4 x float> %p{n})''' for n, (x, y) in enumerate((('%left', '%bottom'), ('%right', '%bottom'), ('%left', '%top'), ('%right', '%top')))) + '''
call void @air.set_indices_mesh.v4i8(ptr addrspace(7) %mesh, i32 0, <4 x i8> <i8 0, i8 1, i8 2, i8 2>)
call void @air.set_index_mesh(ptr addrspace(7) %mesh, i32 4, i8 1)
call void @air.set_index_mesh(ptr addrspace(7) %mesh, i32 5, i8 3)
'''
PASS = fragment('ret <4 x float> %c', [('<4 x float> %c', varying('c', 0))])


class Mesh:
    """A draw of meshes: what the driver does before the pass and what the pass draws."""

    def __init__(self, mesh, shade, grid, object=None, threads=(1, 1, 1), heap_units=4096):
        self.heap = lab.Heap()
        self.shade, self.shade_header = lab.compile(air.assemble(shade), lab.FRAGMENT, meshed=True)
        nir, self.header = lab.compile(air.assemble(mesh), lab.MESH, meshed=object is not None, varyings=self.shade_header.varyings)
        self.mesh, self.vertices = lab.shaders(nir)
        self.memory, self.units = lab.Buffer(bytes([0xee]) * heap_units * UNIT), heap_units
        self.counter = lab.Buffer(struct.pack('<QII', self.memory.address, heap_units, 0))
        # GRID is what the GPU counts, of the first function there is.
        given = (0, 0, *grid)
        payload, header = 0, None
        if object:
            nir, header = lab.compile(air.assemble(object), lab.OBJECT)
            payload = (header.meshBytes + 15) & ~15
        self.drawn = lab.Buffer(struct.pack('<QI3I QI3I 2Q3I 44x', *(given if object else (0,) * 5), *((0,) * 5 if object else given),
                                            self.counter.address, self.memory.address, payload, self.header.corners, self.header.sharesVertices))
        if object:
            self.room(0, 0)
            grids, count, *grid = self.part(0)
            lab.dispatch(nir, header, lab.record(header, self.heap), grid, threads, more=(self.drawn.address,))
            self.launched = [struct.unpack('<3I', lab.c.string_at(grids + 16 * n, 12)) for n in range(count)]
        self.room(1, 1 if object else 0)
        self.records, self.count, *grid = self.part(1)
        self.asked = struct.unpack_from('<I', self.counter.bytes(), 12)[0]                 # for all but the meshes themselves
        if self.count:
            lab.dispatch(self.mesh, self.header, lab.record(self.header, self.heap), grid, threads, more=(self.drawn.address,))
        self.made = struct.unpack_from('<I', self.counter.bytes(), 12)[0]                  # by the mesh function too
        self.draws, *others = struct.unpack_from('<3I', self.drawn.bytes(), 76)
        assert others == [1, 1] and self.draws == (self.count + PER_DRAW - 1) // PER_DRAW
        if self.draws:
            lab.dispatch(lab.mesh_step(True), None, (self.drawn, 0), (self.draws, 1, 1), (8, 1, 1), simdgroup=8)
        self.used = struct.unpack_from('<I', self.counter.bytes(), 12)[0]

    def room(self, meshes, launched):
        lab.dispatch(lab.mesh_step(False), None, (lab.Buffer(struct.pack('<Q2I', self.drawn.address, meshes, launched)), 0), (1, 1, 1), (8, 1, 1), simdgroup=8)

    def part(self, meshes):
        return struct.unpack_from('<Q4I', self.drawn.bytes(), 24 * meshes)

    def corners(self):
        """How many each threadgroup made."""
        return [self.header.corners * struct.unpack('<I', lab.c.string_at(self.records + 16 * n + 8, 4))[0] for n in range(self.count)]

    def words(self):
        no, chain, low, high, size = struct.unpack_from('<5I', self.drawn.bytes(), 96)
        if not self.count:
            assert {no, chain, low, high, size} == {0x70108000}
            return []
        commands = self.records + 16 * self.count
        assert (no, chain, low | high << 32, size) == (0x70108000, 0x70578003, commands, COMMAND_WORDS * self.draws)
        return [struct.unpack(f'<{COMMAND_WORDS}I', lab.c.string_at(commands + 4 * COMMAND_WORDS * n, 4 * COMMAND_WORDS)) for n in range(self.draws)]

    def lists(self):
        """The indices of each draw and the number of its first meshlet; none if there is nothing to draw."""
        memory, found = self.memory.bytes(), []
        for words in self.words():
            if words[0] == NOTHING:
                found.append(((), 0))
                continue
            assert words[INITIATOR] >> 6 & 3 == 0 and not any(words[n] for n in RESTARTS)
            width = words[INITIATOR] >> 10 & 3
            assert width == (1 if self.header.sharesVertices else 2)
            start = (words[INDICES] | words[INDICES + 1] << 32) - self.memory.address
            found.append((struct.unpack_from(f'<{words[COUNT]}{"xHI"[width]}', memory, start), words[VERTEX_ADDED]))
        return found

    def render(self, targets, layers=1, meshlets=None):
        """The commands in turn, of only so many meshlets if that is said."""
        shade_record = lab.record(self.shade_header, self.heap)[0]
        for words, (indices, first) in zip(self.words(), self.lists()):
            if meshlets is not None:
                indices = [i for i in indices if first + (i >> (8 if self.header.sharesVertices else 16)) < meshlets]
            if not indices:
                continue
            topology = {9: 0, 2: 1, 4: 3}[words[INITIATOR] & 15]
            d = lab.Draw(vertices=len(indices), instances=1, topology=topology, width=SIZE, height=SIZE, layers=layers, samples=1, depth=-1)
            for i in range(8):
                d.colours[i] = targets[i].slot if i < len(targets) else -1
            d.constants[0], d.constants[1], d.constants[4] = self.drawn.address, shade_record.address, first
            d.indices = lab.c.cast(lab.c.c_char_p(struct.pack(f'<{len(indices)}I', *indices)), lab.c.c_void_p)
            lab.gpu().gpu_draw(self.vertices, len(self.vertices), self.shade, len(self.shade), d)


def cell_colour(n):
    return (n / 16, 1 - n / 16, 0.5, 1.0)


class Meshes(unittest.TestCase):
    def assertCells(self, expected, target):
        """expected: a colour by the number of the cell, counted from the lower left."""
        pixels = target.pixels()
        for n, colour in enumerate(expected):
            for y, x in itertools.product(range(4), range(4)):
                self.assertEqual(colour, pixels[SIZE * (SIZE - 1 - 4 * (n // 4) - y) + 4 * (n % 4) + x], (n, x, y))

    COLOUR = '''%c0 = sitofp i32 %n to float
%c1 = fmul float %c0, 0.0625
%c2 = fsub float 1.0, %c1
%c3 = insertelement <4 x float> <float 0.0, float 0.0, float 0.5, float 1.0>, float %c1, i32 0
%c = insertelement <4 x float> %c3, float %c2, i32 1
'''
    AT = '''%cx = extractelement <3 x i32> %at, i32 0
%cy = extractelement <3 x i32> %at, i32 1
%row = mul i32 %cy, 4
%n = add i32 %row, %cx
'''
    EACH_VERTEX = '\n'.join(f'call void @air.set_vertex_data_mesh.v4f32(ptr addrspace(7) %mesh, i32 0, i32 {n}, <4 x float> %c)' for n in range(4)) + '\n'

    def test_vertices_that_primitives_share(self):
        body = self.AT + self.COLOUR + CELL + self.EACH_VERTEX + 'call void @air.set_primitive_count_mesh(ptr addrspace(7) %mesh, i32 2)'
        m = Mesh(mesh(body, [POSITION, vertex_data(0, 'vc'), vertex_data(1, 'unread')], vertices=64, primitives=126, inputs=[GRID]), PASS, (4, 4, 1))
        self.assertEqual(16 * (4 * 2 + 1), m.made - m.asked)     # four vertices of 32 bytes and six corners each, of the many there may be
        self.assertEqual(16 * 6 * 2 // 16, m.used - m.made)
        self.assertEqual([([n << 8 | i for n in range(16) for i in (0, 1, 2, 2, 1, 3)], 0)], [(list(some), first) for some, first in m.lists()])
        target = Target(m.heap)
        m.render([target])
        self.assertCells([cell_colour(n) for n in range(16)], target)

    def test_primitives_with_data_of_their_own(self):
        shade = fragment('''%f = uitofp i32 %id to float
%r = insertelement <4 x float> %c, float %f, i32 3
ret <4 x float> %r''', [('<4 x float> %c', '!"air.fragment_input", !"p", !"air.flat", !"air.location", i32 0'), ('i32 %id', '!"air.primitive_id"')])
        body = self.AT + self.COLOUR + CELL + '''%d = shufflevector <4 x float> %c, <4 x float> undef, <4 x i32> <i32 1, i32 0, i32 2, i32 3>
call void @air.set_primitive_data_mesh.v4f32(ptr addrspace(7) %mesh, i32 0, i32 0, <4 x float> %c)
call void @air.set_primitive_data_mesh.v4f32(ptr addrspace(7) %mesh, i32 0, i32 1, <4 x float> %d)
%id0 = mul i32 %n, 1000
%id1 = add i32 %id0, 1
call void @air.set_primitive_id_mesh(ptr addrspace(7) %mesh, i32 0, i32 %id0)
call void @air.set_primitive_id_mesh(ptr addrspace(7) %mesh, i32 1, i32 %id1)
%odd0 = and i32 %n, 1
%odd = icmp eq i32 %odd0, 1
call void @air.set_primitive_culled_mesh(ptr addrspace(7) %mesh, i32 0, i1 %odd)
call void @air.set_primitive_culled_mesh(ptr addrspace(7) %mesh, i32 1, i1 false)
call void @air.set_primitive_count_mesh(ptr addrspace(7) %mesh, i32 2)'''
        m = Mesh(mesh(body, [POSITION], [primitive_data(0, 'p'), '!{!"air.primitive_id"}', '!{!"air.primitive_culled"}'], inputs=[GRID]), shade, (4, 4, 1))
        self.assertEqual([([n << 16 | i for n in range(16) for i in range(6)], 0)], [(list(some), first) for some, first in m.lists()])
        target = Target(m.heap)
        m.render([target])
        pixels = target.pixels()
        for n in range(16):
            lower, upper = (pixels[SIZE * (SIZE - 1 - 4 * (n // 4) - at) + 4 * (n % 4) + at] for at in (0, 3))
            r, g, b, _ = cell_colour(n)
            self.assertEqual((0.0,) * 4 if n % 2 else (r, g, b, 1000.0 * n), lower, n)
            self.assertEqual((g, r, b, 1000.0 * n + 1), upper, n)

    def test_objects_launch_meshes_in_their_order(self):
        """Each object launches another number of mesh threadgroups, some none; each of those draws over all before it."""
        launch = function('object', '''%x = extractelement <3 x i32> %at, i32 0
%y = extractelement <3 x i32> %at, i32 1
%w = extractelement <3 x i32> %grid, i32 0
%row = mul i32 %y, %w
%n = add i32 %row, %x
%tag = mul i32 %n, 100
%second = getelementptr {i32, <4 x i32>}, ptr addrspace(6) %payload, i32 0, i32 1
store i32 %n, ptr addrspace(6) %payload
%tags = insertelement <4 x i32> undef, i32 %tag, i32 2
store <4 x i32> %tags, ptr addrspace(6) %second
%none = icmp eq i32 %n, 1
br i1 %none, label %end, label %some
some:
%first = icmp eq i32 %n, 0
%others = insertelement <3 x i32> <i32 0, i32 2, i32 1>, i32 %n, i32 0
%all = select i1 %first, <3 x i32> <i32 1, i32 1, i32 3>, <3 x i32> %others
call void @air.set_threadgroups_per_grid_mesh_properties(ptr addrspace(3) %properties, <3 x i32> %all)
br label %end
end:''', [('ptr addrspace(6) %payload', '!"air.payload", !"air.arg_type_size", i32 32'), ('ptr addrspace(3) %properties', '!"air.mesh_grid_properties"'), GRID,
        ('<3 x i32> %grid', '!"air.threadgroups_per_grid"')])
        body = '''%n = load i32, ptr addrspace(6) %payload
%second = getelementptr {i32, <4 x i32>}, ptr addrspace(6) %payload, i32 0, i32 1
%tags = load <4 x i32>, ptr addrspace(6) %second
%tag = extractelement <4 x i32> %tags, i32 2
%x = extractelement <3 x i32> %at, i32 0
%y = extractelement <3 x i32> %at, i32 1
%z = extractelement <3 x i32> %at, i32 2
%w = extractelement <3 x i32> %grid, i32 0
%h = extractelement <3 x i32> %grid, i32 1
%slices = mul i32 %z, %h
%rows = add i32 %slices, %y
%line = mul i32 %rows, %w
%k = add i32 %line, %x
%cx = and i32 %k, 1
%cy = add i32 0, 0
%fn = uitofp i32 %tag to float
%fk = uitofp i32 %k to float
%fw = uitofp i32 %w to float
%tz = extractelement <3 x i32> %thread, i32 2
%tzf = uitofp i32 %tz to float
%c0 = insertelement <4 x float> undef, float %fn, i32 0
%c1 = insertelement <4 x float> %c0, float %fk, i32 1
%c2 = insertelement <4 x float> %c1, float %fw, i32 2
%c = insertelement <4 x float> %c2, float %tzf, i32 3
''' + CELL + self.EACH_VERTEX + 'call void @air.set_primitive_count_mesh(ptr addrspace(7) %mesh, i32 2)'
        meshes = mesh(body, [POSITION, vertex_data(0, 'vc')], inputs=[('ptr addrspace(6) %payload', '!"air.payload", !"air.arg_type_size", i32 32'), GRID,
                      ('<3 x i32> %grid', '!"air.threadgroups_per_grid"'), ('<3 x i32> %thread', '!"air.thread_position_in_grid"')])
        m = Mesh(meshes, PASS, (2, 2, 1), launch)
        self.assertEqual([(1, 1, 3), (0, 0, 0), (2, 2, 1), (3, 2, 1)], m.launched)
        self.assertEqual([6] * 13, m.corners())
        target = Target(m.heap)
        m.render([target])
        # The even ones of a threadgroup's meshes draw the first cell, the odd ones the second; the last of the last object win.
        self.assertCells([(300.0, 4.0, 3.0, 0.0), (300.0, 5.0, 3.0, 0.0), (0.0,) * 4], target)
        target = Target(m.heap)
        m.render([target], meshlets=3)                 # the first object's
        self.assertCells([(0.0, 2.0, 1.0, 2.0), (0.0, 1.0, 1.0, 1.0), (0.0,) * 4], target)

    def test_a_payload_needs_an_object_function(self):
        body = '%n = load i32, ptr addrspace(6) %payload\ncall void @air.set_primitive_count_mesh(ptr addrspace(7) %mesh, i32 %n)'
        source = mesh(body, [POSITION], inputs=[('ptr addrspace(6) %payload', '!"air.payload", !"air.arg_type_size", i32 4')])
        with self.assertRaisesRegex(lab.Refused, 'payload'):
            lab.compile(air.assemble(source), lab.MESH)

    def test_a_threadgroup_that_is_too_large(self):
        body = self.AT + self.COLOUR + self.EACH_VERTEX + 'call void @air.set_primitive_count_mesh(ptr addrspace(7) %mesh, i32 0)'
        source = mesh(body, [POSITION, vertex_data(0, 'vc')], vertices=2100, inputs=[GRID])
        with self.assertRaisesRegex(lab.Refused, 'Threadgroup memory of 336'):
            Mesh(source, PASS, (1, 1, 1))

    # Each of 16 threads makes one cell, but only as many as the threadgroup's number: 0, 1 .. 15.
    MANY = '''%g = extractelement <3 x i32> %at, i32 0
%first = icmp eq i32 %t, 0
br i1 %first, label %counts, label %rest
counts:
%primitives = mul i32 %g, 2
call void @air.set_primitive_count_mesh(ptr addrspace(7) %mesh, i32 %primitives)
br label %rest
rest:
%mine = icmp ult i32 %t, %g
br i1 %mine, label %make, label %end
make:
%n = add i32 %t, 0
%cx = and i32 %t, 3
%cy = lshr i32 %t, 2
%v = mul i32 %t, 4
%i = mul i32 %t, 6
%v8 = trunc i32 %v to i8
%i4 = add i32 %i, 4
%i5 = add i32 %i, 5
%corners0 = insertelement <4 x i8> undef, i8 %v8, i32 0
%corners1 = shufflevector <4 x i8> %corners0, <4 x i8> undef, <4 x i32> zeroinitializer
%corners = add <4 x i8> %corners1, <i8 0, i8 1, i8 2, i8 2>
%corner4 = add i8 %v8, 1
%corner5 = add i8 %v8, 3
call void @air.set_indices_mesh.v4i8(ptr addrspace(7) %mesh, i32 %i, <4 x i8> %corners)
call void @air.set_index_mesh(ptr addrspace(7) %mesh, i32 %i4, i8 %corner4)
call void @air.set_index_mesh(ptr addrspace(7) %mesh, i32 %i5, i8 %corner5)
''' + COLOUR
    THREAD = ('i32 %t', '!"air.thread_index_in_threadgroup"')

    def many(self, heap_units):
        cell = CELL[:CELL.index('\ncall void @air.set_indices')]
        for n in range(4):
            cell = cell.replace(f'%mesh, i32 {n},', f'%mesh, i32 %v{n},')
        body = self.MANY + '\n'.join(f'%v{n} = add i32 %v, {n}\ncall void @air.set_vertex_data_mesh.v4f32(ptr addrspace(7) %mesh, i32 0, i32 %v{n}, <4 x float> %c)' for n in range(4)) + \
            '\n' + cell + '\nbr label %end\nend:'
        return Mesh(mesh(body, [POSITION, vertex_data(0, 'vc')], vertices=64, primitives=32, inputs=[GRID, self.THREAD]), PASS, (16, 1, 1), threads=(16, 1, 1), heap_units=heap_units)

    NEEDS = [8 * n + (6 * n + 15) // 16 for n in range(16)]                  # units of memory, by the cells
    ASKED, LIST = 16 + 5, sum(6 * n for n in range(16)) * 2 // 16           # for the records and a command, and for the indices

    def test_threads_share_the_work(self):
        m = self.many(self.ASKED + sum(self.NEEDS) + self.LIST)
        self.assertEqual((self.ASKED + sum(self.NEEDS), self.LIST), (m.made, m.used - m.made))
        self.assertEqual([6 * n for n in range(16)], m.corners())
        target = Target(m.heap)
        m.render([target])
        self.assertCells([cell_colour(n) for n in range(15)] + [(0.0,) * 4], target)

    def test_what_does_not_fit_is_known(self):
        m = self.many(300)
        self.assertGreaterEqual(m.used, self.ASKED + sum(self.NEEDS))        # more than there is, which is what the driver checks
        made = m.corners()
        self.assertLessEqual(sum(need for need, corners in zip(self.NEEDS, made) if corners), 300 - self.ASKED)
        self.assertEqual([6 * n for n in range(16) if made[n]], [corners for corners in made if corners])
        m = self.many(self.ASKED + sum(self.NEEDS) + self.LIST - 1)
        self.assertEqual(self.ASKED + sum(self.NEEDS) + self.LIST, m.used)
        self.assertEqual([((), 0)], m.lists())

    def test_a_draw_is_of_256_threadgroups(self):
        """In their order, whatever some of them made, with vertices to share and without."""
        for data in ([], [primitive_data(0, 'p')]):
            body = '''%n = extractelement <3 x i32> %at, i32 0
%odd = and i32 %n, 511
%count = urem i32 %odd, 7
%some = icmp ult i32 %n, 256
%late = icmp uge i32 %n, 512
%drawn = or i1 %some, %late
%made = select i1 %drawn, i32 %count, i32 0
%low = trunc i32 %n to i8
call void @air.set_position_mesh.v4f32(ptr addrspace(7) %mesh, i32 255, <4 x float> zeroinitializer)
''' + '\n'.join(f'call void @air.set_index_mesh(ptr addrspace(7) %mesh, i32 {i}, i8 {"%low" if i % 3 else 255})' for i in range(18)) + '''
call void @air.set_primitive_data_mesh.v4f32(ptr addrspace(7) %mesh, i32 0, i32 0, <4 x float> zeroinitializer)
call void @air.set_primitive_count_mesh(ptr addrspace(7) %mesh, i32 %made)'''
            shade = fragment('ret <4 x float> %c', [('<4 x float> %c', '!"air.fragment_input", !"p", !"air.flat", !"air.location", i32 0')]) if data else \
                fragment('ret <4 x float> zeroinitializer', [])
            m = Mesh(mesh(body, [POSITION], data, vertices=256, primitives=6, inputs=[GRID]), shade, (600, 1, 1), heap_units=1 << 18)
            counts = [0 if 256 <= n < 512 else 3 * (n % 512 % 7) for n in range(600)]
            self.assertEqual(counts, m.corners())
            name = (lambda n, i: n % 256 << 16 | i) if data else (lambda n, i: n % 256 << 8 | (n & 255 if i % 3 else 255))
            expected = [[name(n, i) for n in range(first, min(first + 256, 600)) for i in range(counts[n])] for first in (0, 256, 512)]
            self.assertEqual([(expected[0], 0), ([], 0), (expected[2], 512)], [(list(some), first) for some, first in m.lists()])

    def test_the_gpu_counts_the_threadgroups(self):
        """Of more objects than a wave has threads, and grids that there is no room for."""
        launch = function('object', '''%n = extractelement <3 x i32> %at, i32 0
%k = and i32 %n, 3
%grid = insertelement <3 x i32> <i32 0, i32 1, i32 2>, i32 %k, i32 0
call void @air.set_threadgroups_per_grid_mesh_properties(ptr addrspace(3) %properties, <3 x i32> %grid)''',
                          [('ptr addrspace(3) %properties', '!"air.mesh_grid_properties"'), GRID])
        none = mesh('call void @air.set_primitive_count_mesh(ptr addrspace(7) %mesh, i32 0)', [POSITION])
        m = Mesh(none, PASS, (37, 1, 1), launch)
        self.assertEqual([(n % 4, 1, 2) for n in range(37)], m.launched)
        self.assertEqual(2 * 54, m.count)
        self.assertEqual([NOTHING], [words[0] for words in m.words()])
        self.assertEqual(37 + 108 + 5, m.used)
        firsts = [struct.unpack('<I', lab.c.string_at(m.part(0)[0] + 16 * n + 12, 4))[0] for n in range(37)]
        self.assertEqual([0, *itertools.accumulate(2 * (n % 4) for n in range(36))], firsts)
        for grid, heap_units in (((70000, 70000, 70000), 4096), ((2, 1, 1), 6), ((65535, 1, 1), 1 << 17)):
            m = Mesh(none, PASS, grid, heap_units=heap_units)
            self.assertEqual((0, 0, 0, 0), m.part(1)[1:])
            self.assertEqual([], m.words())
            self.assertGreater(m.used, heap_units)
        m = Mesh(none, PASS, (3, 0, 5))
        self.assertEqual((0, []), (m.used, m.words()))

    def test_points_layers_and_clip_distances(self):
        body = '''%layer = extractelement <3 x i32> %at, i32 0
%f = sitofp i32 %layer to float
%size = fadd float %f, 2.0
%c = insertelement <4 x float> <float 1.0, float 2.0, float 3.0, float 4.0>, float %size, i32 0
call void @air.set_primitive_count_mesh(ptr addrspace(7) %mesh, i32 2)
''' + '\n'.join(f'''call void @air.set_position_mesh.v4f32(ptr addrspace(7) %mesh, i32 {n}, <4 x float> <float {x}, float 0.0, float 0.0, float 1.0>)
call void @air.set_point_size_mesh.f32(ptr addrspace(7) %mesh, i32 {n}, float %size)
call void @air.set_clip_distance_mesh.f32(ptr addrspace(7) %mesh, i32 0, i32 {n}, float 1.0)
call void @air.set_clip_distance_mesh.f32(ptr addrspace(7) %mesh, i32 1, i32 {n}, float {clip})
call void @air.set_vertex_data_mesh.v4f32(ptr addrspace(7) %mesh, i32 0, i32 {n}, <4 x float> %c)
call void @air.set_index_mesh(ptr addrspace(7) %mesh, i32 {n}, i8 {n})
call void @air.set_render_target_array_index_mesh(ptr addrspace(7) %mesh, i32 {n}, i32 %layer)''' for n, (x, clip) in enumerate(((-0.5, 1.0), (0.5, -1.0))))
        source = mesh(body, [POSITION, '!{!"air.point_size"}', '!{!"air.clip_distance", !"air.clip_distance_array_size", i32 2}', vertex_data(0, 'vc')],
                      ['!{!"air.render_target_array_index"}'], vertices=2, primitives=2, topology='point', inputs=[GRID])
        m = Mesh(source, PASS, (2, 1, 1))
        slot = m.heap.texture(5, 109, 16, SIZE, SIZE, layers=2)
        for layer in range(2):
            lab.upload(slot, bytes(16 * SIZE * SIZE), layer=layer)
        target = Target.__new__(Target)
        target.slot = slot
        m.render([target], layers=2)
        for layer in range(2):
            data = lab.download(slot, 16 * SIZE * SIZE, layer=layer)
            seen = {(n % SIZE, n // SIZE) for n in range(SIZE * SIZE) if struct.unpack_from('<4f', data, 16 * n)[1]}
            side = layer + 2
            self.assertEqual(side * side, len(seen))                          # one point; the other's distance is behind
            self.assertTrue(all(2 <= x < 6 and 6 <= y < 10 for x, y in seen), seen)


if __name__ == '__main__':
    unittest.main()
