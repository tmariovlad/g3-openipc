/*
 * Fake libduml_hal / libduml_vcodec for host tests of video_out.c.
 *
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */
#define _GNU_SOURCE
#include <dlfcn.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

extern void *__real_dlopen(const char *, int);
extern void *__real_dlsym(void *, const char *);
extern char *__real_dlerror(void);

#define FAKE_STRM_DESC_SZ 0x1c8u
#define FAKE_STRM_MEM     0x20u
#define FAKE_STRM_LEN     0x40u
#define FAKE_STRM_PTS     0x1c0u
#define FAKE_STRM_W       0x30u
#define FAKE_STRM_H       0x34u

#define FAKE_FRM_DESC_SZ  0x330u
#define FAKE_FRM_MEM      0x20u
#define FAKE_FRM_VALID_A  0x50u
#define FAKE_FRM_VALID_B  0x6cu
#define FAKE_FRM_PTS      0x30u
#define FAKE_FRM_STRIDE   0x40u
#define FAKE_FRM_H        0x3cu

#define FAKE_U32(p, o) (*(uint32_t *)((uint8_t *)(p) + (o)))
#define FAKE_U64(p, o) (*(uint64_t *)((uint8_t *)(p) + (o)))
#define FAKE_PTR(p, o) (*(void **)((uint8_t *)(p) + (o)))

#define FAKE_SUBMIT_MAX 4
#define FAKE_SUBMIT_BUF 4096u

typedef struct {
    uint8_t data[FAKE_SUBMIT_BUF];
    size_t len;
    uint32_t codec;
} fake_submit_t;

/* panel_out.c k_timing words */
enum { T_KHZ = 0, T_W, T_HSYNC, T_HSYNC_END, T_H, T_SKEW, T_ROWS, T_VSYNC, T_VSYNC_END, T_V, T_WORDS = 13 };

typedef struct fake_mem fake_mem;

struct fake_vdec {
    void *strm_empty_cb;
    void *frame_full_cb;
    void *error_cb;
    void *user;
    void **frames;
    void **strms;
    uint32_t nframes;
    uint32_t nstrm;
    uint32_t frame_rr;
    uint32_t codec;
    int stride;
    int height;
};

struct fake_disp {
    int (*pop_cb)(void *, int8_t, void *, void *);
    void *pop_user;
    void *shown;
};

typedef struct {
    int ready;
    struct fake_mem *mem;
} fake_map_arg;

static struct {
    struct fake_vdec vdec[8];
    unsigned vdec_n;
    struct fake_disp disp;
    int plane;
    int ion_started;
    fake_submit_t submit[FAKE_SUBMIT_MAX];
    unsigned submit_n;
    unsigned submit_delay_us;
    int stalled;
} G;

struct fake_mem {
    uint8_t *va;
    size_t size;
};

static struct fake_vdec *find_vdec(void *h)
{
    for (unsigned i = 0; i < G.vdec_n; i++) {
        if (&G.vdec[i] == h) {
            return &G.vdec[i];
        }
    }
    return NULL;
}

static int fake_initialize(void *tbl)
{
    (void)tbl;
    return 0;
}

static int fake_device_open(const char *name, void *cfg, void **h)
{
    if (!name || !h) {
        return -1;
    }
    if (strcmp(name, "/dev/ion0") == 0) {
        static int ion;
        *h = &ion;
        return 0;
    }
    if (strcmp(name, "/dev/dji_display") == 0) {
        static char disp_h;
        memset(&G.disp, 0, sizeof G.disp);
        *h = &disp_h;
        return 0;
    }
    if (strncmp(name, "/dev/vdec", 9) == 0) {
        if (G.vdec_n >= sizeof G.vdec / sizeof G.vdec[0]) {
            return -1;
        }
        struct fake_vdec *d = &G.vdec[G.vdec_n++];
        memset(d, 0, sizeof *d);
        if (cfg) {
            d->codec = FAKE_U32(cfg, 0);
            memcpy(&d->strm_empty_cb, (uint8_t *)cfg + 8, sizeof(void *));
            memcpy(&d->frame_full_cb, (uint8_t *)cfg + 24, sizeof(void *));
            memcpy(&d->error_cb, (uint8_t *)cfg + 32, sizeof(void *));
            memcpy(&d->user, (uint8_t *)cfg + 40, sizeof(void *));
        }
        *h = d;
        return 0;
    }
    return -1;
}

