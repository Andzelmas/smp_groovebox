#include "control_buf.h"
#include <math.h>
#include <stdatomic.h>
#include <stdlib.h>

typedef struct _control_buf {
    uint32_t capacity;
    uint32_t count;
    uint32_t nframes;
    // written on [audio-thread], taken on [main-thread]
    atomic_uint dropped;
    CONTROL_REC recs[];
} CONTROL_BUF;

CONTROL_BUF *control_buf_new(uint32_t capacity) {
    CONTROL_BUF *buf =
        calloc(1, sizeof(CONTROL_BUF) + (size_t)capacity * sizeof(CONTROL_REC));
    if (!buf)
        return NULL;
    buf->capacity = capacity;
    atomic_init(&buf->dropped, 0);
    return buf;
}

void control_buf_free(CONTROL_BUF *buf) { free(buf); }

void control_buf_clear(CONTROL_BUF *buf, uint32_t nframes) {
    if (!buf)
        return;
    buf->count = 0;
    buf->nframes = nframes;
}

static bool control_rec_valid(const CONTROL_REC *rec) {
    switch (rec->kind) {
    case CONTROL_SET:
    case CONTROL_OFFSET:
        return isfinite(rec->value);
    case CONTROL_RELEASE:
        return true;
    }
    return false;
}

bool control_buf_push(CONTROL_BUF *buf, CONTROL_REC rec) {
    if (!buf)
        return false;
    if (buf->count >= buf->capacity || rec.frame >= buf->nframes ||
        !control_rec_valid(&rec)) {
        atomic_fetch_add(&buf->dropped, 1);
        return false;
    }
    if (buf->count > 0 && rec.frame < buf->recs[buf->count - 1].frame)
        rec.frame = buf->recs[buf->count - 1].frame;
    buf->recs[buf->count] = rec;
    buf->count += 1;
    return true;
}

uint32_t control_buf_count(const CONTROL_BUF *buf) {
    return buf ? buf->count : 0;
}

uint32_t control_buf_room(const CONTROL_BUF *buf) {
    return buf ? buf->capacity - buf->count : 0;
}

CONTROL_BUF_ITER control_buf_iter(const CONTROL_BUF *buf) {
    CONTROL_BUF_ITER it = {.buf = buf, .idx = 0};
    return it;
}

bool control_buf_next(CONTROL_BUF_ITER *it, CONTROL_REC *rec) {
    if (!it || !rec || it->idx >= control_buf_count(it->buf))
        return false;
    *rec = it->buf->recs[it->idx];
    it->idx += 1;
    return true;
}

CONTROL_BUF_MERGE_ITER control_buf_merge_iter(const CONTROL_BUF *const *srcs,
                                              uint32_t n) {
    CONTROL_BUF_MERGE_ITER it = {0};
    if (!srcs)
        return it;
    it.n = n < CONTROL_BUF_MERGE_MAX ? n : CONTROL_BUF_MERGE_MAX;
    for (uint32_t i = 0; i < it.n; i++)
        it.its[i] = control_buf_iter(srcs[i]);
    return it;
}

bool control_buf_merge_next(CONTROL_BUF_MERGE_ITER *it, CONTROL_REC *rec,
                            uint32_t *src) {
    if (!it || !rec)
        return false;
    const CONTROL_REC *first = NULL;
    uint32_t first_src = 0;
    // strict < keeps the lower index first on equal frames
    for (uint32_t i = 0; i < it->n; i++) {
        const CONTROL_BUF_ITER *head = &it->its[i];
        if (head->idx >= control_buf_count(head->buf))
            continue;
        const CONTROL_REC *next = &head->buf->recs[head->idx];
        if (!first || next->frame < first->frame) {
            first = next;
            first_src = i;
        }
    }
    if (!first)
        return false;
    *rec = *first;
    if (src)
        *src = first_src;
    it->its[first_src].idx += 1;
    return true;
}

void control_buf_merge(CONTROL_BUF *dst, const CONTROL_BUF *const *srcs,
                       uint32_t n) {
    if (!dst || !srcs)
        return;
    CONTROL_BUF_MERGE_ITER it = control_buf_merge_iter(srcs, n);
    CONTROL_REC rec;
    while (control_buf_merge_next(&it, &rec, NULL))
        control_buf_push(dst, rec);
    for (uint32_t i = it.n; i < n; i++)
        atomic_fetch_add(&dst->dropped, control_buf_count(srcs[i]));
}

uint32_t control_buf_dropped_take(CONTROL_BUF *buf) {
    if (!buf)
        return 0;
    return atomic_exchange(&buf->dropped, 0);
}
