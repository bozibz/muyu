/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * Transplant ABL runtime nodes from the live Android FDT into Linux's DTB
 * using libfdt (EDK II FdtLib in UEFI, libfdt in host unit tests):
 *   - /hypervisor (Gunyah capability, watchdog IRQ and resource-manager RPC,
 *     read by Linux drivers/virt/gunyah/rsc_mgr.c), stripping phandle and
 *     linux,phandle so vendor phandles cannot collide with the Linux DTB;
 *   - /ddr-regions and /memory describe the memory layout.
 *     Both nodes are optional when absent in the source FDT.
 */
#pragma once

#ifdef MDE_CPU_AARCH64
#include <Library/BaseLib.h>
#include <Library/FdtLib.h>
typedef INT32  lfdt_i32;
typedef UINT32 lfdt_u32;
#define lfdt_32_to_cpu(x)                        Fdt32ToCpu(x)
#define lfdt_check_header(fdt)                   FdtCheckHeader(fdt)
#define lfdt_subnode_offset(fdt, parent, name)   FdtSubnodeOffset((fdt), (parent), (name))
#define lfdt_first_subnode(fdt, node)            FdtFirstSubnode((fdt), (node))
#define lfdt_next_subnode(fdt, node)             FdtNextSubnode((fdt), (node))
#define lfdt_get_name(fdt, node, lenp)           FdtGetName((fdt), (node), (lenp))
#define lfdt_first_prop_off(fdt, node)           FdtFirstPropertyOffset((fdt), (node))
#define lfdt_next_prop_off(fdt, off)             FdtNextPropertyOffset((fdt), (off))
#define lfdt_get_prop_by_off(fdt, off, lenp)     ((const struct lfdt_prop *)FdtGetPropertyByOffset((fdt), (off), (lenp)))
#define lfdt_get_string(fdt, stroff)             FdtGetString((fdt), (stroff), NULL)
#define lfdt_add_subnode(fdt, parent, name)      FdtAddSubnode((fdt), (parent), (name))
#define lfdt_del_node(fdt, node)                 FdtDelNode((fdt), (node))
#define lfdt_setprop(fdt, node, name, val, len)  FdtSetProp((fdt), (node), (name), (val), (UINT32)(len))
#define lfdt_streq(a, b)                         (AsciiStrCmp((a), (b)) == 0)
#else
#include <stdint.h>
#include <string.h>
typedef int32_t  lfdt_i32;
typedef uint32_t lfdt_u32;
extern int         fdt_check_header(const void *fdt);
extern int         fdt_subnode_offset(const void *fdt, int parentoffset, const char *name);
extern int         fdt_first_subnode(const void *fdt, int offset);
extern int         fdt_next_subnode(const void *fdt, int offset);
extern const char *fdt_get_name(const void *fdt, int nodeoffset, int *lenp);
extern int         fdt_first_property_offset(const void *fdt, int nodeoffset);
extern int         fdt_next_property_offset(const void *fdt, int offset);
extern const void *fdt_get_property_by_offset(const void *fdt, int offset, int *lenp);
extern const char *fdt_get_string(const void *fdt, int stroffset, int *lenp);
extern int         fdt_add_subnode(void *fdt, int parentoffset, const char *name);
extern int         fdt_del_node(void *fdt, int nodeoffset);
extern int         fdt_setprop(void *fdt, int nodeoffset, const char *name, const void *val, int len);
static inline lfdt_u32 lfdt_32_to_cpu(lfdt_u32 v) { return __builtin_bswap32(v); }
#define lfdt_check_header(fdt)                   fdt_check_header(fdt)
#define lfdt_subnode_offset(fdt, parent, name)   fdt_subnode_offset((fdt), (parent), (name))
#define lfdt_first_subnode(fdt, node)            fdt_first_subnode((fdt), (node))
#define lfdt_next_subnode(fdt, node)             fdt_next_subnode((fdt), (node))
#define lfdt_get_name(fdt, node, lenp)           fdt_get_name((fdt), (node), (lenp))
#define lfdt_first_prop_off(fdt, node)           fdt_first_property_offset((fdt), (node))
#define lfdt_next_prop_off(fdt, off)             fdt_next_property_offset((fdt), (off))
#define lfdt_get_prop_by_off(fdt, off, lenp)     ((const struct lfdt_prop *)fdt_get_property_by_offset((fdt), (off), (lenp)))
#define lfdt_get_string(fdt, stroff)             fdt_get_string((fdt), (stroff), NULL)
#define lfdt_add_subnode(fdt, parent, name)      fdt_add_subnode((fdt), (parent), (name))
#define lfdt_del_node(fdt, node)                 fdt_del_node((fdt), (node))
#define lfdt_setprop(fdt, node, name, val, len)  fdt_setprop((fdt), (node), (name), (val), (len))
#define lfdt_streq(a, b)                         (strcmp((a), (b)) == 0)
#endif