static int fake_device_start(void *h, void *cfg)
{
    (void)cfg;
    struct fake_vdec *d = find_vdec(h);
    if (!d) {
        if (cfg) {
            G.ion_started = 1;
        }
        return 0;
    }
    if (cfg) {
        typedef struct {
            void **frames;
            void **strms;
            uint32_t nframes;
            uint32_t nstrm;
        } pool_t;
        pool_t *pool = *(pool_t **)((uint8_t *)cfg + 16);
        if (pool) {
            d->frames = pool->frames;
            d->strms = pool->strms;
            d->nframes = pool->nframes;
            d->nstrm = pool->nstrm;
        }
    }
    if (d->nframes && d->frames[0]) {
        void *f = d->frames[0];
        d->stride = (int)FAKE_U32(f, FAKE_FRM_STRIDE);
        d->height = (int)FAKE_U32(f, FAKE_FRM_H);
    }
    return 0;
}

static int fake_device_stop(void *h, void *cfg)
{
    (void)h;
    (void)cfg;
    return 0;
}

static int fake_device_close(void *h)
{
    (void)h;
    return 0;
}

static int fake_mem_alloc(void *ion, void **mem, uint32_t size, uint32_t align, uint32_t a5, uint32_t a6)
{
    (void)ion;
    (void)align;
    (void)a5;
    (void)a6;
    fake_mem *m = calloc(1, sizeof *m);
    if (!m) {
        return -1;
    }
    m->va = calloc(1, size);
    if (!m->va) {
        free(m);
        return -1;
    }
    m->size = size;
    *mem = m;
    return 0;
}

static int fake_mem_map(void *mem, void **va)
{
    fake_mem *m = mem;
    if (!m || !va) {
        return -1;
    }
    *va = m->va;
    return 0;
}

static int fake_mem_free(void *mem)
{
    fake_mem *m = mem;
    if (!m) {
        return 0;
    }
    free(m->va);
    free(m);
    return 0;
}

static int fake_decstrm(void *vdec, void *req)
{
    struct fake_vdec *d = find_vdec(vdec);
    if (!d || !req) {
        return -1;
    }
    void **pair = req;
    void *fb = pair[0];
    void *strm = pair[1];
    if (fb) {
        if (d->strm_empty_cb) {
            typedef int (*cb_t)(void *, void *);
            cb_t cb;
            memcpy(&cb, &d->strm_empty_cb, sizeof cb);
            (void)cb(d->user, fb);
        }
        return 0;
    }
    if (!strm || !d->nframes) {
        return -1;
    }
    if (G.submit_delay_us > 0u) {
        usleep(G.submit_delay_us);
    }
    if (G.stalled) {
        return 0; /* taken, and never given back */
    }
    const uint32_t slen = FAKE_U32(strm, FAKE_STRM_LEN);
    fake_mem *smem = FAKE_PTR(strm, FAKE_STRM_MEM);
    if (G.submit_n < FAKE_SUBMIT_MAX && smem && smem->va && slen > 0u && slen <= FAKE_SUBMIT_BUF) {
        fake_submit_t *rec = &G.submit[G.submit_n++];
        rec->len = slen;
        rec->codec = d->codec;
        memcpy(rec->data, smem->va, slen);
    }
    const char *dump = getenv("OIPC_FAKE_DUMP"); /* a file that gets every picture, of any size */
    if (dump && smem && smem->va) {
        FILE *f = fopen(dump, "ab");
        if (!f || fwrite(smem->va, 1, slen, f) != slen || fclose(f) != 0) {
            abort();
        }
    }
    uint32_t idx = d->frame_rr++ % d->nframes;
    void *frame = d->frames[idx];
    const uint64_t pts = FAKE_U64(strm, FAKE_STRM_PTS);
    const int stride = d->stride > 0 ? d->stride : 256;
    const int h = d->height > 0 ? d->height : 1080;
    FAKE_U64(frame, FAKE_FRM_PTS) = pts;
    FAKE_U32(frame, FAKE_FRM_VALID_A) = (uint32_t)(stride * h);
    FAKE_U32(frame, FAKE_FRM_VALID_B) = (uint32_t)(stride * h / 2);
    if (d->frame_full_cb) {
        typedef int (*cb_t)(void *, void *);
        cb_t cb;
        memcpy(&cb, &d->frame_full_cb, sizeof cb);
        (void)cb(d->user, frame);
    }
    if (d->strm_empty_cb) {
        typedef int (*cb_t)(void *, void *);
        cb_t cb;
        memcpy(&cb, &d->strm_empty_cb, sizeof cb);
        (void)cb(d->user, strm);
    }
    return 0;
}

