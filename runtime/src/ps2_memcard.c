#include "ps2_runtime.h"
#include "ps2_hle.h"
#include "ps2_capture.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <errno.h>
#ifdef _WIN32
#include <windows.h>
#include <io.h>
#else
#include <unistd.h>
#include <dirent.h>
#include <sys/stat.h>
#include <strings.h>
#endif

#define MC_ENTRIES 4096
#define MC_MAX_BYTES (64u * 1024u * 1024u)
#define MC_HANDLES 32
#define MC_PAGE_SIZE 512u
#define MC_SPARE_SIZE 16u
#define MC_PAGE_ECC (MC_PAGE_SIZE + MC_SPARE_SIZE)
#define MC_CLUSTER_PAGES 2u
#define MC_CLUSTER_SIZE (MC_PAGE_SIZE * MC_CLUSTER_PAGES)
#define MC_DEF_CLUSTERS 8192u
#define MC_MAX_CLUSTERS 131072u
#define MC_DEF_ALLOC_OFFSET 41u
#define MC_DEF_ALLOC_END 8135u
#define MC_FAT_FREE 0x7FFFFFFFu
#define MC_FAT_EOC  0xFFFFFFFFu

typedef struct {
    char path[256];
    u8 info[64];
    u8 *data;
    u32 size;
} mc_entry;

typedef struct {
    mc_entry e[MC_ENTRIES];
    int loaded, failed, formatted, dirty, cursor;
    int has_ecc;
    u32 clusters_per_card;
    u32 alloc_offset;
    u32 alloc_end;
    char cwd[256], pattern[256], file[1024];
} mc_card;

static mc_card cards[2];
static struct { int used, card, entry; u32 pos, mode; } handles[MC_HANDLES];
static const char legacy_magic[8] = "AC5MC01";
static const char ps2_magic[29]   = "Sony PS2 Memory Card Format ";

static u16 rd16(const u8 *p) { return (u16)(p[0] | ((u16)p[1] << 8)); }
static void wr16(u8 *p, u16 n) { p[0] = (u8)n; p[1] = (u8)(n >> 8); }
static void wr32(u8 *p, u32 n) { for (int i = 0; i < 4; i++) p[i] = (u8)(n >> (8 * i)); }
static u32 rd32(const u8 *p) {
    return (u32)p[0] | ((u32)p[1] << 8) | ((u32)p[2] << 16) | ((u32)p[3] << 24);
}
static int directory(const mc_entry *e) { return (rd16(e->info + 20) & 0x20u) != 0u; }

/* Standard Sony PS2 / PCSX2 Memory Card 128-byte Hamming ECC */
static u8 ecc_col_mask[256];
static u8 ecc_byte_par[256];
static int ecc_tables_ready;

static void ecc_init_tables(void) {
    static const u8 bit_groups[7] = { 0x55, 0x33, 0x0F, 0x00, 0xAA, 0xCC, 0xF0 };
    if (ecc_tables_ready) return;
    for (int b = 0; b < 256; b++) {
        u8 par = 0, cm = 0;
        for (int t = b; t; t >>= 1) par ^= (u8)(t & 1);
        ecc_byte_par[b] = par;
        for (int g = 0; g < 7; g++) {
            u8 v = (u8)(b & bit_groups[g]), gp = 0;
            for (; v; v >>= 1) gp ^= (u8)(v & 1);
            if (gp) cm |= (u8)(1u << g);
        }
        ecc_col_mask[b] = cm;
    }
    ecc_tables_ready = 1;
}

static void ecc_calc_128(const u8 *data, u8 out[3]) {
    u8 cp = 0x77, lp0 = 0x7F, lp1 = 0x7F;
    for (int i = 0; i < 128; i++) {
        u8 b = data[i];
        cp ^= ecc_col_mask[b];
        if (ecc_byte_par[b]) {
            lp0 ^= (u8)(~i & 0x7F);
            lp1 ^= (u8)(i & 0x7F);
        }
    }
    out[0] = cp;
    out[1] = (u8)(lp0 & 0x7F);
    out[2] = (u8)(lp1 & 0x7F);
}

static void ecc_calc_page(const u8 *page512, u8 spare16[16]) {
    memset(spare16, 0, 16);
    ecc_calc_128(page512 +   0, spare16 + 0);
    ecc_calc_128(page512 + 128, spare16 + 3);
    ecc_calc_128(page512 + 256, spare16 + 6);
    ecc_calc_128(page512 + 384, spare16 + 9);
}

static void stamp(u8 *p) {
    time_t now = time(NULL);
    struct tm *t = localtime(&now);
    memset(p, 0, 8);
    if (!t) return;
    p[1] = (u8)t->tm_sec;
    p[2] = (u8)t->tm_min;
    p[3] = (u8)t->tm_hour;
    p[4] = (u8)t->tm_mday;
    p[5] = (u8)(t->tm_mon + 1);
    wr16(p + 6, (u16)(t->tm_year + 1900));
}

static int find(mc_card *c, const char *path) {
    for (int i = 0; i < MC_ENTRIES; i++)
        if (c->e[i].path[0] && !strcmp(c->e[i].path, path)) return i;
    return -1;
}

static int is_direct_child(const char *dir, const char *p) {
    if (!p[0] || !strcmp(p, "/")) return 0;
    const char *slash = strrchr(p, '/');
    if (!slash) return 0;
    if (!strcmp(dir, "/")) return slash == p;
    size_t dlen = strlen(dir);
    return (size_t)(slash - p) == dlen && !strncmp(dir, p, dlen);
}

static u32 used_clusters(mc_card *c) {
    u32 n = 0;
    for (int i = 0; i < MC_ENTRIES; i++) {
        if (!c->e[i].path[0]) continue;
        if (directory(&c->e[i])) {
            u32 ch = 2; /* "." and ".." */
            for (int j = 0; j < MC_ENTRIES; j++)
                if (c->e[j].path[0] && is_direct_child(c->e[i].path, c->e[j].path)) ch++;
            n += (ch + 1u) / 2u;
        } else {
            n += (c->e[i].size + 1023u) / 1024u;
        }
    }
    return n;
}

static int mc_ieq(const char *a, const char *b) {
#ifdef _WIN32
    return _stricmp(a, b) == 0;
#else
    return strcasecmp(a, b) == 0;
#endif
}

static int mc_has_ext(const char *name, const char *ext) {
    size_t nl = strlen(name), el = strlen(ext);
    return nl > el && mc_ieq(name + nl - el, ext);
}

static void mc_default_layout(u32 total_clusters, u32 *alloc_off, u32 *alloc_end) {
    u32 fat_clusters = (total_clusters + 255u) / 256u;
    u32 ifc_clusters = (fat_clusters + 255u) / 256u;
    u32 first_ifc = 8u;
    u32 aoff = first_ifc + ifc_clusters + fat_clusters;
    u32 backup2_blk = (total_clusters / 8u) - 2u;
    *alloc_off = aoff;
    *alloc_end = backup2_blk * 8u - aoff;
}

static u32 card_alloc_limit(const mc_card *c) {
    return c->alloc_end ? c->alloc_end : MC_DEF_ALLOC_END;
}

static void clear_card(mc_card *c) {
    for (int i = 0; i < MC_ENTRIES; i++) {
        free(c->e[i].data);
        memset(&c->e[i], 0, sizeof(c->e[i]));
    }
    strcpy(c->cwd, "/");
    c->cursor = 0;
    c->pattern[0] = 0;
    c->dirty = 1;
}

static void make_entry(mc_entry *e, const char *p, int dir) {
    memset(e, 0, sizeof(*e));
    strcpy(e->path, p);
    wr16(e->info + 20, dir ? 0x8427u : 0x8497u);
    stamp(e->info);
    memcpy(e->info + 8, e->info, 8);
}

/* ---------- Standard Sony PS2 / PCSX2 .ps2 Image Writer ---------- */

typedef struct {
    u8  *raw;          /* clusters_per_card * 1024 bytes (data pages only) */
    u8  *page_written; /* 1 if page has non-erased data (needs ECC written) */
    u32 *fat;          /* alloc_end entries */
    u32  clusters_per_card;
    u32  alloc_offset;
    u32  alloc_end;
    u32  next_free;
} ps2_writer;

static void ps2w_mark_cluster(ps2_writer *w, u32 abs_cluster) {
    if (abs_cluster < w->clusters_per_card) {
        w->page_written[abs_cluster * 2u] = 1;
        w->page_written[abs_cluster * 2u + 1u] = 1;
    }
}

static u32 ps2w_alloc_chain(ps2_writer *w, u32 n_clusters) {
    if (!n_clusters) return MC_FAT_EOC;
    if (w->next_free + n_clusters > w->alloc_end) return MC_FAT_EOC;
    u32 first = w->next_free;
    for (u32 i = 0; i < n_clusters; i++) {
        u32 cl = w->next_free++;
        w->fat[cl] = (i + 1u < n_clusters) ? ((cl + 1u) | 0x80000000u) : MC_FAT_EOC;
        ps2w_mark_cluster(w, w->alloc_offset + cl);
        memset(w->raw + (size_t)(w->alloc_offset + cl) * MC_CLUSTER_SIZE, 0, MC_CLUSTER_SIZE);
    }
    return first;
}

