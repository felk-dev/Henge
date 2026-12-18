#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "dt_fixup.h"

#include <pthread.h>
#ifdef __APPLE__
#include <pthread/qos.h>
#endif
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>

/* See dt_fixup.h. A background thread (hv_dt_fixup_run) scans guest RAM while
   iBoot runs, so a pass over even 8 GB never stalls the guest's CPU. It looks
   two ways: the tree's magic (page-aligned anywhere, 16-byte aligned in the low
   heap), and the exact address boot_args names (DeviceTreeP) — the final blob
   the kernel takes, wherever iBoot put it. Once boot_args names it, that one
   blob is re-patched every millisecond until the caller stops us at the first
   GPU frame, by which point the kernel has the tree in its registry. */

#define STOCK_NAME "Apple Virtual Machine 1"
#define STOCK_MODEL "VirtualMac2,1"
#define SCAN_WINDOW (256ull << 20)
#define SCAN_EVERY 0.05
#define GIVE_UP 120.0

static uint8_t *ram;
static uint64_t ram_size, ram_base;
static char want_name[32], want_model[32];
static char want_board_up[16], want_board_lo[16];
static int use_mincore;
/* The machine's identity (hv_dt_fixup_set_identity): taken by start() and cleared there, so it
   applies to the machine it was set for and no other. */
static HvPlatformId id_pending, identity;
static int id_ready;  /* set by hv_dt_fixup_set_identity, taken (and cleared) by start */
static int id_active; /* this machine's identity is in `identity` */
/* The model and product name are real values already (the ECID profile's Mac13,1 / Mac Studio),
   not the firmware's stock strings. The chosen identity must replace them, but only in the
   machine's own tree: a copy of some other machine's tree in RAM keeps its name. The boot_args
   tree, and the trees found by their serial-number or own product name, set this; a tree found
   only by its magic in the scan does not. */
static int patch_real;
static _Atomic int active; /* the scan thread reads it; stop() clears it from the guest thread */
/* From Leviidev/Henge #232: the scan thread is joinable, so teardown can wait for it. It used to be
   detached and only told to stop when the GPU drew, so a Mac stopped before its first frame left a
   thread reading freed guest RAM. */
static pthread_t scan_tid;
static int scan_running;
static int total_changed, diag, identity_logged;
static double started, last_pass;
static uint64_t tracked[8];
static int ntracked;
static uint64_t final_off, final_len; /* the tree boot_args names, once known */
static int have_final, final_adt; /* final_adt: Apple's magic-less ADT, not an FDT blob */
static uint64_t passes, magic_seen, magic_valid, string_hits; /* what the scan saw, for the stop summary */
static int magic_logged, ba_logged;
static uint64_t final_span; /* the held ADT's walked size; a short slot can grow it */
static uint64_t final_pub_len; /* DeviceTree length as boot_args publishes it */
static uint64_t final_len_off; /* RAM offset of that length field, if boot_args named the tree */
static int have_final_len_off;
/* ADTs found by the scan anchors (not boot_args): patched once is not enough, because iBoot
   writes its placeholders (the eight-character serial, the stock target-type) into the buffer
   when it finalizes the tree, after an early patch. Remembered and re-patched every pass. */
static uint64_t tracked_adt[8], tracked_adt_span[8];
static int ntracked_adt;
/* A tree found by boot_args sits in a buffer whose size the firmware published, so a value too
   long for its slot can grow in place. These say which buffer a patch may grow, and by how much. */
static uint8_t *grow_root;
static uint64_t grow_span, grow_room;
static double property_scan_at; /* find_by_property's throttle, reset for each new machine */

static double now(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec + (double)ts.tv_nsec * 1e-9;
}

static uint32_t be32(const uint8_t *p) {
    return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | (uint32_t)p[3];
}

static uint32_t le32(const uint8_t *p) {
    return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}

/* A flattened device tree (v17 header), whole within avail. */
/* From Leviidev/Henge #232: the header is read once into h, because guest RAM can change while the
   host reads it (the guest keeps running during the scan), so every later bound comes from this
   snapshot and the header is never read again. */
static int dtb_header(const uint8_t *b, uint64_t avail, HvDtbHeader *h) {
    if (avail < 40) return 0;
    uint32_t magic = be32(b), total = be32(b + 4), off_struct = be32(b + 8), off_strings = be32(b + 12);
    uint32_t version = be32(b + 20), size_strings = be32(b + 32), size_struct = be32(b + 36);
    if (magic != 0xd00dfeed || version < 16 || version > 18 || total < 40 || total > (1u << 20) || total > avail) return 0;
    if (!(off_struct < total && off_strings < total && size_struct <= total - off_struct &&
          size_strings <= total - off_strings)) return 0;
    if (h) *h = (HvDtbHeader){total, off_struct, off_strings, size_struct, size_strings};
    return 1;
}

static int is_dtb(const uint8_t *b, uint64_t avail) { return dtb_header(b, avail, NULL); }

int hv_dtb_header(const uint8_t *b, uint64_t avail, HvDtbHeader *h) { return dtb_header(b, avail, h); }

/* The stock-only replacement: a tree that is not the machine's keeps its own model and name. */
static int replace(uint8_t *data, uint32_t len, const char *stock, const char *want) {
    uint32_t sl = (uint32_t)strlen(stock), n = (uint32_t)strlen(want) + 1;
    if (n > len || len < sl || memcmp(data, stock, sl)) return 0;
    if (len > sl && data[sl] != 0) return 0; /* the stock string must end here */
    memcpy(data, want, n);
    memset(data + n, 0, len - n);
    return 1;
}

/* The serial properties, by name, replaced whatever the firmware left there when the slot has
   room. macOS reads both as strings, and iBoot's tree does not always hold one: its serial-number
   is an eight-character prefix and then bytes it never set, which a guest prints as the serial
   followed by symbols (`C02D5T2M` then `ё$ æ≥;…`) -- the printable-string test below left that
   alone, so that is the value a Mac reported. A slot too short for the value is said once and left.
   The check is only for the log: what is written is this machine's identity either way. */
