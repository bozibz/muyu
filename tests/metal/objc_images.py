# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Objective-C metadata of a dyld shared cache's images and of a linked arm64e image: classes, protocols, methods and their encodings."""
import functools
import mmap
from pathlib import Path
import struct

LC_SEGMENT_64, LC_REEXPORT_DYLIB, LC_EXPORTS_TRIE = 0x19, 0x8000001f, 0x80000033


def uleb(data, at):
    value = shift = 0
    while True:
        byte = data[at]
        value |= (byte & 0x7f) << shift
        at, shift = at + 1, shift + 7
        if byte < 0x80:
            return value, at


class Metadata:
    """What both kinds of image share, over read(address, size) and pointer(address)."""

    def string(self, address):
        text = b''
        while b'\0' not in text:
            text += self.read(address + len(text), 64)
        return text[:text.index(b'\0')].decode('utf8', 'replace')

    def word(self, address, form='<I'):
        return struct.unpack(form, self.read(address, struct.calcsize(form)))[0]

    def load_commands(self, header):
        at = header + 32
        for _ in range(self.word(header + 16)):
            command, size = struct.unpack('<II', self.read(at, 8))
            yield command, at, size
            at += size

    def sections(self, header):
        found = {}
        for command, at, _ in self.load_commands(header):
            if command != LC_SEGMENT_64:
                continue
            for i in range(self.word(at + 64)):
                section = self.read(at + 72 + 80 * i, 80)
                found[section[:16].rstrip(b'\0').decode()] = struct.unpack_from('<QQ', section, 32)
        return found

    def methods(self, address):
        """(selector, encoding, implementation) of a method list."""
        if not address:
            return []
        size, count = struct.unpack('<II', self.read(address, 8))
        if address & 1 or not size & 0x80000000:
            return self.other_methods(address, size, count)
        return [self.small_method(address + 8 + 12 * i, size) for i in range(count)]

    def class_at(self, address):
        data = self.pointer(address + 32) & ~7
        return self.string(self.pointer(data + 24)), self.pointer(address + 8), self.methods(self.pointer(data + 32))

    def classes(self, header):
        start, size = self.sections(header).get('__objc_classlist', (0, 0))
        return [self.class_at(self.pointer(start + i)) for i in range(0, size, 8)]