static void ps2w_write_dirent(u8 *dst512, u16 mode, u32 length, const u8 created[8],
                              u32 cluster, u32 dir_entry, const u8 modified[8],
                              u32 attr, const char *name) {
    memset(dst512, 0, 512);
    wr16(dst512 + 0x00, mode);
    wr32(dst512 + 0x04, length);
    if (created) memcpy(dst512 + 0x08, created, 8);
    wr32(dst512 + 0x10, cluster);
    wr32(dst512 + 0x14, dir_entry);
    if (modified) memcpy(dst512 + 0x18, modified, 8);
    wr32(dst512 + 0x20, attr);
    if (name) {
        size_t nl = strlen(name);
        if (nl > 31) nl = 31;
        memcpy(dst512 + 0x40, name, nl);
    }
}

static int ps2w_build_dir(ps2_writer *w, mc_card *c, int dir_idx,
                          u32 parent_cluster, u32 idx_in_parent,
                          u32 *out_cluster, u32 *out_slots) {
    int kids[MC_ENTRIES];
    u32 nkids = 0;
    const char *dpath = c->e[dir_idx].path;
    for (int i = 0; i < MC_ENTRIES; i++) {
        if (c->e[i].path[0] && is_direct_child(dpath, c->e[i].path))
            kids[nkids++] = i;
    }
    u32 nslots = 2u + nkids;
    u32 ncl = (nslots + 1u) / 2u;
    u32 my_cluster = ps2w_alloc_chain(w, ncl);
    if (my_cluster == MC_FAT_EOC) return -1;

    u8 *base = w->raw + (size_t)(w->alloc_offset + my_cluster) * MC_CLUSTER_SIZE;
    int is_root = !strcmp(dpath, "/");
    u16 dot_mode = (u16)((rd16(c->e[dir_idx].info + 20) & ~0x10u) | 0x8427u);
    ps2w_write_dirent(base + 0, dot_mode, is_root ? nslots : 0u,
                      c->e[dir_idx].info,
                      is_root ? 0u : parent_cluster,
                      is_root ? 0u : idx_in_parent,
                      c->e[dir_idx].info + 8,
                      rd32(c->e[dir_idx].info + 24), ".");
    ps2w_write_dirent(base + 512, 0x8427u, 0u,
                      c->e[dir_idx].info, 0u, 0u,
                      c->e[dir_idx].info + 8, 0u, "..");

    for (u32 k = 0; k < nkids; k++) {
        mc_entry *ch = &c->e[kids[k]];
        const char *name = strrchr(ch->path, '/') + 1;
        u32 slot = 2u + k;
        u8 *ent = base + (size_t)slot * 512u;
        if (directory(ch)) {
            u32 sub_cl = 0, sub_slots = 0;
            if (ps2w_build_dir(w, c, kids[k], my_cluster, slot, &sub_cl, &sub_slots) != 0)
                return -1;
            u16 mode = (u16)((rd16(ch->info + 20) & ~0x10u) | 0x8420u);
            ps2w_write_dirent(ent, mode, sub_slots, ch->info, sub_cl, 0u,
                              ch->info + 8, rd32(ch->info + 24), name);
        } else {
            u32 fcl = MC_FAT_EOC;
            if (ch->size) {
                u32 need = (ch->size + MC_CLUSTER_SIZE - 1u) / MC_CLUSTER_SIZE;
                fcl = ps2w_alloc_chain(w, need);
                if (fcl == MC_FAT_EOC) return -1;
                memcpy(w->raw + (size_t)(w->alloc_offset + fcl) * MC_CLUSTER_SIZE,
                       ch->data, ch->size);
            }
            u16 mode = (u16)((rd16(ch->info + 20) & ~0x20u) | 0x8410u);
            ps2w_write_dirent(ent, mode, ch->size, ch->info, fcl, 0u,
                              ch->info + 8, rd32(ch->info + 24), name);
        }
    }
    *out_cluster = my_cluster;
    *out_slots = nslots;
    return 0;
}

