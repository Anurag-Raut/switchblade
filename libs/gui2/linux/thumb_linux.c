// Image previews for the Linux host. A worker thread decodes PNGs and scales them to their drawn size,
// so a 4K screenshot never blocks the UI thread; the icon atlas then copies the finished pixels.
#define _GNU_SOURCE
#include "gui2_linux.h"
#include "icon_linux_internal.h"
#include <math.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>

#define THUMB_CAP       128u
#define THUMB_FIT_CAP   12u
#define THUMB_PATH_MAX  512u
#define THUMB_MAX_BYTES (64LL * 1024LL * 1024LL)
#define THUMB_MAX_DIM   8192u
#define THUMB_FIT_INSET 20.0f

typedef enum { THUMB_FREE = 0, THUMB_PENDING, THUMB_DECODING, THUMB_READY, THUMB_FAILED } ThumbState;

typedef struct {
    char             path[THUMB_PATH_MAX];
    bool             fit;
    float            w_pt, h_pt, radius_pt, scale;
    ThumbState       state;
    bool             evicted;
    uint64_t         host;
    uint64_t         used;
    uint32_t         img_w, img_h;
    cairo_surface_t *img;
} Thumb;

static struct {
    pthread_mutex_t mu;
    pthread_cond_t  cv;
    bool            started;
    uint64_t        clock;
    Thumb           items[THUMB_CAP];
} g_thumbs = { .mu = PTHREAD_MUTEX_INITIALIZER, .cv = PTHREAD_COND_INITIALIZER };

static cairo_surface_t *thumb_render(const Thumb *t, uint32_t *img_w, uint32_t *img_h) {
    cairo_surface_t *src = sb_icon_load_png(t->path, THUMB_MAX_BYTES, THUMB_MAX_DIM);
    if (!src) return NULL;
    float iw = (float)cairo_image_surface_get_width(src);
    float ih = (float)cairo_image_surface_get_height(src);
    float w = t->w_pt, h = t->h_pt;
    if (t->fit) {
        // Matches the aspect-fit rect materialize_host_media draws the preview into.
        float sc = fminf(fminf(fmaxf(w - THUMB_FIT_INSET, 1.0f) / iw, fmaxf(h - THUMB_FIT_INSET, 1.0f) / ih), 1.0f);
        w = fmaxf(floorf(iw * sc), 1.0f);
        h = fmaxf(floorf(ih * sc), 1.0f);
    }
    int px_w = (int)fmaxf(2.0f, roundf(w * t->scale));
    int px_h = (int)fmaxf(2.0f, roundf(h * t->scale));
    cairo_surface_t *out = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, px_w, px_h);
    cairo_t *cr = cairo_create(out);
    double sc = fmax((double)px_w / iw, (double)px_h / ih);
    sb_icon_cairo_rrect(cr, 0.0, 0.0, px_w, px_h, fmin(t->radius_pt * t->scale, fmin(px_w, px_h) * 0.5));
    cairo_clip(cr);
    cairo_translate(cr, (px_w - iw * sc) * 0.5, (px_h - ih * sc) * 0.5);
    cairo_scale(cr, sc, sc);
    cairo_set_source_surface(cr, src, 0, 0);
    cairo_pattern_set_filter(cairo_get_source(cr), CAIRO_FILTER_BEST);
    cairo_paint(cr);
    bool ok = cairo_status(cr) == CAIRO_STATUS_SUCCESS;
    cairo_destroy(cr);
    cairo_surface_destroy(src);
    if (!ok) {
        cairo_surface_destroy(out);
        return NULL;
    }
    cairo_surface_flush(out);
    *img_w = (uint32_t)iw;
    *img_h = (uint32_t)ih;
    return out;
}

static void *thumb_worker(void *arg) {
    (void)arg;
    pthread_mutex_lock(&g_thumbs.mu);
    for (;;) {
        Thumb *next = NULL;
        for (uint32_t i = 0; i < THUMB_CAP; i++) {
            Thumb *t = &g_thumbs.items[i];
            if (t->state == THUMB_PENDING && (!next || t->used > next->used)) next = t;
        }
        if (!next) {
            pthread_cond_wait(&g_thumbs.cv, &g_thumbs.mu);
            continue;
        }
        next->state = THUMB_DECODING;
        Thumb job = *next;
        pthread_mutex_unlock(&g_thumbs.mu);

        uint32_t iw = 0, ih = 0;
        cairo_surface_t *img = thumb_render(&job, &iw, &ih);

        pthread_mutex_lock(&g_thumbs.mu);
        if (next->evicted) {
            if (img) cairo_surface_destroy(img);
            memset(next, 0, sizeof(*next));
        } else {
            next->img = img;
            next->img_w = iw;
            next->img_h = ih;
            next->state = img ? THUMB_READY : THUMB_FAILED;
        }
        pthread_mutex_unlock(&g_thumbs.mu);
        (void)blood_ui_post_event(job.host, GUI2_EV_TICK, 0, GUI2_TICK_ANIMATION, 0);
        pthread_mutex_lock(&g_thumbs.mu);
    }
    return NULL;
}

