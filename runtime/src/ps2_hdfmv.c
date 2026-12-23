#include "ps2_hdfmv.h"
#include "ps2_vfs.h"
#include "ps2_region.h"

#include <ctype.h>
#include <dirent.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef _WIN32
#define COBJMACROS
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <mfapi.h>
#include <mfidl.h>
#include <mfreadwrite.h>
#endif

/* Exact 66-movie JP/CN mapping verified from PS4 CUSA13351 eboot.bin & CN ISO:
   - /SMV/MOVIE_NJ.PAC : 3 entries  (0..2)
   - /SMV/MOVIE.PAC    : 31 entries (0..30)
   - /SMV/BRIEF.PAC    : 32 entries (0..31) */
enum { PAC_MOVIE_NJ = 0, PAC_MOVIE = 1, PAC_BRIEF = 2, PAC_COUNT = 3 };

static const char *const pac_vfs_paths[PAC_COUNT] = {
    "SMV/MOVIE_NJ.PAC",
    "SMV/MOVIE.PAC",
    "SMV/BRIEF.PAC",
};

static const char *const names_movie_nj[3] = {
    "op_j.mp4", "v00_j.mp4", "v18_j.mp4"
};

static const char *const names_movie[31] = {
    "r06.mp4",   "r07.mp4",   "r13.mp4",   "r18.mp4",   "r19.mp4",
    "r26.mp4",   "r27a1.mp4", "r27a2.mp4", "r27a6.mp4", "r27a7.mp4",
    "r27b.mp4",  "v01.mp4",   "v02.mp4",   "v03.mp4",   "v04.mp4",
    "v05.mp4",   "v06a1.mp4", "v06a2.mp4", "v07.mp4",   "v08.mp4",
    "v09.mp4",   "v10.mp4",   "v11.mp4",   "v12.mp4",   "v13a1.mp4",
    "v13a2.mp4", "v13a3.mp4", "v14.mp4",   "v15.mp4",   "v16.mp4",
    "v17.mp4"
};

static const char *const names_brief[32] = {
    "b01.mp4",   "b02.mp4",   "b05.mp4",   "b06.mp4",   "b06_2.mp4",
    "b07.mp4",   "b07_2.mp4", "b08.mp4",   "b09.mp4",   "b09_2.mp4",
    "b10.mp4",   "b11a.mp4",  "b11b.mp4",  "b12a.mp4",  "b12b.mp4",
    "b13.mp4",   "b13_2.mp4", "b14.mp4",   "b15.mp4",   "b16a.mp4",
    "b16b.mp4",  "b17.mp4",   "b18.mp4",   "b20.mp4",   "b21.mp4",
    "b22.mp4",   "b23.mp4",   "b24.mp4",   "b25.mp4",   "b26.mp4",
    "b27a.mp4",  "b27b.mp4"
};

#define HDFMV_MAX_MOVIES 66

typedef struct {
    int pac;
    u32 idx;
    const char *canonical;
    u32 start_lba;
    u32 end_lba;
    int priority;
    char *mp4_path;
    char mod_id[64];
} hdfmv_entry;

static hdfmv_entry catalog[HDFMV_MAX_MOVIES];
static int catalog_inited;
static int lba_indexed;
static int pac_spans_indexed;
static struct { u32 lo, hi; int is_story; } pac_spans[5];
static int pac_span_count;
static volatile int last_movie_story;
static volatile u32 ipu_csc_seq;
static u32 n_registered;
static u64 stat_played, stat_frames_served;

