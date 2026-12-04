#include "ps2_hdtex.h"

#include <ctype.h>
#include <dirent.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* =========================================================================
   Minimal self-contained RFC 1951 (DEFLATE) + PNG + TGA image loader.
   Zero external library dependencies; compiles cleanly on x64 and ARM64.
   ========================================================================= */

typedef struct {
    const u8 *data;
    size_t size, pos;
    u32 bitbuf;
    int bitcnt;
} bs_t;

static u32 bs_bits(bs_t *b, int n) {
    while (b->bitcnt < n) {
        u32 byte = b->pos < b->size ? b->data[b->pos++] : 0u;
        b->bitbuf |= byte << b->bitcnt;
        b->bitcnt += 8;
    }
    u32 v = b->bitbuf & ((1u << n) - 1u);
    b->bitbuf >>= n;
    b->bitcnt -= n;
    return v;
}

static void bs_align(bs_t *b) {
    int drop = b->bitcnt & 7;
    b->bitbuf >>= drop;
    b->bitcnt -= drop;
}

#define HUFF_MAXBITS 15
#define HUFF_MAXSYM  288

typedef struct {
    u16 count[HUFF_MAXBITS + 1];
    u16 sym[HUFF_MAXSYM];
} huff_t;

static int huff_build(huff_t *h, const u8 *lens, int nsym) {
    u16 offs[HUFF_MAXBITS + 1];
    int i, left = 1;
    memset(h->count, 0, sizeof h->count);
    for (i = 0; i < nsym; i++) {
        if (lens[i] > HUFF_MAXBITS) return -1;
        h->count[lens[i]]++;
    }
    if (h->count[0] == nsym) return 0;
    for (i = 1; i <= HUFF_MAXBITS; i++) {
        left <<= 1;
        left -= h->count[i];
        if (left < 0) return -1;
    }
    offs[1] = 0;
    for (i = 1; i < HUFF_MAXBITS; i++)
        offs[i + 1] = (u16)(offs[i] + h->count[i]);
    for (i = 0; i < nsym; i++)
        if (lens[i]) h->sym[offs[lens[i]]++] = (u16)i;
    return 0;
}

static int huff_decode(bs_t *b, const huff_t *h) {
    int code = 0, first = 0, index = 0, len;
    for (len = 1; len <= HUFF_MAXBITS; len++) {
        code |= (int)bs_bits(b, 1);
        int cnt = h->count[len];
        if (code - cnt < first) return h->sym[index + (code - first)];
        index += cnt;
        first = (first + cnt) << 1;
        code <<= 1;
    }
    return -1;
}

