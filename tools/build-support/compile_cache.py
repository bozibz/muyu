#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Shared compile-level cache (ccache and sccache) stored beside the product cache under INPUTS."""
from pathlib import Path

CCACHE_MAX_SIZE = '8G'
SCCACHE_MAX_SIZE = '8G'
CONTAINER_ROOT = '/compile-cache'


def resolve(inputs):
    """Return the shared compile cache root under inputs (INPUTS/compile-cache)."""
    return Path(inputs).resolve() / 'compile-cache'


def ensure(inputs):
    """Create the private compile cache root and backend directories if missing."""
    root = resolve(inputs)
    if not root.exists():
        root.mkdir(parents=True, mode=0o700, exist_ok=True)
    for sub in ('ccache', 'sccache'):
        (root / sub).mkdir(exist_ok=True)
    return root


def docker_args(inputs):
    """Return docker mount and environment flags enabling ccache and sccache.

    Every build container mounts its workspace at the fixed path /build and the
    repository at /project, so compiler paths are already independent of the host
    output directory without CCACHE_BASEDIR (which rewrites .d depfile paths from
    absolute to relative and breaks XNU incremental make rules such as version.c).
    """
    root = ensure(inputs)
    return [
        '-v', f'{root}:{CONTAINER_ROOT}',
        '-e', f'CCACHE_DIR={CONTAINER_ROOT}/ccache',
        '-e', f'CCACHE_MAXSIZE={CCACHE_MAX_SIZE}',
        '-e', 'CCACHE_NOHASHDIR=1',
        '-e', 'CCACHE_SLOPPINESS=include_file_ctime,include_file_mtime',
        '-e', 'CCACHE_COMPILERCHECK=content',
        '-e', 'MACOS_CCACHE=/usr/bin/ccache',
        '-e', f'SCCACHE_DIR={CONTAINER_ROOT}/sccache',
        '-e', f'SCCACHE_CACHE_SIZE={SCCACHE_MAX_SIZE}',
    ]
