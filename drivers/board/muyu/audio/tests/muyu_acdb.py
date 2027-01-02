# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Bounded readers for MUYU audio calibration tables. No DSP I/O.

The FourCC structure is also documented by the BSD UniXNU-sheng
scripts/sheng_stock_audio.py. Only inspect explicit inputs after checking
their pinned build. Dependency order is distinct from PCM signal direction.
"""
import struct


def require(ok):
    if not ok:
        raise ValueError("invalid calibration structure")


def u32(b, at):
    require(0 <= at <= len(b) - 4)
    return struct.unpack_from("<I", b, at)[0]


def vec(b, at, n):
    require(0 <= n <= 8192 and 0 <= at <= len(b) - 4 * n)
    return struct.unpack_from(f"<{n}I", b, at)


def sections(data):
    require(data[:4] == b"ACDB" and u32(data, 4) == 0 and u32(data, 8) == len(data) - 12)
    found = {}
    pos = 12
    while pos < len(data):
        tag = data[pos:pos + 4].decode("ascii")
        size = u32(data, pos + 4)
        pos += 8
        require(tag not in found and len(found) < 96 and size <= len(data) - pos)
        found[tag] = memoryview(data)[pos:pos + size]
        pos += size
    return found


def pool(parts, pos):
    data = parts["POOL"]
    size = u32(data, pos)
    require(size <= len(data) - pos - 4)
    return data[pos + 4:pos + 4 + size]


def records(data, width):
    require(1 <= width <= 16 and len(data) == 4 + u32(data, 0) * width * 4)
    return struct.iter_unpack(f"<{width}I", data[4:])


def graph_entries(parts):
    info, values = parts["GKVT"], parts["GKVL"]
    pos, total = 4, 0
    groups = u32(info, 0)
    require(0 < groups <= 32)
    for _ in range(groups):
        count, variants = vec(info, pos, 2)
        require(0 < count <= 32 and variants <= 2048)
        pos += 8
        for _ in range(variants):
            *keys, at = vec(info, pos, count + 1)
            pos += 4 * (count + 1)
            n, rows = vec(values, at, 2)
            total += rows
            require(len(set(keys)) == n == count and total <= 65536)
            for j in range(rows):
                *chosen, deps, _props = vec(values, at + 8 + j * 4 * (n + 2), n + 2)
                yield dict(zip(keys, chosen)), deps
    require(pos == len(info))


def dependency_chain(parts, offset):
    # The entries selected by these two analyses are linear chains. Fail
    # on branches rather than silently dropping an extra dependency.
    block = pool(parts, offset)
    count = u32(block, 0)
    require(0 < count <= 32)
    cursor, path = 4, []
    for index in range(count):
        sg, degree = vec(block, cursor, 2)
        require(sg not in path and degree == int(index > 0))
        if index:
            require(u32(block, cursor + 8) == path[-1])
        cursor += 8 + degree * 4
        path.append(sg)
    require(cursor == len(block))
    return path


def aliases(parts):
    tab = parts["GALS"]
    pos = 4
    require(u32(tab, 0) <= 32)
    for _ in range(u32(tab, 0)):
        width, n = vec(tab, pos, 2)
        pos += 8
        require(0 < width <= 32 and n <= 4096)
        for _ in range(n):
            *kv, offset = vec(tab, pos, 2 * width + 1)
            pos += 4 * (2 * width + 1)
            key = tuple(sorted(zip(kv[::2], kv[1::2])))
            name = pool(parts, offset)
            require(u32(name, 0) == len(name) - 4 and len(dict(key)) == width)
            yield key, bytes(name[4:]).rstrip(b"\0")
    require(pos == len(tab))


def modules(parts):
    table = parts["SGIT"]
    entries = {}
    pos = 4
    count = u32(table, 0)
    require(count <= 4096)
    for _ in range(count):
        sg, domains, size = vec(table, pos, 3)
        pos += 12
        end = pos + size
        require(1 <= domains <= 8 and end <= len(table))
        for _ in range(domains):
            domain, n = vec(table, pos, 2)
            pos += 8
            require(n <= (end - pos) // 8)
            for _ in range(n):
                mid, iid = vec(table, pos, 2)
                require(mid and iid and iid not in entries)
                entries[iid] = sg, mid, domain
                pos += 8
        require(pos == end)
    require(pos == len(table))
    return entries


def parameters(parts, owner, sg, defs, data, prefix):
    definition, index = parts[prefix + "DE"], parts[prefix + "DO"]
    size = u32(definition, defs)
    require(size == u32(index, data))
    result = {}
    for j, off in enumerate(vec(index, data + 4, size)):
        iid, pid = vec(definition, defs + 4 + j * 8, 2)
        require(owner[iid][0] == sg)
        node = owner[iid][1], iid, pid
        require(node not in result)
        result[node] = pool(parts, off)
    return result


def calibration_rows(parts, owner, selected, key_ids):
    lut, index = parts["CDLU"], parts["CSLU"]
    count = u32(index, 0)
    require(count <= 4096)
    pos = 4
    for _ in range(count):
        sg, n = vec(index, pos, 2)
        pos += 8
        require(n <= (len(index) - pos) // 8)
        for _ in range(n):
            key, at = vec(index, pos, 2)
            pos += 8
            if sg not in selected:
                continue
            width, rows = vec(lut, at, 2)
            require(width == u32(parts["CAKT"], key) and width <= 32 and rows <= 4096)
            if vec(parts["CAKT"], key + 4, width) != key_ids:
                continue
            require(width or rows == 1)
            for r in range(rows):
                *values, defs, data, _ = vec(lut, at + 8 + 4 * r * (width + 3), width + 3)
                yield sg, tuple(values), parameters(parts, owner, sg, defs, data, "CD")
    require(pos == len(index))


def unkeyed(parts, owner, selected):
    # Never substitute the first keyed variant for an unknown runtime value.
    result = {}
    for sg, _, table in calibration_rows(parts, owner, selected, ()):
        require(sg not in result)
        result[sg] = table
    require(result.keys() == selected)
    return result


def tagged(parts, owner, sg, tag, key_id):
    def lookup(data, key):
        rows = [off for *kv, off in records(parts[data], len(key) + 1) if tuple(kv) == key]
        require(len(rows) == 1)
        return rows[0]

    keys = pool(parts, lookup("MTKL", (tag,)))
    require(len(keys) == 8 and vec(keys, 0, 2) == (1, key_id))
    mt = lookup("TMLU", (sg, tag))
    n = u32(parts["TMDE"], mt)
    require(0 < n <= 64)
    nodes = {vec(parts["TMDE"], mt + 4 + 8 * j, 2) for j in range(n)}
    require(len(nodes) == n)
    at = lookup("MTKT", (sg, tag))
    width, count = vec(parts["MTLU"], at, 2)
    require(width == 1 and 0 < count <= 128)
    variants = {}
    for j in range(count):
        key, defs, data = vec(parts["MTLU"], at + 8 + 12 * j, 3)
        table = parameters(parts, owner, sg, defs, data, "MT")
        require(key not in variants and table and all((m, i) in nodes for m, i, _ in table))
        variants[key] = table
    return variants


def get(block, mid, pid):
    result = [(iid, body) for (m, iid, p), body in block.items() if (m, p) == (mid, pid)]
    require(len(result) == 1)
    return result[0]
