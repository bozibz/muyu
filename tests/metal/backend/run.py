#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Build the backend for this machine and test it against a fake kernel. The shaders are compiled in a process of their own."""
import os
from pathlib import Path
import runpy

HERE = Path(__file__).resolve().parent
REPO = HERE.parents[2]


def main():
    backend = runpy.run_path(str(REPO / 'tools/build-support/metal_backend.py'))
    run, output = backend['run'], Path(os.environ['OUT']).resolve()
    tree = output / 'mesa'
    backend['prepare'](os.environ['METAL_MESA_SOURCE'], tree)
    compiler, driver = backend['build'](tree, output, host_includes=HERE / 'include', jobs=os.environ.get('JOBS', '6'),
                                         driver_options=['b_sanitize=address,undefined', 'b_lundef=false'])

    libraries = ['-Wl,--gc-sections', '-lz', '-lm', '-ldl', '-lpthread']
    shaders = output / 'shaders'
    shaders.mkdir(exist_ok=True)
    run('c++', compiler.compile(HERE / 'shaders.cpp', 'tu_shader.cc', output / 'shaders.o'),
        output / 'host-compiler/libturnip.a', *libraries, '-o', output / 'compile-shaders')
    run(output / 'compile-shaders', shaders)
    objects = [driver.compile(HERE / name, 'device.cc', output / (name + '.o'), '-I' + str(HERE), '-fexceptions')
               for name in ('backend_test.cpp', 'fake_kernel.cpp')]
    run('c++', '-fsanitize=address,undefined', *objects, output / 'driver/libadreno.a', *libraries, '-o', output / 'backend-test')
    run(output / 'backend-test', shaders)


if __name__ == '__main__':
    main()