static int fake_display_open(void *dev, void **disp, uint8_t vop)
{
    (void)dev;
    (void)vop;
    static char disp_h;
    *disp = &disp_h;
    return 0;
}

static int fake_display_close(void *dev, void **disp)
{
    (void)dev;
    if (disp) {
        *disp = NULL;
    }
    return 0;
}

static int fake_aquire_plane(void *disp, uint8_t mode, int8_t *plane)
{
    (void)disp;
    (void)mode;
    if (plane) {
        *plane = 4;
        G.plane = 4;
    }
    return 0;
}

static int fake_release_plane(void *disp, int8_t plane)
{
    (void)disp;
    (void)plane;
    return 0;
}

static int fake_reg_pop_cb(void *disp, int8_t plane, int (*cb)(void *, int8_t, void *, void *), void *user)
{
    (void)disp;
    (void)plane;
    G.disp.pop_cb = cb;
    G.disp.pop_user = user;
    return 0;
}

static int fake_push_frame(void *disp, int8_t plane, void *fb)
{
    void *before = G.disp.shown;

    /* the picture before leaves the screen now, and goes back */
    G.disp.shown = fb;
    if (before && G.disp.pop_cb) {
        (void)G.disp.pop_cb(disp, plane, before, G.disp.pop_user);
    }
    return 0;
}

static int fake_blending_set(void *disp, int8_t plane, void *cfg)
{
    (void)disp;
    (void)plane;
    (void)cfg;
    return 0;
}

static int fake_timing_get(void *disp, void *w)
{
    (void)disp;
    if (!w) {
        return -1;
    }
    uint32_t *words = w;
    memset(words, 0, T_WORDS * sizeof(uint32_t));
    words[T_KHZ] = 237600u;
    words[T_W] = 1920u;
    words[T_HSYNC] = 2040u;
    words[T_HSYNC_END] = 2084u;
    words[T_ROWS] = 1080u;
    return 0;
}

static int fake_attach_vdec(void *tbl, void *dev) { (void)tbl; (void)dev; return 0; }
static int fake_detach_vdec(void *tbl, void *dev) { (void)tbl; (void)dev; return 0; }
static int fake_attach_ion(void *tbl, void *dev) { (void)tbl; (void)dev; return 0; }
static int fake_detach_ion(void *tbl, void *dev) { (void)tbl; (void)dev; return 0; }
static int fake_attach_disp(void *tbl, void *dev) { (void)tbl; (void)dev; return 0; }
static int fake_detach_disp(void *tbl, void *dev) { (void)tbl; (void)dev; return 0; }

void oipc_video_hal_fake_reset(void)
{
    memset(&G, 0, sizeof G);
}

unsigned oipc_video_hal_fake_submit_count(void)
{
    return G.submit_n;
}

int oipc_video_hal_fake_submit_get(unsigned i, const uint8_t **data, size_t *len, uint32_t *codec)
{
    if (i >= G.submit_n || !data || !len) {
        return -1;
    }
    *data = G.submit[i].data;
    *len = G.submit[i].len;
    if (codec) {
        *codec = G.submit[i].codec;
    }
    return 0;
}

void oipc_video_hal_fake_set_stalled(int stalled)
{
    G.stalled = stalled;
}

void oipc_video_hal_fake_set_submit_delay_us(unsigned delay_us)
{
    G.submit_delay_us = delay_us;
}

static void *hal_shim_handle;

static int hal_handle(void *handle) { return handle != NULL && handle == hal_shim_handle; }