static void index_pac_spans_once(void) {
    static const struct { const char *path; int is_story; } known[] = {
        { "SMV/MOVIE_NJ.PAC", 1 },
        { "SMV/MOVIE_NU.PAC", 1 },
        { "SMV/MOVIE_EU.PAC", 1 },
        { "SMV/MOVIE.PAC",    1 },
        { "SMV/BRIEF.PAC",    0 },
    };
    if (pac_spans_indexed || !ps2_vfs_ready()) return;
    pac_spans_indexed = 1;
    pac_span_count = 0;
    for (unsigned i = 0; i < sizeof(known) / sizeof(known[0]); i++) {
        const ps2_disc_file *f = ps2_vfs_find(known[i].path);
        if (!f || !f->size) continue;
        pac_spans[pac_span_count].lo = f->lsn;
        pac_spans[pac_span_count].hi = f->lsn + ((f->size + 2047u) / 2048u);
        pac_spans[pac_span_count].is_story = known[i].is_story;
        pac_span_count++;
    }
}

static void track_movie_pac_read(u32 lsn) {
    if (!pac_spans_indexed) index_pac_spans_once();
    for (int i = 0; i < pac_span_count; i++) {
        if (lsn >= pac_spans[i].lo && lsn < pac_spans[i].hi) {
            __atomic_store_n(&last_movie_story, pac_spans[i].is_story, __ATOMIC_RELEASE);
            return;
        }
    }
}

int ps2_hdfmv_last_movie_is_story(void) {
    return __atomic_load_n(&last_movie_story, __ATOMIC_ACQUIRE);
}

u32 ps2_hdfmv_csc_seq(void) {
    return __atomic_load_n(&ipu_csc_seq, __ATOMIC_ACQUIRE);
}

static int strcasecmp_ascii(const char *a, const char *b) {
    while (*a && *b) {
        int ca = tolower((unsigned char)*a++);
        int cb = tolower((unsigned char)*b++);
        if (ca != cb) return ca - cb;
    }
    return tolower((unsigned char)*a) - tolower((unsigned char)*b);
}

static void catalog_init_once(void) {
    u32 k = 0;
    if (catalog_inited) return;
    catalog_inited = 1;
    for (u32 i = 0; i < 3; i++) {
        catalog[k].pac = PAC_MOVIE_NJ;
        catalog[k].idx = i;
        catalog[k].canonical = names_movie_nj[i];
        k++;
    }
    for (u32 i = 0; i < 31; i++) {
        catalog[k].pac = PAC_MOVIE;
        catalog[k].idx = i;
        catalog[k].canonical = names_movie[i];
        k++;
    }
    for (u32 i = 0; i < 32; i++) {
        catalog[k].pac = PAC_BRIEF;
        catalog[k].idx = i;
        catalog[k].canonical = names_brief[i];
        k++;
    }
}

static int register_movie(int slot, const char *full_path, int priority,
                          const char *mod_id) {
    hdfmv_entry *e = &catalog[slot];
    if (e->mp4_path && e->priority > priority) return 0;
    if (!e->mp4_path) n_registered++;
    else free(e->mp4_path);
    e->mp4_path = strdup(full_path);
    e->priority = priority;
    snprintf(e->mod_id, sizeof e->mod_id, "%s", mod_id ? mod_id : "mod");
    return e->mp4_path != NULL;
}

int ps2_hdfmv_load_dir(const char *dir, int priority, const char *mod_id) {
    DIR *d;
    struct dirent *de;
    int count = 0;
    if (!dir || !*dir) return 0;
    catalog_init_once();
    d = opendir(dir);
    if (!d) return 0;
    while ((de = readdir(d)) != NULL) {
        size_t len = strlen(de->d_name);
        if (len < 5) continue;
        if (strcasecmp_ascii(de->d_name + len - 4, ".mp4") != 0) continue;
        for (int k = 0; k < HDFMV_MAX_MOVIES; k++) {
            if (strcasecmp_ascii(de->d_name, catalog[k].canonical) == 0) {
                char full[1024];
                int n = snprintf(full, sizeof full, "%s/%s", dir, de->d_name);
                if (n > 0 && (size_t)n < sizeof full) {
                    if (register_movie(k, full, priority, mod_id)) count++;
                }
                break;
            }
        }
    }
    closedir(d);
    if (count > 0)
        ps2_log("hdfmv: mod '%s' registered %d HD movie replacement(s) from %s",
                mod_id ? mod_id : "mod", count, dir);
    return count;
}

