# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Every family of AIR's arithmetic, conversion and simdgroup functions, run and compared with values worked out here."""
import math
import random
import struct
import unittest

import air
import lab

inf, nan = math.inf, math.nan
F, H, I = 'float', 'half', 'i32'
GENERAL = [0.0, -0.0, 0.1, -0.1, 0.5, 1.0, -1.0, 1.5, 2.5, -2.5, 3.75, -7.25, 100.0, 1e-4, 1000.5]
UNIT = [0.0, -0.0, 0.1, -0.1, 0.25, -0.3, 0.5, -0.5, 0.75, -0.99, 1.0, -1.0, 1e-3]
POSITIVE = [1e-4, 0.1, 0.5, 1.0, 1.5, 2.0, 10.0, 100.0, 1000.0]
SMALL = [0.0, 0.01, -0.01, 0.1, -0.2, 0.3, 0.5, -0.7, 1.0, -1.5, 2.0, 4.0, -4.0]
WHOLE = [0, 1, -1, 2, 7, -8, 255, 256, -32768, 65535, 0x12345678, -0x80000000, 0x7fffffff]


def signed(x, bits):
    x &= (1 << bits) - 1
    return x - (1 << bits) if x >> (bits - 1) else x


def unsigned(x, bits=32):
    return x & ((1 << bits) - 1)


def c_round(x):
    return math.copysign(math.floor(abs(x) + 0.5), x)


def rint(x):
    return math.copysign(float(round(x)), x)


def fract(x):
    return min(x - math.floor(x), float.fromhex('0x1.fffffep-1'))


def clamp(x, low, high):
    return min(max(x, low), high)


def pairs(xs, ys):
    return [(x, y) for x in xs for y in ys]


def bits(x, at, n):
    return x >> at & ((1 << n) - 1)


def single(x):
    return struct.unpack('<f', struct.pack('<f', x))[0]


# name: ([types of the operands], type of the result, operands, expected value, relative tolerance)
UNARY = {
    'fabs': (GENERAL, abs, 0), 'floor': (GENERAL, math.floor, 0), 'ceil': (GENERAL, math.ceil, 0), 'trunc': (GENERAL, math.trunc, 0),
    'rint': (GENERAL, rint, 0), 'round': (GENERAL + [0.49999997], c_round, 0), 'fract': (GENERAL + [-1e-9], fract, 1e-5),
    'sign': (GENERAL, lambda x: (x > 0) - (x < 0), 0), 'saturate': (GENERAL + [nan], lambda x: 0 if x != x else clamp(x, 0, 1), 0),
    'sqrt': (POSITIVE + [0.0], math.sqrt, 1e-6), 'rsqrt': (POSITIVE, lambda x: 1 / math.sqrt(x), 1e-6),
    'exp': (SMALL, math.exp, 1e-5), 'exp2': (SMALL, lambda x: 2 ** x, 1e-5), 'exp10': (SMALL, lambda x: 10 ** x, 2e-5),
    'log': (POSITIVE, math.log, 1e-5), 'log2': (POSITIVE, math.log2, 1e-5), 'log10': (POSITIVE, math.log10, 1e-5),
    'sin': (GENERAL, math.sin, 1e-4), 'cos': (GENERAL, math.cos, 1e-4), 'tan': (SMALL, math.tan, 1e-4),
    'sinpi': (SMALL + [2.5, 1e6 + 0.5], lambda x: math.sin(math.pi * math.fmod(x, 2)), 1e-5), 'cospi': (SMALL, lambda x: math.cos(math.pi * x), 1e-5),
    'tanpi': ([0.0, 0.1, -0.2, 0.25, 0.4, 1.2], lambda x: math.tan(math.pi * x), 1e-5),
    'asin': (UNIT, math.asin, 1e-5), 'acos': (UNIT, math.acos, 1e-5), 'atan': (GENERAL, math.atan, 1e-6),
    'sinh': (SMALL, math.sinh, 1e-5), 'cosh': (SMALL, math.cosh, 1e-5), 'tanh': (SMALL + [20.0, -90.0, 1e-3], math.tanh, 1e-5),
    'asinh': (SMALL + [100.0, 1e-3], math.asinh, 1e-5), 'acosh': ([1.0, 1.5, 2.0, 10.0, 100.0], math.acosh, 1e-5),
    'atanh': ([0.0, 0.01, 0.1, -0.2, 0.3, 0.5, -0.9, 0.99], math.atanh, 1e-5),
    'cbrt': (GENERAL, lambda x: math.copysign(abs(x) ** (1 / 3), x), 1e-5), 'log1p': (SMALL + [1e-6, -0.75, 100.0], lambda x: math.log1p(x) if x > -1 else nan, 1e-5),
    'expm1': (SMALL + [1e-6, 20.0, -20.0], math.expm1, 1e-5), 'logb': ([0.0, 0.3, 1.0, -7.5, 1024.0], lambda x: math.frexp(x)[1] - 1.0 if x else -inf, 0),
    'asinpi': (UNIT, lambda x: math.asin(x) / math.pi, 1e-5), 'acospi': (UNIT, lambda x: math.acos(x) / math.pi, 1e-5), 'atanpi': (GENERAL, lambda x: math.atan(x) / math.pi, 1e-6),
}
CASES = {f'{prefix}{name}.f32': ([F], F, [(x,) for x in xs], f, tolerance) for name, (xs, f, tolerance) in UNARY.items() for prefix in ('', 'fast_')}
CASES |= {f'{name}.f16': ([H], H, [(x,) for x in xs if abs(x) < 9 and (x == 0 or abs(x) > 1e-2) and x == x], f, 4e-3)
          for name, (xs, f, _) in UNARY.items() if name not in ('exp10', 'round', 'fract', 'tan', 'tanpi')}