static int inflate_zlib(const u8 *src, size_t srclen, u8 *dst, size_t dstlen) {
    static const u16 len_base[29] = {
        3,4,5,6,7,8,9,10,11,13,15,17,19,23,27,31,35,43,51,59,67,83,99,115,
        131,163,195,227,258
    };
    static const u8 len_ext[29] = {
        0,0,0,0,0,0,0,0,1,1,1,1,2,2,2,2,3,3,3,3,4,4,4,4,5,5,5,5,0
    };
    static const u16 dist_base[30] = {
        1,2,3,4,5,7,9,13,17,25,33,49,65,97,129,193,257,385,513,769,1025,
        1537,2049,3073,4097,6145,8193,12289,16385,24577
    };
    static const u8 dist_ext[30] = {
        0,0,0,0,1,1,2,2,3,3,4,4,5,5,6,6,7,7,8,8,9,9,10,10,11,11,12,12,13,13
    };
    static const u8 order[19] = {
        16,17,18,0,8,7,9,6,10,5,11,4,12,3,13,2,14,1,15
    };
    bs_t bs;
    size_t out = 0;
    int bfinal = 0;
    if (srclen < 6) return -1;
    if ((src[0] & 0x0Fu) != 8u || (((u32)src[0] * 256u + src[1]) % 31u) != 0u)
        return -1;
    if (src[1] & 0x20u) return -1; /* preset dictionary unsupported */
    memset(&bs, 0, sizeof bs);
    bs.data = src + 2;
    bs.size = srclen - 2;

    while (!bfinal) {
        u32 btype;
        bfinal = (int)bs_bits(&bs, 1);
        btype = bs_bits(&bs, 2);
        if (btype == 0u) {
            u32 len, nlen;
            bs_align(&bs);
            if (bs.bitcnt != 0) {
                /* drain buffered bytes back to pos */
                bs.pos -= (size_t)(bs.bitcnt / 8);
                bs.bitcnt = 0;
                bs.bitbuf = 0;
            }
            if (bs.pos + 4 > bs.size) return -1;
            len  = (u32)bs.data[bs.pos] | ((u32)bs.data[bs.pos + 1] << 8);
            nlen = (u32)bs.data[bs.pos + 2] | ((u32)bs.data[bs.pos + 3] << 8);
            bs.pos += 4;
            if ((len ^ 0xFFFFu) != nlen) return -1;
            if (bs.pos + len > bs.size || out + len > dstlen) return -1;
            memcpy(dst + out, bs.data + bs.pos, len);
            bs.pos += len;
            out += len;
        } else if (btype == 1u || btype == 2u) {
            huff_t litlen, dist;
            if (btype == 1u) {
                u8 ll[288], dl[32];
                int i;
                for (i = 0; i <= 143; i++) ll[i] = 8;
                for (i = 144; i <= 255; i++) ll[i] = 9;
                for (i = 256; i <= 279; i++) ll[i] = 7;
                for (i = 280; i <= 287; i++) ll[i] = 8;
                for (i = 0; i < 32; i++) dl[i] = 5;
                if (huff_build(&litlen, ll, 288) || huff_build(&dist, dl, 32))
                    return -1;
            } else {
                int hlit  = (int)bs_bits(&bs, 5) + 257;
                int hdist = (int)bs_bits(&bs, 5) + 1;
                int hclen = (int)bs_bits(&bs, 4) + 4;
                u8 clens[19], lens[320];
                huff_t ch;
                int i;
                if (hlit > 286 || hdist > 30) return -1;
                memset(clens, 0, sizeof clens);
                for (i = 0; i < hclen; i++) clens[order[i]] = (u8)bs_bits(&bs, 3);
                if (huff_build(&ch, clens, 19)) return -1;
                for (i = 0; i < hlit + hdist; ) {
                    int s = huff_decode(&bs, &ch);
                    if (s < 0) return -1;
                    if (s < 16) {
                        lens[i++] = (u8)s;
                    } else {
                        u8 v = 0;
                        int rep = 0;
                        if (s == 16) {
                            if (i == 0) return -1;
                            v = lens[i - 1];
                            rep = 3 + (int)bs_bits(&bs, 2);
                        } else if (s == 17) {
                            rep = 3 + (int)bs_bits(&bs, 3);
                        } else {
                            rep = 11 + (int)bs_bits(&bs, 7);
                        }
                        if (i + rep > hlit + hdist) return -1;
                        while (rep--) lens[i++] = v;
                    }
                }
                if (huff_build(&litlen, lens, hlit)
                    || huff_build(&dist, lens + hlit, hdist))
                    return -1;
            }
            for (;;) {
                int s = huff_decode(&bs, &litlen);
                if (s < 0) return -1;
                if (s < 256) {
                    if (out >= dstlen) return -1;
                    dst[out++] = (u8)s;
                } else if (s == 256) {
                    break;
                } else {
                    int li = s - 257, di;
                    u32 length, distance;
                    if (li < 0 || li >= 29) return -1;
                    length = len_base[li] + bs_bits(&bs, len_ext[li]);
                    di = huff_decode(&bs, &dist);
                    if (di < 0 || di >= 30) return -1;
                    distance = dist_base[di] + bs_bits(&bs, dist_ext[di]);
                    if (distance == 0 || distance > out || out + length > dstlen)
                        return -1;
                    while (length--) {
                        dst[out] = dst[out - distance];
                        out++;
                    }
                }
            }
        } else {
            return -1;
        }
    }
    return out == dstlen ? 0 : -1;
}

static u32 be32(const u8 *p) {
    return ((u32)p[0] << 24) | ((u32)p[1] << 16) | ((u32)p[2] << 8) | p[3];
}

static int paeth(int a, int b, int c) {
    int p = a + b - c;
    int pa = p > a ? p - a : a - p;
    int pb = p > b ? p - b : b - p;
    int pc = p > c ? p - c : c - p;
    if (pa <= pb && pa <= pc) return a;
    return pb <= pc ? b : c;
}