int ps2_hdfmv_available(void) {
    return n_registered > 0;
}

static void index_disc_lbas_once(void) {
    u8 hdr[2048];
    if (lba_indexed || !ps2_vfs_ready()) return;
    catalog_init_once();
    lba_indexed = 1;
    for (int p = 0; p < PAC_COUNT; p++) {
        const ps2_disc_file *f = ps2_vfs_find(pac_vfs_paths[p]);
        u32 n;
        if (!f || f->size < 2048u) continue;
        if (ps2_vfs_read(f, 0, sizeof hdr, hdr) < 16) continue;
        n = (u32)hdr[0] | ((u32)hdr[1] << 8) | ((u32)hdr[2] << 16) | ((u32)hdr[3] << 24);
        if (n == 0 || n > 64u) continue;
        for (int k = 0; k < HDFMV_MAX_MOVIES; k++) {
            u32 idx, off, next_off;
            if (catalog[k].pac != p) continue;
            idx = catalog[k].idx;
            if (idx >= n) continue;
            off = (u32)hdr[4 + 4 * idx]
                | ((u32)hdr[5 + 4 * idx] << 8)
                | ((u32)hdr[6 + 4 * idx] << 16)
                | ((u32)hdr[7 + 4 * idx] << 24);
            if (idx + 1u < n) {
                next_off = (u32)hdr[4 + 4 * (idx + 1u)]
                         | ((u32)hdr[5 + 4 * (idx + 1u)] << 8)
                         | ((u32)hdr[6 + 4 * (idx + 1u)] << 16)
                         | ((u32)hdr[7 + 4 * (idx + 1u)] << 24);
            } else {
                next_off = f->size;
            }
            catalog[k].start_lba = f->lsn + (off / 2048u);
            catalog[k].end_lba   = f->lsn + ((next_off + 2047u) / 2048u);
        }
    }
}

#ifdef _WIN32

#define HDFMV_RING 4

typedef struct {
    u8  *bgra;
    s64  frame_idx;
    u32  w, h;
} hdfmv_slot;

static pthread_mutex_t fmv_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t  fmv_cv = PTHREAD_COND_INITIALIZER;
static pthread_t       dec_thread;
static int             dec_thread_started;
static int             dec_quit;

/* Shared playback state protected by fmv_mu */
static char req_path[1024];
static char req_name[64];
static u32  req_seq;           /* incremented on each new movie open/restart */
static u32  dec_seq;           /* last req_seq picked up by decoder thread */
static int  req_close;         /* 1 when renderer wants decoder closed */
static int  playing;           /* 1 while a movie is active */
static s64  target_frame;      /* -1 before first CSC, 0..N after CSCs */
static u32  idle_frames;       /* consecutive frames without movie strips */
static u32  cur_gen;           /* monotonic uploaded-frame generation */
static s64  last_served_idx;
static int  eos_reached;

static hdfmv_slot ring[HDFMV_RING];
static u32        ring_w, ring_h;

static void ring_free_locked(void) {
    for (int i = 0; i < HDFMV_RING; i++) {
        free(ring[i].bgra);
        ring[i].bgra = NULL;
        ring[i].frame_idx = -1;
        ring[i].w = ring[i].h = 0;
    }
    ring_w = ring_h = 0;
}

static int ring_alloc_locked(u32 w, u32 h) {
    size_t bytes = (size_t)w * h * 4u;
    if (ring_w == w && ring_h == h && ring[0].bgra) {
        for (int i = 0; i < HDFMV_RING; i++) ring[i].frame_idx = -1;
        return 0;
    }
    ring_free_locked();
    for (int i = 0; i < HDFMV_RING; i++) {
        ring[i].bgra = (u8 *)malloc(bytes);
        if (!ring[i].bgra) { ring_free_locked(); return -1; }
        ring[i].frame_idx = -1;
        ring[i].w = w;
        ring[i].h = h;
    }
    ring_w = w;
    ring_h = h;
    return 0;
}