class SharedCache(Metadata):
    def __init__(self, directory):
        main = Path(directory) / 'dyld_shared_cache_arm64e'
        self.maps = []
        self._map(main)
        head = self.maps[0][3]
        subcaches, count = struct.unpack_from('<II', head, 0x188)
        for i in range(count):
            suffix = head[subcaches + 56 * i + 24:subcaches + 56 * i + 56].split(b'\0')[0].decode()
            self._map(main.with_name(main.name + suffix))
        self.maps.sort(key=lambda entry: entry[0])
        self.base = self.maps[0][0]
        images, count = struct.unpack_from('<II', head, 0x1c0)
        self.images = {}
        for i in range(count):
            address, _, _, name, _ = struct.unpack_from('<QQQII', head, images + 32 * i)
            self.images[head[name:head.find(b'\0', name)].decode()] = address
        optimizations, = struct.unpack_from('<Q', head, 0x1d0)
        self.selectors = self.base + self.word(self.base + optimizations + 48, '<Q')

    def _map(self, path):
        with open(path, 'rb') as stream:
            data = mmap.mmap(stream.fileno(), 0, access=mmap.ACCESS_READ)
        table, count = struct.unpack_from('<II', data, 0x10)
        for i in range(count):
            address, size, offset, _, _ = struct.unpack_from('<QQQII', data, table + 32 * i)
            self.maps.append((address, size, offset, data))

    def read(self, address, size):
        low, high = 0, len(self.maps)
        while high - low > 1:
            middle = (low + high) // 2
            low, high = (middle, high) if self.maps[middle][0] <= address else (low, middle)
        start, length, offset, data = self.maps[low]
        if not start <= address < start + length:
            raise KeyError(hex(address))
        return data[offset + address - start:offset + address - start + size]

    def pointer(self, address):
        raw = self.word(address, '<Q')
        return self.base + (raw & 0x3ffffffff) if raw else 0

    def small_method(self, at, size):
        name, types, implementation = struct.unpack('<iii', self.read(at, 12))
        selector = self.string(self.selectors + name) if size & 0x40000000 else self.string(self.pointer(at + name))
        encoding = self.string(self.selectors + types) if size & 0x20000000 else self.string(at + 4 + types)
        return selector, encoding, at + 8 + implementation

    def other_methods(self, address, size, count):
        if not address & 1:
            entries = [address + 8 + 24 * i for i in range(count)]
            return [(self.string(self.pointer(e)), self.string(self.pointer(e + 8)), self.pointer(e + 16)) for e in entries]
        address &= ~1                                  # a list of lists: the class's own and its categories'
        _, count = struct.unpack('<II', self.read(address, 8))
        found = []
        for i in range(count):
            entry = address + 8 + 8 * i
            offset = self.word(entry, '<q') >> 16
            try:
                found += self.methods(entry + offset)
            except KeyError:                           # of an image this cache leaves out
                pass
        return found

    def image(self, name):
        return next(address for path, address in self.images.items() if path.endswith('/' + name))

    def protocols(self, header):
        """{name: (inherited names, required methods, optional methods)}"""
        start, size = self.sections(header).get('__objc_protolist', (0, 0))
        found = {}
        for i in range(0, size, 8):
            protocol = self.pointer(start + i)
            parents = self.pointer(protocol + 16)
            count = self.word(parents, '<Q') if parents else 0
            names = [self.string(self.pointer(self.pointer(parents + 8 + 8 * k) + 8)) for k in range(count)]
            found[self.string(self.pointer(protocol + 8))] = (names, self.methods(self.pointer(protocol + 24)),
                                                              self.methods(self.pointer(protocol + 40)))
        return found

    def message_sent(self, address):
        """The selector a call to the stub at ADDRESS sends, or None."""
        try:
            adrp, load = struct.unpack('<II', self.read(address, 8))
        except KeyError:
            return None
        if adrp & 0x9f00001f != 0x90000001:
            return None
        pages = (adrp >> 5 & 0x7ffff) << 2 | adrp >> 29 & 3
        page = (address & ~0xfff) + ((pages ^ 1 << 20) - (1 << 20) << 12)
        if load & 0xffc003ff == 0x91000021:
            return self.string(page + (load >> 10 & 0xfff))
        if load & 0xffc003ff == 0xf9400021:
            return self.string(self.pointer(page + (load >> 10 & 0xfff) * 8))
        return None

    @functools.lru_cache(None)
    def exports(self, path):
        """What a program that links the image at PATH can import, through the images it re-exports too."""
        header, names, trie, linkedit = self.images[path], set(), None, 0
        for command, at, size in self.load_commands(header):
            if command == LC_SEGMENT_64 and self.read(at + 8, 10) == b'__LINKEDIT':
                address, _, offset = struct.unpack('<QQQ', self.read(at + 24, 24))
                linkedit = address - offset
            elif command == LC_EXPORTS_TRIE:
                trie = struct.unpack('<II', self.read(at + 8, 8))
            elif command == LC_REEXPORT_DYLIB:
                library = self.string(at + self.word(at + 8))
                if library in self.images:
                    names |= self.exports(library)
        if trie and trie[1]:
            data, pending = self.read(linkedit + trie[0], trie[1]), [(0, b'')]
            while pending:
                at, prefix = pending.pop()
                terminal, at = uleb(data, at)
                if terminal:
                    names.add(prefix.decode())
                at += terminal
                children, at = data[at], at + 1
                for _ in range(children):
                    end = data.index(b'\0', at)
                    child, following = uleb(data, end + 1)
                    pending.append((child, prefix + data[at:end]))
                    at = following
        return names


class LinkedImage(Metadata):
    """An arm64e file with chained fixups, read at its own addresses."""

    def __init__(self, path):
        self.data = Path(path).read_bytes()
        self.segments, at = [], 32
        for _ in range(struct.unpack_from('<I', self.data, 16)[0]):
            command, size = struct.unpack_from('<II', self.data, at)
            if command == LC_SEGMENT_64:
                self.segments.append(struct.unpack_from('<QQQ', self.data, at + 24))
            at += size
        self.header = next(address for address, _, offset in self.segments if offset == 0)

    def read(self, address, size):
        for start, length, offset in self.segments:
            if start <= address < start + length:
                return self.data[offset + address - start:offset + address - start + size]
        raise KeyError(hex(address))

    def pointer(self, address):
        raw = self.word(address, '<Q')
        if not raw or raw >> 62 & 1:                   # null, or bound to another image
            return 0
        return self.header + (raw & (0xffffffff if raw >> 63 else 0x7ffffffffff))

    def small_method(self, at, size):
        name, types, implementation = struct.unpack('<iii', self.read(at, 12))
        return self.string(self.pointer(at + name)), self.string(at + 4 + types), at + 8 + implementation

    def other_methods(self, address, size, count):
        entries = [address + 8 + 24 * i for i in range(count)]
        return [(self.string(self.pointer(e)), self.string(self.pointer(e + 8)), self.pointer(e + 16)) for e in entries]

    def methods_by_class(self):
        """{class: {selector: encoding}}, with what categories add."""
        found = {name: {s: t for s, t, _ in methods} for name, _, methods in self.classes(self.header)}
        start, size = self.sections(self.header).get('__objc_catlist', (0, 0))
        for i in range(0, size, 8):
            category = self.pointer(start + i)
            owner = self.pointer(category + 8)
            if owner:
                found[self.class_at(owner)[0]].update({s: t for s, t, _ in self.methods(self.pointer(category + 16))})
        return found
