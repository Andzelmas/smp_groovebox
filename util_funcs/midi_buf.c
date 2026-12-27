#include "midi_buf.h"
#include "uniform_buffer.h"
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>

// a centred bend's data bytes are 0 and this
#define MIDI_BEND_CENTRE_MSB 64

// one ub item, starts UB_ALIGN aligned so frame is a plain load
typedef struct _midi_item {
    uint32_t frame;
    uint8_t data[];
} MIDI_ITEM;

typedef struct _midi_buf {
    UB_EVENT *ub;
    uint32_t nframes;
    uint32_t last_frame;
    // written on [audio-thread], taken on [main-thread]
    atomic_uint dropped;
} MIDI_BUF;

MIDI_BUF *midi_buf_new(uint32_t capacity) {
    MIDI_BUF *buf = calloc(1, sizeof(MIDI_BUF));
    if (!buf)
        return NULL;
    // an item takes at least UB_ALIGN bytes, so the capacity is the only limit
    buf->ub = ub_init(capacity, capacity / UB_ALIGN);
    if (!buf->ub) {
        free(buf);
        return NULL;
    }
    atomic_init(&buf->dropped, 0);
    return buf;
}

void midi_buf_free(MIDI_BUF *buf) {
    if (!buf)
        return;
    ub_clean(buf->ub);
    free(buf);
}

void midi_buf_clear(MIDI_BUF *buf, uint32_t nframes) {
    if (!buf)
        return;
    ub_list_reset(buf->ub);
    buf->nframes = nframes;
    buf->last_frame = 0;
}

bool midi_buf_push(MIDI_BUF *buf, uint32_t frame, const uint8_t *data,
                   uint32_t size) {
    if (!buf)
        return false;
    MIDI_ITEM *item = NULL;
    // the size bound keeps the item size from wrapping
    if (data && frame < buf->nframes &&
        size <= UINT32_MAX - sizeof(MIDI_ITEM) && midi_msg_valid(data, size))
        item = ub_push_reserve(buf->ub, (uint32_t)sizeof(MIDI_ITEM) + size);
    if (!item) {
        atomic_fetch_add(&buf->dropped, 1);
        return false;
    }
    if (frame < buf->last_frame)
        frame = buf->last_frame;
    item->frame = frame;
    memcpy(item->data, data, size);
    if (midi_type(item->data) == MIDI_NOTE_ON && item->data[2] == 0) {
        item->data[0] = MIDI_NOTE_OFF | midi_channel(item->data);
        item->data[2] = MIDI_RELEASE_VELOCITY_DEFAULT;
    }
    buf->last_frame = frame;
    return true;
}

static uint64_t align_up(uint64_t bytes) {
    return (bytes + UB_ALIGN - 1) & ~(uint64_t)(UB_ALIGN - 1);
}

bool midi_buf_fits(const MIDI_BUF *buf, uint32_t size, uint32_t keep) {
    if (!buf)
        return false;
    // what follows starts aligned
    uint64_t need = (uint64_t)sizeof(MIDI_ITEM) + size;
    if (keep > 0)
        need = align_up(need) + keep;
    return need <= UINT32_MAX && ub_fits(buf->ub, (uint32_t)need);
}

uint32_t midi_buf_count(const MIDI_BUF *buf) {
    if (!buf)
        return 0;
    return ub_size(buf->ub);
}

uint32_t midi_buf_bytes(const MIDI_BUF *buf) {
    if (!buf)
        return 0;
    // items start aligned from 0
    uint64_t bytes = align_up(ub_bytes(buf->ub));
    return bytes > UINT32_MAX ? UINT32_MAX : (uint32_t)bytes;
}

MIDI_BUF_ITER midi_buf_iter(const MIDI_BUF *buf) {
    MIDI_BUF_ITER it = {.buf = buf, .idx = 0};
    return it;
}

bool midi_buf_next(MIDI_BUF_ITER *it, MIDI_EVENT *ev) {
    if (!it || !it->buf || !ev)
        return false;
    UB_EVENT *ub = it->buf->ub;
    const MIDI_ITEM *item = ub_item_get(ub, it->idx);
    if (!item)
        return false;
    ev->frame = item->frame;
    ev->size = ub_item_get_size(ub, it->idx) - (uint32_t)sizeof(MIDI_ITEM);
    ev->data = item->data;
    it->idx += 1;
    return true;
}