static IMFSourceReader *mf_open_reader(const char *utf8_path, u32 *out_w,
                                       u32 *out_h, s32 *out_stride) {
    wchar_t wpath[1024];
    IMFAttributes *attr = NULL;
    IMFSourceReader *reader = NULL;
    IMFMediaType *mt = NULL, *cur = NULL;
    HRESULT hr;
    UINT64 sz = 0;
    UINT32 stride = 0;

    if (MultiByteToWideChar(CP_UTF8, 0, utf8_path, -1, wpath, 1024) <= 0)
        return NULL;

    hr = MFCreateAttributes(&attr, 2);
    if (FAILED(hr)) return NULL;
    IMFAttributes_SetUINT32(attr, &MF_SOURCE_READER_ENABLE_VIDEO_PROCESSING, TRUE);
    IMFAttributes_SetUINT32(attr, &MF_READWRITE_ENABLE_HARDWARE_TRANSFORMS, TRUE);

    hr = MFCreateSourceReaderFromURL(wpath, attr, &reader);
    IMFAttributes_Release(attr);
    if (FAILED(hr) || !reader) return NULL;

    hr = MFCreateMediaType(&mt);
    if (FAILED(hr)) { IMFSourceReader_Release(reader); return NULL; }
    IMFMediaType_SetGUID(mt, &MF_MT_MAJOR_TYPE, &MFMediaType_Video);
    IMFMediaType_SetGUID(mt, &MF_MT_SUBTYPE, &MFVideoFormat_RGB32);
    hr = IMFSourceReader_SetCurrentMediaType(
        reader, (DWORD)MF_SOURCE_READER_FIRST_VIDEO_STREAM, NULL, mt);
    IMFMediaType_Release(mt);
    if (FAILED(hr)) { IMFSourceReader_Release(reader); return NULL; }

    hr = IMFSourceReader_GetCurrentMediaType(
        reader, (DWORD)MF_SOURCE_READER_FIRST_VIDEO_STREAM, &cur);
    if (FAILED(hr) || !cur) { IMFSourceReader_Release(reader); return NULL; }
    IMFMediaType_GetUINT64(cur, &MF_MT_FRAME_SIZE, &sz);
    *out_w = (u32)(sz >> 32);
    *out_h = (u32)(sz & 0xFFFFFFFFu);
    stride = (*out_w) * 4u;
    IMFMediaType_GetUINT32(cur, &MF_MT_DEFAULT_STRIDE, &stride);
    *out_stride = (s32)stride;
    IMFMediaType_Release(cur);
    if (!*out_w || !*out_h || *out_w > 4096u || *out_h > 4096u) {
        IMFSourceReader_Release(reader);
        return NULL;
    }
    return reader;
}