struct lfdt_prop {
    lfdt_u32 tag;
    lfdt_u32 len;
    lfdt_u32 nameoff;
    char     data[];
};

static int lfdt_copy_subtree(const void *src, lfdt_i32 src_off, void *dst, lfdt_i32 dst_parent,
                             const char *name, unsigned depth)
{
    if (depth > 8u) return -1;
    lfdt_i32 dst_node = lfdt_add_subnode(dst, dst_parent, name);
    if (dst_node < 0) return dst_node;

    for (lfdt_i32 poff = lfdt_first_prop_off(src, src_off); poff >= 0; poff = lfdt_next_prop_off(src, poff)) {
        lfdt_i32 plen = 0;
        const struct lfdt_prop *prop = lfdt_get_prop_by_off(src, poff, &plen);
        if (!prop || plen < 0) return -1;
        const char *pname = lfdt_get_string(src, (lfdt_i32)lfdt_32_to_cpu(prop->nameoff));
        if (!pname) return -1;
        if (lfdt_streq(pname, "phandle") || lfdt_streq(pname, "linux,phandle")) continue;
        int rc = lfdt_setprop(dst, dst_node, pname, prop->data, plen);
        if (rc < 0) return rc;
    }
    for (lfdt_i32 child = lfdt_first_subnode(src, src_off); child >= 0; child = lfdt_next_subnode(src, child)) {
        lfdt_i32 nlen = 0;
        const char *cname = lfdt_get_name(src, child, &nlen);
        if (!cname || nlen <= 0) return -1;
        int rc = lfdt_copy_subtree(src, child, dst, dst_node, cname, depth + 1u);
        if (rc < 0) return rc;
    }
    return 0;
}

static inline int lfdt_is_memory_node(const char *name, lfdt_i32 nlen)
{
    return name && nlen >= 6 &&
           name[0] == 'm' && name[1] == 'e' && name[2] == 'm' &&
           name[3] == 'o' && name[4] == 'r' && name[5] == 'y' &&
           (nlen == 6 || name[6] == '@');
}

static inline int lfdt_add_u32(lfdt_u32 *acc, lfdt_u32 add)
{
    if (*acc > 0xFFFFFFFFU - add) return -1;
    *acc += add;
    return 0;
}

static inline lfdt_u32 lfdt_align4(lfdt_u32 n)
{
    return (n > 0xFFFFFFFCU) ? 0xFFFFFFFFU : ((n + 3U) & ~3U);
}

