#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Check the syntax, names and types of the shaders in the Metal programs with clang, against the declarations in
host/metal_stdlib. Only Metal's own compiler accepts a shader for good.

  check_shaders.py CLANG++ [FILE...]
"""
from concurrent.futures import ThreadPoolExecutor
import itertools
from pathlib import Path
import re
import subprocess
import sys

HERE = Path(__file__).resolve().parent
CONFORMANCE = HERE.parent
SOURCES = sorted([*(CONFORMANCE / 'cases').glob('*.mm'), *(CONFORMANCE.parents[2] / 'userland/bench/metal').glob('*.mm')])
LITERAL = re.compile(r'(?:joined\(\{((?:\w+, )+)@)?R"metal\((.*?)\)metal"', re.S)            # the last of some that are joined, or alone
NAMED = re.compile(r'NSString \*const (\w+) = @R"metal\((.*?)\)metal"', re.S)
# Words a case replaces before it compiles its source, each with what it puts there.
WORDS = {
    'TYPE': ['float', 'int', 'uint'],
    'KIND': ['values[1]'],
    'ELEMENT': ['int', 'ushort', 'char', 'half'],
}


def variants(source, text):
    """The sources a case makes of one literal."""
    if 'COORDINATES' in source:
        shapes = re.findall(r'@"(texture\w+<T, A>)", @"([^"]+)"', text)
        access = 'access::write' if 'image.write' in source else 'access::read'
        for (kind, coordinates), level in itertools.product(shapes, ('', ', level')):
            yield (source.replace('IMAGE', kind.replace('<T', '<uint').replace('A>', access + '>'))
                   .replace('COORDINATES', coordinates).replace('LEVEL', level))
        return
    if 'LOOKUP' in source:
        lookups = re.findall(r'look\(\s*@"([^"]+)",\s*@"([^"]+)"', text)
        lookups += [('texture2d<float>', lookup) for lookup in re.findall(r'\{@"(image\.gather[^"]+)"', text)]
        for (image, lookup), settings in itertools.product(lookups, sorted(set(re.findall(r'@"(filter::[^"]+)"', text)))):
            yield source.replace('IMAGE', image).replace('LOOKUP', lookup).replace('SETTINGS', settings)
        return
    if source.rstrip().endswith('device uint *mine = out + at * stride;'):   # the arithmetic tests put their expressions here
        for expression in re.findall(r'\{"((?:[^"\\]|\\.)*)",', text):
            yield source + f'    mine[0] = {expression};\n}}\n'
        return
    words = [word for word in WORDS if re.search(rf'\b{word}4?\b', source)]
    for values in itertools.product(*(WORDS[word] for word in words)):
        made = source
        for word, value in zip(words, values):
            made = made.replace(word, value)
        yield made


def problems(clang, prelude, source):
    # As an attribute's name threadgroup is not the address space, which the declarations define away.
    program = (prelude + source).replace('[[threadgroup(', '[[threadgroup_buffer(')
    result = subprocess.run([clang, '-std=c++20', '-fsyntax-only', f'-I{HERE}', '-x', 'c++', '-'], input=program, capture_output=True, text=True)
    return result.stderr if result.returncode else ''


def main():
    clang, *files = sys.argv[1:]
    prelude = LITERAL.search((CONFORMANCE / 'Gpu.mm').read_text()).group(2)
    work = []
    for path in [Path(file) for file in files] or SOURCES:
        text = path.read_text()
        named = dict(NAMED.findall(text))
        for match in LITERAL.finditer(text):
            line = text.count('\n', 0, match.start()) + 1
            source = ''.join(named[name] for name in re.findall(r'\w+', match.group(1) or '')) + match.group(2)
            work += [(f'{path.name}:{line}', made) for made in variants(source, text)]
    with ThreadPoolExecutor() as pool:
        found = list(pool.map(lambda item: problems(clang, prelude, item[1]), work))
    for (where, _), text in zip(work, found):
        if text:
            print(f'{where}: line numbers below are within this shader\n{text}')
    print(f'{len(work)} shaders, {sum(map(bool, found))} with problems')
    return any(found) or not work


if __name__ == '__main__':
    sys.exit(main())