static int replace_identity(uint8_t *data, uint32_t len, const char *prop, const char *want, uint32_t *grown,
                            int may_truncate) {
    uint32_t wl = (uint32_t)strlen(want) + 1;
    if (len < wl) {
        /* iBoot sometimes writes an eight-character serial into a slot only that big: a guest then
           prints those characters and whatever follows them in the tree, often the next property's
           name, as the serial. A tree found by boot_args publishes the buffer's size, so move the
           rest of the tree along and take the extra bytes from that buffer's slack. */
        uint32_t oldpad = (len + 3) & ~3u, newpad = (wl + 3) & ~3u;
        uint64_t delta = (uint64_t)newpad - oldpad;
        uint64_t at = grow_root ? (uint64_t)(data - grow_root) : 0;
        if (!grow_root || at + oldpad > grow_span || grow_span + delta > grow_room || delta > 64) {
            /* No room to grow. A serial slot iBoot made eight bytes wide then keeps the
               firmware's bytes, and the guest prints them and the next property's name as
               the serial (Sonoma, 2026-12-09). A NUL-terminated prefix is still a string. */
            if (may_truncate && len >= 2) {
                uint32_t take = len - 1;
                memcpy(data, want, take);
                data[take] = 0;
                if (!diag) {
                    diag = 1;
                    fprintf(stderr, "hengevm: device tree: %s is %u bytes, too short for \"%s\"; wrote \"%.*s\"\n",
                            prop, len, want, (int)take, want);
                }
                if (grown) *grown = len;
                return 1;
            }
            if (!diag) {
                diag = 1;
                fprintf(stderr, "hengevm: device tree: %s is %u bytes, too short for \"%s\"; leaving it\n", prop, len, want);
            }
            return 0;
        }
        memmove(grow_root + at + newpad, grow_root + at + oldpad, grow_span - (at + oldpad));
        const uint8_t size_le[4] = {(uint8_t)wl, (uint8_t)(wl >> 8), (uint8_t)(wl >> 16), (uint8_t)(wl >> 24)};
        memcpy(data - 4, size_le, 4); /* the property's size field, just before its value */
        memcpy(data, want, wl);
        memset(data + wl, 0, newpad - wl);
        grow_span += delta;
        if (!diag) {
            diag = 1;
            fprintf(stderr, "hengevm: device tree: %s is %u bytes, too short for \"%s\"; grew it to %u\n",
                    prop, len, want, wl);
        }
        if (grown) *grown = wl;
        return 1;
    }
    if (memcmp(data, want, wl) == 0) return 0; /* already this machine's */
    if (!diag) {
        uint32_t i = 0;
        while (i < len && data[i] >= 0x20 && data[i] <= 0x7e) i++;
        if (i < len && data[i] != 0) {
            diag = 1;
            if (len >= 8)
                fprintf(stderr, "hengevm: device tree: %s is %u bytes and not a string (\"%.8s...\"); replaced with \"%s\"\n",
                        prop, len, (const char *)data, want);
            else
                fprintf(stderr, "hengevm: device tree: %s is %u bytes and not a string; replaced with \"%s\"\n", prop, len, want);
        }
    }
    memcpy(data, want, wl);
    memset(data + wl, 0, len - wl);
    return 1;
}

/* The identity properties, by name, in one place: the ADT walk and the FDT walk both use it. */
static int identity_prop(const char *name, uint8_t *data, uint32_t len, uint32_t *grown) {
    if (!id_active) return 0;
    if (!strcmp(name, "serial-number")) return replace_identity(data, len, name, identity.serial, grown, 1);
    if (!strcmp(name, "mlb-serial-number")) return replace_identity(data, len, name, identity.mlb, grown, 1);
    /* The part number System Information shows beside the model identifier. The firmware's tree
       may leave it as a reference into its own configuration ("syscfg/Mod#/..."), which no guest
       reads as a model number, so it is replaced by name like the serials. */
    if (!strcmp(name, "model-number") && identity.model_number[0])
        return replace_identity(data, len, name, identity.model_number, grown, 0);
    if (!strcmp(name, "system-id") && len == 16 && memcmp(data, identity.uuid, 16)) {
        memcpy(data, identity.uuid, 16); /* sixteen raw bytes, as the firmware writes it */
        return 1;
    }
    return 0;
}

static const char *board_for_model(const char *model, char *board_up, size_t up_sz, char *board_lo, size_t lo_sz) {
    const char *board = "J714sAP";
    if (model && !strcmp(model, "Mac17,3")) board = "J713sAP";
    else if (model && !strcmp(model, "Mac17,4")) board = "J715sAP";
    else if (model && !strcmp(model, "Mac17,5")) board = "J714cAP";
    else if (model && !strcmp(model, "Mac13,1")) board = "J375cAP";
    else if (model && !strcmp(model, "Macmini9,1")) board = "J274AP";
    else if (model && !strcmp(model, "iMac21,1")) board = "J456AP";
    if (board_up && up_sz) {
        size_t i = 0;
        for (; board[i] && i + 1 < up_sz; i++)
            board_up[i] = (board[i] >= 'a' && board[i] <= 'z') ? (char)(board[i] - 32) : board[i];
        board_up[i] = 0;
    }
    if (board_lo && lo_sz) {
        size_t i = 0;
        for (; board[i] && i + 1 < lo_sz; i++)
            board_lo[i] = (board[i] >= 'A' && board[i] <= 'Z') ? (char)(board[i] + 32) : board[i];
        board_lo[i] = 0;
    }
    return board;
}

/* Apple's ADT (m1n1 proxyclient/m1n1/adt.py): no magic. A node is {u32 prop_count,
   u32 child_count, prop_count properties, child_count child nodes}; a property is
   {char name[32], u32 size, u8 value[size & 0x7fffffff]}, each property 4-aligned.
   Patch identity properties by name and stock value — "model" by name leaves the
   "compatible" array (driver matching) alone. Returns bytes consumed, 0 on error.
   apply=0 only measures the node: the same walk checks a candidate root before
   anything is written to it. */
static int replace_compatible(uint8_t *data, uint32_t len, const char *model) {
    static const char stock_prefix[] = "VMA2MACOSAP\0VirtualMac2,1";
    const uint32_t stock_len = sizeof stock_prefix;
    if (len < stock_len || memcmp(data, stock_prefix, stock_len) != 0) return 0;
    const char *board = board_for_model(model, NULL, 0, NULL, 0);
    const char *m = (model && *model) ? model : "Mac17,13";
    uint32_t blen = (uint32_t)strlen(board) + 1;
    uint32_t mlen = (uint32_t)strlen(m) + 1;
    if (blen + mlen > stock_len) return 0;
    uint32_t tail_len = len - stock_len;
    memmove(data + blen + mlen, data + stock_len, tail_len);
    memcpy(data, board, blen);
    memcpy(data + blen, m, mlen);
    memset(data + blen + mlen + tail_len, 0, stock_len - (blen + mlen));
    return 1;
}

