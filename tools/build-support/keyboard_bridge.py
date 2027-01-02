# SPDX-License-Identifier: BSD-2-Clause-Patent
"""The O81 board bridge is distinct from keyboard and touchpad update images."""
import hashlib
import os
from pathlib import Path
import stat

SIZE = 82716
SHA256 = '69495bc12b38605be8dbb2c214c4ee4d93b466a79369d60f19c556054c303f0c'


def checked_image(path):
    path = Path(path)
    meta = path.lstat()
    if not stat.S_ISREG(meta.st_mode) or meta.st_size != SIZE:
        raise ValueError('expected a regular O81 board bridge image')
    fd = os.open(path, os.O_RDONLY | os.O_NOFOLLOW | os.O_NONBLOCK)
    with os.fdopen(fd, 'rb') as stream:
        opened = os.fstat(fd)
        if not os.path.samestat(meta, opened):
            raise ValueError('bridge input changed while opening')
        data = stream.read(SIZE + 1)
    if len(data) != SIZE or hashlib.sha256(data).hexdigest() != SHA256:
        raise ValueError('wrong O81 board bridge release')
    return data