static u8 *load_png(const u8 *buf, size_t len, u32 *out_w, u32 *out_h) {
    static const u8 sig[8] = { 137, 80, 78, 71, 13, 10, 26, 10 };
    u32 w = 0, h = 0;
    u8 bit_depth = 0, color_type = 0, interlace = 0;
    u8 plte[256 * 3], trns[256];
    int has_plte = 0, has_trns = 0;
    u8 *idat = NULL;
    size_t idat_len = 0, idat_cap = 0;
    size_t pos = 8;
    int bpp;
    size_t stride, raw_sz;
    u8 *raw = NULL, *rgba = NULL;

    if (len < 33 || memcmp(buf, sig, 8) != 0) return NULL;
    memset(plte, 0, sizeof plte);
    memset(trns, 255, sizeof trns);

    while (pos + 12 <= len) {
        u32 clen = be32(buf + pos);
        const u8 *ctype = buf + pos + 4;
        const u8 *cdata = buf + pos + 8;
        if (pos + 12 + clen > len) break;
        if (!memcmp(ctype, "IHDR", 4) && clen >= 13) {
            w = be32(cdata);
            h = be32(cdata + 4);
            bit_depth = cdata[8];
            color_type = cdata[9];
            interlace = cdata[12];
        } else if (!memcmp(ctype, "PLTE", 4)) {
            size_t n = clen > sizeof plte ? sizeof plte : clen;
            memcpy(plte, cdata, n);
            has_plte = 1;
        } else if (!memcmp(ctype, "tRNS", 4)) {
            size_t n = clen > sizeof trns ? sizeof trns : clen;
            memcpy(trns, cdata, n);
            has_trns = 1;
        } else if (!memcmp(ctype, "IDAT", 4)) {
            if (idat_len + clen > idat_cap) {
                size_t nc = idat_cap ? idat_cap * 2 : 65536;
                while (nc < idat_len + clen) nc *= 2;
                u8 *nb = (u8 *)realloc(idat, nc);
                if (!nb) { free(idat); return NULL; }
                idat = nb;
                idat_cap = nc;
            }
            memcpy(idat + idat_len, cdata, clen);
            idat_len += clen;
        } else if (!memcmp(ctype, "IEND", 4)) {
            break;
        }
        pos += 12 + clen;
    }

    if (!w || !h || w > 8192u || h > 8192u || bit_depth != 8 || interlace != 0
        || !idat || !idat_len) {
        free(idat);
        return NULL;
    }
    switch (color_type) {
    case 0: bpp = 1; break; /* Grayscale */
    case 2: bpp = 3; break; /* RGB */
    case 3: bpp = 1; if (!has_plte) { free(idat); return NULL; } break; /* Indexed */
    case 4: bpp = 2; break; /* Grayscale + Alpha */
    case 6: bpp = 4; break; /* RGBA */
    default: free(idat); return NULL;
    }
    stride = (size_t)w * (size_t)bpp;
    raw_sz = (stride + 1u) * (size_t)h;
    raw = (u8 *)malloc(raw_sz);
    if (!raw || inflate_zlib(idat, idat_len, raw, raw_sz) != 0) {
        free(idat);
        free(raw);
        return NULL;
    }
    free(idat);

    /* Unfilter scanlines in place */
    for (u32 y = 0; y < h; y++) {
        u8 *row = raw + (size_t)y * (stride + 1u);
        u8 f = row[0];
        u8 *cur = row + 1;
        u8 *prev = y ? (row - (stride + 1u) + 1) : NULL;
        for (size_t x = 0; x < stride; x++) {
            int a = x >= (size_t)bpp ? cur[x - (size_t)bpp] : 0;
            int b = prev ? prev[x] : 0;
            int c = (prev && x >= (size_t)bpp) ? prev[x - (size_t)bpp] : 0;
            switch (f) {
            case 0: break;
            case 1: cur[x] = (u8)(cur[x] + a); break;
            case 2: cur[x] = (u8)(cur[x] + b); break;
            case 3: cur[x] = (u8)(cur[x] + ((a + b) >> 1)); break;
            case 4: cur[x] = (u8)(cur[x] + paeth(a, b, c)); break;
            default: free(raw); return NULL;
            }
        }
    }

    rgba = (u8 *)malloc((size_t)w * h * 4u);
    if (!rgba) { free(raw); return NULL; }
    for (u32 y = 0; y < h; y++) {
        const u8 *src = raw + (size_t)y * (stride + 1u) + 1u;
        u8 *dst = rgba + (size_t)y * w * 4u;
        for (u32 x = 0; x < w; x++) {
            u8 *d = dst + (size_t)x * 4u;
            switch (color_type) {
            case 0: d[0] = d[1] = d[2] = src[x]; d[3] = 255; break;
            case 2: d[0] = src[x*3]; d[1] = src[x*3+1]; d[2] = src[x*3+2]; d[3] = 255; break;
            case 3: {
                u8 idx = src[x];
                d[0] = plte[idx*3]; d[1] = plte[idx*3+1]; d[2] = plte[idx*3+2];
                d[3] = has_trns ? trns[idx] : 255;
                break;
            }
            case 4: d[0] = d[1] = d[2] = src[x*2]; d[3] = src[x*2+1]; break;
            case 6: memcpy(d, src + (size_t)x * 4u, 4); break;
            }
        }
    }
    free(raw);
    *out_w = w;
    *out_h = h;
    return rgba;
}