static uint64_t adt_walk(uint8_t *p, uint64_t avail, int depth, int *changed, int apply) {
    if (depth > 64 || avail < 8) return 0;
    uint32_t nprop = le32(p), nchild = le32(p + 4);
    if (nprop > 4096 || nchild > 4096) return 0;
    uint64_t off = 8;
    for (uint32_t i = 0; i < nprop; i++) {
        if (off + 36 > avail) return 0;
        const char *name = (const char *)(p + off);
        uint32_t size = le32(p + off + 32) & 0x7fffffff;
        off += 36;
        if (size > avail - off) return 0;
        uint32_t taken = size;
        if (apply && memchr(name, 0, 32)) {
            /* target-type and /chosen product-type properties hold the model identifier
               macOS 27's System Information and auth daemons read ("Model Identifier"). */
            if (want_model[0] && (!strcmp(name, "target-type") || (depth == 0 && !strcmp(name, "model")) ||
                                  !strcmp(name, "prtp") || !strcmp(name, "fdr-product-type") ||
                                  !strcmp(name, "sub-product-type")))
                *changed += patch_real ? replace_identity(p + off, size, name, want_model, &taken, 0)
                                       : replace(p + off, size, STOCK_MODEL, want_model);
            else if (want_model[0] && (!strcmp(name, "target-sub-type") || !strcmp(name, "tagt") ||
                                       !strcmp(name, "unique-model")))
                *changed += patch_real ? replace_identity(p + off, size, name, want_board_up, &taken, 0)
                                       : replace(p + off, size, "VMA2MACOSAP", want_board_up);
            else if (want_model[0] && !strcmp(name, "tatp"))
                *changed += patch_real ? replace_identity(p + off, size, name, want_board_lo, &taken, 0)
                                       : replace(p + off, size, "vma2macos", want_board_lo);
            else if (depth == 0 && want_model[0] && !strcmp(name, "compatible"))
                *changed += replace_compatible(p + off, size, want_model);
            else if (want_name[0] && !strcmp(name, "product-name"))
                *changed += patch_real ? replace_identity(p + off, size, name, want_name, &taken, 0)
                                       : replace(p + off, size, STOCK_NAME, want_name);
            else
                *changed += identity_prop(name, p + off, size, &taken);
        }
        off += (taken + 3) & ~3u;
    }
    for (uint32_t i = 0; i < nchild; i++) {
        if (off >= avail) return 0;
        uint64_t used = adt_walk(p + off, avail - off, depth + 1, changed, apply);
        if (!used) return 0;
        off += used;
    }
    return off;
}

/* Read a node's name from its "name" property. Returns the name or NULL. */
static const char *adt_node_name(const uint8_t *p, uint64_t avail) {
    if (avail < 8) return NULL;
    uint32_t nprop = le32(p);
    if (nprop > 4096) return NULL;
    uint64_t off = 8;
    for (uint32_t i = 0; i < nprop; i++) {
        if (off + 36 > avail) return NULL;
        const char *pname = (const char *)(p + off);
        uint32_t size = le32(p + off + 32) & 0x7fffffff;
        off += 36;
        if (size > avail - off) return NULL;
        if (memchr(pname, 0, 32) && !strcmp(pname, "name")) return (const char *)(p + off);
        off += (size + 3) & ~3u;
    }
    return NULL;
}

/* The value of a node's property `want`, or NULL; sets *out_size when found. */
static const uint8_t *adt_prop_value(const uint8_t *p, uint64_t avail, const char *want, uint32_t *out_size) {
    if (avail < 8) return NULL;
    uint32_t nprop = le32(p);
    if (nprop > 4096) return NULL;
    uint64_t off = 8;
    for (uint32_t i = 0; i < nprop; i++) {
        if (off + 36 > avail) return NULL;
        const char *pname = (const char *)(p + off);
        uint32_t size = le32(p + off + 32) & 0x7fffffff;
        off += 36;
        if (size > avail - off) return NULL;
        if (memchr(pname, 0, 32) && !strcmp(pname, want)) {
            if (out_size) *out_size = size;
            return p + off;
        }
        off += (size + 3) & ~3u;
    }
    return NULL;
}

/* Say what the machine's tree holds for the identity, once: the next log then shows which
   property a guest reads a value from, instead of leaving it to guesswork. */
static void log_identity_node(uint8_t *p, uint64_t avail, int depth, int *left) {
    if (depth > 64 || avail < 8 || *left <= 0) return;
    uint32_t nprop = le32(p), nchild = le32(p + 4);
    if (nprop > 4096 || nchild > 4096) return;
    uint64_t off = 8;
    for (uint32_t i = 0; i < nprop && *left > 0; i++) {
        if (off + 36 > avail) return;
        const char *name = (const char *)(p + off);
        uint32_t size = le32(p + off + 32) & 0x7fffffff;
        off += 36;
        if (size > avail - off) return;
        static const char *wanted[] = {"model", "target-type", "product-name", "serial-number",
                                       "mlb-serial-number", "model-number", "system-id"};
        for (size_t k = 0; k < sizeof wanted / sizeof wanted[0]; k++) {
            if (strcmp(name, wanted[k])) continue;
            char value[25];
            uint32_t n = 0;
            while (n < size && n < sizeof value - 1 && p[off + n] >= 0x20 && p[off + n] <= 0x7e) {
                value[n] = (char)p[off + n];
                n++;
            }
            value[n] = 0;
            fprintf(stderr, "hengevm: device tree:   %s = \"%s\" (%u bytes)\n", name, value, size);
            (*left)--;
            break;
        }
        off += (size + 3) & ~3u;
    }
    for (uint32_t i = 0; i < nchild && *left > 0; i++) {
        if (off >= avail) return;
        uint64_t before = off;
        log_identity_node(p + off, avail - off, depth + 1, left);
        int dummy = 0;
        uint64_t used = adt_walk(p + off, avail - off, 0, &dummy, 0);
        if (!used) return;
        off += used;
        if (off <= before) return;
    }
}

/* Find a node by path (for "/arm-io"): the first child at each step whose name matches. */
static uint8_t *adt_find_path(uint8_t *root, uint64_t avail, const char *path, uint64_t *out_off) {
    if (!path || path[0] != '/') return NULL;
    uint8_t *cur = root;
    uint64_t cur_off = 0;
    const char *p = path + 1;
    while (*p) {
        const char *slash = strchr(p, '/');
        uint32_t namelen = slash ? (uint32_t)(slash - p) : (uint32_t)strlen(p);
        if (namelen > 31) return NULL;
        char name[32];
        memcpy(name, p, namelen);
        name[namelen] = 0;
        if (cur_off + 8 > avail) return NULL;
        uint32_t nprop = le32(cur), nchild = le32(cur + 4);
        if (nprop > 4096 || nchild > 4096) return NULL;
        uint64_t off = 8;
        for (uint32_t i = 0; i < nprop; i++) {
            if (off + 36 > avail) return NULL;
            uint32_t size = le32(cur + off + 32) & 0x7fffffff;
            off += 36;
            if (size > avail - off) return NULL;
            off += (size + 3) & ~3u;
        }
        int found = 0;
        for (uint32_t i = 0; i < nchild; i++) {
            if (cur_off + off + 8 > avail) return NULL;
            uint8_t *child = cur + off;
            const char *cname = adt_node_name(child, avail - (cur_off + off));
            if (cname && !strcmp(cname, name)) { cur = child; cur_off += off; found = 1; break; }
            int dummy = 0;
            uint64_t child_size = adt_walk(child, avail - (cur_off + off), 0, &dummy, 0);
            if (!child_size) return NULL;
            off += child_size;
        }
        if (!found) return NULL;
        p = slash ? slash + 1 : p + namelen;
    }
    if (out_off) *out_off = cur_off;
    return cur;
}