void *__wrap_dlopen(const char *name, int flags)
{
    if (strcmp(name, "libduml_hal.so") == 0 || strcmp(name, "libduml_vcodec.so") == 0) {
        static int mark;
        hal_shim_handle = (void *)&mark;
        return hal_shim_handle;
    }
    return __real_dlopen(name, flags);
}

char *__wrap_dlerror(void) { return __real_dlerror(); }

/* A 2D unit that only says that it has copied */
static int fake_2d_draw(void *inst, void *param) { (void)inst; (void)param; return 0; }
static int fake_2d_open(void *zero, void **dev) { *dev = zero; return 0; }
static int fake_2d_create(void *dev, const uint8_t *cfg, void **inst) { (void)cfg; *inst = dev; return 0; }

void *__wrap_dlsym(void *handle, const char *name)
{
    if (hal_handle(handle)) {
        if (strcmp(name, "duss_hal_initialize") == 0) return (void *)(intptr_t)fake_initialize;
        if (strcmp(name, "duss_hal_device_open") == 0) return (void *)(intptr_t)fake_device_open;
        if (strcmp(name, "duss_hal_device_start") == 0) return (void *)(intptr_t)fake_device_start;
        if (strcmp(name, "duss_hal_device_stop") == 0) return (void *)(intptr_t)fake_device_stop;
        if (strcmp(name, "duss_hal_device_close") == 0) return (void *)(intptr_t)fake_device_close;
        if (strcmp(name, "duss_hal_mem_alloc") == 0) return (void *)(intptr_t)fake_mem_alloc;
        if (strcmp(name, "duss_hal_mem_map") == 0) return (void *)(intptr_t)fake_mem_map;
        if (strcmp(name, "duss_hal_mem_free") == 0) return (void *)(intptr_t)fake_mem_free;
        if (strcmp(name, "duss_hal_display_open") == 0) return (void *)(intptr_t)fake_display_open;
        if (strcmp(name, "duss_hal_display_close") == 0) return (void *)(intptr_t)fake_display_close;
        if (strcmp(name, "duss_hal_display_aquire_plane") == 0) return (void *)(intptr_t)fake_aquire_plane;
        if (strcmp(name, "duss_hal_display_release_plane") == 0) return (void *)(intptr_t)fake_release_plane;
        if (strcmp(name, "duss_hal_display_register_frame_cycle_callback") == 0) return (void *)(intptr_t)fake_reg_pop_cb;
        if (strcmp(name, "duss_hal_display_push_frame") == 0) return (void *)(intptr_t)fake_push_frame;
        if (strcmp(name, "duss_hal_display_plane_blending_set") == 0) return (void *)(intptr_t)fake_blending_set;
        if (strcmp(name, "duss_hal_display_timing_detail_get") == 0) return (void *)(intptr_t)fake_timing_get;
        if (strcmp(name, "duss_hal_attach_vdec") == 0) return (void *)(intptr_t)fake_attach_vdec;
        if (strcmp(name, "duss_hal_detach_vdec") == 0) return (void *)(intptr_t)fake_detach_vdec;
        if (strcmp(name, "duss_hal_attach_ion_mem") == 0) return (void *)(intptr_t)fake_attach_ion;
        if (strcmp(name, "duss_hal_detach_ion_mem") == 0) return (void *)(intptr_t)fake_detach_ion;
        if (strcmp(name, "duss_hal_attach_disp") == 0) return (void *)(intptr_t)fake_attach_disp;
        if (strcmp(name, "duss_hal_detach_disp") == 0) return (void *)(intptr_t)fake_detach_disp;
        if (strcmp(name, "duss_hal_vdec_decstrm") == 0) return (void *)(intptr_t)fake_decstrm;
        if (strcmp(name, "duss_hal_display_wait_sync_signal") == 0) return NULL;
        if (getenv("OIPC_FAKE_2D") != NULL) { /* else there is none */
            if (strcmp(name, "duss_hal_2d_draw") == 0) return (void *)(intptr_t)fake_2d_draw;
            if (strcmp(name, "duss_hal_2d_device_open") == 0) return (void *)(intptr_t)fake_2d_open;
            if (strcmp(name, "duss_hal_2d_create_instance") == 0) return (void *)(intptr_t)fake_2d_create;
        }
        return NULL;
    }
    return __real_dlsym(handle, name);
}