static void *decoder_main(void *arg) {
    IMFSourceReader *reader = NULL;
    u32 w = 0, h = 0;
    s32 stride = 0;
    s64 decoded = 0;
    u32 local_seq = 0;
    u8 *tmp_buf = NULL;
    size_t tmp_cap = 0;
    (void)arg;

    CoInitializeEx(NULL, COINIT_MULTITHREADED);
    MFStartup(MF_VERSION, MFSTARTUP_NOSOCKET);

    for (;;) {
        char open_path[1024];
        char open_name[64];
        int do_open = 0, do_close = 0, do_decode = 0;

        pthread_mutex_lock(&fmv_mu);
        for (;;) {
            if (dec_quit) {
                pthread_mutex_unlock(&fmv_mu);
                goto exit_thread;
            }
            if (req_close) {
                do_close = 1;
                req_close = 0;
                break;
            }
            if (req_seq != local_seq && req_path[0]) {
                do_open = 1;
                local_seq = req_seq;
                snprintf(open_path, sizeof open_path, "%s", req_path);
                snprintf(open_name, sizeof open_name, "%s", req_name);
                break;
            }
            if (reader && !eos_reached) {
                s64 want = target_frame < 0 ? 0 : target_frame;
                if (decoded < want + HDFMV_RING - 1) {
                    do_decode = 1;
                    break;
                }
            }
            pthread_cond_wait(&fmv_cv, &fmv_mu);
        }
        pthread_mutex_unlock(&fmv_mu);

        if (do_close) {
            if (reader) { IMFSourceReader_Release(reader); reader = NULL; }
            pthread_mutex_lock(&fmv_mu);
            ring_free_locked();
            playing = 0;
            eos_reached = 0;
            dec_seq = local_seq;
            pthread_mutex_unlock(&fmv_mu);
            continue;
        }

        if (do_open) {
            if (reader) { IMFSourceReader_Release(reader); reader = NULL; }
            decoded = 0;
            reader = mf_open_reader(open_path, &w, &h, &stride);
            pthread_mutex_lock(&fmv_mu);
            dec_seq = local_seq;
            if (reader && ring_alloc_locked(w, h) == 0) {
                size_t need = (size_t)w * h * 4u;
                if (need > tmp_cap) {
                    u8 *nb = (u8 *)realloc(tmp_buf, need);
                    if (nb) { tmp_buf = nb; tmp_cap = need; }
                }
                playing = 1;
                eos_reached = 0;
                stat_played++;
                ps2_log("hdfmv: playing %s (%ux%u) from %s", open_name, w, h, open_path);
            } else {
                if (reader) { IMFSourceReader_Release(reader); reader = NULL; }
                playing = 0;
                ps2_log("hdfmv: failed to open %s via Media Foundation; falling back to PS2 IPU",
                        open_path);
            }
            pthread_cond_broadcast(&fmv_cv);
            pthread_mutex_unlock(&fmv_mu);
            continue;
        }

        if (do_decode && reader && tmp_buf) {
            DWORD sidx = 0, flags = 0;
            LONGLONG ts = 0;
            IMFSample *sample = NULL;
            HRESULT hr = IMFSourceReader_ReadSample(
                reader, (DWORD)MF_SOURCE_READER_FIRST_VIDEO_STREAM, 0,
                &sidx, &flags, &ts, &sample);
            if (FAILED(hr) || (flags & MF_SOURCE_READERF_ENDOFSTREAM)) {
                if (sample) IMFSample_Release(sample);
                pthread_mutex_lock(&fmv_mu);
                eos_reached = 1;
                pthread_cond_broadcast(&fmv_cv);
                pthread_mutex_unlock(&fmv_mu);
                continue;
            }
            if (!sample) continue;
            {
                IMFMediaBuffer *buf = NULL;
                int ok = 0;
                if (SUCCEEDED(IMFSample_ConvertToContiguousBuffer(sample, &buf)) && buf) {
                    BYTE *px = NULL;
                    DWORD maxl = 0, curl = 0;
                    if (SUCCEEDED(IMFMediaBuffer_Lock(buf, &px, &maxl, &curl)) && px) {
                        size_t row_bytes = (size_t)w * 4u;
                        if (stride == (s32)row_bytes && (size_t)curl >= row_bytes * h) {
                            memcpy(tmp_buf, px, row_bytes * h);
                            ok = 1;
                        } else if (stride > 0 && (size_t)curl >= (size_t)stride * h) {
                            for (u32 y = 0; y < h; y++)
                                memcpy(tmp_buf + (size_t)y * row_bytes,
                                       px + (size_t)y * (size_t)stride, row_bytes);
                            ok = 1;
                        } else if (stride < 0 && (size_t)curl >= (size_t)(-stride) * h) {
                            size_t abs_s = (size_t)(-stride);
                            for (u32 y = 0; y < h; y++)
                                memcpy(tmp_buf + (size_t)y * row_bytes,
                                       px + (size_t)(h - 1u - y) * abs_s, row_bytes);
                            ok = 1;
                        }
                        IMFMediaBuffer_Unlock(buf);
                    }
                    IMFMediaBuffer_Release(buf);
                }
                IMFSample_Release(sample);
                if (ok) {
                    pthread_mutex_lock(&fmv_mu);
                    if (req_seq == local_seq && !req_close && ring[0].bgra
                        && ring_w == w && ring_h == h) {
                        int slot = (int)(decoded % HDFMV_RING);
                        memcpy(ring[slot].bgra, tmp_buf, (size_t)w * h * 4u);
                        ring[slot].frame_idx = decoded;
                        ring[slot].w = w;
                        ring[slot].h = h;
                        decoded++;
                        pthread_cond_broadcast(&fmv_cv);
                    }
                    pthread_mutex_unlock(&fmv_mu);
                }
            }
        }
    }

exit_thread:
    if (reader) IMFSourceReader_Release(reader);
    free(tmp_buf);
    pthread_mutex_lock(&fmv_mu);
    ring_free_locked();
    playing = 0;
    pthread_mutex_unlock(&fmv_mu);
    MFShutdown();
    CoUninitialize();
    return NULL;
}