static bool thumb_start_worker(void) {
    if (g_thumbs.started) return true;
    pthread_t th;
    if (pthread_create(&th, NULL, thumb_worker, NULL) != 0) return false;
    pthread_detach(th);
    g_thumbs.started = true;
    return true;
}

uint64_t gui2_linux_thumb_resolve(uint64_t host, const uint8_t *path, uint64_t len, bool fit,
                                  float w_pt, float h_pt, float radius_pt, float scale) {
    if (!path || len == 0 || len >= THUMB_PATH_MAX || path[0] != '/') return 0;
    uint64_t packed = 0;
    pthread_mutex_lock(&g_thumbs.mu);
    Thumb *hit = NULL, *victim = NULL, *fit_victim = NULL;
    uint32_t fits = 0;
    for (uint32_t i = 0; i < THUMB_CAP; i++) {
        Thumb *t = &g_thumbs.items[i];
        if (t->state != THUMB_FREE && !t->evicted && t->fit == fit && t->w_pt == w_pt && t->h_pt == h_pt &&
            t->radius_pt == radius_pt && t->scale == scale &&
            strlen(t->path) == len && memcmp(t->path, path, len) == 0) {
            hit = t;
            break;
        }
        if (t->state != THUMB_FREE && t->fit) fits++;
        if (t->state == THUMB_DECODING) continue;
        if (!victim || t->used < victim->used) victim = t;
        if (t->state != THUMB_FREE && t->fit && (!fit_victim || t->used < fit_victim->used)) fit_victim = t;
    }
    // Large previews are capped separately so they never fill the cache with megabytes each.
    if (fit && fits >= THUMB_FIT_CAP) victim = fit_victim;
    if (hit) {
        hit->used = ++g_thumbs.clock;
        if (hit->state == THUMB_READY) {
            uint64_t slot = (uint64_t)(hit - g_thumbs.items) + 1u;
            packed = slot | ((uint64_t)hit->img_w << 32) | ((uint64_t)hit->img_h << 48);
        }
    } else if (victim && thumb_start_worker()) {
        if (victim->img) cairo_surface_destroy(victim->img);
        *victim = (Thumb){
            .fit = fit, .w_pt = w_pt, .h_pt = h_pt, .radius_pt = radius_pt, .scale = scale,
            .state = THUMB_PENDING, .host = host, .used = ++g_thumbs.clock,
        };
        memcpy(victim->path, path, len);
        pthread_cond_signal(&g_thumbs.cv);
    }
    pthread_mutex_unlock(&g_thumbs.mu);
    return packed;
}

void gui2_linux_thumb_evict(const uint8_t *path, uint64_t len) {
    if (!path || len == 0 || len >= THUMB_PATH_MAX) return;
    pthread_mutex_lock(&g_thumbs.mu);
    for (uint32_t i = 0; i < THUMB_CAP; i++) {
        Thumb *t = &g_thumbs.items[i];
        if (t->state == THUMB_FREE || strlen(t->path) != len || memcmp(t->path, path, len) != 0) continue;
        if (t->state == THUMB_DECODING) {
            t->evicted = true;
        } else {
            if (t->img) cairo_surface_destroy(t->img);
            memset(t, 0, sizeof(*t));
        }
    }
    pthread_mutex_unlock(&g_thumbs.mu);
}

bool sb_icon_draw_thumb(cairo_t *cr, const char *path, uint32_t px_w, uint32_t px_h) {
    bool drawn = false;
    pthread_mutex_lock(&g_thumbs.mu);
    for (uint32_t i = 0; i < THUMB_CAP && !drawn; i++) {
        Thumb *t = &g_thumbs.items[i];
        if (t->state != THUMB_READY || strcmp(t->path, path) != 0) continue;
        int w = cairo_image_surface_get_width(t->img), h = cairo_image_surface_get_height(t->img);
        if (abs(w - (int)px_w) > 1 || abs(h - (int)px_h) > 1) continue;
        cairo_set_source_surface(cr, t->img, 0, 0);
        cairo_paint(cr);
        drawn = true;
    }
    pthread_mutex_unlock(&g_thumbs.mu);
    return drawn;
}