/* From Leviidev/Henge #232: walks the struct block within the bounds of a header snapshot. Every
   field is read once, and every read and write stays inside [off_struct, off_struct + size_struct)
   or [off_strings, off_strings + size_strings) of h, whatever the guest writes meanwhile. Names are
   compared with bounded memcmp, never strcmp, because a terminator checked a moment ago may be gone
   by the next read. The identity half (the iDream port) is the property names it recognises beyond
   the stock model and product name. */
int hv_dt_fixup_walk(uint8_t *b, const HvDtbHeader *h) {
    const uint32_t size_strings = h->size_strings;
    const uint8_t *strings = b + h->off_strings, *stop = b + h->off_struct + h->size_struct;
    const uint8_t *p = b + h->off_struct;
    int depth = 0, in_product = 0, changed = 0;
    char board_up[16], board_lo[16];
    board_for_model(want_model, board_up, sizeof board_up, board_lo, sizeof board_lo);
    while (p + 4 <= stop) {
        uint32_t tok = be32(p);
        p += 4;
        if (tok == 9) break;    /* FDT_END */
        if (tok == 4) continue; /* FDT_NOP */
        if (tok == 1) {         /* FDT_BEGIN_NODE: name, NUL-terminated, padded to 4 */
            const uint8_t *name = p;
            while (p < stop && *p) p++;
            if (p >= stop) break;
            size_t nlen = (size_t)(p - name); /* bytes before the NUL this pass saw */
            p++;
            p += (4 - ((uintptr_t)p & 3)) & 3;
            if (p > stop) break;
            depth++;
            if (depth == 2) in_product = nlen == 7 && memcmp(name, "product", 7) == 0;
            continue;
        }
        if (tok == 2) { /* FDT_END_NODE */
            if (depth == 2) in_product = 0;
            depth--;
            continue;
        }
        if (tok != 3 || p + 8 > stop) break; /* FDT_PROP: {len, nameoff, data} */
        uint32_t len = be32(p), nameoff = be32(p + 4);
        p += 8;
        if (len > (uint64_t)(stop - p) || nameoff >= size_strings) break;
        uint8_t *data = (uint8_t *)p;
        p += (len + 3) & ~3u;
        if (p > stop) break;
        const uint8_t *pname = strings + nameoff;
        uint32_t room = size_strings - nameoff; /* bytes of the strings block from pname */
        uint32_t taken = len;
        int r = 0;
        if (want_model[0] && room >= 11 && memcmp(pname, "target-type", 11) == 0)
            r = patch_real ? replace_identity(data, len, "target-type", want_model, &taken, 0)
                           : replace(data, len, STOCK_MODEL, want_model);
        else if (depth == 1 && want_model[0] && room >= 6 && memcmp(pname, "model", 6) == 0)
            r = patch_real ? replace_identity(data, len, "model", want_model, &taken, 0)
                           : replace(data, len, STOCK_MODEL, want_model);
        else if (want_model[0] && room >= 5 && memcmp(pname, "prtp", 5) == 0)
            r = patch_real ? replace_identity(data, len, "prtp", want_model, &taken, 0)
                           : replace(data, len, STOCK_MODEL, want_model);
        else if (want_name[0] && depth == 2 && in_product && room >= 13 &&
                 memcmp(pname, "product-name", 13) == 0)
            r = patch_real ? replace_identity(data, len, "product-name", want_name, &taken, 0)
                           : replace(data, len, STOCK_NAME, want_name);
        else if (id_active && room >= 14 && memcmp(pname, "serial-number", 14) == 0)
            r = identity_prop("serial-number", data, len, &taken);
        else if (id_active && room >= 18 && memcmp(pname, "mlb-serial-number", 18) == 0)
            r = identity_prop("mlb-serial-number", data, len, &taken);
        else if (id_active && room >= 13 && memcmp(pname, "model-number", 13) == 0)
            r = identity_prop("model-number", data, len, &taken);
        else if (id_active && room >= 10 && memcmp(pname, "system-id", 10) == 0 && len == 16)
            r = identity_prop("system-id", data, len, &taken);
        changed += r;
        /* A value that grew moved the rest of the block: this walk cannot go on from p. */
        if (taken != len) break;
    }
    return changed;
}

int hv_dt_fixup_blob(uint8_t *b, uint64_t avail) {
    HvDtbHeader h;
    if (!dtb_header(b, avail, &h)) return 0;
    return hv_dt_fixup_walk(b, &h);
}

void hv_dt_fixup_set_identity(const HvPlatformId *id) {
    id_ready = 0;
    if (!id) return;
    memcpy(&id_pending, id, sizeof id_pending);
    id_ready = 1;
}

int hv_dt_fixup_start(uint8_t *r, uint64_t size, uint64_t base, const char *product_name, const char *model_id) {
    hv_dt_fixup_join(); /* never re-point ram under a thread that still reads the old one */
    ram = r;
    ram_size = size;
    ram_base = base;
    want_name[0] = want_model[0] = 0;
    want_board_up[0] = want_board_lo[0] = 0;
    use_mincore = 0;
    patch_real = 0;
    active = total_changed = ntracked = have_final = final_adt = diag = identity_logged = 0;
    /* The identity set for this machine, or none. One shot: a later start does not inherit it. */
    memset(&identity, 0, sizeof identity);
    if (id_ready) {
        memcpy(&identity, &id_pending, sizeof identity);
        id_ready = 0;
        memset(&id_pending, 0, sizeof id_pending);
    }
    /* id_active, not id_ready: the pending copy is spent above, and the walks below read the
       identity this machine started with. */
    int have_identity = identity.serial[0] || identity.mlb[0] || identity.uuid[0];
    id_active = have_identity ? 1 : 0;
    final_off = final_len = final_span = 0;
    final_pub_len = final_len_off = 0;
    have_final_len_off = 0;
    ntracked_adt = 0;
    grow_root = NULL;
    property_scan_at = 0;
    passes = magic_seen = magic_valid = string_hits = 0;
    magic_logged = ba_logged = 0;
    started = last_pass = 0;
    if (!r) return 0;
    if (product_name && *product_name) {
        if (strlen(product_name) > strlen(STOCK_NAME))
            fprintf(stderr, "hengevm: device tree: \"%s\" is longer than the name slot; leaving it\n", product_name);
        else snprintf(want_name, sizeof want_name, "%s", product_name);
    }
    if (model_id && *model_id) {
        if (strlen(model_id) > strlen(STOCK_MODEL))
            fprintf(stderr, "hengevm: device tree: \"%s\" is longer than the model slot; leaving it\n", model_id);
        else snprintf(want_model, sizeof want_model, "%s", model_id);
    }
    board_for_model(want_model, want_board_up, sizeof want_board_up, want_board_lo, sizeof want_board_lo);
    active = want_name[0] || want_model[0] || have_identity;
    if (active) {
        started = now();
        fprintf(stderr, "hengevm: device tree: watching for the guest's tree (name \"%s\", model \"%s\")\n",
                want_name[0] ? want_name : "-", want_model[0] ? want_model : "-");
    }
    return active;
}