static void ensure_decoder_thread(void) {
    if (dec_thread_started) return;
    dec_thread_started = 1;
    dec_quit = 0;
    if (pthread_create(&dec_thread, NULL, decoder_main, NULL) != 0)
        dec_thread_started = 0;
}

void ps2_hdfmv_on_cd_read(u32 lsn, u32 sectors) {
    (void)sectors;
    track_movie_pac_read(lsn);
    if (!n_registered) return;
    if (!lba_indexed) index_disc_lbas_once();
    for (int k = 0; k < HDFMV_MAX_MOVIES; k++) {
        if (!catalog[k].start_lba) continue;
        if (lsn == catalog[k].start_lba) {
            pthread_mutex_lock(&fmv_mu);
            if (!catalog[k].mp4_path) {
                /* Unmodded movie started: close any lingering HD decoder */
                if (playing || req_seq != dec_seq) {
                    req_close = 1;
                    playing = 0;
                    target_frame = -1;
                    pthread_cond_broadcast(&fmv_cv);
                }
                pthread_mutex_unlock(&fmv_mu);
                return;
            }
            /* Avoid redundant re-open if the game probes the first sector twice
               before any CSC frame has been decoded for this movie. */
            if ((playing || req_seq != dec_seq) && !eos_reached && target_frame < 0
                && strcmp(req_path, catalog[k].mp4_path) == 0) {
                idle_frames = 0;
                pthread_mutex_unlock(&fmv_mu);
                return;
            }
            ensure_decoder_thread();
            snprintf(req_path, sizeof req_path, "%s", catalog[k].mp4_path);
            snprintf(req_name, sizeof req_name, "%s", catalog[k].canonical);
            req_close = 0;
            req_seq++;
            target_frame = -1;
            last_served_idx = -1;
            idle_frames = 0;
            eos_reached = 0;
            pthread_cond_broadcast(&fmv_cv);
            pthread_mutex_unlock(&fmv_mu);
            return;
        }
    }
}

void ps2_hdfmv_on_csc(u32 mbc) {
    if (mbc < 256u) return;
    __atomic_fetch_add(&ipu_csc_seq, 1u, __ATOMIC_RELEASE);
    if (!n_registered) return;
    pthread_mutex_lock(&fmv_mu);
    if (playing || req_seq != dec_seq) {
        target_frame++;
        idle_frames = 0;
        pthread_cond_broadcast(&fmv_cv);
    }
    pthread_mutex_unlock(&fmv_mu);
}