static u8 *load_tga(const u8 *buf, size_t len, u32 *out_w, u32 *out_h) {
    u32 idlen, itype, w, h, bpp, desc;
    size_t off, row_bytes;
    u8 *rgba;
    if (len < 18) return NULL;
    idlen = buf[0];
    itype = buf[2];
    w = (u32)buf[12] | ((u32)buf[13] << 8);
    h = (u32)buf[14] | ((u32)buf[15] << 8);
    bpp = buf[16];
    desc = buf[17];
    if (itype != 2u || (bpp != 24u && bpp != 32u) || !w || !h || w > 8192u || h > 8192u)
        return NULL;
    off = 18u + idlen;
    row_bytes = (size_t)w * (bpp / 8u);
    if (off + row_bytes * h > len) return NULL;
    rgba = (u8 *)malloc((size_t)w * h * 4u);
    if (!rgba) return NULL;
    for (u32 y = 0; y < h; y++) {
        u32 sy = (desc & 0x20u) ? y : (h - 1u - y);
        const u8 *s = buf + off + (size_t)sy * row_bytes;
        u8 *d = rgba + (size_t)y * w * 4u;
        for (u32 x = 0; x < w; x++) {
            if (bpp == 32u) {
                d[x*4+0] = s[x*4+2];
                d[x*4+1] = s[x*4+1];
                d[x*4+2] = s[x*4+0];
                d[x*4+3] = s[x*4+3];
            } else {
                d[x*4+0] = s[x*3+2];
                d[x*4+1] = s[x*3+1];
                d[x*4+2] = s[x*3+0];
                d[x*4+3] = 255u;
            }
        }
    }
    *out_w = w;
    *out_h = h;
    return rgba;
}

static u8 *load_image_file(const char *path, u32 *out_w, u32 *out_h) {
    FILE *fp = fopen(path, "rb");
    long sz;
    u8 *buf, *rgba;
    if (!fp) return NULL;
    fseek(fp, 0, SEEK_END);
    sz = ftell(fp);
    fseek(fp, 0, SEEK_SET);
    if (sz <= 0 || sz > (64L << 20)) { fclose(fp); return NULL; }
    buf = (u8 *)malloc((size_t)sz);
    if (!buf || fread(buf, 1, (size_t)sz, fp) != (size_t)sz) {
        free(buf);
        fclose(fp);
        return NULL;
    }
    fclose(fp);
    rgba = load_png(buf, (size_t)sz, out_w, out_h);
    if (!rgba) rgba = load_tga(buf, (size_t)sz, out_w, out_h);
    free(buf);
    return rgba;
}

/* =========================================================================
   Mod HD texture registry & runtime hash lookup
   ========================================================================= */

typedef struct {
    u64 hash;
    int priority;
    char *path;
    char *mod_id;
    u8 *rgba;
    u32 w, h;
    int loaded; /* 0 = pending, 1 = ok, -1 = failed */
    u64 hits;
} hdtex_ent;

static hdtex_ent *entries;
static u32 nentries, centries;
static pthread_mutex_t hdtex_mu = PTHREAD_MUTEX_INITIALIZER;
static int dump_mode = -1;

static u64 *dumped_hashes;
static u32 ndumped, cdumped;

static int want_dump(void) {
    if (dump_mode < 0) {
        const char *e = getenv("PS2_HDTEX_DUMP");
        dump_mode = (e && *e && *e != '0') ? 1 : 0;
    }
    return dump_mode;
}