static int lfdt_measure_subtree(const void *src, lfdt_i32 src_off, const char *name,
                                unsigned depth, lfdt_u32 *struct_bytes, lfdt_u32 *strings_bytes)
{
    if (depth > 8u || !name) return -1;
    lfdt_u32 name_len = 0;
    while (name[name_len] != '\0') {
        if (name_len > 255u) return -1;
        ++name_len;
    }
    lfdt_u32 aligned_name = lfdt_align4(name_len + 1u);
    if (aligned_name == 0xFFFFFFFFU ||
        lfdt_add_u32(struct_bytes, 4u + aligned_name + 4u) != 0) {
        return -1;
    }

    for (lfdt_i32 poff = lfdt_first_prop_off(src, src_off); poff >= 0; poff = lfdt_next_prop_off(src, poff)) {
        lfdt_i32 plen = 0;
        const struct lfdt_prop *prop = lfdt_get_prop_by_off(src, poff, &plen);
        if (!prop || plen < 0) return -1;
        const char *pname = lfdt_get_string(src, (lfdt_i32)lfdt_32_to_cpu(prop->nameoff));
        if (!pname) return -1;
        if (lfdt_streq(pname, "phandle") || lfdt_streq(pname, "linux,phandle")) continue;
        lfdt_u32 pname_len = 0;
        while (pname[pname_len] != '\0') {
            if (pname_len > 255u) return -1;
            ++pname_len;
        }
        lfdt_u32 aligned_val = lfdt_align4((lfdt_u32)plen);
        if (aligned_val == 0xFFFFFFFFU ||
            lfdt_add_u32(struct_bytes, 12u + aligned_val) != 0 ||
            lfdt_add_u32(strings_bytes, pname_len + 1u) != 0) {
            return -1;
        }
    }
    for (lfdt_i32 child = lfdt_first_subnode(src, src_off); child >= 0; child = lfdt_next_subnode(src, child)) {
        lfdt_i32 nlen = 0;
        const char *cname = lfdt_get_name(src, child, &nlen);
        if (!cname || nlen <= 0) return -1;
        int rc = lfdt_measure_subtree(src, child, cname, depth + 1u, struct_bytes, strings_bytes);
        if (rc < 0) return rc;
    }
    return 0;
}

static inline int lfdt_free_bytes(const void *fdt, lfdt_u32 *out_free)
{
    const lfdt_u32 *hdr = (const lfdt_u32 *)fdt;
    lfdt_u32 totalsize = lfdt_32_to_cpu(hdr[1]);
    lfdt_u32 off_struct = lfdt_32_to_cpu(hdr[2]);
    lfdt_u32 off_strings = lfdt_32_to_cpu(hdr[3]);
    lfdt_u32 size_strings = lfdt_32_to_cpu(hdr[8]);
    lfdt_u32 size_struct = lfdt_32_to_cpu(hdr[9]);
    if (off_struct > totalsize || size_struct > totalsize - off_struct ||
        off_strings > totalsize || size_strings > totalsize - off_strings) {
        return -1;
    }
    lfdt_u32 end_struct = off_struct + size_struct;
    lfdt_u32 end_strings = off_strings + size_strings;
    lfdt_u32 used_end = (end_strings > end_struct) ? end_strings : end_struct;
    *out_free = totalsize - used_end;
    return 0;
}