void ps2_hdfmv_frame_tick(int saw_movie_strips) {
    if (!n_registered) return;
    pthread_mutex_lock(&fmv_mu);
    if (saw_movie_strips) {
        idle_frames = 0;
    } else if (playing) {
        idle_frames++;
        if (idle_frames > 60u) {
            req_close = 1;
            playing = 0;
            target_frame = -1;
            pthread_cond_broadcast(&fmv_cv);
        }
    }
    pthread_mutex_unlock(&fmv_mu);
}

int ps2_hdfmv_acquire_frame(const u8 **out_bgra, u32 *out_w, u32 *out_h,
                            u32 *out_gen) {
    s64 want;
    int best = -1;
    s64 best_idx = -1;
    if (!n_registered) return 0;

    pthread_mutex_lock(&fmv_mu);
    if (!playing && req_seq == dec_seq) {
        pthread_mutex_unlock(&fmv_mu);
        return 0;
    }
    want = target_frame < 0 ? 0 : target_frame;

    /* Wait briefly (up to ~20 ms) if the requested frame is still being decoded
       so playback stays strictly frame-locked on the very first frame. */
    for (int tries = 0; tries < 20; tries++) {
        best = -1;
        best_idx = -1;
        for (int i = 0; i < HDFMV_RING; i++) {
            if (!ring[i].bgra || ring[i].frame_idx < 0) continue;
            if (ring[i].frame_idx == want) { best = i; best_idx = want; break; }
            if (ring[i].frame_idx <= want && ring[i].frame_idx > best_idx) {
                best = i;
                best_idx = ring[i].frame_idx;
            }
        }
        if (best >= 0 && best_idx == want) break;
        if (eos_reached) break;
        if (!playing && req_seq == dec_seq) {
            pthread_mutex_unlock(&fmv_mu);
            return 0;
        }
        pthread_mutex_unlock(&fmv_mu);
        Sleep(1);
        pthread_mutex_lock(&fmv_mu);
    }

    if (best < 0 || !ring[best].bgra) {
        pthread_mutex_unlock(&fmv_mu);
        return 0;
    }
    if (best_idx != last_served_idx) {
        last_served_idx = best_idx;
        cur_gen++;
        stat_frames_served++;
    }
    *out_bgra = ring[best].bgra;
    *out_w    = ring[best].w;
    *out_h    = ring[best].h;
    *out_gen  = cur_gen;
    /* Keep fmv_mu locked until ps2_hdfmv_release_frame()! */
    return 1;
}

void ps2_hdfmv_release_frame(void) {
    pthread_mutex_unlock(&fmv_mu);
}

void ps2_hdfmv_shutdown(void) {
    if (dec_thread_started) {
        pthread_mutex_lock(&fmv_mu);
        dec_quit = 1;
        pthread_cond_broadcast(&fmv_cv);
        pthread_mutex_unlock(&fmv_mu);
        pthread_join(dec_thread, NULL);
        dec_thread_started = 0;
    }
    if (n_registered || stat_played) {
        ps2_log("hdfmv: %u movie replacement(s) registered, %llu playback(s), "
                "%llu HD frame(s) displayed",
                n_registered,
                (unsigned long long)stat_played,
                (unsigned long long)stat_frames_served);
    }
}

#else

void ps2_hdfmv_on_cd_read(u32 lsn, u32 sectors) {
    (void)sectors;
    track_movie_pac_read(lsn);
}
void ps2_hdfmv_on_csc(u32 mbc) {
    if (mbc >= 256u) __atomic_fetch_add(&ipu_csc_seq, 1u, __ATOMIC_RELEASE);
}
void ps2_hdfmv_frame_tick(int saw_movie_strips) { (void)saw_movie_strips; }
int  ps2_hdfmv_acquire_frame(const u8 **out_bgra, u32 *out_w, u32 *out_h,
                             u32 *out_gen) {
    (void)out_bgra; (void)out_w; (void)out_h; (void)out_gen;
    return 0;
}
void ps2_hdfmv_release_frame(void) {}
void ps2_hdfmv_shutdown(void) {}

#endif