void hv_dt_fixup_set_sparse_scan(int on) {
    use_mincore = on ? 1 : 0;
}

/* Patch an ADT, measuring it first so a value can grow within `room` bytes of root (0: only the
   tree's own span, so nothing outside it can move). Returns strings changed, or -1 for no tree. */
static int adt_patch(uint8_t *root, uint64_t avail, uint64_t room, uint64_t *span_out) {
    int dummy = 0;
    uint64_t span = adt_walk(root, avail, 0, &dummy, 0);
    if (!span) return -1;
    if (!room) room = span;
    grow_root = root;
    grow_span = span;
    grow_room = room;
    int changed = 0;
    adt_walk(root, room, 0, &changed, 1); /* room >= span: a value grown past the tree's old span still walks */
    if (span_out) *span_out = grow_span;
    grow_root = NULL;
    return changed;
}

/* Remember a scan-found ADT so every pass re-patches it (see tracked_adt above). */
static void track_adt(uint64_t off, uint64_t span) {
    for (int i = 0; i < ntracked_adt; i++) {
        if (tracked_adt[i] != off) continue;
        if (span > tracked_adt_span[i]) tracked_adt_span[i] = span;
        return;
    }
    if (ntracked_adt < 8) {
        tracked_adt[ntracked_adt] = off;
        tracked_adt_span[ntracked_adt++] = span;
    }
}

static int in_tracked_adt(uint64_t hoff) {
    for (int i = 0; i < ntracked_adt; i++)
        if (hoff >= tracked_adt[i] && hoff < tracked_adt[i] + tracked_adt_span[i]) return 1;
    return 0;
}

/* Rewrite the held final tree in its own format. */
static int patch_final(void) {
    patch_real = 1; /* the final tree is this machine's, named by boot_args */
    if (final_adt) {
        uint64_t span = final_span;
        /* Published length plus the slack a grown value needs: a slot iBoot made
           eight bytes wide holds the full serial only if the tree may grow. */
        uint64_t bound = (final_len > final_span ? final_len : final_span) + 64;
        if (bound > ram_size - final_off) bound = ram_size - final_off;
        int ch = adt_patch(ram + final_off, bound, bound, &span);
        if (ch < 0) return 0;
        /* A grown tree is longer than the length boot_args published: publish
           the new length there too, or the kernel copies a tree missing its tail. */
        if (span > final_pub_len && have_final_len_off) {
            memcpy(ram + final_len_off, &span, 8);
            final_pub_len = span;
        }
        if (span > final_len) final_len = span;
        final_span = span;
        return ch;
    }
    return hv_dt_fixup_blob(ram + final_off, final_len);
}

int hv_dt_fixup_tree(uint64_t offset, uint64_t len) {
    if (!active) return 0;
    if (have_final && (offset == final_off || !len)) return 1;
    if (offset + 40 > ram_size || len < 40 || len > (1u << 20) || offset + len > ram_size) return 0;
    patch_real = 1; /* boot_args names this tree: it is this machine's */
    uint8_t *b = ram + offset;
    int adt = 0, n = 0;
    uint64_t span = 0;
    if (is_dtb(b, len)) {
        n = hv_dt_fixup_blob(b, len);
    } else {
        /* Room past the published length: a short slot (the eight-byte serial) grows
           into the buffer's slack, and patch_final publishes the longer length. */
        uint64_t room = len + 64;
        if (room > ram_size - offset) room = ram_size - offset;
        int ch = adt_patch(b, room, room, &span);
        if (ch < 0) return 0; /* neither an FDT blob nor an ADT */
        adt = 1;
        n = ch;
        if (!have_final) final_span = span;
        if (!identity_logged) {
            identity_logged = 1;
            int left = 8;
            log_identity_node(b, len, 0, &left);
        }
    }
    if (have_final) {
        /* A second copy (iBoot's template, or a tree it built from one): patch and
           track it, but the tree boot_args named stays the held final one. */
        if (adt) track_adt(offset, span);
        else {
            int known = 0;
            for (int i = 0; i < ntracked; i++) known |= tracked[i] == offset;
            if (!known && ntracked < 8) tracked[ntracked++] = offset;
        }
        if (n) {
            fprintf(stderr, "hengevm: device tree at RAM +%llx: rewrote %d string%s\n",
                    (unsigned long long)offset, n, n == 1 ? "" : "s");
            total_changed += n;
        }
        return 1;
    }
    have_final = 1;
    final_off = offset;
    final_len = len;
    final_pub_len = len;
    have_final_len_off = 0;
    final_span = span;
    final_adt = adt;
    fprintf(stderr, "hengevm: device tree: holding the final tree at RAM +%llx (%llu bytes, %s)\n",
            (unsigned long long)offset, (unsigned long long)len, adt ? "Apple ADT" : "FDT");
    if (n) {
        fprintf(stderr, "hengevm: device tree (final) at RAM +%llx: rewrote %d string%s\n",
                (unsigned long long)offset, n, n == 1 ? "" : "s");
        total_changed += n;
    }
    return 1;
}

/* Patch a tree found by the scan, remembering it so a value iBoot puts back is
   replaced again. */
static void consider(uint64_t off, uint64_t avail) {
    if (!is_dtb(ram + off, avail)) return;
    patch_real = 0; /* only the stock strings: this may be another machine's tree */
    int known = 0;
    for (int i = 0; i < ntracked; i++) known |= tracked[i] == off;
    if (!known && ntracked < 8) tracked[ntracked++] = off;
    int n = hv_dt_fixup_blob(ram + off, avail);
    if (n) {
        fprintf(stderr, "hengevm: device tree at RAM +%llx: rewrote %d identity string%s\n",
                (unsigned long long)off, n, n == 1 ? "" : "s");
        total_changed += n;
    }
}

/* boot_args names the final tree's exact address: DeviceTreeP at +96 (q[12]),
   length at +104 (q[13]); try +88 (q[11]) too in case this revision has no
   machineType. DeviceTreeP is a kASLR-slid VIRTUAL address (0xfffffe…): physical
   is vaddr - virt_base + phys_base, as m1n1's boot protocol documents. The magic
   check decides which candidate is right. */
static uint64_t dt_phys(uint64_t v, uint64_t virt_base, uint64_t phys_base) {
    if (v >> 40 == 0xfffffe && virt_base) return v - virt_base + phys_base;
    return v; /* already physical */
}

/* A quick gate before the full parse: an FDT magic, or an ADT root with sane
   nonzero counts. Keeps the walker off obvious garbage. */
static int looks_like_tree(const uint8_t *b, uint64_t avail) {
    if (avail < 40) return 0;
    if (be32(b) == 0xd00dfeed) return 1;
    uint32_t nprop = le32(b), nchild = le32(b + 4);
    return nprop > 0 && nprop <= 4096 && nchild <= 4096;
}

