# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Rays through structures of triangles, boxes and instances: Turnip's loop over the nodes against every primitive tried in turn.

The structures are written here as Turnip's shaders lay them out in memory, with trees that are deeper than the loop's stack, and
rays.cpp stands in for the GPU's intersection unit."""
import math
import random
import struct
import unittest

import air
import lab

OPAQUE, NON_OPAQUE = 4, 8                                             # of an instance, as are these two
NO_CULLING, COUNTERCLOCKWISE = 1, 2
FAR = 1e9


# ---- geometry, by hand

def sub(a, b): return tuple(x - y for x, y in zip(a, b))
def dot(a, b): return sum(x * y for x, y in zip(a, b))
def cross(a, b): return (a[1] * b[2] - a[2] * b[1], a[2] * b[0] - a[0] * b[2], a[0] * b[1] - a[1] * b[0])
def single(x): return struct.unpack('<f', struct.pack('<f', x))[0]


def moved(matrix, p, w=1):
    """MATRIX is three rows of four."""
    return tuple(dot(row[:3], p) + row[3] * w for row in matrix)


def inverse(m):
    c = [cross(m[1][:3], m[2][:3]), cross(m[2][:3], m[0][:3]), cross(m[0][:3], m[1][:3])]
    d = dot(m[0][:3], c[0])
    rows = [[c[j][i] / d for j in range(3)] for i in range(3)]
    return [(*row, -dot(row, [m[i][3] for i in range(3)])) for row in rows]


class Triangle:
    box = False

    def __init__(self, corners, opaque=True):
        self.corners, self.opaque = [tuple(map(single, c)) for c in corners], opaque
        self.low, self.high = ([f(c[i] for c in self.corners) for i in range(3)] for f in (min, max))

    def hit(self, origin, direction):
        """Distance, weights of the second and third corner, whether it is seen from its front (its corners go round clockwise, in axes where
        the third points away), and how far inside the edges the ray passes."""
        a, b, c = self.corners
        e, f = sub(b, a), sub(c, a)
        normal = cross(e, f)
        facing = dot(direction, normal)
        if abs(facing) < 1e-12:
            return None
        s = sub(origin, a)
        q = cross(s, direction)
        u, v = -dot(f, q) / facing, dot(e, q) / facing
        return -dot(s, normal) / facing, u, v, facing < 0, min(u, v, 1 - u - v)


class Box:
    box = True

    def __init__(self, low, high, opaque=True):
        self.low, self.high, self.opaque = tuple(map(single, low)), tuple(map(single, high)), opaque

    def hit(self, origin, direction):
        spans = [sorted(((l - o) / d, (h - o) / d)) for l, h, o, d in zip(self.low, self.high, origin, direction)]
        return max(s[0] for s in spans), min(s[1] for s in spans)


# ---- structures in memory

def bfloat_below(x):
    bits = struct.unpack('<I', struct.pack('<f', x))[0]
    return ((bits + 0xffff if x < 0 else bits) >> 16) & 0xffff


