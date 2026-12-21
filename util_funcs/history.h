#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

// A linear undo history. A step holds records, each (kind, target, image):
// what the target held before the step. Applying a record restores its image
// and keeps what the target held instead, so undo and redo are the same walk:
// a step's records applied last to first move it to the other stack. Knows
// nothing of what a target or an image means. [main-thread]

// longest step label kept, with its NUL. A longer one is cut
#define HISTORY_LABEL_MAX 128

typedef struct _history HISTORY;

// what a record is about. A target is bytes, told apart byte for byte - zero
// its padding. The functions get the history's user_data
typedef struct _history_kind {
    // malloc'ed image of what target holds now, *out_size > 0. like: the
    // record's image it is compared with or replaces, NULL when target is
    // recorded - a kind whose image says what it covers reads that there.
    // NULL when the target is gone or on failure
    void *(*capture)(void *user_data, const void *target, size_t target_size,
                     const void *like, size_t like_size, size_t *out_size);
    // make target hold image. false when it is gone or refuses it
    bool (*restore)(void *user_data, const void *target, size_t target_size,
                    const void *image, size_t size);
    // optional: an older and a newer image of one target as one malloc'ed
    // image, the older's part where both hold one. NULL on failure. Without
    // it the newer is dropped
    void *(*merge)(void *user_data, const void *older, size_t older_size,
                   const void *newer, size_t newer_size, size_t *out_size);
    // optional: whether target still holds image, asked at a step's end.
    // Without it a new capture is compared with image
    bool (*holds)(void *user_data, const void *target, size_t target_size,
                  const void *image, size_t size);
    // a changed record whose target the top step already holds merges into
    // it: a knob turn is one step
    bool coalesce;
} HISTORY_KIND;

typedef enum {
    HISTORY_APPLIED, // every record restored
    HISTORY_PARTIAL, // the records whose target is gone were dropped
    HISTORY_STALE,   // no record restored, the step is dropped
    HISTORY_NONE,    // no step, or the open step already holds records
} HistoryApply;

// budget: the bytes both stacks may hold, the oldest steps go first
HISTORY *history_init(size_t budget, void *user_data);
void history_clean(HISTORY *history);

// begin / end nest, the outermost pair makes one step named by its label. At
// its end a record whose target holds its image again is dropped, a
// coalescing one merges into the top step, an empty step is dropped. A change
// drops the redo stack. join (the outermost's): the step goes into the top
// step when that one joined so too, under the same label, and nothing changed
// the history since - its records merge into those of their targets, the
// others are added
void history_begin(HISTORY *history, const char *label, bool join);
void history_end(HISTORY *history);
// the next step does not join the top one
void history_cut(HISTORY *history);

// the open step takes target's image: image (copied) when it is not NULL,
// what target held before the change; else it is captured - call it before
// the change then. When the open step holds target already, kind->merge
// merges the two, else this one is dropped. Ignored outside a step or while
// applying. -1 when the image could not be taken or merged
int history_record(HISTORY *history, const HISTORY_KIND *kind,
                   const void *target, size_t target_size, const void *image,
                   size_t image_size);

HistoryApply history_undo(HISTORY *history);
HistoryApply history_redo(HISTORY *history);

// the label of the step history_undo / history_redo would apply, NULL for none
const char *history_label(const HISTORY *history, bool redo);

// drops every step and what the open one holds
void history_clear(HISTORY *history);

// changes whenever history_label may return something else
uint64_t history_generation(const HISTORY *history);