static inline int linux_fdt_transplant(const void *abl_fdt, void *linux_fdt)
{
    static const char *const root_nodes[] = { "hypervisor", "ddr-regions" };
    if (!abl_fdt || !linux_fdt || lfdt_check_header(abl_fdt) != 0 || lfdt_check_header(linux_fdt) != 0) {
        return -1;
    }

    /* Pre-flight: verify matching source nodes and sufficient free space before deleting anything. */
    lfdt_u32 need_struct = 0;
    lfdt_u32 need_strings = 0;
    int has_src_memory = 0;
    for (unsigned i = 0; i < 2u; ++i) {
        lfdt_i32 src = lfdt_subnode_offset(abl_fdt, 0, root_nodes[i]);
        if (src < 0) continue;
        lfdt_i32 nlen = 0;
        const char *actual = lfdt_get_name(abl_fdt, src, &nlen);
        if (!actual || nlen <= 0) return -1;
        if (lfdt_measure_subtree(abl_fdt, src, actual, 0u, &need_struct, &need_strings) < 0) {
            return -1;
        }
    }
    for (lfdt_i32 src = lfdt_first_subnode(abl_fdt, 0); src >= 0; src = lfdt_next_subnode(abl_fdt, src)) {
        lfdt_i32 nlen = 0;
        const char *name = lfdt_get_name(abl_fdt, src, &nlen);
        if (!lfdt_is_memory_node(name, nlen)) continue;
        has_src_memory = 1;
        if (lfdt_measure_subtree(abl_fdt, src, name, 0u, &need_struct, &need_strings) < 0) {
            return -1;
        }
    }
    lfdt_u32 free_bytes = 0;
    lfdt_u32 need_total = need_struct;
    if (lfdt_add_u32(&need_total, need_strings) != 0 ||
        lfdt_free_bytes(linux_fdt, &free_bytes) < 0 ||
        need_total > free_bytes) {
        return -1;
    }

    for (unsigned i = 0; i < 2u; ++i) {
        lfdt_i32 src = lfdt_subnode_offset(abl_fdt, 0, root_nodes[i]);
        if (src < 0) continue;
        lfdt_i32 nlen = 0;
        const char *actual = lfdt_get_name(abl_fdt, src, &nlen);
        if (!actual || nlen <= 0) return -1;
        lfdt_i32 old = lfdt_subnode_offset(linux_fdt, 0, root_nodes[i]);
        if (old >= 0) {
            int rc = lfdt_del_node(linux_fdt, old);
            if (rc < 0) return rc;
        }
        int rc = lfdt_copy_subtree(abl_fdt, src, linux_fdt, 0, actual, 0u);
        if (rc < 0) return rc;
    }
    /* Replace every memory bank only when abl_fdt provides at least one matching /memory* node. */
    if (!has_src_memory) {
        return 0;
    }
    for (;;) {
        lfdt_i32 old = lfdt_first_subnode(linux_fdt, 0);
        int removed = 0;
        while (old >= 0) {
            lfdt_i32 nlen = 0;
            const char *name = lfdt_get_name(linux_fdt, old, &nlen);
            if (lfdt_is_memory_node(name, nlen)) {
                int rc = lfdt_del_node(linux_fdt, old);
                if (rc < 0) return rc;
                removed = 1;
                break;
            }
            old = lfdt_next_subnode(linux_fdt, old);
        }
        if (!removed) break;
    }
    for (lfdt_i32 src = lfdt_first_subnode(abl_fdt, 0); src >= 0; src = lfdt_next_subnode(abl_fdt, src)) {
        lfdt_i32 nlen = 0;
        const char *name = lfdt_get_name(abl_fdt, src, &nlen);
        if (!lfdt_is_memory_node(name, nlen)) continue;
        int rc = lfdt_copy_subtree(abl_fdt, src, linux_fdt, 0, name, 0u);
        if (rc < 0) return rc;
    }
    return 0;
}

/*
 * Publish the UEFI-computed installed-OS bitmap (bit STAGE0_ID_*) as a
 * big-endian u32 at /chosen/erhai,installed-os in the Linux FDT.
 */
static inline int linux_fdt_set_installed_os(void *linux_fdt, lfdt_u32 installed_os)
{
    if (!linux_fdt || lfdt_check_header(linux_fdt) != 0) {
        return -1;
    }
    lfdt_i32 chosen = lfdt_subnode_offset(linux_fdt, 0, "chosen");
    if (chosen < 0) {
        chosen = lfdt_add_subnode(linux_fdt, 0, "chosen");
        if (chosen < 0) return chosen;
    }
    unsigned char be[4];
    be[0] = (unsigned char)((installed_os >> 24) & 0xFFu);
    be[1] = (unsigned char)((installed_os >> 16) & 0xFFu);
    be[2] = (unsigned char)((installed_os >> 8) & 0xFFu);
    be[3] = (unsigned char)(installed_os & 0xFFu);
    return lfdt_setprop(linux_fdt, chosen, "erhai,installed-os", be, 4);
}