class Structure:
    """GEOMETRIES: lists of primitives. INSTANCES: (structure, matrix, flags, mask, user's number and what it adds to the index of a function).
    DATA: bytes per primitive by geometry. OFFSETS: what each geometry adds to the index of its function."""

    def __init__(self, geometries=(), instances=(), data=None, offsets=None, rng=random.Random(1), arity=8):
        self.geometries, self.instances, self.offsets = geometries, instances, offsets or [0] * len(geometries)
        leaves, front = [], b''
        for g, primitives in enumerate(geometries):
            for n, p in enumerate(primitives):
                values = (*p.low, *p.high, 0, 0, 0) if p.box else [x for c in p.corners for x in c]
                kind = 1 << 25 | (not p.opaque) << 26 | p.box << 27
                leaves.append((p.low, p.high, struct.pack('<I9fI16xI', n, *values, g, kind)))
        for n, (structure, matrix, flags, mask, user, *offset) in enumerate(instances):
            corners = [moved(matrix, [(structure.low, structure.high)[i >> axis & 1][axis] for axis in range(3)]) for i in range(8)]
            low, high = ([f(c[i] for c in corners) for i in range(3)] for f in (min, max))
            low, high = [x - 1e-4 for x in low], [x + 1e-4 for x in high]
            eight = 0
            for i in range(4):
                eight |= mask >> 8 * i & 0xff
            leaves.append((low, high, struct.pack('<I6fI28xI', n, *low, *high, eight << 8 | flags & 12, 1 << 24 | 1 << 25)))
            front += struct.pack('<QII12fIIII12f', structure.address + structure.nodes, 0, flags << 24, *(x for row in inverse(matrix) for x in row), structure.nodes,
                                 user, mask, *(offset or [0]), *(x for row in matrix for x in row))
        for g in range(len(geometries)):
            at = 128 + 16 * len(geometries) + sum(map(len, data[:g])) if data else 0
            front += struct.pack('<QII', at, len(data[g]) // len(geometries[g]) if data else 0, self.offsets[g])
        front += b''.join(data or ())
        self.low, self.high = ([f([leaf[i][axis] for leaf in leaves] or [0]) for axis in range(3)] for i, f in ((0, min), (1, max)))

        nodes, parents = [None], [0xffffffff]

        def put(at, some):
            """The tree over SOME at node AT."""
            if len(some) == 1:
                nodes[at] = some[0][2]
                return
            axis = rng.randrange(3)
            some = sorted(some, key=lambda leaf: leaf[0][axis] + leaf[1][axis])
            cuts = sorted(rng.sample(range(1, len(some)), min(arity, len(some)) - 1))
            parts = [some[i:j] for i, j in zip([0, *cuts], [*cuts, len(some)])]
            first = len(nodes)
            nodes.extend([None] * len(parts))
            parents.extend([at] * len(parts))
            bounds = [([min(l[0][i] for l in p) for i in range(3)], [max(l[1][i] for l in p) for i in range(3)]) for p in parts]
            bases = [bfloat_below(min(b[0][i] for b in bounds)) for i in range(3)]
            base = [struct.unpack('<f', struct.pack('<I', b << 16))[0] for b in bases]
            exponents = []
            for i in range(3):
                e = 1
                while (max(b[1][i] for b in bounds) - base[i]) / 2.0 ** (e - 134) > 255:
                    e += 1
                exponents.append(e)
            mantissas = b''
            for low, high in bounds:
                mantissas += bytes(math.floor((low[i] - base[i]) / 2.0 ** (exponents[i] - 134)) for i in range(3))
                mantissas += bytes(math.ceil((high[i] - base[i]) / 2.0 ** (exponents[i] - 134)) for i in range(3))
            mantissas += (b'\xff' * 3 + bytes(3)) * (8 - len(parts))
            nodes[at] = struct.pack('<I3H48s3BBH', first, *bases, mantissas, *exponents, len(parts), 0)
            for i, part in enumerate(parts):
                put(first + i, part)
        if leaves:
            put(0, leaves)
        else:
            nodes[0] = struct.pack('<I3H48s3BBH', 0, 0, 0, 0, b'', 0, 0, 0, 0, 0)

        before = 128 + len(front) + 4 * len(nodes)
        self.nodes = (before + 63) & ~63
        self.memory = lab.Buffer(bytes(self.nodes + 64 * len(nodes)))
        self.address = self.memory.address
        header = struct.pack('<6fQI12x4Q', *self.low, *self.high, self.address + self.nodes, 0, 0, 0, 0, len(instances)).ljust(128, b'\0')
        links = struct.pack(f'<{len(nodes)}I', *reversed(parents))
        whole = (header + front).ljust(self.nodes - len(links), b'\0') + links + b''.join(nodes)
        lab.c.memmove(self.address, whole, len(whole))

    def primitives(self):
        """(instance, matrix, flags, mask, geometry, number, primitive)"""
        for i, (structure, matrix, flags, mask, *_) in enumerate(self.instances):
            for _, _, _, _, g, n, p in structure.primitives():
                yield i, matrix, flags, mask, g, n, p
        for g, primitives in enumerate(self.geometries):
            for n, p in enumerate(primitives):
                yield None, None, 0, ~0, g, n, p


class Ray:
    def __init__(self, origin, direction, least=0.0, most=FAR):
        self.origin, self.direction = tuple(map(single, origin)), tuple(map(single, direction))
        self.least, self.most = single(least), single(most)


def nearest(scene, ray, mask=~0, cull=0, winding=0, opacity_cull=0, forced=0, boxes=False):
    """(distance, instance, geometry, number, u, v, front) of the first triangle, or None; and whether rounding could change that. With BOXES
    also those, at the distance where the ray enters."""
    found, unsure = [], False
    for instance, matrix, flags, instance_mask, g, n, p in scene.primitives():
        if not mask & instance_mask:
            continue
        opaque = p.opaque
        if flags & 12: opaque = bool(flags & OPAQUE)
        if forced: opaque = forced == 1
        if opacity_cull & (1 if opaque else 2):
            continue
        origin, direction = ray.origin, ray.direction
        if matrix:
            back = inverse(matrix)
            origin, direction = moved(back, origin), moved(back, direction, 0)
        if p.box:
            enter, leave = p.hit(origin, direction)
            unsure |= abs(enter - leave) < 1e-3
            if boxes and max(enter, ray.least) <= min(leave, ray.most): found.append((max(enter, ray.least), instance, g, n, 0, 0, True))
            continue
        hit = p.hit(origin, direction)
        if not hit:
            continue
        t, u, v, front, inside = hit
        front ^= bool(winding or flags & COUNTERCLOCKWISE)
        if inside < -1e-3 or not ray.least - 1e-3 < t < ray.most + 1e-3 or (cull & (1 if front else 2) and not flags & NO_CULLING):
            continue
        unsure |= inside < 1e-3 or min(abs(t - ray.least), abs(t - ray.most)) < 1e-3
        found.append((t, instance, g, n, u, v, front))
    found.sort(key=lambda f: f[0])
    unsure |= len(found) > 1 and found[1][0] - found[0][0] < 1e-3
    return (found[0] if found else None), unsure


# ---- kernels

F3 = '<3 x float>'
RAY = [F3, F3, 'float', 'float']
HIT, INSTANCED, TRIANGLE, WORLD = ['i32', 'float', 'i32', 'i32', 'ptr addrspace(1)'], ['i32', 'i32'], ['<2 x float>', 'i1'], [F3] * 8
NAMES = ['winding', 'cull', 'geometry_cull', 'opacity_cull', 'forced', 'types', 'basis', 'curve', 'points']


def parameters(any=False, instanced=False, **given):
    values = {**dict.fromkeys(NAMES, 0), 'types': 3, **given}
    return ', '.join([f'i32 {values[n]}' for n in NAMES] + ['i1 false'] * instanced + [f'i1 {str(any).lower()}'])


def run(body, declarations, outputs, scene, rays, more=(), table=None, metadata=''):
    """BODY of a kernel that has a ray in %x0 to %x3 and the structure in %scene, for each ray, and maybe a TABLE of intersection functions in
    %table. MORE: further inputs as (type, values)."""
    inputs = RAY + [t for t, _ in more]
    n = len(inputs) + len(outputs)
    kind = 'instance' if scene.instances else 'primitive'
    extra = [('ptr addrspace(1) %scene', f'!"air.{kind}_acceleration_structure", !"air.location_index", i32 {n}, i32 1, !"air.read"')]
    extra += [('ptr addrspace(1) %table', f'!"air.intersection_function_table", !"air.location_index", i32 {n + 1}, i32 1, !"air.read"')] if table else []
    nir, header = lab.compile(air.assemble(air.kernel(body, inputs, outputs, declarations, extra=extra) + metadata), lab.COMPUTE)
    columns = [[r.origin for r in rays], [r.direction for r in rays], [r.least for r in rays], [r.most for r in rays], *(v for _, v in more)]
    memory = [lab.Buffer(air.pack(t, v)) for t, v in zip(inputs, columns)]
    memory += [lab.Buffer(bytes(len(rays) * (1 if t == 'i1' else air.stride(t)))) for t in outputs]
    buffers = {i: b.address for i, b in enumerate(memory)} | {n: scene.address} | ({n + 1: table} if table else {})
    lab.dispatch(nir, header, lab.record(header, lab.Heap(), buffers), (len(rays), 1, 1), (1, 1, 1))
    return list(zip(*(air.unpack(t, b.bytes(), unsigned=True) for t, b in zip(outputs, memory[len(inputs):]))))


def results(tags, fields):
    """The same FIELDS, which intersect returns, as a callback reads them from %h, and the declarations for it."""
    matrix = '{ ' + ', '.join([F3] * 4) + ' }'
    names = ['get_type', 'get_distance', 'get_primitive_id', 'get_geometry_id', 'get_primitive_data', *(['get_instance_id', 'get_user_instance_id'] if '.instancing' in tags else []),
             'get_triangle_barycentric_coord', 'is_triangle_front_facing']
    calls = [(t, f'@air.{name}_intersection_result{tags}') for name, t in zip(names, fields)]
    body = '%q = extractvalue { ptr addrspace(9), ptr addrspace(5) } %h, 0\n' + ''.join(f'%{"p" * (n == 4)}r{n} = call {t} {name}(ptr addrspace(9) %q)\n' for n, (t, name) in enumerate(calls))
    if len(fields) > len(names):
        for k, name in enumerate(('world_to_object', 'object_to_world')):
            calls.append((matrix, f'@air.get_{name}_transform_intersection_result{tags}'))
            body += f'%m{k} = call {matrix} {calls[-1][1]}(ptr addrspace(9) %q)\n' + ''.join(f'%r{len(names) + 4 * k + i} = extractvalue {matrix} %m{k}, {i}\n' for i in range(4))
    calls.append(('void', f'@air.release_intersection_result{tags}'))
    return body + f'call void {calls[-1][1]}(ptr addrspace(9) %q)\n', ''.join(f'\ndeclare {t} {name}(ptr addrspace(9))' for t, name in calls)


def intersect(scene, rays, world=False, mask=~0, masks=None, callback=False, **given):
    """What an intersector returns, or gives to a CALLBACK: type, distance, primitive, geometry, address of the primitive's data, instance and
    user's number if the scene has any, barycentrics, front, and the two matrices of world_space_data."""
    instanced = bool(scene.instances)
    fields = HIT + INSTANCED * instanced + TRIANGLE + WORLD * world
    tags = '.instancing' * instanced + '.triangle_data' + '.world_space_data' * world
    form = '{ ptr addrspace(9), ptr addrspace(5) }' if callback else '{ ' + ', '.join(fields) + ' }'
    name = '@air.intersect' + '_direct_access' * callback + tags
    kinds = [F3, F3, 'float', 'float', 'ptr addrspace(1)'] + ['i32'] * instanced + ['ptr addrspace(1)', 'ptr', 'i64'] + ['i32'] * 9 + ['i1'] * instanced + ['i1']
    values = '<3 x float> %x0, <3 x float> %x1, float %x2, float %x3, ptr addrspace(1) %scene, ' + f'i32 {"%x4" if masks else mask}, ' * instanced
    body = f'%h = call {form} {name}({values}ptr addrspace(1) null, ptr null, i64 0, {parameters(instanced=instanced, **given)})\n'
    declarations = f'declare {form} {name}({", ".join(kinds)})'
    if callback:
        reads, more = results(tags, fields)
        body, declarations = body + reads, declarations + more
    else:
        body += ''.join(f'%{"p" * (n == 4)}r{n} = extractvalue {form} %h, {n}\n' for n in range(len(fields)))
    body = body.replace('%pr4', '%data') + '%r4 = ptrtoint ptr addrspace(1) %data to i64'
    outputs = ['i64' if t.startswith('ptr') else t for t in fields]
    return run(body, declarations, outputs, scene, rays, [('i32', masks)] if masks else [])


# ---- scenes

def cloud(rng, count, size=0.6, opaque=lambda n: True):
    """Triangles of random size and direction in the cube of -4 to 4."""
    made = []
    for n in range(count):
        center, scale = [rng.uniform(-4, 4) for _ in range(3)], rng.uniform(0.05, 1) * size * 4
        made.append(Triangle([[c + rng.gauss(0, 1) * scale for c in center] for _ in range(3)], opaque(n)))
    return made


def aim(rng, count, radius=9, **given):
    """Rays from around the scene to somewhere in it."""
    made = []
    for _ in range(count):
        origin = [rng.gauss(0, 1) for _ in range(3)]
        origin = [x * radius / math.hypot(*origin) for x in origin]
        made.append(Ray(origin, sub([rng.uniform(-3, 3) for _ in range(3)], origin), **given))
    return made


def placed(rng, least=0.2, most=0.7):
    """A turn, scales that differ by axis, a mirror now and then, and a move."""
    a, b, c = (rng.uniform(0, 2 * math.pi) for _ in range(3))
    x, y, z = ([[1, 0, 0], [0, math.cos(a), -math.sin(a)], [0, math.sin(a), math.cos(a)]], [[math.cos(b), 0, math.sin(b)], [0, 1, 0], [-math.sin(b), 0, math.cos(b)]],
               [[math.cos(c), -math.sin(c), 0], [math.sin(c), math.cos(c), 0], [0, 0, 1]])
    turn = [[sum(z[i][k] * sum(y[k][l] * x[l][j] for l in range(3)) for k in range(3)) for j in range(3)] for i in range(3)]
    scale = [rng.uniform(least, most) * rng.choice((1, 1, 1, -1)) for _ in range(3)]
    return [(*(single(turn[i][j] * scale[j]) for j in range(3)), single(rng.uniform(-3, 3))) for i in range(3)]


class Rays(unittest.TestCase):
    def compare(self, scene, rays, got, floor=0.1, masks=None, **given):
        """Every ray that rounding cannot turn; at least FLOOR of all have to hit and to miss."""
        hits = misses = 0
        for n, (ray, g) in enumerate(zip(rays, got)):
            want, unsure = nearest(scene, ray, **{**given, **({'mask': masks[n]} if masks else {})})
            if unsure:
                continue
            if not want:
                misses += 1
                self.assertEqual((0, ray.most), g[:2], n)
                self.assertFalse(any(x if isinstance(x, (int, float)) else any(x) for x in g[2:]), (n, g))
                continue
            hits += 1
            distance, instance, geometry, number, u, v, front = want
            at = 7 if scene.instances else 5
            self.assertEqual((1, number, geometry), (g[0], g[2], g[3]), (n, want, g))
            if scene.instances:
                self.assertEqual((instance, scene.instances[instance][4]), g[5:7], n)
            self.assertAlmostEqual(distance, g[1], delta=2e-4 * max(1, distance))
            self.assertAlmostEqual(u, g[at][0], delta=2e-3)
            self.assertAlmostEqual(v, g[at][1], delta=2e-3)
            self.assertEqual(front, bool(g[at + 1]), n)
        self.assertGreater(hits, floor * len(rays))
        self.assertGreater(misses, floor * len(rays))
        return hits

    def test_triangles(self):
        rng = random.Random(2)
        for count, arity in ((1, 8), (7, 8), (120, 8), (60, 2), (90, 3)):
            with self.subTest(f'{count} triangles, {arity} children'):
                triangles = cloud(rng, count, 1.5 if count < 10 else 0.3)
                scene = Structure([triangles[:count // 2], triangles[count // 2:]] if count > 1 else [triangles], rng=rng, arity=arity)
                rays = aim(rng, 600)
                self.compare(scene, rays, intersect(scene, rays), 0.05 if count > 1 else -1)

    def test_distances(self):
        rng = random.Random(3)
        scene = Structure([cloud(rng, 60)], rng=rng)
        rays = [Ray(r.origin, r.direction, a := rng.uniform(0, 1), a + rng.uniform(0, 0.5)) for r in aim(rng, 800)]
        self.compare(scene, rays, intersect(scene, rays))

    def test_facing_and_opacity(self):
        rng = random.Random(4)
        scene = Structure([cloud(rng, 80, opaque=lambda n: n % 3 > 0)], rng=rng)
        rays = aim(rng, 400)
        for given in ({'winding': 1}, {'cull': 1}, {'cull': 2}, {'cull': 1, 'winding': 1}, {'opacity_cull': 1}, {'opacity_cull': 2}, {'forced': 1}, {'forced': 2},
                      {'cull': 2, 'opacity_cull': 2}):
            with self.subTest(given):
                self.compare(scene, rays, intersect(scene, rays, **given), **given)

    def test_instances(self):
        rng = random.Random(5)
        models = [Structure([cloud(rng, 12, 0.5, lambda n: n % 2 > 0)], rng=rng), Structure([cloud(rng, 5, 0.6), cloud(rng, 4, 0.6)], rng=rng, arity=2), Structure([cloud(rng, 1, 3)])]
        instances = [(rng.choice(models), placed(rng), rng.choice((0, 0, NO_CULLING, COUNTERCLOCKWISE, OPAQUE, NON_OPAQUE)), 1 << rng.randrange(32) | 1 << rng.randrange(32),
                      rng.getrandbits(32)) for _ in range(30)]
        for arity in (8, 2):
            scene = Structure(instances=instances, rng=rng, arity=arity)
            rays = aim(rng, 200)
            for given in ({}, {'cull': 1}, {'cull': 2, 'winding': 1}, {'opacity_cull': 2}, {'opacity_cull': 1}, {'opacity_cull': 1, 'forced': 2}, {'mask': 0xffff}):
                with self.subTest(given, arity=arity):
                    self.compare(scene, rays, intersect(scene, rays, **given), **given)
            with self.subTest('a mask of its own for each ray', arity=arity):       # of 32 bits: instances whose masks differ by a multiple of eight are apart
                masks = [1 << rng.randrange(32) | 1 << rng.randrange(32) | 1 << rng.randrange(32) for _ in rays]
                self.compare(scene, rays, intersect(scene, rays, masks=masks), 0.02, masks=masks)

    def test_matrices_and_data(self):
        rng = random.Random(6)
        data = [bytes(12 * 30), bytes(20 * 10)]
        model = Structure([cloud(rng, 30, 1.5), cloud(rng, 10, 1.5)], data=data, rng=rng)
        scene = Structure(instances=[(model, placed(rng), 0, 1, n) for n in range(12)], rng=rng)
        rays = aim(rng, 300)
        hits = 0
        for g in intersect(scene, rays, world=True):
            if not g[0]:
                self.assertEqual(0, g[4])
                continue
            hits += 1
            self.assertEqual(model.address + 128 + 2 * 16 + (g[2] * 12 if g[3] == 0 else 360 + g[2] * 20), g[4])
            matrix = scene.instances[g[5]][1]
            for columns, rows in ((g[9:13], inverse(matrix)), (g[13:17], matrix)):
                for i in range(3):
                    for j in range(4):
                        self.assertAlmostEqual(rows[i][j], columns[j][i], delta=1e-3 * max(1, abs(rows[i][j])))
        self.assertGreater(hits, 50)
        got = [g for g in intersect(model, rays) if g[0]]
        self.assertTrue(got and all(g[4] == model.address + 160 + (g[2] * 12 if g[3] == 0 else 360 + g[2] * 20) for g in got))
        bare = Structure([model.geometries[0]])
        self.assertEqual({0}, {g[4] for g in intersect(bare, rays)})

    def test_a_callback_reads_the_same(self):
        rng = random.Random(13)
        model = Structure([cloud(rng, 30, 0.4), cloud(rng, 10, 0.4)], data=[bytes(12 * 30), bytes(20 * 10)], rng=rng)
        rays = aim(rng, 300)
        for scene in (model, Structure(instances=[(model, placed(rng), 0, 1, 50 + n) for n in range(6)], rng=rng)):
            pairs = list(zip(intersect(scene, rays, world=bool(scene.instances)), intersect(scene, rays, world=bool(scene.instances), callback=True)))
            for returned, read in pairs:
                self.assertEqual(returned if returned[0] else returned[:2], read if read[0] else read[:2])
            self.assertGreater(sum(r[0] == 1 for r, _ in pairs), 50)
            self.assertGreater(sum(r[0] == 0 for r, _ in pairs), 50)

    def test_any_hit(self):
        rng = random.Random(7)
        scene = Structure([cloud(rng, 100)], rng=rng, arity=4)
        rays = aim(rng, 800)
        found = 0
        for ray, g in zip(rays, intersect(scene, rays, any=True)):
            want, unsure = nearest(scene, ray)
            if unsure:
                continue
            self.assertEqual(bool(want), bool(g[0]))
            if want:                                                                  # what it returns lies on the ray
                found += 1
                t, u, v, front, inside = scene.geometries[0][g[2]].hit(ray.origin, ray.direction)
                self.assertGreater(inside, -1e-3)
                self.assertAlmostEqual(t, g[1], delta=1e-3)
        self.assertGreater(found, 100)

    def test_invalid_rays(self):
        scene = Structure([[Triangle([(-9, -9, 5), (0, 9, 5), (9, -9, 5)])]])
        inf, nan = math.inf, math.nan
        good = [Ray((0, 0, 0), (0, 0, 1)), Ray((0, 0, 0), (0, 0, 1), 0, inf), Ray((0, 0, 0), (0, 0, 1e-3), 0, inf), Ray((0, 0, 0), (0, 0, 1), 4, 6)]
        bad = [Ray((nan, 0, 0), (0, 0, 1)), Ray((0, inf, 0), (0, 0, 1)), Ray((0, 0, 0), (0, 0, 0)), Ray((0, 0, 0), (0, nan, 1)), Ray((0, 0, 0), (0, 0, inf)), Ray((0, 0, 0), (0, 0, 1), nan),
               Ray((0, 0, 0), (0, 0, 1), 0, nan), Ray((0, 0, 0), (0, 0, 1), 6, 4), Ray((0, 0, 0), (0, 0, 1), -1), Ray((0, 0, 0), (0, 0, 1), inf, inf)]
        self.assertEqual([1] * len(good) + [0] * len(bad), [g[0] for g in intersect(scene, good + bad)])
        nothing = Structure()
        nothing.address = 0
        self.assertEqual([0], [g[0] for g in intersect(nothing, good[:1])])
        self.assertEqual([0], [g[0] for g in intersect(Structure(), good[:1])])


class Functions(unittest.TestCase):
    """Intersection functions: one that takes triangles by their number, one that cuts a corner off, and one that finds balls in boxes."""
    DECLARATIONS = """
declare float @air.dot.v3f32(<3 x float>, <3 x float>)
declare float @air.sqrt.f32(float)
define i1 @even(i32 %n, ptr addrspace(5) %payload) {
%second = getelementptr [2 x i32], ptr addrspace(5) %payload, i32 0, i32 1
%calls = load i32, ptr addrspace(5) %second
%more = add i32 %calls, 1
store i32 %more, ptr addrspace(5) %second
%which = load i32, ptr addrspace(5) %payload
%bit = and i32 %n, 1
%r = icmp eq i32 %bit, %which
ret i1 %r }
define { i8, i8 } @corner(<2 x float> %weights, float %t, float %most, i1 %front) {
%u = extractelement <2 x float> %weights, i32 0
%small = fcmp olt float %u, 5.0e-01
%near = fcmp ole float %t, %most
%some = and i1 %small, %near
%r = and i1 %some, %front
%b = zext i1 %r to i8
%a = insertvalue { i8, i8 } poison, i8 %b, 0
%all = insertvalue { i8, i8 } %a, i8 GOON, 1
ret { i8, i8 } %all }
define { float, i1 } @ball(<3 x float> %o, <3 x float> %d, float %least, float %most, i16 %g, i32 %n, ptr addrspace(2) %balls, i32 %instance) {
%wide = zext i16 %g to i32
%first = mul i32 %wide, 16
%which = add i32 %first, %n
%place = getelementptr <4 x float>, ptr addrspace(2) %balls, i32 %which
%ball = load <4 x float>, ptr addrspace(2) %place
%c = shufflevector <4 x float> %ball, <4 x float> poison, <3 x i32> <i32 0, i32 1, i32 2>
%radius = extractelement <4 x float> %ball, i32 3
%l = fsub <3 x float> %c, %o
%a = call float @air.dot.v3f32(<3 x float> %d, <3 x float> %d)
%h = call float @air.dot.v3f32(<3 x float> %l, <3 x float> %d)
%ll = call float @air.dot.v3f32(<3 x float> %l, <3 x float> %l)
%rr = fmul float %radius, %radius
%cc = fsub float %ll, %rr
%hh = fmul float %h, %h
%ac = fmul float %a, %cc
%disc = fsub float %hh, %ac
%meets = fcmp oge float %disc, 0.0
%root = call float @air.sqrt.f32(float %disc)
%down = fsub float %h, %root
%up = fadd float %h, %root
%t0 = fdiv float %down, %a
%t1 = fdiv float %up, %a
%outside = fcmp oge float %t0, %least
%t = select i1 %outside, float %t0, float %t1
%after = fcmp oge float %t, %least
%before = fcmp ole float %t, %most
%between = and i1 %after, %before
%is = and i1 %between, %meets
%r = insertvalue { float, i1 } poison, float %t, 0
%all = insertvalue { float, i1 } %r, i1 %is, 1
ret { float, i1 } %all }
define i1 @other(ptr addrspace(2) %data) {
%word = load i32, ptr addrspace(2) %data
%r = icmp eq i32 %word, 0
ret i1 %r }
"""
    # The other one is for the other way to say which function a geometry has.
    METADATA = """
!air.intersection = !{!100, !101, !102, !103}
!100 = !{ptr @even, !{!{!"air.accept_intersection"}}, !{!{i32 0, !"air.primitive_id"}, !{i32 1, !"air.payload"}}, !"air.triangle", !"air.instancing", !"air.triangle_data"TAG}
!101 = !{ptr @corner, !{!{!"air.accept_intersection"}, !{!"air.continue_search"}}, !{!{i32 0, !"air.barycentric_coord"}, !{i32 1, !"air.distance"},
!{i32 2, !"air.max_distance"}, !{i32 3, !"air.front_facing"}}, !"air.triangle", !"air.instancing", !"air.triangle_data"TAG}
!102 = !{ptr @ball, !{!{!"air.distance"}, !{!"air.accept_intersection"}}, !{!{i32 0, !"air.origin"}, !{i32 1, !"air.direction"}, !{i32 2, !"air.min_distance"},
!{i32 3, !"air.max_distance"}, !{i32 4, !"air.geometry_id"}, !{i32 5, !"air.primitive_id"}, !{i32 6, BALLS}, !{i32 7, !"air.instance_id"}},
!"air.bounding_box", !"air.instancing", !"air.triangle_data"TAG}
!103 = !{ptr @other, !{!{!"air.accept_intersection"}}, !{!{i32 0, WORD}}, !"air.triangle", !"air.instancing", !"air.triangle_data"OF}
"""

    def scene(self, rng):
        self.balls = [(*[rng.uniform(-2, 2) for _ in range(3)], rng.uniform(0.3, 0.9)) for _ in range(28)]
        boxes = [Box([x - r for x in c], [x + r for x in c], rng.random() < 0.5) for *c, r in self.balls]
        half = lambda n: n % 3 == 0                    # opaque triangles have no function
        models = [Structure([cloud(rng, 20, 1, half), cloud(rng, 20, 1, half)], offsets=[0, 1], rng=rng), Structure([boxes[:16], boxes[16:]], offsets=[0, 2], rng=rng)]
        return Structure(instances=[(models[n % 2], placed(rng), 0, 0xffffffff, n, 3 * (n % 2) + 6 * (n > 7)) for n in range(12)], rng=rng)

    # By what the instance and the geometry add up to; the later instances have none.
    TABLE = ['even', 'corner', None, 'ball', None, 'ball', None, None, None, None, None, None]

    def hits(self, scene, ray, table, which):
        """All that the ray's functions accept: (distance, instance, geometry, number); and whether rounding may change them."""
        found, unsure = [], False
        for instance, matrix, _, _, g, n, p in scene.primitives():
            back = inverse(matrix)
            origin, direction = moved(back, ray.origin), moved(back, ray.direction, 0)
            structure, offset = scene.instances[instance][0], scene.instances[instance][5]
            name = table(offset, structure.offsets[g], g)
            if p.box:
                *c, r = self.balls[16 * g + n]
                l = sub(c, origin)
                a, h, cc = dot(direction, direction), dot(l, direction), dot(l, l) - r * r
                disc = h * h - a * cc
                unsure |= abs(disc) < 1e-2 * a
                if name and disc >= 0: found.append(((h - math.sqrt(disc)) / a, instance, g, n))
                continue
            hit = p.hit(origin, direction)
            if not hit or hit[4] < -1e-3 or not 0 < hit[0]: continue
            t, u, v, front, inside = hit
            unsure |= inside < 1e-3 or abs(u - 0.5) < 1e-3
            if p.opaque or not name or (n & 1) == which if name != 'corner' or p.opaque else u < 0.5 and front: found.append((t, instance, g, n))
        return sorted(found), unsure

    def intersect(self, scene, rays, which, buffer=False, goes_on=1, table=None, base=0, multiplier=0, callback=False):
        balls = lab.Buffer(struct.pack('<112f', *(x for ball in self.balls for x in ball)))
        fields = HIT + ['i32'] * buffer + INSTANCED + TRIANGLE
        tags = '.intersection_function_buffer' * buffer + '.instancing.triangle_data' + '.user_data' * buffer
        form = '{ ptr addrspace(9), ptr addrspace(5) }' if callback else '{ ' + ', '.join(fields) + ' }'
        name = '@air.intersect' + '_direct_access' * callback + tags
        kinds = [F3, F3, 'float', 'float', 'ptr addrspace(1)', 'i32', 'ptr addrspace(1)', *(['i64', 'i64', 'ptr addrspace(1)'] if buffer else []), 'ptr', 'i64', *['i32'] * 9, 'i1', 'i1',
                 *['i32', 'i32'] * buffer]
        handles = [lab.function_handle(f) if f else 0 for f in table or self.TABLE]
        if buffer:                                     # further data of the application's between the handles
            memory = lab.Buffer(b''.join(struct.pack('<3Q', h, 2 ** 64 - 1, 2 ** 64 - 1) for h in handles))
            data = f'i64 {24 * len(handles)}, i64 24, ptr addrspace(1) %balls, '
        else:
            memory, data = lab.function_table(table or self.TABLE, [balls.address]), ''
        body = f"""%payload = alloca [2 x i32]
store i32 {which}, ptr %payload
%calls = getelementptr [2 x i32], ptr %payload, i32 0, i32 1
store i32 0, ptr %calls
%balls = inttoptr i64 {balls.address} to ptr addrspace(1)
%h = call {form} {name}(<3 x float> %x0, <3 x float> %x1, float %x2, float %x3, ptr addrspace(1) %scene, i32 -1, ptr addrspace(1) %table, {data}ptr %payload, i64 8, {parameters(instanced=True)}{f", i32 {base}, i32 {multiplier}" * buffer})
"""
        declarations = f'declare {form} {name}({", ".join(kinds)})' + self.DECLARATIONS.replace('GOON', str(goes_on))
        reads = [('type', 'i32'), ('distance', 'float'), ('primitive_id', 'i32'), ('geometry_id', 'i32'), ('instance_id', 'i32'), *[('function_id', 'i32')] * buffer]
        if callback:                                   # what was passed is as it was, and the callback has the other
            body += '%q = extractvalue { ptr addrspace(9), ptr addrspace(5) } %h, 0\n%after = extractvalue { ptr addrspace(9), ptr addrspace(5) } %h, 1\n'
            for n, (what, t) in enumerate(reads):
                body += f'%r{n if n < 5 else 7} = call {t} @air.get_{what}_intersection_result{tags}(ptr addrspace(9) %q)\n'
                declarations += f'declare {t} @air.get_{what}_intersection_result{tags}(ptr addrspace(9))\n'
            declarations += f'declare void @air.release_intersect_payload{tags}(ptr addrspace(5), i64)\n'
            body += f'%counted = getelementptr [2 x i32], ptr addrspace(5) %after, i32 0, i32 1\n%r5 = load i32, ptr addrspace(5) %counted\n%r6 = load i32, ptr %calls\n'
            body += f'call void @air.release_intersect_payload{tags}(ptr addrspace(5) %after, i64 8)\n'
        else:
            places = [0, 1, 2, 3, 5 + buffer, *[5] * buffer]
            body += ''.join(f'%r{n if n < 5 else 7} = extractvalue {form} %h, {at}\n' for n, at in enumerate(places)) + '%r5 = load i32, ptr %calls\n%r6 = add i32 0, 0\n'
        ways = [('!"air.buffer", !"air.location_index", i32 0, i32 1, !"air.read"', ''), ('!"air.user_data_buffer"', ', !"air.intersection_function_buffer"')]
        metadata = self.METADATA
        for name, text in zip(['BALLS', 'TAG', 'WORD', 'OF'], ways[buffer] + ways[not buffer]): metadata = metadata.replace(name, text)
        return run(body, declarations, ['i32', 'float', *['i32'] * (5 + buffer)], scene, rays, table=memory.address, metadata=metadata)

    def compare(self, scene, rays, got, table, which):
        checked = missed = 0
        for n, (ray, g) in enumerate(zip(rays, got)):
            hits, unsure = self.hits(scene, ray, table, which)
            if unsure or (len(hits) > 1 and hits[1][0] - hits[0][0] < 1e-3):
                continue
            if not hits:
                missed += 1
                self.assertEqual((0, ray.most), g[:2], n)
                continue
            checked += 1
            t, instance, geometry, number = hits[0]
            self.assertEqual((2 if instance % 2 else 1, number, geometry, instance), (g[0], g[2], g[3], g[4]), n)
            self.assertAlmostEqual(t, g[1], delta=5e-4 * max(1, t))
        self.assertGreater(checked, 80)
        self.assertGreater(missed, 5)

    def test_a_table_has_the_function_of_a_geometry(self):
        rng = random.Random(9)
        scene, rays = self.scene(rng), aim(rng, 300)
        table = lambda instance, geometry, _: self.TABLE[instance + geometry]
        for which in (0, 1):
            got = self.intersect(scene, rays, which)
            self.compare(scene, rays, got, table, which)
            self.assertTrue(any(g[5] for g in got) and not all(g[5] for g in got))
        self.compare(scene, rays, self.intersect(scene, rays, 0, table=[None] * 12), lambda *_: None, 0)

    def test_a_buffer_has_the_function_of_a_geometry(self):
        rng = random.Random(10)
        scene, rays = self.scene(rng), aim(rng, 300)
        table = ['ball', 'even', 'corner', None, 'ball', 'ball', None, None, None, None, None, None]
        got = self.intersect(scene, rays, 0, buffer=True, table=table, base=1, multiplier=1)
        self.compare(scene, rays, got, lambda instance, _, geometry: table[1 + instance + geometry], 0)
        for g in got:
            if g[0]: self.assertEqual(1 + scene.instances[g[4]][5] + g[3], g[7])
        self.assertEqual([g if g[0] else (*g[:2], g[5]) for g in got],
                         [g if g[0] else (*g[:2], g[5]) for g in self.intersect(scene, rays, 0, buffer=True, table=table, base=1, multiplier=1, callback=True)])

    def test_a_function_ends_the_search(self):
        rng = random.Random(11)
        scene, rays = self.scene(rng), aim(rng, 200)
        table = ['corner', 'corner', None, *[None] * 9]
        sooner = 0
        for ray, g in zip(rays, self.intersect(scene, rays, 0, goes_on=0, table=table)):
            hits, unsure = self.hits(scene, ray, lambda instance, geometry, _: table[instance + geometry], 0)
            if unsure: continue
            self.assertEqual(bool(hits), bool(g[0]))
            if hits:
                self.assertIn(g[2:5], [(n, geometry, instance) for _, instance, geometry, n in hits])
                sooner += abs(hits[0][0] - g[1]) > 1e-3
        self.assertGreater(sooner, 0)


class Levels(unittest.TestCase):
    """Instances of structures that have instances themselves."""
    MOST = 3                                           # of them in each other

    def scene(self, rng):
        opaque = lambda n: n % 3 > 0
        models = [Structure([cloud(rng, 12, 0.8, opaque)], rng=rng), Structure([cloud(rng, 4, 1.2), cloud(rng, 6, 0.8, opaque)], rng=rng, arity=2)]
        for count in (3, 4, 5):                        # each has some of all that is there already
            of = [rng.choice(models[:2]), models[-1], *(rng.choice(models) for _ in range(count - 2))]
            models.append(Structure(instances=[(m, placed(rng, 0.6, 1), rng.choice((0, 0, COUNTERCLOCKWISE)), rng.choice((3, 1, 2)), rng.getrandbits(32)) for m in of], rng=rng,
                                    arity=rng.choice((2, 8))))
        return models[-1]

    def models(self, structure, mask, levels, path=(), users=(), matrix=((1, 0, 0, 0), (0, 1, 0, 0), (0, 0, 1, 0)), flags=0):
        """What a ray may come to: (structure of triangles, path, users, matrix, its inverse, flags of the last instance)."""
        if structure.geometries: yield structure, path, users, matrix, inverse(matrix), flags
        for i, (child, placement, own, instance_mask, user) in enumerate(structure.instances):
            if len(path) == levels or not mask & instance_mask: continue
            product = [[sum(matrix[r][k] * placement[k][c] for k in range(3)) + (matrix[r][3] if c == 3 else 0) for c in range(4)] for r in range(3)]
            yield from self.models(child, mask, levels, (*path, i), (*users, user), product, own)

    def found(self, models, ray, takes):
        """All that it meets: (distance, path, users, geometry, number, u, v, front, matrix, how far inside)."""
        for structure, path, users, matrix, back, flags in models:
            origin, direction = moved(back, ray.origin), moved(back, ray.direction, 0)
            for g, primitives in enumerate(structure.geometries):
                for n, p in enumerate(primitives):
                    hit = p.hit(origin, direction)
                    if hit and hit[4] > -1e-3 and ray.least < hit[0] < ray.most and (p.opaque or takes(path, n)):
                        yield (hit[0], path, users, g, n, hit[1], hit[2], hit[3] ^ bool(flags & COUNTERCLOCKWISE), matrix, hit[4])

    OUTPUTS = ['i32', 'float', 'i32', 'i32', 'i32', *TRIANGLE, *WORLD, *['i32'] * (2 * MOST)]

    def compare(self, models, rays, got, takes=lambda *_: True):
        depths = set()
        for n, (ray, g) in enumerate(zip(rays, got)):
            found = sorted(self.found(models, ray, takes), key=lambda f: f[0])
            if any(f[9] < 1e-3 for f in found) or (len(found) > 1 and found[1][0] - found[0][0] < 2e-3): continue
            if not found:
                self.assertEqual((0, ray.most), g[:2], n)
                continue
            distance, path, users, geometry, number, u, v, front, matrix, _ = found[0]
            depths.add(len(path))
            self.assertEqual((1, number, geometry, len(path)), (g[0], g[2], g[3], g[4]), n)
            self.assertEqual((path, users), (g[15:15 + len(path)], g[15 + self.MOST:15 + self.MOST + len(path)]), n)
            self.assertAlmostEqual(distance, g[1], delta=1e-3 * max(1, distance))
            self.assertAlmostEqual(u, g[5][0], delta=1e-2)
            self.assertAlmostEqual(v, g[5][1], delta=1e-2)
            self.assertEqual(front, bool(g[6]))
            for columns, rows in ((g[7:11], inverse(matrix)), (g[11:15], matrix)):
                for i in range(3):
                    for j in range(4): self.assertAlmostEqual(rows[i][j], columns[j][i], delta=2e-3 * max(1, *map(abs, rows[i])))
        return depths

    def intersect(self, scene, rays, levels, mask, table=None, declarations='', metadata=''):
        form = '{ ' + ', '.join(HIT + ['i8'] + TRIANGLE + WORLD) + ' }'
        kinds = [F3, F3, 'float', 'float', 'ptr addrspace(1)', 'i32', 'ptr addrspace(1)', 'ptr', 'i64', 'i8', 'ptr', 'ptr', *['i32'] * 9, 'i1', 'i1']
        body = f"""%ids = alloca [{self.MOST} x i32]
%users = alloca [{self.MOST} x i32]
%h = call {form} @air.intersect.multi_level_instancing.triangle_data.world_space_data(<3 x float> %x0, <3 x float> %x1, float %x2, float %x3, ptr addrspace(1) %scene, i32 {mask}, ptr addrspace(1) {"%table" if table else "null"}, ptr null, i64 0, i8 {levels + 1}, ptr %ids, ptr %users, {parameters(instanced=True)})
%count = extractvalue {form} %h, 5
%r4 = zext i8 %count to i32
""" + ''.join(f'%r{n} = extractvalue {form} %h, {n + (n > 4)}\n' for n in range(15) if n != 4) + ''.join(
            f'%word{n} = getelementptr [{self.MOST} x i32], ptr {("%ids", "%users")[n // self.MOST]}, i32 0, i32 {n % self.MOST}\n%r{15 + n} = load i32, ptr %word{n}\n' for n in range(2 * self.MOST))
        return run(body, f'declare {form} @air.intersect.multi_level_instancing.triangle_data.world_space_data({", ".join(kinds)})\n' + declarations, self.OUTPUTS, scene, rays,
                   table=table, metadata=metadata)

    def test_the_way_to_the_nearest(self):
        rng = random.Random(12)
        for levels, mask in ((3, 1), (3, 2), (2, 1), (1, 3)):
            depths = set()
            for _ in range(4):
                scene, rays = self.scene(rng), aim(rng, 120)
                got = self.intersect(scene, rays, levels, mask)
                self.assertEqual({0}, {g[4] for g in got if not g[0]})
                depths |= self.compare(list(self.models(scene, mask, levels)), rays, got)
            self.assertIn(levels, depths)

    def test_a_function_gets_the_way(self):
        rng = random.Random(14)
        function = """
define i1 @way(ptr %ids, i8 %count, ptr %users, i8 %again, i32 %n) {
%wide = zext i8 %count to i64
%at = sub i64 %wide, 1
%place = getelementptr i32, ptr %ids, i64 %at
%id = load i32, ptr %place
%sum = add i32 %id, %n
%odd = and i32 %sum, 1
%taken = icmp ne i32 %odd, 0
%same = icmp eq i8 %count, %again
%r = and i1 %taken, %same
ret i1 %r }
"""
        metadata = """
!air.intersection = !{!100}
!100 = !{ptr @way, !{!{!"air.accept_intersection"}}, !{!{i32 0, !"air.instance_id"}, !{i32 1, !"air.instance_id_count"}, !{i32 2, !"air.user_instance_id"},
!{i32 3, !"air.user_instance_id_count"}, !{i32 4, !"air.primitive_id"}}, !"air.triangle", !"air.multi_level_instancing", !"air.triangle_data"}
"""
        table, depths = lab.function_table(['way'] * 4, []), set()
        for _ in range(3):
            scene, rays = self.scene(rng), aim(rng, 120)
            got = self.intersect(scene, rays, 3, 1, table.address, function, metadata)
            depths |= self.compare(list(self.models(scene, 1, 3)), rays, got, lambda path, n: (path[-1] + n) & 1)
        self.assertIn(3, depths)

    def test_a_query_goes_the_same_way(self):
        rng = random.Random(15)
        tags = '.multi_level_instancing.triangle_data.world_space_data'
        matrix, declared = '{ ' + ', '.join([F3] * 4) + ' }', []

        def call(t, name, kinds='', values=''):
            declared.append(f'declare {t} @air.{name}_intersection_query{tags}({", ".join(["ptr"] * (name != "allocate") + ([kinds] if kinds else []))})')
            return f'call {t} @air.{name}_intersection_query{tags}({", ".join(["ptr %q"] * (name != "allocate") + ([values] if values else []))})\n'
        reads = [('get_committed_intersection_type', 'i32'), ('get_committed_distance', 'float'), ('get_committed_primitive_id', 'i32'), ('get_committed_geometry_id', 'i32'),
                 ('get_committed_instance_count', 'i8'), ('get_committed_triangle_barycentric_coord', '<2 x float>'), ('is_committed_triangle_front_facing', 'i1')]
        for levels, mask in ((3, 1), (2, 3)):
            depths = set()
            for _ in range(3):
                declared.clear()
                body = f'%q = {call("ptr", "allocate", "i8", f"i8 {levels + 1}")}' + call('void', 'reset', f'{F3}, {F3}, float, float, ptr addrspace(1), {"i32, " * 10}i1, i1', (
                    f'{F3} %x0, {F3} %x1, float %x2, float %x3, ptr addrspace(1) %scene, i32 {mask}, {parameters(instanced=True)}')) + 'br label %loop\nloop:\n%more = '
                body += call('i1', 'next', 'i8', f'i8 {levels + 1}') + 'br i1 %more, label %candidate, label %done\ncandidate:\n'
                body += call('void', 'commit_triangle_intersection') + 'br label %loop\ndone:\n'
                body += ''.join(f'%{"count" if n == 4 else f"r{n}"} = {call(t, name)}' for n, (name, t) in enumerate(reads)) + '%r4 = zext i8 %count to i32\n'
                for k, name in enumerate(('world_to_object', 'object_to_world')):
                    body += f'%m{k} = {call(matrix, f"get_committed_{name}_transform")}' + ''.join(f'%r{7 + 4 * k + i} = extractvalue {matrix} %m{k}, {i}\n' for i in range(4))
                for n in range(2 * self.MOST):
                    body += f'%r{15 + n} = {call("i32", "get_committed_" + "user_" * (n // self.MOST) + "instance_id", "i32", f"i32 {n % self.MOST}")}'
                scene, rays = self.scene(rng), aim(rng, 120)
                depths |= self.compare(list(self.models(scene, mask, levels)), rays, run(body, '\n'.join(dict.fromkeys(declared)), self.OUTPUTS, scene, rays))
            self.assertIn(levels, depths)


class Queries(unittest.TestCase):
    def test_every_candidate(self):
        """A loop that rejects each candidate counts them all; one that commits what an own rule takes finds the nearest of those."""
        rng = random.Random(8)
        scene = Structure([cloud(rng, 40, 1, lambda n: False), [Box(low := [rng.uniform(-4, 3) for _ in range(3)], [x + rng.uniform(0.3, 2) for x in low], False) for _ in range(20)]], rng=rng)
        rays = aim(rng, 500)
        get = lambda name, t, which='candidate': (f'air.get_{which}_{name}_intersection_query.triangle_data', t)
        calls = {'type': get('intersection_type', 'i32'), 'number': get('primitive_id', 'i32'), 'distance': get('triangle_distance', 'float'),
                 'committed': get('intersection_type', 'i32', 'committed'), 'nearest': get('distance', 'float', 'committed'), 'geometry': get('geometry_id', 'i32', 'committed'),
                 'primitive': get('primitive_id', 'i32', 'committed'), 'weights': get('triangle_barycentric_coord', '<2 x float>', 'committed')}
        call = lambda name: f'call {calls[name][1]} @{calls[name][0]}(ptr %q)'
        declarations = ''.join(f'declare {t} @{name}(ptr)\n' for name, t in calls.values()) + f"""
declare ptr @air.allocate_intersection_query.triangle_data()
declare void @air.deallocate_intersection_query.triangle_data(ptr)
declare void @air.reset_intersection_query.triangle_data(ptr, {F3}, {F3}, float, float, ptr addrspace(1), {'i32, ' * 9}i1)
declare i1 @air.next_intersection_query.triangle_data(ptr)
declare void @air.commit_triangle_intersection_intersection_query.triangle_data(ptr)
declare void @air.commit_bounding_box_intersection_intersection_query.triangle_data(ptr, float)
"""
        body = f"""%q = call ptr @air.allocate_intersection_query.triangle_data()
call void @air.reset_intersection_query.triangle_data(ptr %q, {F3} %x0, {F3} %x1, float %x2, float %x3, ptr addrspace(1) %scene, {parameters()})
%seen = alloca i32
%boxes = alloca i32
store i32 0, ptr %seen
store i32 0, ptr %boxes
br label %loop
loop:
%more = call i1 @air.next_intersection_query.triangle_data(ptr %q)
br i1 %more, label %candidate, label %done
candidate:
%type = {call('type')}
%number = {call('number')}
%even = and i32 %number, 1
%taken = icmp eq i32 %even, 0
%box = icmp eq i32 %type, 2
br i1 %box, label %of_box, label %of_triangle
of_triangle:
%s0 = load i32, ptr %seen
%s1 = add i32 %s0, 1
store i32 %s1, ptr %seen
%take = and i1 %taken, %commits
br i1 %take, label %commit, label %loop
commit:
call void @air.commit_triangle_intersection_intersection_query.triangle_data(ptr %q)
br label %loop
of_box:
%held = load i32, ptr %boxes
%next = add i32 %held, 1
store i32 %next, ptr %boxes
br label %loop
done:
%r0 = load i32, ptr %seen
%r1 = load i32, ptr %boxes
%r2 = {call('committed')}
%r3 = {call('nearest')}
%r4 = {call('geometry')}
%r5 = {call('primitive')}
%r6 = {call('weights')}
call void @air.deallocate_intersection_query.triangle_data(ptr %q)"""
        for commits in (False, True):
            got = run('%commits = icmp eq i32 0, ' + ('0\n' if commits else '1\n') + body, declarations, ['i32', 'i32', 'i32', 'float', 'i32', 'i32', '<2 x float>'], scene, rays)
            checked = 0
            for ray, g in zip(rays, got):
                hits = [(n, h) for n, t in enumerate(scene.geometries[0]) if (h := t.hit(ray.origin, ray.direction)) and h[4] > -1e-3 and h[0] > 0]
                spans = [b.hit(ray.origin, ray.direction) for b in scene.geometries[1]]
                if any(h[4] < 1e-3 for _, h in hits) or any(abs(a - b) < 1e-3 for a, b in spans):
                    continue
                checked += 1
                if not commits:
                    self.assertEqual((len(hits), sum(a <= b and b > 0 for a, b in spans), 0), g[:3])
                    continue
                taken = min(((h, n) for n, h in hits if n % 2 == 0), default=None)
                self.assertEqual(bool(taken), g[2] == 1)
                if taken:
                    self.assertEqual((0, taken[1]), g[4:6])
                    self.assertAlmostEqual(taken[0][0], g[3], delta=2e-3)
                    self.assertAlmostEqual(taken[0][1], g[6][0], delta=2e-3)
                    self.assertAlmostEqual(taken[0][2], g[6][1], delta=2e-3)
            self.assertGreater(checked, 300)


if __name__ == '__main__':
    unittest.main()