static int commit(mc_card *c) {
    if (c->failed) return -5;
    if (!c->dirty) return 0;
    ecc_init_tables();

    u32 total_clusters = c->clusters_per_card ? c->clusters_per_card : MC_DEF_CLUSTERS;
    u32 total_pages = total_clusters * MC_CLUSTER_PAGES;
    u32 fat_clusters = (total_clusters + 255u) / 256u;
    u32 ifc_clusters = (fat_clusters + 255u) / 256u;
    if (ifc_clusters > 32u) return -5;
    u32 first_ifc = 8u; /* block 0 (clusters 0..7) holds superblock */
    u32 first_fat = first_ifc + ifc_clusters;
    u32 alloc_off = first_fat + fat_clusters;
    /* Reserve last 2 blocks (16 clusters) as backup blocks */
    u32 backup2_blk = (total_clusters / 8u) - 2u;
    u32 backup1_blk = (total_clusters / 8u) - 1u;
    u32 alloc_end = backup2_blk * 8u - alloc_off;

    ps2_writer w;
    memset(&w, 0, sizeof w);
    w.clusters_per_card = total_clusters;
    w.alloc_offset = alloc_off;
    w.alloc_end = alloc_end;
    w.raw = (u8 *)malloc((size_t)total_clusters * MC_CLUSTER_SIZE);
    w.page_written = (u8 *)calloc(total_pages, 1);
    w.fat = (u32 *)malloc((size_t)alloc_end * sizeof(u32));
    if (!w.raw || !w.page_written || !w.fat) {
        free(w.raw); free(w.page_written); free(w.fat);
        return -5;
    }
    memset(w.raw, 0xFF, (size_t)total_clusters * MC_CLUSTER_SIZE);
    for (u32 i = 0; i < alloc_end; i++) w.fat[i] = MC_FAT_FREE;

    if (c->formatted) {
        int root_idx = find(c, "/");
        if (root_idx < 0) {
            free(w.raw); free(w.page_written); free(w.fat);
            return -5;
        }
        u32 root_cl = 0, root_slots = 0;
        if (ps2w_build_dir(&w, c, root_idx, 0, 0, &root_cl, &root_slots) != 0) {
            free(w.raw); free(w.page_written); free(w.fat);
            return -3;
        }

        /* Write Superblock at page 0 */
        u8 *sb = w.raw;
        memset(sb, 0xFF, MC_PAGE_SIZE);
        memset(sb, 0, 0x154);
        memcpy(sb, ps2_magic, 28);
        memcpy(sb + 28, "1.2.0.0", 7);
        wr16(sb + 0x28, (u16)MC_PAGE_SIZE);
        wr16(sb + 0x2A, (u16)MC_CLUSTER_PAGES);
        wr16(sb + 0x2C, 16u);
        wr16(sb + 0x2E, 0xFF00u);
        wr32(sb + 0x30, total_clusters);
        wr32(sb + 0x34, alloc_off);
        wr32(sb + 0x38, alloc_end);
        wr32(sb + 0x3C, root_cl);
        wr32(sb + 0x40, backup1_blk);
        wr32(sb + 0x44, backup2_blk);
        for (u32 i = 0; i < 32u; i++)
            wr32(sb + 0x50 + i * 4u, i < ifc_clusters ? (first_ifc + i) : 0u);
        for (u32 i = 0; i < 32u; i++)
            wr32(sb + 0xD0 + i * 4u, 0xFFFFFFFFu);
        sb[0x150] = 2u;    /* cardtype: PS2 */
        sb[0x151] = c->has_ecc ? 0x2Bu : 0x2Au; /* cardflags: bad-block + erase=0xFF (+ ECC if present) */
        w.page_written[0] = 1;

        /* Write IFC cluster(s) */
        for (u32 ic = 0; ic < ifc_clusters; ic++) {
            u8 *p = w.raw + (size_t)(first_ifc + ic) * MC_CLUSTER_SIZE;
            for (u32 j = 0; j < 256u; j++) {
                u32 fidx = ic * 256u + j;
                wr32(p + j * 4u, fidx < fat_clusters ? (first_fat + fidx) : 0xFFFFFFFFu);
            }
            ps2w_mark_cluster(&w, first_ifc + ic);
        }

        /* Write FAT clusters */
        for (u32 fc = 0; fc < fat_clusters; fc++) {
            u8 *p = w.raw + (size_t)(first_fat + fc) * MC_CLUSTER_SIZE;
            for (u32 j = 0; j < 256u; j++) {
                u32 idx = fc * 256u + j;
                wr32(p + j * 4u, idx < alloc_end ? w.fat[idx] : 0xFFFFFFFFu);
            }
            ps2w_mark_cluster(&w, first_fat + fc);
        }
    }

    char temp[1060];
    snprintf(temp, sizeof temp, "%s.tmp", c->file);
    FILE *f = fopen(temp, "wb");
    int ok = f != NULL;
    if (ok) {
        if (c->has_ecc) {
            u8 *outbuf = (u8 *)malloc(64u * MC_PAGE_ECC);
            if (!outbuf) ok = 0;
            for (u32 p = 0; p < total_pages && ok; p += 64u) {
                u32 batch = total_pages - p < 64u ? total_pages - p : 64u;
                for (u32 k = 0; k < batch; k++) {
                    const u8 *src = w.raw + (size_t)(p + k) * MC_PAGE_SIZE;
                    u8 *dst = outbuf + (size_t)k * MC_PAGE_ECC;
                    memcpy(dst, src, MC_PAGE_SIZE);
                    if (w.page_written[p + k])
                        ecc_calc_page(src, dst + MC_PAGE_SIZE);
                    else
                        memset(dst + MC_PAGE_SIZE, 0xFF, MC_SPARE_SIZE);
                }
                if (fwrite(outbuf, MC_PAGE_ECC, batch, f) != batch) ok = 0;
            }
            free(outbuf);
        } else {
            size_t total_bytes = (size_t)total_clusters * MC_CLUSTER_SIZE;
            if (fwrite(w.raw, 1, total_bytes, f) != total_bytes) ok = 0;
        }
        if (fflush(f)) ok = 0;
#ifdef _WIN32
        if (ok && _commit(_fileno(f))) ok = 0;
#else
        if (ok && fsync(fileno(f))) ok = 0;
#endif
        if (fclose(f)) ok = 0;
    }
    free(w.raw);
    free(w.page_written);
    free(w.fat);

#ifdef _WIN32
    if (ok) {
        int moved = 0;
        for (int tries = 0; tries < 5; tries++) {
            if (MoveFileExA(temp, c->file, MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
                moved = 1;
                break;
            }
            Sleep(20);
        }
        if (!moved) ok = 0;
    }
#else
    if (ok && rename(temp, c->file)) ok = 0;
#endif
    if (!ok) {
        ps2_log("memcard: could not commit '%s'; previous card preserved", c->file);
        return -5;
    }
    c->alloc_offset = alloc_off;
    c->alloc_end = alloc_end;
    c->dirty = 0;
    return 0;
}

/* ---------- Standard Sony PS2 / PCSX2 .ps2 Image Reader ---------- */

typedef struct {
    FILE *fp;
    int has_ecc;
    u32 page_stride;
    u32 clusters_per_card;
    u32 alloc_offset;
    u32 alloc_end;
    u32 *fat;
    u32 fat_len;
} ps2_reader;

static int ps2r_read_page(ps2_reader *r, u32 page, u8 out512[512]) {
    u64 off = (u64)page * r->page_stride;
#ifdef _WIN32
    if (_fseeki64(r->fp, (__int64)off, SEEK_SET) != 0) return -1;
#else
    if (fseeko(r->fp, (off_t)off, SEEK_SET) != 0) return -1;
#endif
    return fread(out512, 1, MC_PAGE_SIZE, r->fp) == MC_PAGE_SIZE ? 0 : -1;
}

static int ps2r_read_cluster(ps2_reader *r, u32 abs_cluster, u8 out1024[1024]) {
    if (abs_cluster >= r->clusters_per_card) return -1;
    if (ps2r_read_page(r, abs_cluster * 2u, out1024) != 0) return -1;
    if (ps2r_read_page(r, abs_cluster * 2u + 1u, out1024 + 512) != 0) return -1;
    return 0;
}

static u8 *ps2r_read_chain_opt(ps2_reader *r, u32 start_cluster, u32 byte_len,
                               int allow_short, u32 *out_len) {
    if (out_len) *out_len = 0;
    if (!byte_len) return NULL;
    u8 *buf = (u8 *)malloc(byte_len);
    if (!buf) return NULL;
    u32 pos = 0, cl = start_cluster, steps = 0;
    u8 tmp[MC_CLUSTER_SIZE];
    while (pos < byte_len) {
        if (cl >= r->alloc_end || steps++ >= r->alloc_end) {
            if (allow_short && pos > 0) break;
            free(buf);
            return NULL;
        }
        if (ps2r_read_cluster(r, r->alloc_offset + cl, tmp) != 0) {
            if (allow_short && pos > 0) break;
            free(buf);
            return NULL;
        }
        u32 take = byte_len - pos < MC_CLUSTER_SIZE ? byte_len - pos : MC_CLUSTER_SIZE;
        memcpy(buf + pos, tmp, take);
        pos += take;
        if (pos >= byte_len) break;
        if (cl >= r->fat_len) {
            if (allow_short && pos > 0) break;
            free(buf);
            return NULL;
        }
        u32 nxt = r->fat[cl];
        if (!(nxt & 0x80000000u) || nxt == MC_FAT_EOC) {
            if (allow_short && pos > 0) break;
            free(buf);
            return NULL;
        }
        cl = nxt & 0x7FFFFFFFu;
    }
    if (out_len) *out_len = pos;
    return buf;
}

static u8 *ps2r_read_chain(ps2_reader *r, u32 start_cluster, u32 byte_len) {
    return ps2r_read_chain_opt(r, start_cluster, byte_len, 0, NULL);
}

static int ps2r_add_entry(mc_card *c, const char *path, const u8 *ent512,
                          u8 *data, u32 size) {
    if (find(c, path) >= 0) { free(data); return 0; }
    int slot = -1;
    for (int i = 0; i < MC_ENTRIES; i++) {
        if (!c->e[i].path[0]) { slot = i; break; }
    }
    if (slot < 0) { free(data); return -1; }
    mc_entry *e = &c->e[slot];
    memset(e, 0, sizeof *e);
    snprintf(e->path, sizeof e->path, "%s", path);
    memcpy(e->info + 0,  ent512 + 0x08, 8); /* created */
    memcpy(e->info + 8,  ent512 + 0x18, 8); /* modified */
    wr32(e->info + 16, size);
    wr16(e->info + 20, rd16(ent512 + 0x00)); /* mode */
    wr32(e->info + 24, rd32(ent512 + 0x20)); /* attr */
    e->data = data;
    e->size = size;
    return 0;
}

static int ps2r_walk_dir(ps2_reader *r, mc_card *c, const char *dir_path,
                         u32 start_cluster, u32 expected_entries, int depth) {
    if (depth > 8) return 0;
    u8 clbuf[MC_CLUSTER_SIZE];
    u32 n_entries = expected_entries;
    if (n_entries == 0) {
        /* Root directory: read entry 0 (".") to learn entry count */
        if (ps2r_read_cluster(r, r->alloc_offset + start_cluster, clbuf) != 0) return -1;
        n_entries = rd32(clbuf + 0x04);
        if (n_entries < 2u || n_entries > MC_ENTRIES * 2u) return -1;
        if (ps2r_add_entry(c, "/", clbuf, NULL, 0) != 0) return -1;
    }
    if (n_entries > MC_ENTRIES * 2u) n_entries = MC_ENTRIES * 2u;
    u32 bytes = n_entries * 512u, got_bytes = 0;
    u8 *dirdata = ps2r_read_chain_opt(r, start_cluster, bytes, 1, &got_bytes);
    if (!dirdata) return depth == 0 ? -1 : 0;
    u32 actual_entries = got_bytes / 512u;

    for (u32 i = 0; i < actual_entries; i++) {
        const u8 *ent = dirdata + (size_t)i * 512u;
        u16 mode = rd16(ent + 0x00);
        if (!(mode & 0x8000u)) continue; /* deleted / unused slot */
        char name[33];
        memcpy(name, ent + 0x40, 32);
        name[32] = 0;
        if (!name[0] || !strcmp(name, ".") || !strcmp(name, "..")) continue;
        char full[256];
        int n;
        if (!strcmp(dir_path, "/"))
            n = snprintf(full, sizeof full, "/%s", name);
        else
            n = snprintf(full, sizeof full, "%s/%s", dir_path, name);
        if (n <= 0 || (size_t)n >= sizeof full) continue;

        u32 len = rd32(ent + 0x04);
        u32 cl  = rd32(ent + 0x10);
        if (mode & 0x20u) {
            if (ps2r_add_entry(c, full, ent, NULL, 0) != 0) {
                ps2_log("memcard: entry table full, skipping '%s'", full);
                continue;
            }
            if (len >= 2u && cl < r->alloc_end) {
                if (ps2r_walk_dir(r, c, full, cl, len, depth + 1) != 0) {
                    ps2_log("memcard: warning reading subdir '%s'", full);
                }
            }
        } else if (mode & 0x10u) {
            if (len > MC_MAX_BYTES) {
                ps2_log("memcard: skipping oversized entry '%s' (%u bytes)", full, len);
                continue;
            }
            u8 *fdata = NULL;
            if (len > 0) {
                fdata = ps2r_read_chain(r, cl, len);
                if (!fdata) {
                    ps2_log("memcard: skipping unreadable file '%s' (%u bytes, cl=%u)", full, len, cl);
                    continue;
                }
            }
            if (ps2r_add_entry(c, full, ent, fdata, len) != 0) {
                ps2_log("memcard: entry table full, skipping '%s'", full);
                continue;
            }
        }
    }
    free(dirdata);
    return 0;
}

static int load_ps2_raw_file(mc_card *c, FILE *f, u64 fsize) {
    u8 sb[MC_PAGE_SIZE];
    if (fsize < (u64)MC_DEF_CLUSTERS * MC_CLUSTER_PAGES * MC_PAGE_SIZE) return -1;
    rewind(f);
    if (fread(sb, 1, MC_PAGE_SIZE, f) != MC_PAGE_SIZE) return -1;

    /* Check if unformatted (all 0xFF or all 0x00) for 8/16/32/64/128 MB cards (ECC or raw) */
    if (memcmp(sb, ps2_magic, 28) != 0) {
        int all_ff = 1, all_00 = 1;
        for (u32 i = 0; i < MC_PAGE_SIZE; i++) {
            if (sb[i] != 0xFFu) all_ff = 0;
            if (sb[i] != 0x00u) all_00 = 0;
        }
        if (all_ff || all_00) {
            for (u32 mult = 1u; mult <= 16u; mult *= 2u) {
                u32 cpc = MC_DEF_CLUSTERS * mult;
                u64 pages = (u64)cpc * MC_CLUSTER_PAGES;
                if (fsize == pages * MC_PAGE_ECC || fsize == pages * MC_PAGE_SIZE) {
                    u32 aoff = 0, aend = 0;
                    mc_default_layout(cpc, &aoff, &aend);
                    c->has_ecc = (fsize == pages * MC_PAGE_ECC);
                    c->clusters_per_card = cpc;
                    c->alloc_offset = aoff;
                    c->alloc_end = aend;
                    c->formatted = 0;
                    c->dirty = 0;
                    return 0;
                }
            }
        }
        return -1;
    }

    u16 page_len = rd16(sb + 0x28);
    u16 ppc      = rd16(sb + 0x2A);
    u32 cpc      = rd32(sb + 0x30);
    u32 alloc_off = rd32(sb + 0x34);
    u32 alloc_end = rd32(sb + 0x38);
    u32 root_cl   = rd32(sb + 0x3C);
    if (page_len != MC_PAGE_SIZE || ppc != MC_CLUSTER_PAGES
        || cpc < MC_DEF_CLUSTERS || cpc > MC_MAX_CLUSTERS
        || alloc_off >= cpc || alloc_end == 0 || alloc_off + alloc_end > cpc
        || root_cl >= alloc_end)
        return -1;

    u64 expected_ecc = (u64)cpc * ppc * MC_PAGE_ECC;
    u64 expected_raw = (u64)cpc * ppc * MC_PAGE_SIZE;
    ps2_reader r;
    memset(&r, 0, sizeof r);
    r.fp = f;
    if (fsize == expected_ecc) {
        r.has_ecc = 1;
        r.page_stride = MC_PAGE_ECC;
    } else if (fsize == expected_raw) {
        r.has_ecc = 0;
        r.page_stride = MC_PAGE_SIZE;
    } else if (fsize > expected_ecc && (sb[0x151] & 1u)) {
        r.has_ecc = 1;
        r.page_stride = MC_PAGE_ECC;
    } else if (fsize >= expected_raw) {
        r.has_ecc = 0;
        r.page_stride = MC_PAGE_SIZE;
    } else {
        return -1;
    }
    r.clusters_per_card = cpc;
    r.alloc_offset = alloc_off;
    r.alloc_end = alloc_end;

    /* Load FAT via indirect FAT clusters (ifc_list[32]) */
    u32 fat_cap = cpc;
    r.fat = (u32 *)malloc((size_t)fat_cap * sizeof(u32));
    if (!r.fat) return -1;
    for (u32 i = 0; i < fat_cap; i++) r.fat[i] = MC_FAT_FREE;

    u8 ifc_buf[MC_CLUSTER_SIZE], fat_buf[MC_CLUSTER_SIZE];
    for (u32 i = 0; i < 32u; i++) {
        u32 ifc_cl = rd32(sb + 0x50 + i * 4u);
        if (ifc_cl == 0 || ifc_cl == 0xFFFFFFFFu || ifc_cl >= cpc) continue;
        if (ps2r_read_cluster(&r, ifc_cl, ifc_buf) != 0) { free(r.fat); return -1; }
        for (u32 j = 0; j < 256u; j++) {
            u32 fat_cl = rd32(ifc_buf + j * 4u);
            if (fat_cl == 0 || fat_cl == 0xFFFFFFFFu || fat_cl >= cpc) continue;
            if (ps2r_read_cluster(&r, fat_cl, fat_buf) != 0) { free(r.fat); return -1; }
            u32 base = (i * 256u + j) * 256u;
            for (u32 k = 0; k < 256u && base + k < fat_cap; k++) {
                r.fat[base + k] = rd32(fat_buf + k * 4u);
                if (base + k + 1u > r.fat_len) r.fat_len = base + k + 1u;
            }
        }
    }

    int rc = ps2r_walk_dir(&r, c, "/", root_cl, 0, 0);
    free(r.fat);
    if (rc != 0) { clear_card(c); return -1; }

    c->has_ecc = r.has_ecc;
    c->clusters_per_card = cpc;
    c->alloc_offset = alloc_off;
    c->alloc_end = alloc_end;
    c->formatted = 1;
    c->dirty = 0;
    return 0;
}

/* ---------- Legacy AC5MC01 Reader (for seamless auto-migration) ---------- */

static int load_legacy_ac5mc_file(mc_card *c, FILE *f) {
    u8 h[16];
    rewind(f);
    int ok = fread(h, 1, 16, f) == 16 && !memcmp(h, legacy_magic, 8);
    u32 count = ok ? rd32(h + 8) : 0, total = 0;
    if (!ok || count > MC_ENTRIES || rd32(h + 12) > 1) return -1;
    c->formatted = (int)rd32(h + 12);
    for (u32 i = 0; i < count && ok; i++) {
        mc_entry *e = &c->e[i];
        ok = fread(e->path, 1, 256, f) == 256 && fread(e->info, 1, 64, f) == 64;
        if (!ok || !memchr(e->path, 0, 256) || e->path[0] != '/') { ok = 0; break; }
        for (u32 j = 0; j < i; j++) if (!strcmp(c->e[j].path, e->path)) ok = 0;
        e->size = rd32(e->info + 16);
        if (e->size > (8u << 20) - total || (directory(e) && e->size)) { ok = 0; break; }
        total += e->size;
        if (e->size) {
            e->data = (u8 *)malloc(e->size);
            if (!e->data || fread(e->data, 1, e->size, f) != e->size) ok = 0;
        }
    }
    if (fgetc(f) != EOF || ferror(f)) ok = 0;
    int rootidx = find(c, "/");
    if (c->formatted && (rootidx < 0 || !directory(&c->e[rootidx]))) ok = 0;
    if (!ok || used_clusters(c) > MC_DEF_ALLOC_END) {
        clear_card(c);
        return -1;
    }
    c->has_ecc = 1;
    c->clusters_per_card = MC_DEF_CLUSTERS;
    c->alloc_offset = MC_DEF_ALLOC_OFFSET;
    c->alloc_end = MC_DEF_ALLOC_END;
    return 0;
}

static u64 file_size_fp(FILE *f) {
#ifdef _WIN32
    if (_fseeki64(f, 0, SEEK_END) != 0) return 0;
    __int64 sz = _ftelli64(f);
    _fseeki64(f, 0, SEEK_SET);
    return sz > 0 ? (u64)sz : 0;
#else
    if (fseeko(f, 0, SEEK_END) != 0) return 0;
    off_t sz = ftello(f);
    fseeko(f, 0, SEEK_SET);
    return sz > 0 ? (u64)sz : 0;
#endif
}

static int file_exists(const char *path) {
#ifdef _WIN32
    DWORD attr = GetFileAttributesA(path);
    return attr != INVALID_FILE_ATTRIBUTES && !(attr & FILE_ATTRIBUTE_DIRECTORY);
#else
    struct stat st;
    return stat(path, &st) == 0 && S_ISREG(st.st_mode);
#endif
}

static int mc_ensure_root(mc_card *c) {
    if (!c->formatted) {
        clear_card(c);
        c->formatted = 1;
    }
    if (find(c, "/") < 0) {
        for (int i = 0; i < MC_ENTRIES; i++) {
            if (!c->e[i].path[0]) {
                make_entry(&c->e[i], "/", 1);
                return 0;
            }
        }
        return -1;
    }
    return 0;
}

static int mc_add_imported_entry(mc_card *c, const char *path, int is_dir,
                                 u16 mode, const u8 created[8], const u8 modified[8],
                                 u32 attr, u8 *data, u32 size) {
    if (find(c, path) >= 0) { free(data); return 0; }
    int slot = -1;
    for (int i = 0; i < MC_ENTRIES; i++) {
        if (!c->e[i].path[0]) { slot = i; break; }
    }
    if (slot < 0) { free(data); return -1; }
    mc_entry *e = &c->e[slot];
    memset(e, 0, sizeof *e);
    snprintf(e->path, sizeof e->path, "%s", path);
    if (created) memcpy(e->info + 0, created, 8);
    else stamp(e->info + 0);
    if (modified) memcpy(e->info + 8, modified, 8);
    else memcpy(e->info + 8, e->info + 0, 8);
    wr32(e->info + 16, is_dir ? 0u : size);
    if (is_dir)
        wr16(e->info + 20, (u16)(((mode & ~0x4010u) | 0x8427u)));
    else
        wr16(e->info + 20, (u16)(((mode & ~0x4020u) | 0x8497u)));
    wr32(e->info + 24, attr);
    e->data = is_dir ? NULL : data;
    e->size = is_dir ? 0u : size;
    if (is_dir) free(data);
    return 0;
}

static int mc_valid_ps2_name(const char *s) {
    if (!s || !s[0] || !strcmp(s, ".") || !strcmp(s, "..")) return 0;
    if (strlen(s) > 31) return 0;
    if (strpbrk(s, "/\\:*?\"<>|")) return 0;
    return 1;
}

/* Import EMS / uLaunchELF / MyMC++ .psu save into card if folder does not yet exist */
static int import_psu_file(mc_card *c, const char *filepath) {
    FILE *f = fopen(filepath, "rb");
    if (!f) return 0;
    u64 fsize = file_size_fp(f);
    if (fsize < 1536u || fsize > MC_MAX_BYTES) { fclose(f); return 0; }

    u8 hdr[512];
    if (fread(hdr, 1, 512, f) != 512) { fclose(f); return 0; }
    u16 dmode = rd16(hdr + 0x00);
    u32 n_entries = rd32(hdr + 0x04);
    char dname[33];
    memcpy(dname, hdr + 0x40, 32);
    dname[32] = 0;
    if ((dmode & 0x8020u) != 0x8020u || n_entries < 2u || n_entries > 512u || !mc_valid_ps2_name(dname)) {
        fclose(f);
        return 0;
    }

    char dpath[64];
    snprintf(dpath, sizeof dpath, "/%.31s", dname);
    if (find(c, dpath) >= 0) { fclose(f); return 0; }
    if (mc_ensure_root(c) != 0) { fclose(f); return 0; }
    if (mc_add_imported_entry(c, dpath, 1, dmode, hdr + 0x08, hdr + 0x18,
                              rd32(hdr + 0x20), NULL, 0) != 0) {
        fclose(f);
        return 0;
    }

    u32 imported_files = 0;
    for (u32 i = 0; i < n_entries; i++) {
        u8 ent[512];
        if (fread(ent, 1, 512, f) != 512) break;
        u16 mode = rd16(ent + 0x00);
        u32 len  = rd32(ent + 0x04);
        char fname[33];
        memcpy(fname, ent + 0x40, 32);
        fname[32] = 0;
        if (!strcmp(fname, ".") || !strcmp(fname, "..")) continue;
        if (!(mode & 0x8000u) || (mode & 0x20u)) continue;
        if (len > MC_MAX_BYTES || !mc_valid_ps2_name(fname)) break;

        u8 *fdata = NULL;
        if (len > 0) {
            fdata = (u8 *)malloc(len);
            if (!fdata || fread(fdata, 1, len, f) != len) {
                free(fdata);
                break;
            }
            u32 pad = (1024u - (len & 1023u)) & 1023u;
            if (pad) {
#ifdef _WIN32
                _fseeki64(f, (__int64)pad, SEEK_CUR);
#else
                fseeko(f, (off_t)pad, SEEK_CUR);
#endif
            }
        }
        char fpath[128];
        snprintf(fpath, sizeof fpath, "%s/%.31s", dpath, fname);
        if (mc_add_imported_entry(c, fpath, 0, mode, ent + 0x08, ent + 0x18,
                                  rd32(ent + 0x20), fdata, len) == 0) {
            imported_files++;
        }
    }
    fclose(f);
    if (imported_files > 0) {
        c->dirty = 1;
        ps2_log("memcard: imported .psu save '%s' -> '%s' (%u files)", filepath, dpath, imported_files);
        return 1;
    }
    { int di = find(c, dpath); if (di >= 0) memset(&c->e[di], 0, sizeof(c->e[di])); }
    return 0;
}

/* Import PS3 exported PS2 .psv save into card if folder does not yet exist */
static int import_psv_file(mc_card *c, const char *filepath) {
    FILE *f = fopen(filepath, "rb");
    if (!f) return 0;
    u64 fsize = file_size_fp(f);
    if (fsize < 0xA0u || fsize > MC_MAX_BYTES) { fclose(f); return 0; }

    u8 hdr[0xA0];
    if (fread(hdr, 1, sizeof hdr, f) != sizeof hdr) { fclose(f); return 0; }
    if (hdr[0] != 0x00u || hdr[1] != 'V' || hdr[2] != 'S' || hdr[3] != 'P') { fclose(f); return 0; }
    if (rd32(hdr + 0x3C) != 2u) { fclose(f); return 0; } /* PS2 save type = 2 */
    u32 nfiles = rd32(hdr + 0x64);
    if (nfiles == 0u || nfiles > 512u || 0xA0u + (u64)nfiles * 60u > fsize) { fclose(f); return 0; }

    char dname[33];
    memcpy(dname, hdr + 0x68 + 24, 32);
    dname[32] = 0;
    if (!mc_valid_ps2_name(dname)) { fclose(f); return 0; }

    char dpath[64];
    snprintf(dpath, sizeof dpath, "/%.31s", dname);
    if (find(c, dpath) >= 0) { fclose(f); return 0; }

    u8 *ftab = (u8 *)malloc((size_t)nfiles * 60u);
    if (!ftab || fread(ftab, 60u, nfiles, f) != nfiles) { free(ftab); fclose(f); return 0; }

    if (mc_ensure_root(c) != 0) { free(ftab); fclose(f); return 0; }
    if (mc_add_imported_entry(c, dpath, 1, (u16)rd32(hdr + 0x68 + 20),
                              hdr + 0x68, hdr + 0x68 + 8, 0u, NULL, 0) != 0) {
        free(ftab);
        fclose(f);
        return 0;
    }

    u32 imported_files = 0;
    for (u32 i = 0; i < nfiles; i++) {
        const u8 *fe = ftab + (size_t)i * 60u;
        u32 len = rd32(fe + 16);
        u16 mode = (u16)rd32(fe + 20);
        u32 pos = rd32(fe + 56);
        char fname[33];
        memcpy(fname, fe + 24, 32);
        fname[32] = 0;
        if (!mc_valid_ps2_name(fname) || len > MC_MAX_BYTES || (u64)pos + len > fsize) continue;
        u8 *fdata = NULL;
        if (len > 0) {
            fdata = (u8 *)malloc(len);
            if (!fdata) continue;
#ifdef _WIN32
            if (_fseeki64(f, (__int64)pos, SEEK_SET) != 0 || fread(fdata, 1, len, f) != len) {
                free(fdata); continue;
            }
#else
            if (fseeko(f, (off_t)pos, SEEK_SET) != 0 || fread(fdata, 1, len, f) != len) {
                free(fdata); continue;
            }
#endif
        }
        char fpath[128];
        snprintf(fpath, sizeof fpath, "%s/%.31s", dpath, fname);
        if (mc_add_imported_entry(c, fpath, 0, mode, fe, fe + 8, 0u, fdata, len) == 0) {
            imported_files++;
        }
    }
    free(ftab);
    fclose(f);
    if (imported_files > 0) {
        c->dirty = 1;
        ps2_log("memcard: imported .psv save '%s' -> '%s' (%u files)", filepath, dpath, imported_files);
        return 1;
    }
    { int di = find(c, dpath); if (di >= 0) memset(&c->e[di], 0, sizeof(c->e[di])); }
    return 0;
}

/* Import a PCSX2 Folder Memory Card save directory (contains icon.sys) if not yet on card */
static int import_folder_save(mc_card *c, const char *disk_dir, const char *save_name) {
    if (!mc_valid_ps2_name(save_name)) return 0;
    char iconsys[1100];
    snprintf(iconsys, sizeof iconsys, "%s/icon.sys", disk_dir);
    if (!file_exists(iconsys)) return 0;

    char dpath[64];
    snprintf(dpath, sizeof dpath, "/%.31s", save_name);
    if (find(c, dpath) >= 0) return 0;
    if (mc_ensure_root(c) != 0) return 0;
    if (mc_add_imported_entry(c, dpath, 1, 0x8427u, NULL, NULL, 0u, NULL, 0) != 0) return 0;

    u32 imported_files = 0;
#ifdef _WIN32
    char pat[1100];
    snprintf(pat, sizeof pat, "%s/*", disk_dir);
    WIN32_FIND_DATAA fd;
    HANDLE h = FindFirstFileA(pat, &fd);
    if (h != INVALID_HANDLE_VALUE) {
        do {
            if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;
            if (!mc_valid_ps2_name(fd.cFileName)) continue;
            if (mc_has_ext(fd.cFileName, ".lock") || mc_has_ext(fd.cFileName, ".tmp")) continue;
            char fdisk[1400];
            snprintf(fdisk, sizeof fdisk, "%s/%s", disk_dir, fd.cFileName);
            FILE *ff = fopen(fdisk, "rb");
            if (!ff) continue;
            u64 sz = file_size_fp(ff);
            if (sz > MC_MAX_BYTES) { fclose(ff); continue; }
            u8 *fdata = NULL;
            if (sz > 0) {
                fdata = (u8 *)malloc((size_t)sz);
                if (!fdata || fread(fdata, 1, (size_t)sz, ff) != (size_t)sz) {
                    free(fdata); fclose(ff); continue;
                }
            }
            fclose(ff);
            char fpath[128];
            snprintf(fpath, sizeof fpath, "%s/%.31s", dpath, fd.cFileName);
            if (mc_add_imported_entry(c, fpath, 0, 0x8497u, NULL, NULL, 0u, fdata, (u32)sz) == 0)
                imported_files++;
        } while (FindNextFileA(h, &fd));
        FindClose(h);
    }
#else
    DIR *dp = opendir(disk_dir);
    if (dp) {
        struct dirent *de;
        while ((de = readdir(dp)) != NULL) {
            if (!mc_valid_ps2_name(de->d_name)) continue;
            if (mc_has_ext(de->d_name, ".lock") || mc_has_ext(de->d_name, ".tmp")) continue;
            char fdisk[1400];
            snprintf(fdisk, sizeof fdisk, "%s/%s", disk_dir, de->d_name);
            struct stat st;
            if (stat(fdisk, &st) != 0 || !S_ISREG(st.st_mode)) continue;
            if ((u64)st.st_size > MC_MAX_BYTES) continue;
            FILE *ff = fopen(fdisk, "rb");
            if (!ff) continue;
            u32 sz = (u32)st.st_size;
            u8 *fdata = NULL;
            if (sz > 0) {
                fdata = (u8 *)malloc(sz);
                if (!fdata || fread(fdata, 1, sz, ff) != sz) {
                    free(fdata); fclose(ff); continue;
                }
            }
            fclose(ff);
            char fpath[128];
            snprintf(fpath, sizeof fpath, "%s/%.31s", dpath, de->d_name);
            if (mc_add_imported_entry(c, fpath, 0, 0x8497u, NULL, NULL, 0u, fdata, sz) == 0)
                imported_files++;
        }
        closedir(dp);
    }
#endif
    if (imported_files > 0) {
        c->dirty = 1;
        ps2_log("memcard: imported folder save '%s' -> '%s' (%u files)", disk_dir, dpath, imported_files);
        return 1;
    }
    { int di = find(c, dpath); if (di >= 0) memset(&c->e[di], 0, sizeof(c->e[di])); }
    return 0;
}

static void scan_and_import_saves(mc_card *c, const char *root) {
    int imported = 0;
#ifdef _WIN32
    char pat[1060];
    snprintf(pat, sizeof pat, "%s/*", root);
    WIN32_FIND_DATAA fd;
    HANDLE h = FindFirstFileA(pat, &fd);
    if (h != INVALID_HANDLE_VALUE) {
        do {
            if (!strcmp(fd.cFileName, ".") || !strcmp(fd.cFileName, "..")) continue;
            char full[1100];
            snprintf(full, sizeof full, "%s/%s", root, fd.cFileName);
            if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
                if (import_folder_save(c, full, fd.cFileName)) {
                    imported = 1;
                } else if (mc_ieq(fd.cFileName, "Mcd001") || mc_ieq(fd.cFileName, "Mcd001.ps2")
                           || mc_ieq(fd.cFileName, "card0")) {
                    /* PCSX2 Folder Memory Card layout: saves/Mcd001/<save_dir>/icon.sys */
                    char subpat[1150];
                    snprintf(subpat, sizeof subpat, "%s/*", full);
                    WIN32_FIND_DATAA sfd;
                    HANDLE sh = FindFirstFileA(subpat, &sfd);
                    if (sh != INVALID_HANDLE_VALUE) {
                        do {
                            if (!(sfd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) continue;
                            if (!strcmp(sfd.cFileName, ".") || !strcmp(sfd.cFileName, "..")) continue;
                            char sfull[1400];
                            snprintf(sfull, sizeof sfull, "%s/%s", full, sfd.cFileName);
                            if (import_folder_save(c, sfull, sfd.cFileName)) imported = 1;
                        } while (FindNextFileA(sh, &sfd));
                        FindClose(sh);
                    }
                }
            } else if (mc_has_ext(fd.cFileName, ".psu")) {
                if (import_psu_file(c, full)) imported = 1;
            } else if (mc_has_ext(fd.cFileName, ".psv")) {
                if (import_psv_file(c, full)) imported = 1;
            }
        } while (FindNextFileA(h, &fd));
        FindClose(h);
    }
#else
    DIR *dp = opendir(root);
    if (dp) {
        struct dirent *de;
        while ((de = readdir(dp)) != NULL) {
            if (!strcmp(de->d_name, ".") || !strcmp(de->d_name, "..")) continue;
            char full[1100];
            snprintf(full, sizeof full, "%s/%s", root, de->d_name);
            struct stat st;
            if (stat(full, &st) != 0) continue;
            if (S_ISDIR(st.st_mode)) {
                if (import_folder_save(c, full, de->d_name)) {
                    imported = 1;
                } else if (mc_ieq(de->d_name, "Mcd001") || mc_ieq(de->d_name, "card0")) {
                    DIR *sdp = opendir(full);
                    if (sdp) {
                        struct dirent *sde;
                        while ((sde = readdir(sdp)) != NULL) {
                            if (!strcmp(sde->d_name, ".") || !strcmp(sde->d_name, "..")) continue;
                            char sfull[1400];
                            snprintf(sfull, sizeof sfull, "%s/%s", full, sde->d_name);
                            struct stat sst;
                            if (stat(sfull, &sst) == 0 && S_ISDIR(sst.st_mode)) {
                                if (import_folder_save(c, sfull, sde->d_name)) imported = 1;
                            }
                        }
                        closedir(sdp);
                    }
                }
            } else if (mc_has_ext(de->d_name, ".psu")) {
                if (import_psu_file(c, full)) imported = 1;
            } else if (mc_has_ext(de->d_name, ".psv")) {
                if (import_psv_file(c, full)) imported = 1;
            }
        }
        closedir(dp);
    }
#endif
    if (imported) commit(c);
}

static int find_any_card_image(const char *root, char *out, size_t outsz) {
#ifdef _WIN32
    char pat[1060];
    snprintf(pat, sizeof pat, "%s/*", root);
    WIN32_FIND_DATAA fd;
    HANDLE h = FindFirstFileA(pat, &fd);
    if (h == INVALID_HANDLE_VALUE) return 0;
    int found = 0;
    do {
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;
        const char *n = fd.cFileName;
        if (mc_ieq(n, "card1.ps2") || mc_ieq(n, "Mcd002.ps2")
            || mc_ieq(n, "card1.vm2") || mc_ieq(n, "card1.mcd")
            || mc_ieq(n, "card1.mc2") || mc_ieq(n, "card1.bin")) continue;
        if (mc_has_ext(n, ".ps2") || mc_has_ext(n, ".vm2")
            || mc_has_ext(n, ".mcd") || mc_has_ext(n, ".mc2")) {
            snprintf(out, outsz, "%s/%s", root, n);
            found = 1;
            break;
        }
    } while (FindNextFileA(h, &fd));
    FindClose(h);
    return found;
#else
    DIR *dp = opendir(root);
    if (!dp) return 0;
    int found = 0;
    struct dirent *de;
    while ((de = readdir(dp)) != NULL) {
        const char *n = de->d_name;
        if (mc_ieq(n, "card1.ps2") || mc_ieq(n, "Mcd002.ps2")
            || mc_ieq(n, "card1.vm2") || mc_ieq(n, "card1.mcd")
            || mc_ieq(n, "card1.mc2") || mc_ieq(n, "card1.bin")) continue;
        if (mc_has_ext(n, ".ps2") || mc_has_ext(n, ".vm2")
            || mc_has_ext(n, ".mcd") || mc_has_ext(n, ".mc2")) {
            snprintf(out, outsz, "%s/%s", root, n);
            found = 1;
            break;
        }
    }
    closedir(dp);
    return found;
#endif
}

static int load_card(int port) {
    mc_card *c = &cards[port];
    if (c->loaded) return c->failed ? -5 : 0;
    c->loaded = 1;
    strcpy(c->cwd, "/");
    c->has_ecc = 1;
    c->clusters_per_card = MC_DEF_CLUSTERS;
    c->alloc_offset = MC_DEF_ALLOC_OFFSET;
    c->alloc_end = MC_DEF_ALLOC_END;

    const char *root = getenv("PS2_SAVE_DIR");
    if (!root || !*root) root = "saves";
    if (strlen(root) > 900) { c->failed = 1; return -5; }
    ps2_mkdir_p(root);

    /* Resolution order (no .lock file created so saves can be freely copied):
       1. <root>/card0.ps2, Mcd001.ps2, card0.vm2/mcd/mc2/bin, Mcd001.mcd/bin
       2. (port 0) Any other *.ps2 / *.vm2 / *.mcd / *.mc2 image in <root>/
       3. <root>/card0.ps2mc (legacy AC5MC01 -> auto-migrated into card0.ps2)
       4. Otherwise create a new standard 8MB PS2/PCSX2 card at <root>/card0.ps2 */
    char ps2_path[1024], legacy_path[1024], cand[1024];
    snprintf(ps2_path, sizeof ps2_path, "%s/card%d.ps2", root, port);
    snprintf(legacy_path, sizeof legacy_path, "%s/card%d.ps2mc", root, port);

    static const char *const card_fmts[] = {
        "%s/card%d.ps2",
        "%s/Mcd%03d.ps2",
        "%s/card%d.vm2",
        "%s/card%d.mcd",
        "%s/card%d.mc2",
        "%s/card%d.bin",
        "%s/Mcd%03d.mcd",
        "%s/Mcd%03d.bin",
    };

    int found_img = 0, migrating_legacy = 0;
    for (size_t i = 0; i < sizeof(card_fmts) / sizeof(card_fmts[0]); i++) {
        int arg = strstr(card_fmts[i], "Mcd") ? (port + 1) : port;
        snprintf(cand, sizeof cand, card_fmts[i], root, arg);
        if (file_exists(cand)) {
            snprintf(c->file, sizeof c->file, "%s", cand);
            found_img = 1;
            break;
        }
    }
    if (!found_img && port == 0 && find_any_card_image(root, cand, sizeof cand)) {
        snprintf(c->file, sizeof c->file, "%s", cand);
        found_img = 1;
    }
    if (!found_img) {
        snprintf(c->file, sizeof c->file, "%s", ps2_path);
        if (file_exists(legacy_path)) migrating_legacy = 1;
    }

    if (migrating_legacy) {
        FILE *lf = fopen(legacy_path, "rb");
        if (lf && load_legacy_ac5mc_file(c, lf) == 0) {
            fclose(lf);
            c->dirty = 1;
            if (commit(c) != 0) { c->failed = 1; return -5; }
            ps2_log("memcard: migrated legacy '%s' -> PS2/PCSX2 standard '%s' (original preserved)",
                    legacy_path, c->file);
            if (port == 0) scan_and_import_saves(c, root);
            return 0;
        }
        if (lf) fclose(lf);
        ps2_log("memcard: could not read legacy '%s'; refusing to overwrite", legacy_path);
        c->failed = 1;
        return -5;
    }

    FILE *f = fopen(c->file, "rb");
    if (!f) {
        if (errno != ENOENT) { c->failed = 1; return -5; }
        c->formatted = 1;
        make_entry(&c->e[0], "/", 1);
        c->dirty = 1;
        if (commit(c)) { c->failed = 1; return -5; }
        ps2_log("memcard: created standard PS2/PCSX2 8MB card '%s'", c->file);
        if (port == 0) scan_and_import_saves(c, root);
        return 0;
    }

    u64 fsize = file_size_fp(f);
    int rc = load_ps2_raw_file(c, f, fsize);
    if (rc != 0) {
        /* Fallback: if user renamed an old AC5MC01 card to .ps2, auto-upgrade it */
        if (load_legacy_ac5mc_file(c, f) == 0) {
            fclose(f);
            c->dirty = 1;
            if (commit(c) != 0) { c->failed = 1; return -5; }
            ps2_log("memcard: upgraded legacy format in '%s' to PS2/PCSX2 standard .ps2", c->file);
            if (port == 0) scan_and_import_saves(c, root);
            return 0;
        }
        fclose(f);
        clear_card(c);
        c->failed = 1;
        ps2_log("memcard: invalid card '%s' (%llu bytes); refusing to overwrite it",
                c->file, (unsigned long long)fsize);
        return -5;
    }
    fclose(f);
    {
        u32 nfiles = 0;
        for (int i = 0; i < MC_ENTRIES; i++) if (c->e[i].path[0]) nfiles++;
        ps2_log("memcard: loaded PS2/PCSX2 card '%s' (%u MB, %s, %s, %u entries)",
                c->file, c->clusters_per_card / 1024u,
                c->has_ecc ? "ECC" : "no-ECC",
                c->formatted ? "formatted" : "unformatted", nfiles);
    }
    if (port == 0) scan_and_import_saves(c, root);
    return 0;
}

static int ram_ok(u32 a, u32 n) { a &= 0x1fffffff; return a < PS2_RAM_SIZE && n <= PS2_RAM_SIZE - a; }
static void to_guest(u32 a, const void *data, u32 n) { const u8 *p = data; for (u32 i = 0; i < n; i++) ps2_w8(a + i, p[i]); }
static void from_guest(void *data, u32 a, u32 n) { u8 *p = data; for (u32 i = 0; i < n; i++) p[i] = ps2_r8(a + i); }

static int path_name(mc_card *c, u32 a, char *out) {
    char in[1024], joined[1280];
    unsigned i;
    for (i = 0; i < sizeof(in) - 1; i++) { in[i] = (char)ps2_r8(a + i); if (!in[i]) break; }
    if (i == sizeof(in) - 1) return -5;
    snprintf(joined, sizeof joined, "%s%s%s", in[0] == '/' ? "" : c->cwd, in[0] == '/' ? "" : "/", in);
    strcpy(out, "/");
    char *p = joined;
    while (*p) {
        while (*p == '/' || *p == '\\') p++;
        if (!*p) break;
        char part[33];
        unsigned n = 0;
        while (*p && *p != '/' && *p != '\\') { if (n == 32) return -5; part[n++] = *p++; }
        part[n] = 0;
        if (!strcmp(part, ".")) continue;
        if (!strcmp(part, "..")) { char *q = strrchr(out, '/'); if (q != out) *q = 0; else out[1] = 0; continue; }
        if (strchr(part, ':') || strlen(out) + n + 2 >= 256) return -5;
        if (strcmp(out, "/")) strcat(out, "/");
        strcat(out, part);
    }
    return 0;
}

static int parent(mc_card *c, const char *path) {
    char p[256];
    strcpy(p, path);
    char *q = strrchr(p, '/');
    if (q == p) p[1] = 0; else *q = 0;
    int i = find(c, p);
    return i >= 0 && directory(&c->e[i]);
}

static int child(const char *dir, const char *p) {
    size_t n = strlen(dir);
    return strcmp(dir, "/") ? !strncmp(dir, p, n) && p[n] == '/' : p[0] == '/' && p[1];
}

static int match(const char *pat, const char *s) {
    const char *star = NULL, *retry = NULL;
    while (*s) {
        if (*pat == '?' || *pat == *s) { pat++; s++; }
        else if (*pat == '*') { star = pat++; retry = s; }
        else if (star) { pat = star + 1; s = ++retry; }
        else return 0;
    }
    while (*pat == '*') pat++;
    return !*pat;
}

static int entry_open(int port, int e) {
    for (int i = 0; i < MC_HANDLES; i++)
        if (handles[i].used && handles[i].card == port && handles[i].entry == e) return 1;
    return 0;
}

static int operation(u32 f, u32 s, int ssize) {
    int named = f == 2 || f == 12 || f == 13 || f == 14 || f == 15 || f == 18;
    if (ssize < (named ? 1044 : 48) || !ram_ok(s, (u32)ssize)) return -5;
    int port = (int)ps2_r32(s + (named ? 0 : 4)), slot = (int)ps2_r32(s + (named ? 4 : 8));
    u32 fd = ps2_r32(s);
    if (f == 3 || f == 4 || f == 5 || f == 6 || f == 10) {
        if (fd >= MC_HANDLES || !handles[fd].used) return -5;
        port = handles[fd].card;
        slot = 0;
    }
    if (f == 20) return 0;
    if (f == 21) return port >= 0 && port < 2 ? 1 : -5;
    if (port < 0 || port > 1 || slot != 0) return -1;
    int rc = load_card(port);
    if (rc) return rc;
    mc_card *c = &cards[port];
    u32 max_cl = card_alloc_limit(c);

    if (f == 1) {
        u32 a = ps2_r32(s + 28);
        if (!ram_ok(a, 192)) return -5;
        u32 used = used_clusters(c);
        u32 free_cl = used < max_cl ? max_cl - used : 0u;
        u8 info[192] = { 0 };
        wr32(info, 2);
        wr32(info + 4, free_cl);
        wr32(info + 144, (u32)c->formatted);
        to_guest(a, info, sizeof info);
        return c->formatted ? 0 : -2;
    }
    if (f == 16 || f == 17) {
        for (int i = 0; i < MC_HANDLES; i++)
            if (handles[i].used && handles[i].card == port) return -5;
        clear_card(c);
        c->formatted = (f == 16);
        if (c->formatted) make_entry(&c->e[0], "/", 1);
        return commit(c);
    }
    if (!c->formatted) return -2;
    if (f == 3 || f == 10) {
        rc = commit(c);
        if (!rc && f == 3) handles[fd].used = 0;
        return rc;
    }
    if (f == 4 || f == 5 || f == 6) {
        mc_entry *e = &c->e[handles[fd].entry];
        u32 pos = handles[fd].pos, n = ps2_r32(s + 12), buf = ps2_r32(s + 24);
        if (f == 4) {
            u32 whence = ps2_r32(s + 20);
            if (whence > 2) return -5;
            s64 p = (s32)ps2_r32(s + 16) + (s64)(whence == 0 ? 0 : whence == 1 ? pos : e->size);
            if (p < 0 || p > (s64)MC_MAX_BYTES) return -5;
            handles[fd].pos = (u32)p;
            return (int)p;
        }
        if (f == 5) {
            if (!(handles[fd].mode & 1) || n > MC_MAX_BYTES || !ram_ok(buf, n)) return -5;
            u32 fix = ps2_r32(s + 28);
            if (!ram_ok(fix, 192)) return -5;
            u8 zero[192] = { 0 };
            to_guest(fix, zero, 192);
            if (pos >= e->size) n = 0;
            else if (n > e->size - pos) n = e->size - pos;
            if (n) to_guest(buf, e->data + pos, n);
            handles[fd].pos = pos + n;
            return (int)n;
        }
        u32 lead = ps2_r32(s + 20);
        if (!(handles[fd].mode & 2) || lead > 16 || n > MC_MAX_BYTES - lead || (n && !ram_ok(buf, n))) return -5;
        if (handles[fd].mode & 0x100) pos = e->size;
        u32 total = n + lead;
        if (total > MC_MAX_BYTES - pos) return -3;
        u32 end = pos + total;
        if (end > e->size) {
            if (used_clusters(c) - (e->size + 1023u) / 1024u + (end + 1023u) / 1024u > max_cl) return -3;
            u8 *p = (u8 *)realloc(e->data, end);
            if (!p) return -3;
            memset(p + e->size, 0, end - e->size);
            e->data = p;
            e->size = end;
        }
        if (lead) from_guest(e->data + pos, s + 32, lead);
        if (n) from_guest(e->data + pos + lead, buf, n);
        handles[fd].pos = end;
        stamp(e->info + 8);
        c->dirty = 1;
        return (int)total;
    }
    if (!named) return -5;
    char path[256];
    if (path_name(c, s + 20, path)) return -5;
    int idx = find(c, path);
    u32 flags = ps2_r32(s + 8), dest = ps2_r32(s + 16);
    if (f == 2) {
        if (strchr(path, '*') || strchr(path, '?')) return -5;
        if (flags & 64) {
            if (idx >= 0) return -5;
            if (!parent(c, path)) return -4;
            if (used_clusters(c) + 1u >= max_cl) return -3;
            for (idx = 0; idx < MC_ENTRIES && c->e[idx].path[0]; idx++) {}
            if (idx == MC_ENTRIES) return -3;
            make_entry(&c->e[idx], path, 1);
            c->dirty = 1;
            return commit(c);
        }
        if (!(flags & 3) || ((flags & 0x400) && !(flags & 2))) return -5;
        int h;
        for (h = 0; h < MC_HANDLES && handles[h].used; h++) {}
        if (h == MC_HANDLES) return -7;
        if (idx < 0) {
            if (!(flags & 0x200)) return -4;
            if (!parent(c, path)) return -4;
            if (used_clusters(c) >= max_cl) return -3;
            for (idx = 0; idx < MC_ENTRIES && c->e[idx].path[0]; idx++) {}
            if (idx == MC_ENTRIES) return -3;
            make_entry(&c->e[idx], path, 0);
            c->dirty = 1;
        }
        mc_entry *e = &c->e[idx];
        if (directory(e) || entry_open(port, idx)) return -5;
        if (((flags & 1) && !(rd16(e->info + 20) & 1)) || ((flags & 2) && !(rd16(e->info + 20) & 2))) return -5;
        if (flags & 0x400) { free(e->data); e->data = NULL; e->size = 0; c->dirty = 1; }
        handles[h].used = 1;
        handles[h].card = port;
        handles[h].entry = idx;
        handles[h].mode = flags;
        handles[h].pos = (flags & 0x100) ? e->size : 0;
        return h;
    }
    if (f == 13) {
        s32 max = (s32)ps2_r32(s + 12);
        if (max < -1 || max > MC_ENTRIES + 2) return -5;
        if (!flags) { strcpy(c->pattern, path); c->cursor = 0; }
        else if (strcmp(c->pattern, path)) return -5;
        if (max > 0 && !ram_ok(dest, (u32)max * 64)) return -5;
        char dir[256];
        strcpy(dir, path);
        *strrchr(dir, '/') = 0;
        if (!dir[0]) strcpy(dir, "/");
        const char *pattern = strrchr(path, '/') + 1;
        int parentidx = find(c, dir);
        if (parentidx < 0 || !directory(&c->e[parentidx])) return -4;
        int found = 0, start = max == -1 ? 0 : c->cursor;
        for (int i = start; i < MC_ENTRIES + 2; i++) {
            if (max >= 0 && found == max) { c->cursor = i; return found; }
            mc_entry *item;
            const char *name;
            if (i < 2) {
                name = i ? ".." : ".";
                char p[256];
                strcpy(p, dir);
                if (i && strcmp(p, "/")) { char *q = strrchr(p, '/'); if (q == p) p[1] = 0; else *q = 0; }
                int pi = find(c, p);
                if (pi < 0) continue;
                item = &c->e[pi];
            } else {
                item = &c->e[i - 2];
                if (!item->path[0] || !strcmp(item->path, "/")) continue;
                name = strrchr(item->path, '/') + 1;
                size_t plen = (size_t)(name - item->path - 1);
                if (strcmp(dir, "/") ? (strlen(dir) != plen || strncmp(dir, item->path, plen)) : plen != 0) continue;
            }
            if (!match(pattern, name)) continue;
            if (max >= 0) {
                u8 row[64];
                memcpy(row, item->info, 64);
                wr32(row + 16, item->size);
                memset(row + 32, 0, 32);
                memcpy(row + 32, name, strlen(name));
                to_guest(dest + (u32)found * 64u, row, 64);
            }
            found++;
        }
        if (max >= 0) c->cursor = MC_ENTRIES + 2;
        return found;
    }
    if (idx < 0) return -4;
    mc_entry *e = &c->e[idx];
    if (f == 12) {
        if (!directory(e) || !ram_ok(dest, 1024)) return -5;
        u8 old[1024] = { 0 };
        strcpy((char *)old, c->cwd);
        to_guest(dest, old, 1024);
        strcpy(c->cwd, path);
        return 0;
    }
    if (f == 18) {
        if (!directory(e)) return -4;
        int free_entries = 0;
        for (int i = 0; i < MC_ENTRIES; i++) free_entries += !c->e[i].path[0];
        return free_entries;
    }
    if (f == 15) {
        if (!strcmp(path, "/") || entry_open(port, idx)) return -5;
        for (int i = 0; i < MC_ENTRIES; i++)
            if (c->e[i].path[0] && child(path, c->e[i].path)) return -6;
        free(e->data);
        memset(e, 0, sizeof(*e));
        c->dirty = 1;
        return commit(c);
    }
    if (f == 14) {
        if (!ram_ok(dest, 64)) return -5;
        u8 info[64];
        from_guest(info, dest, 64);
        if (flags & 16) {
            if (!strcmp(path, "/") || entry_open(port, idx) || !memchr(info + 32, 0, 32)) return -5;
            const char *name = (const char *)info + 32;
            if (!*name || strpbrk(name, "/\\:*?") || !strcmp(name, ".") || !strcmp(name, "..")) return -5;
            char renamed[256];
            strcpy(renamed, path);
            *(strrchr(renamed, '/') + 1) = 0;
            if (strlen(renamed) + strlen(name) >= 256) return -5;
            strcat(renamed, name);
            if (find(c, renamed) >= 0) return -5;
            size_t oldlen = strlen(path), newlen = strlen(renamed);
            for (int i = 0; i < MC_ENTRIES; i++)
                if (c->e[i].path[0] && child(path, c->e[i].path)) {
                    if (entry_open(port, i) || newlen + strlen(c->e[i].path + oldlen) >= 256) return -5;
                }
            for (int i = 0; i < MC_ENTRIES; i++)
                if (c->e[i].path[0] && child(path, c->e[i].path)) {
                    char p[256];
                    strcpy(p, renamed);
                    strcat(p, c->e[i].path + oldlen);
                    strcpy(c->e[i].path, p);
                }
            if (!strcmp(c->cwd, path) || child(path, c->cwd)) {
                char p[256];
                snprintf(p, sizeof p, "%s%s", renamed, c->cwd + oldlen);
                strcpy(c->cwd, p);
            }
            strcpy(e->path, renamed);
        }
        if (flags & 1) memcpy(e->info, info, 8);
        if (flags & 2) memcpy(e->info + 8, info + 8, 8);
        if (flags & 4) wr16(e->info + 20, (u16)((rd16(info + 20) & ~0x30u) | (rd16(e->info + 20) & 0x30u) | 0x8000u));
        c->dirty = 1;
        return commit(c);
    }
    return -5;
}

int ps2_memcard_rpc(ps2_ctx *ctx, u32 f, u32 send, int ssize, u32 recv, int rsize) {
    (void)ctx;
    if (!recv || rsize < 4 || !ram_ok(recv, (u32)rsize)) return 0;
    for (int i = 0; i < rsize; i++) ps2_w8(recv + (u32)i, 0);
    if (f == 254) {
        if (rsize >= 12) { ps2_w32(recv + 4, 522); ps2_w32(recv + 8, 526); }
    } else {
        ps2_w32(recv, (u32)operation(f, send, ssize));
    }
    return 0;
}