static int parse_hex64(const char *s, u64 *out) {
    u64 v = 0;
    int n = 0;
    if (s[0] == '0' && (s[1] == 'x' || s[1] == 'X')) s += 2;
    while (*s && isxdigit((unsigned char)*s)) {
        u32 d = (u32)(*s <= '9' ? *s - '0' : (tolower((unsigned char)*s) - 'a' + 10));
        v = (v << 4) | d;
        n++;
        s++;
    }
    if (n != 16 || *s != '\0') return -1;
    *out = v;
    return 0;
}

static int register_one(u64 hash, const char *path, int priority, const char *mod_id) {
    for (u32 i = 0; i < nentries; i++) {
        if (entries[i].hash == hash) {
            if (priority >= entries[i].priority) {
                ps2_log("hdtex: %016llX overridden by mod '%s' (priority %d >= %d)",
                        (unsigned long long)hash, mod_id, priority, entries[i].priority);
                free(entries[i].path);
                free(entries[i].mod_id);
                entries[i].path = strdup(path);
                entries[i].mod_id = strdup(mod_id);
                entries[i].priority = priority;
                return 1;
            }
            return 0;
        }
    }
    if (nentries == centries) {
        u32 nc = centries ? centries * 2u : 32u;
        hdtex_ent *ne = (hdtex_ent *)realloc(entries, (size_t)nc * sizeof *ne);
        if (!ne) return 0;
        entries = ne;
        centries = nc;
    }
    {
        hdtex_ent *e = &entries[nentries++];
        memset(e, 0, sizeof *e);
        e->hash = hash;
        e->priority = priority;
        e->path = strdup(path);
        e->mod_id = strdup(mod_id);
    }
    return 1;
}

static char *trim_ws(char *s) {
    char *e;
    while (*s == ' ' || *s == '\t' || *s == '\r' || *s == '\n') s++;
    e = s + strlen(s);
    while (e > s && (e[-1] == ' ' || e[-1] == '\t' || e[-1] == '\r' || e[-1] == '\n'))
        *--e = '\0';
    return s;
}

int ps2_hdtex_load_dir(const char *dir, int priority, const char *mod_id) {
    char mpath[1024];
    FILE *fp;
    DIR *d;
    struct dirent *de;
    int added = 0;

    /* 1. Optional manifest: textures/textures.txt */
    snprintf(mpath, sizeof mpath, "%s/textures.txt", dir);
    fp = fopen(mpath, "r");
    if (fp) {
        char line[1024];
        while (fgets(line, sizeof line, fp)) {
            char *p = line, *eq, *k, *v, *c;
            u64 h;
            char fpath[1024];
            if (!memcmp(p, "\xEF\xBB\xBF", 3)) p += 3;
            c = strchr(p, '#');
            if (c) *c = '\0';
            p = trim_ws(p);
            if (!*p) continue;
            eq = strchr(p, '=');
            if (!eq) continue;
            *eq = '\0';
            k = trim_ws(p);
            v = trim_ws(eq + 1);
            if (!*k || !*v || parse_hex64(k, &h) != 0) continue;
            snprintf(fpath, sizeof fpath, "%s/%s", dir, v);
            added += register_one(h, fpath, priority, mod_id);
        }
        fclose(fp);
    }

    /* 2. Auto-discovered <16-hex-hash>.png / .tga in textures/ */
    d = opendir(dir);
    if (d) {
        while ((de = readdir(d)) != NULL) {
            size_t n = strlen(de->d_name);
            char stem[32], fpath[1024];
            u64 h;
            if (n != 20) continue; /* 16 hex + ".png" / ".tga" */
            if (strcasecmp(de->d_name + 16, ".png") != 0
                && strcasecmp(de->d_name + 16, ".tga") != 0)
                continue;
            memcpy(stem, de->d_name, 16);
            stem[16] = '\0';
            if (parse_hex64(stem, &h) != 0) continue;
            snprintf(fpath, sizeof fpath, "%s/%s", dir, de->d_name);
            added += register_one(h, fpath, priority, mod_id);
        }
        closedir(d);
    }
    if (added > 0)
        ps2_log("hdtex: mod '%s' registered %d HD texture replacement(s) from %s",
                mod_id, added, dir);
    return added;
}

int ps2_hdtex_active(void) {
    return nentries > 0 || want_dump();
}