MIDI_BUF_MERGE_ITER midi_buf_merge_iter(const MIDI_BUF *const *srcs,
                                        uint32_t n) {
    MIDI_BUF_MERGE_ITER it = {0};
    if (!srcs)
        return it;
    it.n = n < MIDI_BUF_MERGE_MAX ? n : MIDI_BUF_MERGE_MAX;
    for (uint32_t i = 0; i < it.n; i++) {
        it.its[i] = midi_buf_iter(srcs[i]);
        it.live[i] = midi_buf_next(&it.its[i], &it.heads[i]);
    }
    return it;
}

bool midi_buf_merge_next(MIDI_BUF_MERGE_ITER *it, MIDI_EVENT *ev,
                         uint32_t *src) {
    if (!it || !ev)
        return false;
    // strict < keeps the lower source first on equal frames
    int best = -1;
    for (uint32_t i = 0; i < it->n; i++) {
        if (it->live[i] &&
            (best == -1 || it->heads[i].frame < it->heads[best].frame))
            best = (int)i;
    }
    if (best == -1)
        return false;
    *ev = it->heads[best];
    if (src)
        *src = (uint32_t)best;
    it->live[best] = midi_buf_next(&it->its[best], &it->heads[best]);
    return true;
}

void midi_buf_merge(MIDI_BUF *dst, const MIDI_BUF *const *srcs, uint32_t n) {
    if (!dst || !srcs)
        return;
    MIDI_BUF_MERGE_ITER it = midi_buf_merge_iter(srcs, n);
    MIDI_EVENT ev;
    while (midi_buf_merge_next(&it, &ev, NULL))
        midi_buf_push(dst, ev.frame, ev.data, ev.size);
    for (uint32_t i = it.n; i < n; i++)
        atomic_fetch_add(&dst->dropped, midi_buf_count(srcs[i]));
}

static void ctl_held_set(uint16_t *chs, const uint8_t *data, bool off_rest) {
    uint16_t ch = (uint16_t)(1U << midi_channel(data));
    *chs = off_rest ? *chs | ch : *chs & (uint16_t)~ch;
}

void midi_ctl_held_msg(MIDI_CTL_HELD *held, const uint8_t *data) {
    uint8_t type = midi_type(data);
    if (type == MIDI_CC && (data[1] & 0x7F) == MIDI_CC_SUSTAIN)
        ctl_held_set(&held->pedals, data, (data[2] & 0x7F) != 0);
    else if (type == MIDI_PITCH_BEND)
        ctl_held_set(&held->bends, data,
                     (data[1] & 0x7F) != 0 ||
                         (data[2] & 0x7F) != MIDI_BEND_CENTRE_MSB);
    else if (type == MIDI_CHANNEL_PRESSURE)
        ctl_held_set(&held->pressures, data, (data[1] & 0x7F) != 0);
}

// the message type d1 d2 on each channel of chs
static bool ctl_held_rest(uint16_t *chs, uint8_t type, uint8_t d1, uint8_t d2,
                          MIDI_BUF *buf, uint32_t keep) {
    while (*chs) {
        uint8_t msg[3] = {(uint8_t)(type | __builtin_ctz(*chs)), d1, d2};
        uint32_t size = midi_expected_size(type);
        if (!midi_buf_fits(buf, size, keep) ||
            !midi_buf_push(buf, 0, msg, size))
            return false;
        *chs &= (uint16_t)(*chs - 1);
    }
    return true;
}

bool midi_ctl_held_end(MIDI_CTL_HELD *held, MIDI_BUF *buf, uint32_t keep) {
    return ctl_held_rest(&held->pedals, MIDI_CC, MIDI_CC_SUSTAIN, 0, buf,
                         keep) &&
           ctl_held_rest(&held->bends, MIDI_PITCH_BEND, 0, MIDI_BEND_CENTRE_MSB,
                         buf, keep) &&
           ctl_held_rest(&held->pressures, MIDI_CHANNEL_PRESSURE, 0, 0, buf,
                         keep);
}

uint32_t midi_buf_dropped_take(MIDI_BUF *buf) {
    if (!buf)
        return 0;
    return atomic_exchange(&buf->dropped, 0);
}