CASES |= {
    'atan2.f32': ([F, F], F, pairs([0.0, 1.0, -1.0, 0.3, -5.0], [1.0, -1.0, 0.5, -4.0, 0.0]), math.atan2, 1e-6),
    'atan2pi.f32': ([F, F], F, pairs([0.0, 1.0, -5.0], [1.0, -1.0, 0.0]), lambda y, x: math.atan2(y, x) / math.pi, 1e-6),
    'hypot.f32': ([F, F], F, pairs([0.0, 3.0, -1e30], [0.0, -4.0, 1e30]), math.hypot, 1e-6), 'mad.f32': ([F, F, F], F, [(2.0, 3.0, 4.0)], lambda x, y, z: x * y + z, 0),
    'pown.f32': ([F, I], F, pairs([0.5, 2.0, -3.0], [-2, 0, 3]), math.pow, 1e-5),
    'rootn.f32': ([F, I], F, [(8.0, 3), (-8.0, 3), (4.0, -2), (-4.0, 2)], lambda x, n: math.copysign(abs(x) ** (1 / n), x) if x > 0 or n % 2 else nan, 1e-5),
    'remainder.f32': ([F, F], F, pairs([5.5, -5.5, 7.0], [2.0, -3.0]), math.remainder, 1e-5),
    'mul24.s.i32': ([I, I], I, [(-300, 7), (4000, 2000)], lambda x, y: x * y, 0), 'mad24.u.i32': ([I, I, I], I, [(300, 7, 5), (4000, 2000, -1)], lambda x, y, z: x * y + z, 0),
    'any_msb.v3i32': (['<3 x i32>'], I, [((0, 1, -1),), ((0, 1, 2),)], lambda x: int(min(x) < 0), 0), 'all_msb.v3i32': (['<3 x i32>'], I, [((-1, 1, -1),), ((-1, -2, -3),)], lambda x: int(max(x) < 0), 0),
    'pow.f32': ([F, F], F, pairs([0.5, 1.0, 2.0, 10.0], [-2.0, 0.0, 0.5, 3.0]) + [(-2.0, 3.0), (-2.0, 2.0), (-2.0, 0.0), (0.0, 2.0)], math.pow, 1e-5),
    'fast_powr.f32': ([F, F], F, pairs([0.5, 1.0, 2.0, 10.0], [-2.0, 0.5, 3.0]), math.pow, 1e-5),
    'fmod.f32': ([F, F], F, pairs([5.5, -5.5, 0.25, 7.0], [2.0, -2.0, 0.75, 3.0]), math.fmod, 1e-5),
    'fmin.f32': ([F, F], F, pairs([1.0, -2.0, nan], [0.5, 3.0]), lambda x, y: y if x != x else min(x, y), 0),
    'fmax.f32': ([F, F], F, pairs([1.0, -2.0, nan], [0.5, 3.0]), lambda x, y: y if x != x else max(x, y), 0),
    'fdim.f32': ([F, F], F, pairs([1.0, -2.0], [0.5, 3.0]), lambda x, y: max(x - y, 0), 0),
    'fmin3.f32': ([F, F, F], F, [(3, 1, 2), (1, 2, 3), (2, 3, 1)], min, 0), 'fmax3.f32': ([F, F, F], F, [(3, 1, 2), (1, 2, 3), (2, 3, 1)], max, 0),
    'fmedian3.f32': ([F, F, F], F, [(3, 1, 2), (1, 2, 3), (2, 3, 1), (1, 1, 5)], lambda *x: sorted(x)[1], 0),
    'clamp.f32': ([F, F, F], F, [(x, -1.0, 2.0) for x in GENERAL], clamp, 0),
    'mix.f32': ([F, F, F], F, [(1.0, 5.0, a) for a in (0.0, 0.25, 0.5, 1.0, 2.0)], lambda x, y, a: x + (y - x) * a, 1e-6),
    'fma.f32': ([F, F, F], F, [(1 + 2 ** -12, 1 - 2 ** -12, -1.0), (2.0, 3.0, 4.0)], lambda x, y, z: x * y + z, 0),
    'ldexp.f32': ([F, I], F, pairs([1.0, -0.75, 3.0], [0, 1, -3, 10]), math.ldexp, 0),
    'abs.s.i32': ([I], I, [(x,) for x in WHOLE], lambda x: signed(abs(x), 32), 0),
    'abs_diff.u.i32': ([I, I], I, [(1, 5), (5, 1), (-1, 1)], lambda x, y: signed(abs(unsigned(x) - unsigned(y)), 32), 0),
    'abs_diff.s.i32': ([I, I], I, [(1, 5), (5, 1), (-1, 1)], lambda x, y: abs(x - y), 0),
    'min.s.i32': ([I, I], I, pairs(WHOLE, [3, -3]), min, 0), 'max.s.i32': ([I, I], I, pairs(WHOLE, [3, -3]), max, 0),
    'min.u.i32': ([I, I], I, pairs(WHOLE, [3, -3]), lambda x, y: signed(min(unsigned(x), unsigned(y)), 32), 0),
    'max.u.i32': ([I, I], I, pairs(WHOLE, [3, -3]), lambda x, y: signed(max(unsigned(x), unsigned(y)), 32), 0),
    'min3.s.i32': ([I, I, I], I, [(3, -1, 2), (1, 2, 3)], min, 0), 'max3.u.i32': ([I, I, I], I, [(3, -1, 2), (1, 2, 3)], lambda *x: signed(max(map(unsigned, x)), 32), 0),
    'median3.s.i32': ([I, I, I], I, [(3, -1, 2), (1, 2, 3), (2, 3, 1)], lambda *x: sorted(x)[1], 0),
    'clamp.s.i32': ([I, I, I], I, [(x, -10, 300) for x in WHOLE], clamp, 0),
    'clamp.u.i32': ([I, I, I], I, [(x, 10, 300) for x in WHOLE], lambda x, a, b: clamp(unsigned(x), a, b), 0),
    'add_sat.s.i32': ([I, I], I, pairs(WHOLE, [1, -1]), lambda x, y: clamp(x + y, -2 ** 31, 2 ** 31 - 1), 0),
    'add_sat.u.i32': ([I, I], I, pairs(WHOLE, [1, -1]), lambda x, y: signed(min(unsigned(x) + unsigned(y), 2 ** 32 - 1), 32), 0),
    'sub_sat.s.i32': ([I, I], I, pairs(WHOLE, [1, -1]), lambda x, y: clamp(x - y, -2 ** 31, 2 ** 31 - 1), 0),
    'sub_sat.u.i32': ([I, I], I, pairs(WHOLE, [1, -1]), lambda x, y: signed(max(unsigned(x) - unsigned(y), 0), 32), 0),
    'hadd.s.i32': ([I, I], I, pairs(WHOLE, [1, -1]), lambda x, y: (x + y) >> 1, 0),
    'hadd.u.i32': ([I, I], I, pairs(WHOLE, [1, -1]), lambda x, y: signed((unsigned(x) + unsigned(y)) >> 1, 32), 0),
    'rhadd.u.i16': (['i16', 'i16'], 'i16', [(1, 2), (-1, 3), (7, 7)], lambda x, y: signed((unsigned(x, 16) + unsigned(y, 16) + 1) >> 1, 16), 0),
    'mul_hi.s.i32': ([I, I], I, pairs(WHOLE, [3, -0x40000000]), lambda x, y: (x * y) >> 32, 0),
    'mul_hi.u.i32': ([I, I], I, pairs(WHOLE, [3, -0x40000000]), lambda x, y: signed((unsigned(x) * unsigned(y)) >> 32, 32), 0),
    'mad_hi.s.i32': ([I, I, I], I, [(x, 0x40000000, 5) for x in WHOLE], lambda x, y, z: signed(((x * y) >> 32) + z, 32), 0),
    'rotate.i32': ([I, I], I, pairs([0x12345678, 1], [0, 1, 4, 31, 32, 33]), lambda x, n: signed(unsigned(x) << n % 32 | unsigned(x) >> (32 - n % 32), 32), 0),
    'popcount.i32': ([I], I, [(x,) for x in WHOLE], lambda x: bin(unsigned(x)).count('1'), 0),
    'popcount.i64': (['i64'], 'i64', [(0,), (-1,), (0x123456789abcdef,)], lambda x: bin(unsigned(x, 64)).count('1'), 0),
    'reverse_bits.i32': ([I], I, [(x,) for x in WHOLE], lambda x: signed(int(f'{unsigned(x):032b}'[::-1], 2), 32), 0),
    'reverse_bits.i16': (['i16'], 'i16', [(1,), (0x1234,), (-2,)], lambda x: signed(int(f'{unsigned(x, 16):016b}'[::-1], 2), 16), 0),
    'extract_bits.u.i32': ([I, I, I], I, [(x, o, n) for x in (0x12345678, -1) for o, n in ((0, 0), (0, 32), (4, 8), (31, 1), (16, 16))], lambda x, o, n: signed(bits(unsigned(x), o, n), 32), 0),
    'extract_bits.s.i32': ([I, I, I], I, [(x, o, n) for x in (0x12345678, -1, 0x00f0) for o, n in ((0, 0), (0, 32), (4, 4), (4, 8), (31, 1))], lambda x, o, n: signed(bits(unsigned(x), o, n), n) if n else 0, 0),
    'insert_bits.u.i32': ([I, I, I, I], I, [(-1, 0x5a, o, n) for o, n in ((0, 0), (0, 32), (4, 8), (24, 8))],
                          lambda x, y, o, n: signed(unsigned(x) & ~(((1 << n) - 1) << o) | (y & ((1 << n) - 1)) << o, 32), 0),
    'llvm.bswap.i32': ([I], I, [(x,) for x in WHOLE], lambda x: signed(int.from_bytes(unsigned(x).to_bytes(4, 'little'), 'big'), 32), 0),
    'llvm.fshl.i32': ([I, I, I], I, [(0x12345678, -2, n) for n in (0, 1, 8, 31)], lambda x, y, n: signed((unsigned(x) << 32 | unsigned(y)) << n >> 32, 32), 0),
    'llvm.fshr.i32': ([I, I, I], I, [(0x12345678, -2, n) for n in (0, 1, 8, 31, 32)], lambda x, y, n: signed((unsigned(x) << 32 | unsigned(y)) >> n % 32, 32), 0),
    'llvm.usub.sat.i32': ([I, I], I, [(1, 5), (5, 1), (-1, 1)], lambda x, y: signed(max(unsigned(x) - unsigned(y), 0), 32), 0),
}
ZERO_IS_DEFINED = {f'{name}.{t}': ([t], t, [(x,) for x in (0, 1, 2, 255, 0x1000, -1, -2 ** (n - 1))], f, 0) for t, n in (('i16', 16), ('i32', 32), ('i64', 64)) for name, f in (
    ('clz', lambda x, n=n: n - unsigned(x, n).bit_length()), ('ctz', lambda x, n=n: n if not x else (unsigned(x, n) & -unsigned(x, n)).bit_length() - 1))}


