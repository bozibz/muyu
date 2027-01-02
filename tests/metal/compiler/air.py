# SPDX-License-Identifier: BSD-2-Clause-Patent
"""AIR text for the tests, and its assembly into the bitcode a compiler plug-in receives."""
import os
import struct
import subprocess

HEADER = '''target datalayout = "e-p:64:64:64-i1:8:8-i8:8:8-i16:16:16-i32:32:32-i64:64:64-f32:32:32-f64:64:64-v16:16:16-v24:32:32-\
v32:32:32-v48:64:64-v64:64:64-v96:128:128-v128:128:128-v192:256:256-v256:256:256-v512:512:512-v1024:1024:1024-n8:16:32"
target triple = "air64-apple-macosx26.0.0"
'''
FORMAT = {'float': 'f', 'half': 'e', 'i8': 'b', 'i16': 'h', 'i32': 'i', 'i64': 'q', 'i1': 'b'}
UNSIGNED = {'i8': 'B', 'i16': 'H', 'i32': 'I', 'i64': 'Q', 'i1': 'B'}


def assemble(text):
    run = subprocess.run([os.environ.get('LLVM_AS', 'llvm-as'), '-o', '-'], input=(HEADER + text).encode(), capture_output=True)
    if run.returncode:
        raise ValueError(run.stderr.decode() + text)
    return run.stdout


def lanes(t):
    return int(t[1:t.index(' ')]) if t[0] == '<' else 1


def scalar(t):
    return t.split(' x ')[1][:-1] if t[0] == '<' else t


def stride(t):
    """Bytes from one element of an array to the next: vectors of three are as large as four."""
    n = lanes(t)
    return struct.calcsize(FORMAT[scalar(t)]) * (4 if n == 3 else n)


def pack(t, values):
    code = FORMAT[scalar(t)]
    out = b''
    for v in values:
        for x in (v if lanes(t) > 1 else [v]):
            if code not in 'fe':
                size = 8 * struct.calcsize(code)
                x = int(x) & ((1 << size) - 1)
                out += x.to_bytes(size // 8, 'little')
            else:
                out += struct.pack('<' + code, x)
        out += bytes(stride(t) - struct.calcsize(code) * lanes(t))
    return out


def unpack(t, data, unsigned=False):
    code = (UNSIGNED if unsigned and scalar(t) in UNSIGNED else FORMAT)[scalar(t)]
    n, out = lanes(t), []
    for at in range(0, len(data), stride(t)):
        v = struct.unpack_from(f'<{n}{code}', data, at)
        out.append(v if n > 1 else v[0])
    return out


def kernel(body, inputs, outputs, declarations='', attributes='', extra=()):
    """A kernel over one buffer per input, then one per output, indexed by %i. body reads %x0.. and leaves its results in %r0..
    extra: (parameter, metadata) of further arguments."""
    types = [*inputs, *outputs]
    parameters = [f'ptr addrspace(1) %b{n}' for n in range(len(types))] + ['i32 %i'] + [p for p, _ in extra]
    memory = lambda t: t.replace('i1', 'i8') if scalar(t) == 'i1' else t
    lines = [f'%p{n} = getelementptr {memory(t)}, ptr addrspace(1) %b{n}, i32 %i' for n, t in enumerate(types)]
    for n, t in enumerate(inputs):
        if memory(t) == t:
            lines.append(f'%x{n} = load {t}, ptr addrspace(1) %p{n}')
        else:
            lines += [f'%m{n} = load {memory(t)}, ptr addrspace(1) %p{n}', f'%x{n} = trunc {memory(t)} %m{n} to {t}']
    lines.append(body)
    for n, t in enumerate(outputs):
        at = len(inputs) + n
        if memory(t) == t:
            lines.append(f'store {t} %r{n}, ptr addrspace(1) %p{at}')
        else:
            lines += [f'%w{n} = zext {t} %r{n} to {memory(t)}', f'store {memory(t)} %w{n}, ptr addrspace(1) %p{at}']
    metadata = [f'!{{i32 {n}, !"air.buffer", !"air.location_index", i32 {n}, i32 1, !"air.read_write"}}' for n in range(len(types))]
    metadata.append(f'!{{i32 {len(types)}, !"air.thread_position_in_grid"}}')
    metadata += [f'!{{i32 {len(types) + 1 + n}, {m}}}' for n, (_, m) in enumerate(extra)]
    return f'''{declarations}
define void @test({", ".join(parameters)}) {{
{chr(10).join(lines)}
ret void
}}
!air.kernel = !{{!0}}
!0 = !{{ptr @test, !{{}}, !{{{", ".join(metadata)}}}{attributes}}}
'''