/* Iterate contiguous ranges of guest RAM pages that have been touched (resident or paged out),
   skipping untouched zero pages on anonymous/no-footprint mappings so scanning 4-8 GB never
   faults gigabytes of zeros during boot. Falls back to [from, limit) on small/unaligned/file-backed RAM. */
static int next_touched_run(uint64_t from, uint64_t limit, uint64_t *out_start, uint64_t *out_end) {
    if (from >= limit || !atomic_load(&active)) return 0;
    size_t hp = (size_t)getpagesize();
    if (!use_mincore || ram_size < (4ull << 20) || hp < 4096 || hp > 65536 || ((uintptr_t)ram & (hp - 1)) != 0) {
        *out_start = from;
        *out_end = limit;
        return 1;
    }
    enum { MC_CHUNK = 4u << 20 };
    char vec[MC_CHUNK / 4096];
    uint64_t aligned_limit = limit & ~(uint64_t)(hp - 1);
    uint64_t run_start = 0, run_end = 0;
    int in_run = 0;
    uint64_t chunk_start = from & ~(uint64_t)(hp - 1);
    while (chunk_start < aligned_limit) {
        if (!atomic_load(&active)) return 0;
        uint64_t chunk_end = chunk_start + MC_CHUNK;
        if (chunk_end > aligned_limit) chunk_end = aligned_limit;
        size_t len = (size_t)(chunk_end - chunk_start);
        if (mincore((void *)(ram + chunk_start), len, vec) != 0) {
            *out_start = in_run ? run_start : from;
            *out_end = limit;
            return 1;
        }
        size_t npages = len / hp;
        for (size_t k = 0; k < npages; k++) {
            uint64_t p0 = chunk_start + (uint64_t)k * hp;
            uint64_t p1 = p0 + hp;
            if (p1 <= from) continue;
            int touched = (vec[k] & (MINCORE_INCORE | MINCORE_PAGED_OUT)) != 0;
            if (touched) {
                if (!in_run) {
                    run_start = p0 < from ? from : p0;
                    in_run = 1;
                }
                run_end = p1 > limit ? limit : p1;
            } else if (in_run) {
                *out_start = run_start;
                *out_end = run_end;
                return 1;
            }
        }
        chunk_start = chunk_end;
    }
    if (aligned_limit < limit) {
        if (!in_run) run_start = aligned_limit < from ? from : aligned_limit;
        run_end = limit;
        in_run = 1;
    }
    if (in_run) {
        *out_start = run_start;
        *out_end = run_end;
        return 1;
    }
    return 0;
}

static void find_boot_args_tree(void) {
    if (have_final) return;
    uint64_t cur = 0, rstart = 0, rend = 0;
    while (next_touched_run(cur, ram_size, &rstart, &rend)) {
        cur = rend;
        for (uint64_t off = (rstart + 0x3fff) & ~0x3fffull; off + 0x1000 <= rend; off += 0x4000) {
            const uint64_t *q = (const uint64_t *)(ram + off);
            const uint16_t *h = (const uint16_t *)(ram + off);
            if (h[0] < 2 || h[0] > 3 || h[1] < 1 || h[1] > 3) continue; /* revision, version */
            if (q[1] >> 40 != 0xfffffe || q[2] < ram_base || q[2] >= ram_base + ram_size || q[3] == 0 || q[3] > ram_size)
                continue;
            if (ba_logged < 3) {
                ba_logged++;
                uint64_t pa = dt_phys(q[12], q[1], q[2]);
                fprintf(stderr, "hengevm: device tree: boot_args at RAM +%llx: virt_base=%llx phys_base=%llx devtree=%llx -> phys %llx, len %u\n",
                        (unsigned long long)off, (unsigned long long)q[1], (unsigned long long)q[2],
                        (unsigned long long)q[12], (unsigned long long)pa, (uint32_t)q[13]);
                if (pa >= ram_base && pa - ram_base + 16 <= ram_size) {
                    const uint8_t *d = ram + (pa - ram_base);
                    fprintf(stderr, "hengevm: device tree:   bytes at the tree: %02x %02x %02x %02x %02x %02x %02x %02x\n",
                            d[0], d[1], d[2], d[3], d[4], d[5], d[6], d[7]);
                }
            }
            const uint64_t cand[2] = {q[12], q[11]};
            const uint32_t clen[2] = {(uint32_t)q[13], (uint32_t)q[12]};
            for (int c = 0; c < 2; c++) {
                uint64_t dt_pa = dt_phys(cand[c], q[1], q[2]);
                uint32_t dt_len = clen[c];
                if (dt_pa < ram_base || dt_pa - ram_base + 40 > ram_size || dt_len < 40 || dt_len > (1u << 20) ||
                    dt_pa - ram_base + dt_len > ram_size) continue;
                uint64_t dt_off = dt_pa - ram_base;
                if (looks_like_tree(ram + dt_off, dt_len) && hv_dt_fixup_tree(dt_off, dt_len)) {
                    if (c == 0) { /* the length field patch_final republishs after a grow */
                        final_len_off = off + 104;
                        have_final_len_off = 1;
                    }
                    return;
                }
            }
        }
    }
}

/* The surest anchor: the product-name string the kernel displays. boot_args may
   point at a wrapped tree, and the magic may sit at any alignment, so find the
   string itself, then the tree header before it. If the tree parses, both strings
   are rewritten through it; if its format is opaque, the display string is patched
   in place (safe for product-name; the model identifier is left to a real tree). */
static void patch_name_in_place(uint64_t off) {
    uint32_t sl = (uint32_t)strlen(STOCK_NAME) + 1, n = (uint32_t)strlen(want_name) + 1;
    if (!want_name[0] || n > sl || memcmp(ram + off, STOCK_NAME, sl)) return;
    memcpy(ram + off, want_name, n);
    memset(ram + off + n, 0, sl - n);
    total_changed++;
    fprintf(stderr, "hengevm: device tree: patched product-name in place at RAM +%llx\n", (unsigned long long)off);
}

/* The final tree is not always one boot_args names. On macOS 27's installer and recovery stages
   (field log, 2026-12-09: five boots, the tree found on one of them) no readable boot_args names
   an ADT, the scan sees no FDT magic because the tree is an ADT, and only the product name's
   string is anchored. Patching that string alone leaves a Mac whose name says one thing while its
   model, serial, board serial and UUID are still the stock VirtualMac2,1 ones — a different machine
   from the one the previous boot showed, and the machine identity is what account, FileVault and
   activation state are tied to. Every identity property is in the same ADT, so find the node that
   owns the string, check that it is the boot tree (/product's product-name, /arm-io beside it), and
   rewrite the whole identity in place. Values only: the tree keeps its size and address, so no
   length has to be published. */