def saturated(x, low, high):
    return 0 if x != x else clamp(math.trunc(clamp(x, -1e30, 1e30)), low, high)


EXTREMES = [0.0, 1.9, -1.9, 127.6, -128.9, 300.0, -300.0, 40000.0, -40000.0, 70000.0, 3e9, -3e9, 6e9, nan, inf, -inf]
for kind, low, high in (('s', lambda n: -2 ** (n - 1), lambda n: 2 ** (n - 1) - 1), ('u', lambda n: 0, lambda n: 2 ** n - 1)):
    for n in (8, 16, 32):
        CASES[f'convert.{kind}.i{n}.f.f32'] = ([F], f'i{n}', [(x,) for x in EXTREMES], lambda x, n=n, a=low(n), b=high(n): signed(saturated(x, a, b), n), 0)
CASES |= {
    'convert.f.f32.s.i32': ([I], F, [(x,) for x in WHOLE], single, 0), 'convert.f.f32.u.i32': ([I], F, [(x,) for x in WHOLE], lambda x: single(unsigned(x)), 0),
    'convert.f.f32.s.i8': (['i8'], F, [(-128,), (5,)], float, 0), 'convert.f.f16.u.i16': (['i16'], H, [(3,), (1000,), (-1,)], lambda x: float(unsigned(x, 16)) if x > 0 else inf, 0),
    'convert.s.i32.s.i16': (['i16'], I, [(-5,), (7,)], int, 0), 'convert.u.i32.u.i16': (['i16'], I, [(-5,), (7,)], lambda x: unsigned(x, 16), 0),
    'convert.f.f16.f.f32': ([F], H, [(0.1,), (65504.0,), (1e9,), (-2.5,)], lambda x: inf if x > 65520 else struct.unpack('<e', struct.pack('<e', x))[0], 0),
}


def unorm(x, n):
    return round(clamp(x, 0, 1) * ((1 << n) - 1))


def snorm(x, n):
    return round(clamp(x, -1, 1) * ((1 << (n - 1)) - 1)) & ((1 << n) - 1)


def joined(values, sizes):
    word, at = 0, 0
    for v, n in zip(values, sizes):
        word |= v << at
        at += n
    return word


def srgb(x):
    return 12.92 * x if x <= 0.0031308 else 1.055 * x ** (1 / 2.4) - 0.055


def linear(x):
    return x / 12.92 if x <= 0.04045 else ((x + 0.055) / 1.055) ** 2.4


V4, V3, V2 = '<4 x float>', '<3 x float>', '<2 x float>'
COLOURS = [(0.0, 0.25, 0.5, 1.0), (-0.5, 2.0, 0.1, 0.95), (0.002, 0.71, 0.31, 0.41)]
WORDS = [0, -1, 0x12345678, -0x7f7f7f80]
CASES |= {
    'pack.unorm4x8.v4f32': ([V4], I, [(c,) for c in COLOURS], lambda c: signed(joined([unorm(x, 8) for x in c], [8] * 4), 32), 0),
    'pack.snorm4x8.v4f32': ([V4], I, [(c,) for c in COLOURS], lambda c: signed(joined([snorm(x, 8) for x in c], [8] * 4), 32), 0),
    'pack.unorm2x16.v2f32': ([V2], I, [(c[:2],) for c in COLOURS], lambda c: signed(joined([unorm(x, 16) for x in c], [16] * 2), 32), 0),
    'pack.unorm.rgb10a2.v4f32': ([V4], I, [(c,) for c in COLOURS], lambda c: signed(joined([unorm(x, n) for x, n in zip(c, (10, 10, 10, 2))], (10, 10, 10, 2)), 32), 0),
    'pack.unorm.rgb565.v3f32': ([V3], 'i16', [(c[:3],) for c in COLOURS], lambda c: signed(unorm(c[0], 5) | unorm(c[1], 6) << 5 | unorm(c[2], 5) << 11, 16), 0),
    'pack.unorm4x8.srgb.v4f32': ([V4], I, [(c,) for c in COLOURS], lambda c: signed(joined([unorm(srgb(clamp(x, 0, 1)), 8) for x in c[:3]] + [unorm(c[3], 8)], [8] * 4), 32), 0),
    'unpack.unorm4x8.v4f32': ([I], V4, [(w,) for w in WORDS], lambda w: tuple(bits(unsigned(w), 8 * n, 8) / 255 for n in range(4)), 1e-6),
    'unpack.snorm4x8.v4f32': ([I], V4, [(w,) for w in WORDS], lambda w: tuple(max(signed(w >> 8 * n, 8) / 127, -1) for n in range(4)), 1e-6),
    'unpack.unorm2x16.v2f32': ([I], V2, [(w,) for w in WORDS], lambda w: tuple(bits(unsigned(w), 16 * n, 16) / 65535 for n in range(2)), 1e-6),
    'unpack.snorm2x16.v2f32': ([I], V2, [(w,) for w in WORDS], lambda w: tuple(max(signed(w >> 16 * n, 16) / 32767, -1) for n in range(2)), 1e-6),
    'unpack.unorm.rgb10a2.v4f32': ([I], V4, [(w,) for w in WORDS], lambda w: (*(bits(unsigned(w), 10 * n, 10) / 1023 for n in range(3)), (unsigned(w) >> 30) / 3), 1e-6),
    'unpack.unorm4x8.srgb.v4f32': ([I], V4, [(w,) for w in WORDS], lambda w: (*(linear(bits(unsigned(w), 8 * n, 8) / 255) for n in range(3)), (unsigned(w) >> 24) / 255), 1e-4),
    'unpack.unorm.rg11b10f.v3f32': ([I], V3, [(0x3c0 | 0x380 << 11 | 0x1c0 << 22,)], lambda w: (1.0, 0.5, 0.5), 0),
    'unpack.unorm.rgb9e5.v3f32': ([I], V3, [(0x100 | 0x80 << 9 | 0x1ff << 18 | 16 << 27,)], lambda w: (1.0, 0.5, 511 / 256), 0),
    'dot.v3f32': ([V3, V3], F, [((1, 2, 3), (4, -5, 6))], lambda x, y: sum(a * b for a, b in zip(x, y)), 0),
}


def spread(low, high):
    """Numbers of all sizes between these, and of both signs."""
    return [single(random.choice((-1, 1)) * math.exp(random.uniform(math.log(low), math.log(high)))) for _ in range(2000)]


def between(low, high):
    return [single(random.uniform(low, high)) for _ in range(2000)]