u64 ps2_hdtex_hash(const u8 *rgba, u32 w, u32 h) {
    u64 h64 = 14695981039346656037ull;
    size_t n = (size_t)w * h * 4u;
    h64 ^= w; h64 *= 1099511628211ull;
    h64 ^= h; h64 *= 1099511628211ull;
    for (size_t i = 0; i < n; i++) {
        h64 ^= rgba[i];
        h64 *= 1099511628211ull;
    }
    return h64;
}

static u64 ps2_hdtex_hash_sub(const u8 *rgba, u32 stride_w, u32 sw, u32 sh) {
    u64 h64 = 14695981039346656037ull;
    h64 ^= sw; h64 *= 1099511628211ull;
    h64 ^= sh; h64 *= 1099511628211ull;
    for (u32 y = 0; y < sh; y++) {
        const u8 *row = rgba + (size_t)y * stride_w * 4u;
        size_t n = (size_t)sw * 4u;
        for (size_t i = 0; i < n; i++) {
            h64 ^= row[i];
            h64 *= 1099511628211ull;
        }
    }
    return h64;
}

static int hdtex_find_locked(u64 hash, u32 w, u32 h,
                             const u8 **out_rgba, u32 *out_w, u32 *out_h) {
    for (u32 i = 0; i < nentries; i++) {
        hdtex_ent *e = &entries[i];
        if (e->hash != hash) continue;
        if (e->loaded == 0) {
            e->rgba = load_image_file(e->path, &e->w, &e->h);
            if (e->rgba) {
                e->loaded = 1;
                ps2_log("hdtex: replaced %016llX (%ux%u -> %ux%u) from %s [%s]",
                        (unsigned long long)hash, w, h, e->w, e->h, e->path, e->mod_id);
            } else {
                e->loaded = -1;
                ps2_log("hdtex: failed to load %s for %016llX",
                        e->path, (unsigned long long)hash);
            }
        }
        if (e->loaded == 1) {
            e->hits++;
            *out_rgba = e->rgba;
            *out_w = e->w;
            *out_h = e->h;
            return 1;
        }
        break;
    }
    return 0;
}

int ps2_hdtex_lookup(const u8 *rgba, u32 w, u32 h,
                     const u8 **out_rgba, u32 *out_w, u32 *out_h) {
    u64 hash;
    int hit;
    if (!ps2_hdtex_active() || !rgba || !w || !h) return 0;
    hash = ps2_hdtex_hash(rgba, w, h);

    if (want_dump()) {
        pthread_mutex_lock(&hdtex_mu);
        int seen = 0;
        for (u32 i = 0; i < ndumped; i++)
            if (dumped_hashes[i] == hash) { seen = 1; break; }
        if (!seen) {
            if (ndumped == cdumped) {
                u32 nc = cdumped ? cdumped * 2u : 256u;
                u64 *nb = (u64 *)realloc(dumped_hashes, (size_t)nc * sizeof *nb);
                if (nb) { dumped_hashes = nb; cdumped = nc; }
            }
            if (ndumped < cdumped) dumped_hashes[ndumped++] = hash;
            ps2_log("hdtex-dump: %016llX  %ux%u", (unsigned long long)hash, w, h);
        }
        pthread_mutex_unlock(&hdtex_mu);
    }

    if (!nentries) return 0;

    pthread_mutex_lock(&hdtex_mu);
    hit = hdtex_find_locked(hash, w, h, out_rgba, out_w, out_h);
    if (!hit && w == 64u && h == 64u) {
        /* AC5 aircraft HUD damage silhouettes (planetex.bin) are 48x48 uploaded
           into a 64x64 GS texture slot whose right/bottom margin is unused. */
        u64 sub_hash = ps2_hdtex_hash_sub(rgba, 64u, 48u, 48u);
        hit = hdtex_find_locked(sub_hash, w, h, out_rgba, out_w, out_h);
    }
    pthread_mutex_unlock(&hdtex_mu);
    return hit;
}

void ps2_hdtex_report(void) {
    u32 loaded = 0;
    u64 hits = 0;
    if (!nentries) return;
    for (u32 i = 0; i < nentries; i++) {
        if (entries[i].loaded == 1) loaded++;
        hits += entries[i].hits;
    }
    ps2_log("hdtex: %u replacement(s) registered, %u loaded, %llu texture bind(s) upgraded",
            nentries, loaded, (unsigned long long)hits);
}