static int patch_adt_containing(uint64_t hoff) {
    uint64_t floor = hoff > (1u << 21) ? hoff - (1u << 21) : 0; /* a boot tree is under 1 MB */
    for (uint64_t r = hoff & ~3ull; r > floor; r -= 4) {
        uint32_t nprop = le32(ram + r), nchild = le32(ram + r + 4);
        if (!nprop || nprop > 256 || !nchild || nchild > 256) continue;
        int dummy = 0;
        uint64_t span = adt_walk(ram + r, ram_size - r, 0, &dummy, 0);
        if (!span || span > ram_size - r || r + span <= hoff) continue;
        uint8_t *product = adt_find_path(ram + r, span, "/product", NULL);
        uint32_t psz = 0;
        if (!product) continue;
        const uint8_t *name = adt_prop_value(product, span - (uint64_t)(product - (ram + r)),
                                             "product-name", &psz);
        if (name != ram + hoff) continue;
        if (!adt_find_path(ram + r, span, "/arm-io", NULL)) continue;
        /* A tree found by its name has no published buffer size. iBoot's tree buffers carry a few
           kilobytes more than the tree itself, so a short serial may use a little of that; values
           that already fit never touch a byte past the tree. */
        uint64_t room = r + span + 64 <= ram_size ? span + 64 : span;
        uint64_t after = span;
        patch_real = 1; /* the tree that owns this product name is this machine's */
        int changed = adt_patch(ram + r, room, room, &after);
        if (changed < 0) changed = 0;
        else track_adt(r, after); /* iBoot may write its placeholders into it later: keep patching */
        fprintf(stderr, "hengevm: device tree: the name sits in an ADT at RAM +%llx (%llu bytes, no boot_args "
                "naming it): rewrote %d identity string%s in place\n", (unsigned long long)r,
                (unsigned long long)span, changed, changed == 1 ? "" : "s");
        total_changed += changed;
        return 1;
    }
    return 0;
}

/* The same backward walk, but anchored by a property name rather than a value: a tree whose
   product name is not the stock one still carries serial-number and the rest. */
static int patch_adt_containing_prop(uint64_t hoff) {
    uint64_t floor = hoff > (1u << 21) ? hoff - (1u << 21) : 0;
    for (uint64_t r = hoff & ~3ull; r > floor; r -= 4) {
        uint32_t nprop = le32(ram + r), nchild = le32(ram + r + 4);
        if (!nprop || nprop > 256 || !nchild || nchild > 256) continue;
        int dummy = 0;
        uint64_t span = adt_walk(ram + r, ram_size - r, 0, &dummy, 0);
        if (!span || hoff < r || hoff >= r + span) continue;
        if (!adt_find_path(ram + r, span, "/product", NULL) ||
            !adt_find_path(ram + r, span, "/arm-io", NULL)) continue;
        uint64_t room = r + span + 64 <= ram_size ? span + 64 : span;
        uint64_t after = span;
        patch_real = 1; /* its serial-number names this machine's tree */
        int changed = adt_patch(ram + r, room, room, &after);
        if (changed < 0) changed = 0;
        else track_adt(r, after);
        fprintf(stderr, "hengevm: device tree: an ADT at RAM +%llx (%llu bytes) carries serial-number; "
                "rewrote %d identity string%s in place\n", (unsigned long long)r,
                (unsigned long long)span, changed, changed == 1 ? "" : "s");
        total_changed += changed;
        return 1;
    }
    return 0;
}

/* The magic of an FDT whose strings block holds the hit. */
static int patch_fdt_containing(uint64_t hoff) {
    uint64_t floor = hoff > (1u << 20) ? hoff - (1u << 20) : 0;
    for (uint64_t b = hoff & ~3ull; b > floor; b -= 4) {
        const uint8_t *c = ram + b;
        if (c[0] != 0xd0 || c[1] != 0x0d || c[2] != 0xfe || c[3] != 0xed) continue;
        if (!is_dtb(c, ram_size - b) || b + be32(c + 4) <= hoff) continue;
        patch_real = 1; /* its stock name or serial-number names this machine's tree */
        hv_dt_fixup_tree(b, be32(c + 4));
        return 1;
    }
    return 0;
}

/* A tree is not always found by its product name: iBoot on a Sonoma guest builds one whose name
   is already the chosen one, while its serial, board serial, model number and UUID are still the
   firmware's. Every one of those trees has a serial-number property, so its name anchors the tree
   even when no stock string is left. */
static void find_by_property(void) {
    double t = now();
    if (t - property_scan_at < 1) return; /* the scan repeats; this need not run on each pass */
    property_scan_at = t;
    static const char marker[] = "serial-number";
    uint64_t cur = 0, rstart = 0, rend = 0;
    int hits = 0;
    /* Every copy in RAM, not the first: iBoot's template precedes the tree it builds
       the final one from, and patching the template alone left the guest with the
       firmware's eight-character serial and stock target-type written in afterwards
       (Sonoma's garbled serial; macOS 27's VirtualMac2,1 model identifier). Copies
       already tracked or held need no search, so their hits are skipped. */
    while (hits < 64 && next_touched_run(cur, ram_size, &rstart, &rend)) {
        cur = rend;
        uint64_t pos = rstart;
        while (pos + sizeof marker <= rend && hits < 64) {
            const uint8_t *hit = memmem(ram + pos, (size_t)(rend - pos), marker, sizeof marker);
            if (!hit) break;
            uint64_t hoff = (uint64_t)(hit - ram);
            pos = hoff + sizeof marker;
            hits++;
            if (in_tracked_adt(hoff)) continue;
            if (have_final && hoff >= final_off && hoff < final_off + final_span) continue;
            int tracked_fdt = 0;
            for (int i = 0; i < ntracked; i++) {
                uint64_t tr = tracked[i];
                if (tr + 40 <= ram_size && is_dtb(ram + tr, ram_size - tr) &&
                    hoff >= tr && hoff < tr + be32(ram + tr + 4))
                    tracked_fdt = 1;
            }
            if (tracked_fdt) continue;
            patch_fdt_containing(hoff);
            patch_adt_containing_prop(hoff);
        }
    }
}