random = random.Random(1)
ANGLES = between(-4, 4) + spread(1e-10, 1e5) + spread(1e5, 3e38) + [0.0, single(math.pi), single(math.pi / 2), 16367173 * 2.0 ** 72, 13176795.0]
# expression or function: (operands, expected value, how many units of the last place it may be off)
PRECISE = {
    'fdiv': (list(zip(spread(1e-15, 1e15), spread(1e-15, 1e15))) + [(float(x * y), float(y)) for x in range(1, 60) for y in range(1, 60)], lambda x, y: x / y, 0.501),
    'sqrt': ([(abs(x),) for x in spread(1e-15, 1e15)] + [(float(x * x),) for x in range(1000)], math.sqrt, 0.501),
    'fmod': (list(zip(spread(0.1, 1e3), spread(0.01, 1e3))) + [(5.5, -5.5), (-1.0, 3.0)], math.fmod, 0),
    'sin': ([(x,) for x in ANGLES], math.sin, 2.5), 'cos': ([(x,) for x in ANGLES], math.cos, 2.5), 'tan': ([(x,) for x in ANGLES], math.tan, 6),
    'exp': ([(x,) for x in between(-87, 88)], math.exp, 4), 'exp10': ([(x,) for x in between(-37, 38)], lambda x: 10 ** x, 4),
    'asin': ([(x,) for x in between(-1, 1)], math.asin, 4), 'asinh': ([(x,) for x in between(-3, 3) + spread(1e-8, 1e30)], math.asinh, 4),
    'acosh': ([(abs(x),) for x in between(1, 3) + spread(1.0000002, 1e30)], math.acosh, 4),
    'sinh': ([(x,) for x in between(-10, 10)], math.sinh, 4), 'cosh': ([(x,) for x in between(-10, 10)], math.cosh, 4),
    'pow': ([(abs(x), y) for x, y in zip(spread(0.01, 100), between(-19, 19))] + [(1 + x / 1000, 2000.0) for x in range(1, 40)] + [(3.0, 2.0), (-2.0, 3.0), (1.0, 7.0)], math.pow, 16),
}