static void find_by_string(void) {
    /* No have_final early-out: a held final tree does not cover the other copies
       iBoot built (or its template), and those are the ones a later finalization
       overwrites. The anchors below skip what patch_final already owns. */
    size_t nlen = strlen(STOCK_NAME) + 1; /* the property value, NUL included */
    uint64_t cur = 0, rstart = 0, rend = 0;
    int hits = 0;
    while (next_touched_run(cur, ram_size, &rstart, &rend)) {
        cur = rend;
        uint64_t pos = rstart;
        while (pos + nlen <= rend) {
            const uint8_t *hit = memmem(ram + pos, (size_t)(rend - pos), STOCK_NAME, nlen);
            if (!hit) break;
            uint64_t hoff = (uint64_t)(hit - ram);
            string_hits++;
            if (hits < 3)
                fprintf(stderr, "hengevm: device tree: product-name string at RAM +%llx\n", (unsigned long long)hoff);
            hits++;
            /* The tree's magic precedes the string; walk back to the nearest valid
               header whose span reaches the string. */
            uint64_t floor = hoff > (1u << 20) ? hoff - (1u << 20) : 0;
            int found = 0;
            for (uint64_t b = hoff & ~3ull; b > floor; b -= 4) {
                const uint8_t *c = ram + b;
                if (c[0] != 0xd0 || c[1] != 0x0d || c[2] != 0xfe || c[3] != 0xed) continue;
                if (!is_dtb(c, ram_size - b) || b + be32(c + 4) <= hoff) continue;
                fprintf(stderr, "hengevm: device tree: the string sits in a tree at RAM +%llx (%u bytes)\n",
                        (unsigned long long)b, be32(c + 4));
                hv_dt_fixup_tree(b, be32(c + 4));
                found = 1;
                break;
            }
            if (found) { find_by_property(); return; } /* other copies may still be waiting */
            if (patch_adt_containing(hoff)) { find_by_property(); return; }
            if (hits <= 3)
                fprintf(stderr, "hengevm: device tree: no tree magic before the string at +%llx; patching the string\n",
                        (unsigned long long)hoff);
            patch_name_in_place(hoff);
            pos = hoff + nlen;
        }
    }
    find_by_property();
}

/* One scan pass. Runs on the background thread (or, in tests, inline). */
static void scan_pass(void) {
    passes++;
    /* Trees already found may have had a value put back. */
    for (int i = 0; i < ntracked; i++) {
        if (tracked[i] + 40 > ram_size || !is_dtb(ram + tracked[i], ram_size - tracked[i])) continue;
        int n = hv_dt_fixup_blob(ram + tracked[i], ram_size - tracked[i]);
        if (n) {
            fprintf(stderr, "hengevm: device tree at RAM +%llx: rewrote %d string%s again\n",
                    (unsigned long long)tracked[i], n, n == 1 ? "" : "s");
            total_changed += n;
        }
    }
    for (int i = 0; i < ntracked_adt; i++) {
        uint64_t off = tracked_adt[i];
        if (off >= ram_size) continue;
        uint64_t room = tracked_adt_span[i] + 64;
        if (room > ram_size - off) room = ram_size - off;
        uint64_t after = tracked_adt_span[i];
        patch_real = 1;
        int n = adt_patch(ram + off, room, room, &after);
        if (n > 0) {
            if (after > tracked_adt_span[i]) tracked_adt_span[i] = after;
            fprintf(stderr, "hengevm: device tree (ADT) at RAM +%llx: rewrote %d string%s again\n",
                    (unsigned long long)off, n, n == 1 ? "" : "s");
            total_changed += n;
        }
    }
    /* Page-aligned trees anywhere in RAM: iBoot may load the tree high. */
    uint64_t cur = 0, rstart = 0, rend = 0;
    while (next_touched_run(cur, ram_size, &rstart, &rend)) {
        cur = rend;
        for (uint64_t off = (rstart + 0xfff) & ~0xfffull; off + 40 <= rend && off + 40 <= ram_size; off += 0x1000) {
            const uint8_t *b = ram + off;
            if (b[0] != 0xd0 || b[1] != 0x0d || b[2] != 0xfe || b[3] != 0xed) continue;
            magic_seen++;
            if (!is_dtb(b, ram_size - off)) {
                if (magic_logged < 5) {
                    magic_logged++;
                    fprintf(stderr, "hengevm: device tree: magic at RAM +%llx, header rejected (ver %u, total %u, struct@%u, strings@%u)\n",
                            (unsigned long long)off, be32(b + 20), be32(b + 4), be32(b + 8), be32(b + 12));
                }
                continue;
            }
            magic_valid++;
            consider(off, ram_size - off);
        }
    }
    /* Finer: iBoot's heap allocations are 16-byte aligned, not always page-aligned. */
    uint64_t limit = ram_size < SCAN_WINDOW ? ram_size : SCAN_WINDOW;
    uint64_t lcur = 0, lrstart = 0, lrend = 0;
    while (next_touched_run(lcur, limit, &lrstart, &lrend)) {
        lcur = lrend;
        for (uint64_t off = (lrstart + 15) & ~15ull; off + 40 <= lrend && off + 40 <= limit; off += 16) {
            const uint8_t *b = ram + off;
            if (b[0] == 0xd0 && b[1] == 0x0d && b[2] == 0xfe && b[3] == 0xed) consider(off, limit - off);
        }
    }
    find_boot_args_tree();
    find_by_string();
}

void hv_dt_fixup_poll(void) {
    if (!atomic_load(&active)) return;
    double t = now();
    if (t - started > GIVE_UP) {
        fprintf(stderr, "hengevm: device tree: giving up after %.0f s (%d rewritten)\n", GIVE_UP, total_changed);
        active = 0;
        return;
    }
    /* The final tree, once boot_args has named it: re-patch at once, no throttle. */
    if (have_final) {
        int n = patch_final();
        if (n) {
            fprintf(stderr, "hengevm: device tree (final) at RAM +%llx: rewrote %d string%s\n",
                    (unsigned long long)final_off, n, n == 1 ? "" : "s");
            total_changed += n;
        }
    }
    double every = have_final ? 0.25 : SCAN_EVERY;
    if (t - last_pass < every) return;
    last_pass = t;
    scan_pass();
}

static void *scan_thread(void *arg) {
    (void)arg;
#ifdef __APPLE__
    pthread_set_qos_class_self_np(QOS_CLASS_BACKGROUND, 0);
#endif
    while (atomic_load(&active)) {
        hv_dt_fixup_poll();
        usleep(have_final ? 5000 : 1000);
    }
    return NULL;
}

void hv_dt_fixup_run(void) {
    if (scan_running || !atomic_load(&active)) return;
    if (pthread_create(&scan_tid, NULL, scan_thread, NULL) == 0) scan_running = 1;
}

/* Stop and wait: the RAM the thread reads is about to go. */
void hv_dt_fixup_join(void) {
    atomic_store(&active, 0); /* quietly: the thread checks it between steps, so it leaves within one */
    if (!scan_running) return;
    if (!pthread_equal(scan_tid, pthread_self())) pthread_join(scan_tid, NULL);
    scan_running = 0;
}

void hv_dt_fixup_stop(void) {
    int was_active = atomic_exchange(&active, 0);
    hv_dt_fixup_join();
    if (!was_active) return;
    fprintf(stderr, "hengevm: device tree: scan stopped after %llu passes (%llu tree magic seen, %llu valid, %llu name strings); %d string%s rewritten%s\n",
            (unsigned long long)passes, (unsigned long long)magic_seen, (unsigned long long)magic_valid,
            (unsigned long long)string_hits, total_changed, total_changed == 1 ? "" : "s",
            total_changed ? "" : ", the guest keeps its own name");
}