class Builtins(unittest.TestCase):
    def evaluate(self, body, inputs, outputs, columns, declarations='', threads=1, extra=(), simdgroup=4):
        bitcode = air.assemble(air.kernel(body, inputs, outputs, declarations, extra=extra))
        nir, header = lab.compile(bitcode, lab.COMPUTE)
        count = len(columns[0])
        buffers = [lab.Buffer(air.pack(t, c)) for t, c in zip(inputs, columns)] + [lab.Buffer(bytes(air.stride(t) * count)) for t in outputs]
        self.assertEqual(count % threads, 0)
        lab.dispatch(nir, header, lab.record(header, lab.Heap(), {n: b.address for n, b in enumerate(buffers)}), (count // threads, 1, 1), (threads, 1, 1), simdgroup)
        return [air.unpack(t, b.bytes()) for t, b in zip(outputs, buffers[len(inputs):])]

    def assertClose(self, got, want, tolerance, name):
        for g, w in zip(got, want) if isinstance(want, tuple) else [(got, want)]:
            w = single(w) if isinstance(w, float) else w
            if w != w:
                self.assertNotEqual(g, g, name)
            elif g != w:
                self.assertLessEqual(abs(g - w), tolerance * max(abs(w), 1e-2), f'{name}: got {g}, want {w}')

    def check(self, table, operand='', flags=''):
        for name, (inputs, result, rows, expected, tolerance) in table.items():
            with self.subTest(name):
                function = name if name.startswith('llvm.') else 'air.' + name
                arguments = ', '.join(f'{t} %x{n}' for n, t in enumerate(inputs)) + operand
                got, = self.evaluate(f'%r0 = call {flags} {result} @{function}({arguments})', inputs, [result], list(zip(*rows)),
                                     f'declare {result} @{function}({", ".join(inputs)}{operand and ", i1"})')
                for row, g in zip(zip(*(air.unpack(t, air.pack(t, column)) for t, column in zip(inputs, zip(*rows)))), got):
                    self.assertClose(g, expected(*row), tolerance, f'{name}{row}')

    def test_arithmetic(self):
        self.check(CASES)

    def test_as_exact_as_metal_promises(self):
        for name, (rows, expected, limit) in PRECISE.items():
            with self.subTest(name):
                columns = [list(c) for c in zip(*rows)]
                operands, types = ', '.join(f'{F} %x{n}' for n in range(len(columns))), [F] * len(columns)
                body = '%r0 = fdiv float %x0, %x1' if name == 'fdiv' else f'%r0 = call float @air.{name}.f32({operands})'
                got, = self.evaluate(body, types, [F], columns, f'declare float @air.{name}.f32({", ".join(types)})')
                worst = max((abs(g - expected(*row)) / 2.0 ** (max(math.frexp(expected(*row))[1], -125) - 24), row, g) for row, g in zip(zip(*(air.unpack(F, air.pack(F, c)) for c in columns)), got))
                self.assertLessEqual(worst[0], limit, worst)

    def test_division_across_exponents(self):
        """By numbers so large that the hardware takes their reciprocal for zero, and so small that a product loses its last places."""
        small, large = 2.0 ** -126, float.fromhex('0x1.fffffep127')
        rows = [(1e38, 2e38), (3e38, -3e38), (2, 2.0 ** 127), (-5, large), (3e38, 1.5), (large, 1), (large, 3), (1, 2.0 ** 126),
                (small, small), (3 * small, 5 * small), (small, 1), (1, small), (1e-15, 7e-37), (-1, 3e-37)]
        rows = [(single(x), single(y)) for x, y in rows]
        got, = self.evaluate('%r0 = fdiv float %x0, %x1', [F, F], [F], list(zip(*rows)))
        for (x, y), g in zip(rows, got):
            with self.subTest(x=x, y=y):
                self.assertEqual(g, single(x / y))

    def test_division_mixed_lanes(self):
        large = 2.0 ** 127
        x = [(large, -0.0, 1.0, -large), (inf, -1.0, 3.0, nan)]
        y = [(-large, large, -0.0, 0.25), (inf, inf, 2.0, 1.0)]
        got, = self.evaluate('%r0 = fdiv <4 x float> %x0, %x1', [V4, V4], [V4], [x, y])
        self.assertEqual(air.pack(V4, got[:1]), air.pack(V4, [(-1.0, -0.0, -inf, -inf)]))
        self.assertEqual(air.pack(F, got[1][1:3]), air.pack(F, [-0.0, 1.5]))
        self.assertTrue(math.isnan(got[1][0]) and math.isnan(got[1][3]))

    def test_powers_of_whole_numbers_are_whole(self):
        rows = [(float(x), float(y)) for y in range(1, 4) for x in range(1, 101)]
        got, = self.evaluate('%r0 = call float @air.pow.f32(float %x0, float %x1)', [F, F], [F], [list(c) for c in zip(*rows)], 'declare float @air.pow.f32(float, float)')
        self.assertEqual(got, [x ** y for x, y in rows])

    def assertBits(self, name, inputs, output, rows, expected, width):
        args = ', '.join(f'{t} %x{i}' for i, t in enumerate(inputs))
        decls = f'declare {output} @air.{name}({", ".join(inputs)})'
        got, = self.evaluate(f'%r0 = call {output} @air.{name}({args})', inputs, [output], [list(c) for c in zip(*rows)], decls)
        fmt_f, fmt_u = ('<f', '<I') if width == 32 else ('<e', '<H')
        for row, actual, want in zip(rows, got, expected):
            if math.isnan(want):
                self.assertTrue(math.isnan(actual), f'{name}{row}: want NaN, got {actual}')
            else:
                got_bits = struct.unpack(fmt_u, struct.pack(fmt_f, actual))[0]
                want_bits = struct.unpack(fmt_u, struct.pack(fmt_f, want))[0]
                self.assertEqual(got_bits, want_bits, f'{name}{row}: got {actual!r} ({got_bits:#x}), want {want!r} ({want_bits:#x})')

    def test_power_signed_zero_bits(self):
        """Odd powers and odd roots of -0.0 preserve the sign bit without breaking even/fractional cases."""
        pow_rows = [
            (-0.0, 3.0), (-0.0, -3.0), (0.0, 3.0), (0.0, -3.0),
            (-0.0, 2.0), (-0.0, -2.0), (-0.0, 0.5), (-0.0, -0.5),
            (-0.0, 0.0), (-0.0, -0.0), (-2.0, 0.5), (-2.0, 0.0),
            (-1.0, 3.0), (-1.0, 2.0),
        ]
        pow_want = [
            -0.0, -inf, 0.0, inf,
            0.0, inf, 0.0, inf,
            1.0, 1.0, nan, 1.0,
            -1.0, 1.0,
        ]
        with self.subTest('pow.f32'):
            self.assertBits('pow.f32', [F, F], F,
                            pow_rows + [(-2.0, 3.0), (-2.0, 2.0), (-0.0, nan), (nan, 3.0), (nan, 0.0)],
                            pow_want + [-8.0, 4.0, nan, nan, 1.0], 32)
        for name, kind, width in (('fast_pow.f32', F, 32), ('pow.f16', H, 16)):
            with self.subTest(name):
                self.assertBits(name, [kind, kind], kind, pow_rows, pow_want, width)

        pown_rows = [(-0.0, 3), (-0.0, -3), (0.0, 3), (0.0, -3), (-0.0, 2), (-0.0, -2), (-0.0, 0), (-1.0, 3), (-1.0, 2)]
        pown_want = [-0.0, -inf, 0.0, inf, 0.0, inf, 1.0, -1.0, 1.0]
        for name, kind, width, big_odd in (('pown.f32', F, 32, 16777217), ('pown.f16', H, 16, 2049)):
            with self.subTest(name):
                self.assertBits(name, [kind, I], kind, pown_rows + [(-1.0, big_odd)], pown_want + [-1.0], width)

        rootn_rows = [(-0.0, 3), (-0.0, -3), (0.0, 3), (0.0, -3), (-0.0, 2), (-0.0, -2), (-4.0, 2), (0.0, 0), (1.0, 0), (-1.0, 0)]
        rootn_want = [-0.0, -inf, 0.0, inf, 0.0, inf, nan, nan, nan, nan]
        for name, kind, width in (('rootn.f32', F, 32), ('rootn.f16', H, 16)):
            with self.subTest(name):
                self.assertBits(name, [kind, I], kind, rootn_rows, rootn_want, width)

    def test_of_infinity(self):
        for name, pairs in {'sin': {inf: nan}, 'cos': {-inf: nan}, 'exp': {inf: inf, -inf: 0.0, nan: nan, 100.0: inf, -200.0: 0.0}, 'exp10': {39.0: inf, inf: inf}, 'sinpi': {inf: nan, 3.0: 0.0}, 'sqrt': {inf: inf, -1.0: nan, 0.0: 0.0}}.items():
            got, = self.evaluate(f'%r0 = call float @air.{name}.f32(float %x0)', [F], [F], [list(pairs)], f'declare float @air.{name}.f32(float)')
            for g, w in zip(got, pairs.values()):
                self.assertClose(g, w, 0, name)
        rows = {(0.0, 0.5): 0.0, (0.0, -1.0): inf, (inf, 0.5): inf, (inf, -0.5): 0.0, (2.0, inf): inf, (0.5, inf): 0.0, (1.0, inf): 1.0, (nan, 0.0): 1.0, (2.0, 1000.0): inf, (2.0, -1000.0): 0.0, (2.0, nan): nan, (10.0, 1e30): inf, (-2.0, 0.5): nan}
        got, = self.evaluate('%r0 = call float @air.pow.f32(float %x0, float %x1)', [F, F], [F], [list(c) for c in zip(*rows)], 'declare float @air.pow.f32(float, float)')
        for g, (row, w) in zip(got, rows.items()):
            self.assertClose(g, w, 0, f'pow{row}')
        rows = {(1.0, 0.0): inf, (-1.0, 0.0): -inf, (0.0, 0.0): nan, (1.0, inf): 0.0, (inf, 2.0): inf, (3e38, 2.0): single(1.5e38), (1e-37, 1e-37): 1.0}
        got, = self.evaluate('%r0 = fdiv float %x0, %x1', [F, F], [F], [list(c) for c in zip(*rows)])
        for g, (row, w) in zip(got, rows.items()):
            self.assertClose(g, w, 1e-6, f'{row}')

    def test_coordinate_limits(self):
        """A precise function has them in a module of fast math too. Halves have the fast functions only, which leave infinities out."""
        angles = {'atan': math.atan, 'atanpi': lambda y: math.atan(y) / math.pi, 'atan2': math.atan2, 'atan2pi': lambda y, x: math.atan2(y, x) / math.pi}
        functions, values = angles | {'hypot': math.hypot}, [0.0, -0.0, 1.0, -1.0, nan]
        for t, suffix, flags, functions, values in ((F, 'f32', '', functions, values + [inf, -inf]), (F, 'f32', 'fast', angles, values + [inf, -inf]), (H, 'f16', '', functions, values)):
            for name, reference in functions.items():
                unary = name in ('atan', 'atanpi')
                rows = [(v,) for v in values if abs(v) != 1] if unary else [(y, x) for y, x in pairs(values, values) if abs(y) != 1 or abs(x) != 1]
                args = f'{t} %x0' if unary else f'{t} %x0, {t} %x1'
                inputs = [t] * len(rows[0])
                got, = self.evaluate(f'%r0 = call {flags} {t} @air.{name}.{suffix}({args})', inputs, [t], list(zip(*rows)),
                                     f'declare {t} @air.{name}.{suffix}({", ".join(inputs)})')
                for row, g in zip(rows, got):
                    with self.subTest(name, t=t, flags=flags, row=row):
                        want = reference(*row)
                        if math.isnan(want):
                            self.assertTrue(math.isnan(g))
                        else:
                            self.assertEqual(air.pack(t, [g]), air.pack(t, [want]))

    def test_coordinate_scales(self):
        large = (float.fromhex('0x1.ffed84p127'), float.fromhex('0x1.13171cp122'))
        floats = [(1e38, 2e38), (-2e38, 1e38), large, (2.0 ** -126, 2.0 ** -126), (2.0 ** -63, 2.0 ** -64)]
        for name, t, suffix, rows, reference, limit in (('atan2', F, 'f32', floats, math.atan2, 6), ('hypot', F, 'f32', floats, math.hypot, 4),
                                                        ('hypot', H, 'f16', [(32768, 30208), (64640, 10600)], math.hypot, 1)):
            columns = [air.unpack(t, air.pack(t, c)) for c in zip(*rows)]
            got, = self.evaluate(f'%r0 = call {t} @air.{name}.{suffix}({t} %x0, {t} %x1)', [t, t], [t], columns, f'declare {t} @air.{name}.{suffix}({t}, {t})')
            for row, g in zip(zip(*columns), got):
                with self.subTest(name, t=t, row=row):
                    want = reference(*row)
                    self.assertLessEqual(abs(g - want), limit * 2.0 ** (math.frexp(want)[1] - (24 if t == F else 11)))

    def test_coordinate_lanes(self):
        t = '<4 x float>'
        row = ((inf, -0.0, 1e38, 1.0), (-inf, -0.0, 2e38, nan))
        self.check({'atan2pi.v4f32': ([t, t], t, [row], lambda y, x: tuple(math.atan2(a, b) / math.pi for a, b in zip(y, x)), 1e-6)})

    def test_fast_math_chooses_the_number_beside_nan(self):
        self.check({name: CASES[name] for name in ('fmin.f32', 'fmax.f32', 'saturate.f32')}, flags='fast')

    def test_counts_of_zero(self):
        self.check(ZERO_IS_DEFINED, ', i1 false')

    def test_unknown_function(self):
        with self.assertRaisesRegex(lab.Refused, r'air\.no_such_function\.f32'):
            self.evaluate('%r0 = call float @air.no_such_function.f32(float %x0)', [F], [F], [[1.0]], 'declare float @air.no_such_function.f32(float)')

    def test_integers_of_other_widths(self):
        values = [0, 1, 2, 3, 6, 29, -1, 0x12345678]
        got = self.evaluate("""%two = trunc i32 %x0 to i2
%five = trunc i32 %x0 to i5
%other = xor i5 %five, -1
%high = lshr i5 %other, 2
%r1 = zext i5 %high to i32
br label %start
start:
switch i2 %two, label %after [ i2 1, label %one
i2 -2, label %minus ]
one:
br label %after
minus:
br label %after
after:
%small = phi i2 [ -1, %start ], [ 0, %one ], [ 1, %minus ]
%r0 = zext i2 %small to i32""", ['i32'], ['i32', 'i32'], [values])
        self.assertEqual([[{1: 0, 2: 1}.get(v & 3, 3) for v in values], [(~v & 31) >> 2 for v in values]], got)
        with self.assertRaisesRegex(lab.Refused, 'The instruction bitcast .* widths'):
            self.evaluate('%a = trunc i32 %x0 to i24\n%b = bitcast i24 %a to <3 x i8>\n%c = extractelement <3 x i8> %b, i32 0\n%r0 = zext i8 %c to i32', ['i32'], ['i32'], [[1]])

    def test_arithmetic_of_other_widths(self):
        pairs = [(a, b) for a in (0, 1, 7, 100, 0x7fffff, 0x800000, 0xfffffe, 0x123456) for b in (1, 3, 8, 17, 0x7ffffe, 0x800001, 0xffffff)]
        signed = lambda v: v - (v >> 23 << 24)
        quotient = lambda a, b: abs(a) // abs(b) * (1 if (a < 0) == (b < 0) else -1)
        cases = {'add': lambda a, b: a + b, 'sub': lambda a, b: a - b, 'mul': lambda a, b: a * b, 'udiv': lambda a, b: a // b, 'urem': lambda a, b: a % b,
                 'sdiv': lambda a, b: quotient(signed(a), signed(b)), 'srem': lambda a, b: signed(a) - quotient(signed(a), signed(b)) * signed(b),
                 'shl': lambda a, b: a << b % 24, 'ashr': lambda a, b: signed(a) >> b % 24}
        for name, result in cases.items():
            with self.subTest(name):
                amount = '%n = urem i24 %q, 24' if name in ('shl', 'ashr') else '%n = or i24 %q, 0'
                got = self.evaluate(f'%p = trunc i32 %x0 to i24\n%q = trunc i32 %x1 to i24\n{amount}\n%v = {name} i24 %p, %n\n%r0 = zext i24 %v to i32\n%r1 = sext i24 %v to i32\n%less = icmp slt i24 %v, %q\n%r2 = zext i1 %less to i32',
                                    ['i32', 'i32'], ['i32'] * 3, list(zip(*pairs)))
                want = [result(a, b) & 0xffffff for a, b in pairs]
                self.assertEqual([want, [signed(w) for w in want], [int(signed(w) < signed(b)) for w, (_, b) in zip(want, pairs)]], got)

    def test_types_without_a_register(self):
        """Those that LLVM's own passes make of others: vectors are held in larger ones, wider integers are refused."""
        numbers = [[3, -7, 0x7654321], [2, 5, -6], [1, 1000000, 9]]
        for whole, given in (('<3 x i64>', '<6 x i32>'), ('<3 x i32>', '<12 x i8>'), ('<4 x i32>', 'i128')):
            element = whole[5:-1]
            body = '\n'.join(f'%n{n} = sext i32 %x{n} to i64\n%c{n} = trunc i64 %n{n} to {element}' if element == 'i32' else f'%c{n} = sext i32 %x{n} to i64' for n in range(3)) + f"""
%w0 = insertelement {whole} undef, {element} %c0, i32 0
%w1 = insertelement {whole} %w0, {element} %c1, i32 1
%w2 = insertelement {whole} %w1, {element} %c2, i32 2
%g = bitcast {whole} %w2 to {given}
%f = freeze {given} %g
%d = bitcast {given} %f to {whole}
""" + '\n'.join(f'%e{n} = extractelement {whole} %d, i32 {n}\n%h{n} = lshr {element} %e{n}, {8 * n}\n' + (f'%r{n} = trunc i64 %h{n} to i32' if element == 'i64' else f'%r{n} = add i32 %h{n}, 0') for n in range(3))
            with self.subTest(given):
                if given == 'i128':
                    with self.assertRaisesRegex(lab.Refused, f'The type {given} is not supported'):
                        self.evaluate(body, ['i32'] * 3, ['i32'] * 3, numbers)
                    continue
                want = [[(v & (1 << int(element[1:])) - 1) >> 8 * n & 0xffffffff for v in row] for n, row in enumerate(numbers)]
                self.assertEqual(want, [[v & 0xffffffff for v in row] for row in self.evaluate(body, ['i32'] * 3, ['i32'] * 3, numbers)])

    def test_vectors_of_ten(self):
        """Multiplies the lanes in turn, takes %x1 of them, and shuffles them with others."""
        got = self.evaluate("""br label %each
each:
%v = phi <10 x i32> [ <i32 1, i32 2, i32 3, i32 4, i32 5, i32 6, i32 7, i32 8, i32 9, i32 10>, %0 ], [ %w, %each ]
%k = phi i32 [ 0, %0 ], [ %next, %each ]
%old = extractelement <10 x i32> %v, i32 %k
%new = mul i32 %old, %x0
%w = insertelement <10 x i32> %v, i32 %new, i32 %k
%next = add i32 %k, 1
%end = icmp eq i32 %next, 10
br i1 %end, label %done, label %each
done:
%r0 = extractelement <10 x i32> %w, i32 %x1
%large = add <10 x i32> %w, splat (i32 100)
%some = shufflevector <10 x i32> %w, <10 x i32> %large, <10 x i32> <i32 9, i32 0, i32 10, i32 19, i32 1, i32 2, i32 3, i32 4, i32 15, i32 5>
%r1 = extractelement <10 x i32> %some, i32 %x1
%r2 = extractelement <10 x i32> %some, i32 3""", ['i32', 'i32'], ['i32'] * 3, [[2] * 10, list(range(10))])
        self.assertEqual([[2 * n for n in range(1, 11)], [20, 2, 102, 120, 4, 6, 8, 10, 112, 12], [120] * 10], got)
        with self.assertRaisesRegex(lab.Refused, 'A vector of 10 lanes in memory'):
            self.evaluate('%w = load <10 x i32>, ptr addrspace(1) %p0\n%r0 = extractelement <10 x i32> %w, i32 7', ['i32'], ['i32'], [[1]])

    def test_two_results(self):
        sine, cosine = self.evaluate('%c = alloca float\n%r0 = call float @air.sincos.f32(float %x0, ptr %c)\n%r1 = load float, ptr %c', [F], [F, F], [GENERAL],
                                     'declare float @air.sincos.f32(float, ptr)')
        for x, s, c in zip(GENERAL, sine, cosine):
            self.assertClose(s, math.sin(x), 1e-4, x)
            self.assertClose(c, math.cos(x), 1e-4, x)

    def test_whole_part_beside_the_fraction(self):
        part, whole = self.evaluate('%c = alloca float\n%r0 = call float @air.fract.f32(float %x0, ptr %c)\n%r1 = load float, ptr %c', [F], [F, F], [[2.75, -2.75]],
                                    'declare float @air.fract.f32(float, ptr)')
        self.assertEqual([[0.75, 0.25], [2.0, -3.0]], [part, whole])

    def test_coordinates_of_a_rate_map(self):
        """AdrenoRateMap squeezes nothing, so the functions look at nothing of it."""
        body = '\n'.join(f'%r{n} = call <2 x float> @air.map_{way}_coordinates.v2f32.p2i8.i32(<2 x float> %x0, ptr addrspace(2) null, i32 0)'
                         for n, way in enumerate(('screen_to_physical', 'physical_to_screen')))
        places = [(0.0, 0.0), (17.25, 3.5)]
        got = self.evaluate(body, ['<2 x float>'], ['<2 x float>'] * 2, [places],
                            '\n'.join(f'declare <2 x float> @air.map_{way}_coordinates.v2f32.p2i8.i32(<2 x float>, ptr addrspace(2), i32)'
                                      for way in ('screen_to_physical', 'physical_to_screen')))
        self.assertEqual([places, places], [[tuple(p) for p in column] for column in got])

    def test_barrier_of_opencl(self):
        """Its flags may be a variable, and a fence swaps the two of them."""
        got, = self.evaluate("""call void @air.wg.barrier(i32 %x0, i32 1)
%two = trunc i32 %x0 to i2
%swapped = call i2 @llvm.bitreverse.i2(i2 %two)
%r0 = zext i2 %swapped to i32
call void @air.atomic.fence(i32 %r0, i32 4, i32 1)""", [I], [I], [[1, 2, 3, 4]],
                             'declare void @air.wg.barrier(i32, i32)\ndeclare i2 @llvm.bitreverse.i2(i2)\ndeclare void @air.atomic.fence(i32, i32, i32)')
        self.assertEqual([2, 1, 3, 0], got)

    def test_barrier_scopes(self):
        """A barrier wider than a threadgroup also empties the cache of the thread's core, which is one more instruction."""
        def size(function, operands, scope):
            barrier = f'call void @air.{function}({"i32 1, " * operands}i32 {scope})\n'
            body = ''.join(f'store volatile i32 {n}, ptr addrspace(1) %p1\n{barrier}' for n in range(64)) + '%r0 = add i32 %x0, 0'
            return lab.compile(air.assemble(air.kernel(body, [I], [I], f'declare void @air.{function}({"i32, " * operands}i32)')), lab.COMPUTE)[1].codeBytes[0]
        for function, operands in (('wg.barrier', 1), ('wg.barrier', 2), ('simdgroup.barrier', 2), ('atomic.fence', 2)):
            with self.subTest(function, operands=operands):
                self.assertGreater(min(size(function, operands, scope) for scope in (2, 3, 5)), max(size(function, operands, scope) for scope in (0, 1, 4)))

    def test_inline_assembly(self):
        """Chromium has an empty statement in each of its loops."""
        loop = """br label %start
start:
br label %loop
loop:
%turn = phi i32 [ 0, %start ], [ %next, %loop ]
call void asm sideeffect "TEXT", ""()
%next = add i32 %turn, 1
%more = icmp slt i32 %next, %x0
br i1 %more, label %loop, label %after
after:
%r0 = add i32 %next, 0"""
        got, = self.evaluate(loop.replace('TEXT', ''), [I], [I], [[1, 2, 5]])
        self.assertEqual([1, 2, 5], got)
        with self.assertRaisesRegex(lab.Refused, 'Inline assembly'):
            self.evaluate(loop.replace('TEXT', 'nop'), [I], [I], [[1]])

    def test_atomics_of_64_bits(self):
        bitcode = air.assemble("""define void @test(ptr addrspace(1) %most, i32 %i) {
%turned = mul i32 %i, 37
%high = and i32 %turned, 63
%pair0 = insertelement <2 x i32> undef, i32 %i, i32 0
%pair = insertelement <2 x i32> %pair0, i32 %high, i32 1
%whole = bitcast <2 x i32> %pair to i64
%least = getelementptr i64, ptr addrspace(1) %most, i64 1
call void @air.atomic.global.max.u.i64(ptr addrspace(1) %most, i64 %whole, i32 0, i32 2, i1 true)
call void @air.atomic.global.min.u.i64(ptr addrspace(1) %least, i64 %whole, i32 0, i32 2, i1 true)
ret void
}
declare void @air.atomic.global.max.u.i64(ptr addrspace(1), i64, i32, i32, i1)
declare void @air.atomic.global.min.u.i64(ptr addrspace(1), i64, i32, i32, i1)
!air.kernel = !{!0}
!0 = !{ptr @test, !{}, !{!1, !2}}
!1 = !{i32 0, !"air.buffer", !"air.location_index", i32 0, i32 1, !"air.read_write"}
!2 = !{i32 1, !"air.thread_position_in_grid"}
""")
        nir, header = lab.compile(bitcode, lab.COMPUTE)
        memory = lab.Buffer(struct.pack('<2Q', 0, 2**64 - 1))
        lab.dispatch(nir, header, lab.record(header, lab.Heap(), {0: memory.address}), (1, 1, 1), (64, 1, 1))
        brought = [(n * 37 % 64 << 32) | n for n in range(64)]
        self.assertEqual((max(brought), min(brought)), struct.unpack('<2Q', memory.bytes()))

    def test_any_and_all(self):
        rows = [(0, 0, 0), (1, 0, 1), (1, 1, 1)]
        any_, all_ = self.evaluate('%b = icmp ne <3 x i32> %x0, zeroinitializer\n%r0 = call i1 @air.any.v3i1(<3 x i1> %b)\n%r1 = call i1 @air.all.v3i1(<3 x i1> %b)', ['<3 x i32>'],
                                   ['i1', 'i1'], [rows], 'declare i1 @air.any.v3i1(<3 x i1>)\ndeclare i1 @air.all.v3i1(<3 x i1>)')
        self.assertEqual(any_, [0, 1, 1])
        self.assertEqual(all_, [0, 0, 1])

    def test_simdgroup(self):
        """Against the lanes the driver reports, whatever their number."""
        count = 64
        values = [(7 * n) % 23 - 5 for n in range(count)]
        calls = {
            'simd_sum.s.i32': ('i32', '', lambda v, lane: sum(v)), 'simd_product.s.i32': ('i32', '', lambda v, lane: signed(math.prod(v), 32)),
            'simd_min.s.i32': ('i32', '', lambda v, lane: min(v)), 'simd_max.s.i32': ('i32', '', lambda v, lane: max(v)),
            'simd_prefix_exclusive_sum.s.i32': ('i32', '', lambda v, lane: sum(v[:lane])), 'simd_prefix_inclusive_sum.s.i32': ('i32', '', lambda v, lane: sum(v[:lane + 1])),
            'simd_broadcast.s.i32': ('i32', ', i16 2', lambda v, lane: v[2]), 'simd_broadcast_first.s.i32': ('i32', '', lambda v, lane: v[0]),
            'simd_shuffle_xor.s.i32': ('i32', ', i16 1', lambda v, lane: v[lane ^ 1]), 'simd_shuffle_rotate_down.s.i32': ('i32', ', i16 3', lambda v, lane: v[(lane + 3) % len(v)]),
            'simd_shuffle_rotate_up.s.i32': ('i32', ', i16 3', lambda v, lane: v[(lane - 3) % len(v)]),
            'simd_shuffle_down.s.i32': ('i32', ', i16 1', lambda v, lane: v[min(lane + 1, len(v) - 1)]),
            'simd_shuffle_up.s.i32': ('i32', ', i16 1', lambda v, lane: v[max(lane - 1, 0)]),
            'quad_sum.s.i32': ('i32', '', lambda v, lane: sum(v[lane & ~3:(lane & ~3) + 4])), 'quad_broadcast.s.i32': ('i32', ', i16 3', lambda v, lane: v[lane | 3]),
            'quad_shuffle.s.i32': ('i32', ', i16 1', lambda v, lane: v[lane & ~3 | 1]), 'quad_shuffle_xor.s.i32': ('i32', ', i16 2', lambda v, lane: v[lane ^ 2]),
            'quad_shuffle_rotate_down.s.i32': ('i32', ', i16 1', lambda v, lane: v[lane & ~3 | (lane + 1) & 3]),
        }
        body = '%a = trunc i32 %lane to i16\n%b = add i16 %a, 0\n%r0 = add i32 %lane, 0\n'
        declarations, outputs = '', [I]
        for n, (name, (t, operand, _)) in enumerate(calls.items(), 1):
            body += f'%r{n} = call {t} @air.{name}({t} %x0{operand})\n'
            declarations += f'declare {t} @air.{name}({t}{", i16" if operand else ""})\n'
            outputs.append(t)
        # Past the end of its segment of lanes, a shuffle takes the fill value.
        fills = {'simd_shuffle_and_fill_down.s.i32': (4, lambda v, lane: v[lane + 1] if lane % 4 < 3 else v[lane - 3] + 100),
                 'simd_shuffle_and_fill_up.s.i32': (4, lambda v, lane: v[lane - 1] if lane % 4 else v[lane + 3] + 100),
                 'quad_shuffle_and_fill_down.s.i32': (4, lambda v, lane: v[lane + 1] if lane % 4 < 3 else v[lane - 3] + 100),
                 'quad_shuffle_and_fill_up.s.i32': (2, lambda v, lane: v[lane - 1] if lane % 2 else v[lane + 1] + 100)}
        body += '%fill = add i32 %x0, 100\n'
        for n, (name, (segment, _)) in enumerate(fills.items(), len(outputs)):
            body += f'%r{n} = call i32 @air.{name}(i32 %x0, i32 %fill, i16 1, i16 {segment})\n'
            declarations += f'declare i32 @air.{name}(i32, i32, i16, i16)\n'
            outputs.append(I)
        results = self.evaluate(body, [I], outputs, [values], declarations, threads=count, extra=[('i32 %lane', '!"air.thread_index_in_simdgroup"')])
        lanes = results[0]
        size = max(lanes) + 1
        self.assertGreaterEqual(size, 4)
        for (name, expected), got in zip([(k, v[2]) for k, v in calls.items()] + [(k, v[1]) for k, v in fills.items()], results[1:]):
            with self.subTest(name):
                for i, lane in enumerate(lanes):
                    group = values[i - lane:i - lane + size]
                    want = expected(group, lane)
                    if want is not None:
                        self.assertEqual(got[i], want, f'{name} in lane {lane}')

    def test_scans_of_a_quad(self):
        ints, floats = [(7 * n) % 23 - 5 for n in range(64)], [(5 * n) % 7 / 2 + 0.5 for n in range(64)]
        body, outputs, wanted, declarations = '', [], [], ''
        for exclusive in (True, False):
            for name, whole in (('sum', sum), ('product', math.prod)):
                for t, operand, values, suffix in ((I, '%x0', ints, 's.i32'), (F, '%x1', floats, 'f32')):
                    function = f'air.quad_prefix_{"exclusive" if exclusive else "inclusive"}_{name}.{suffix}'
                    body += f'%r{len(outputs)} = call {t} @{function}({t} {operand})\n'
                    declarations += f'declare {t} @{function}({t})\n'
                    outputs.append(t)
                    wanted.append([whole(values[n & ~3:n + (not exclusive)]) for n in range(64)])
        # Where two threads of the four go, the scan is of those two.
        body += f"""%two = icmp ne i32 %x2, 0
br i1 %two, label %some, label %after
some:
%part = call i32 @air.quad_prefix_inclusive_sum.s.i32(i32 %x0)
br label %after
after:
%r{len(outputs)} = phi i32 [ 0, %0 ], [ %part, %some ]"""
        outputs.append(I)
        goes = [n % 4 in (1, 2) for n in range(64)]
        wanted.append([sum(v for v, g in zip(ints[n & ~3:n + 1], goes[n & ~3:]) if g) if goes[n] else 0 for n in range(64)])
        self.assertEqual(wanted, self.evaluate(body, [I, F, I], outputs, [ints, floats, goes], declarations, threads=64))

    def test_votes(self):
        """Of masks that a program made itself, whose bits above the group's threads say nothing."""
        body = """%mask = zext i32 %x0 to i64
%quad = trunc i32 %x0 to i16
%all = call i1 @air.simd_vote_all.i64(i64 %mask)
%any = call i1 @air.simd_vote_any.i64(i64 %mask)
%qall = call i1 @air.quad_vote_all.i16(i16 %quad)
%qany = call i1 @air.quad_vote_any.i16(i16 %quad)
%r0 = zext i1 %all to i32
%r1 = zext i1 %any to i32
%r2 = zext i1 %qall to i32
%r3 = zext i1 %qany to i32
%r4 = add i32 %lanes, 0"""
        values = [0, 1, 15, 14, 0xff, 0xf0, -1, -16]
        *votes, size = self.evaluate(body, [I], [I] * 5, [values], ''.join(f'declare i1 @air.{kind}_vote_{name}.{t}({t})\n' for kind, t in (('simd', 'i64'), ('quad', 'i16')) for name in ('all', 'any')),
                                     extra=[('i32 %lanes', '!"air.threads_per_simdgroup"')])
        group = 2**size[0] - 1
        self.assertEqual([[v & group == group for v in values], [v & group != 0 for v in values], [v & 15 == 15 for v in values], [v & 15 != 0 for v in values]], votes)

    def test_ballots(self):
        body = '''%b = icmp sgt i32 %x0, 0
%m = call i64 @air.simd_ballot.i64(i1 %b)
%r0 = trunc i64 %m to i32
%any = call i1 @air.simd_any(i1 %b)
%all = call i1 @air.simd_all(i1 %b)
%qany = call i1 @air.quad_any(i1 %b)
%qall = call i1 @air.quad_all(i1 %b)
%first = call i1 @air.simd_is_first()
%r1 = zext i1 %any to i32
%r2 = zext i1 %all to i32
%r3 = zext i1 %qany to i32
%r4 = zext i1 %qall to i32
%r5 = zext i1 %first to i32
%r6 = add i32 %lane, 0'''
        declarations = 'declare i64 @air.simd_ballot.i64(i1)\ndeclare i1 @air.simd_is_first()\n' + ''.join(f'declare i1 @air.{n}(i1)\n' for n in ('simd_any', 'simd_all', 'quad_any', 'quad_all'))
        values = [1, 0, 1, 1, 1, 1, 1, 1] * 8
        mask, any_, all_, quad_any, quad_all, first, lanes = self.evaluate(body, [I], [I] * 7, [values], declarations, threads=64, extra=[('i32 %lane', '!"air.thread_index_in_simdgroup"')])
        size = max(lanes) + 1
        for i, lane in enumerate(lanes):
            group, quad = values[i - lane:i - lane + size], values[i & ~3:(i & ~3) + 4]
            self.assertEqual(unsigned(mask[i]), joined(group, [1] * size) & 0xffffffff)
            self.assertEqual((any_[i], all_[i], quad_any[i], quad_all[i], first[i]), (any(group), all(group), any(quad), all(quad), lane == 0))

    def test_quads_of_a_wide_wave(self):
        """A function that asks nothing of simdgroups runs in waves of 64 or 128 threads, each with sixteen quads or more."""
        body = '''%b = icmp sgt i32 %x0, 0
%any = call i1 @air.quad_any(i1 %b)
%all = call i1 @air.quad_all(i1 %b)
%r0 = zext i1 %any to i32
%r1 = zext i1 %all to i32
%set = call i16 @air.quad_ballot.i16(i1 %b)
%r2 = zext i16 %set to i32
%running = call i16 @air.quad_active_threads_mask()
%r3 = zext i16 %running to i32
%first = call i1 @air.quad_is_first()
%r4 = zext i1 %first to i32
%r5 = call i32 @air.quad_broadcast_first.s.i32(i32 %x0)'''
        declarations = '''declare i1 @air.quad_any(i1)
declare i1 @air.quad_all(i1)
declare i16 @air.quad_ballot.i16(i1)
declare i16 @air.quad_active_threads_mask()
declare i1 @air.quad_is_first()
declare i32 @air.quad_broadcast_first.s.i32(i32)'''
        values = [n + 1 if (n >> 2) >> (n & 3) & 1 else 0 for n in range(128)]              # every set of a quad's threads twice in 128
        any_, all_, ballot, running, first, broadcast = self.evaluate(body, [I], [I] * 6, [values], declarations, threads=128, simdgroup=128)
        sets = [n >> 2 & 15 for n in range(128)]
        self.assertEqual(([s != 0 for s in sets], [s == 15 for s in sets], sets), (any_, all_, ballot))
        self.assertEqual(([15] * 128, [n % 4 == 0 for n in range(128)], [values[n & ~3] for n in range(128)]), (running, first, broadcast))


if __name__ == '__main__':
    unittest.main()
