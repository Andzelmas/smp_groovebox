#include "history.h"
#include "string_funcs.h"
#include <stdlib.h>
#include <string.h>

typedef struct _history_record {
    const HISTORY_KIND *kind;
    void *target;
    size_t target_size;
    void *image;
    size_t image_size;
} HISTORY_RECORD;

typedef struct _history_step {
    char label[HISTORY_LABEL_MAX];
    HISTORY_RECORD *records;
    size_t count;
    size_t cap;
    // what it weighs against the budget, set when pushed
    size_t bytes;
} HISTORY_STEP;

typedef struct _history_stack {
    HISTORY_STEP **steps; // [0] is the oldest
    size_t count;
    size_t cap;
} HISTORY_STACK;

struct _history {
    void *user_data;
    size_t budget;
    size_t bytes; // of both stacks
    HISTORY_STACK undo;
    HISTORY_STACK redo;
    HISTORY_STEP open;
    bool open_join;
    // the top undo step while a joining step may go into it, else NULL
    HISTORY_STEP *join_top;
    unsigned int depth;
    bool applying;
    uint64_t generation;
};

static void record_free(HISTORY_RECORD *record) {
    free(record->target);
    free(record->image);
}

static void step_records_free(HISTORY_STEP *step) {
    for (size_t i = 0; i < step->count; i++)
        record_free(&step->records[i]);
    free(step->records);
    step->records = NULL;
    step->count = 0;
    step->cap = 0;
}

static void step_free(HISTORY_STEP *step) {
    step_records_free(step);
    free(step);
}

static size_t step_bytes(const HISTORY_STEP *step) {
    size_t bytes = sizeof(*step) + step->cap * sizeof(HISTORY_RECORD);
    for (size_t i = 0; i < step->count; i++)
        bytes += step->records[i].target_size + step->records[i].image_size;
    return bytes;
}

static HISTORY_RECORD *step_find(const HISTORY_STEP *step,
                                 const HISTORY_KIND *kind, const void *target,
                                 size_t target_size) {
    for (size_t i = 0; i < step->count; i++) {
        HISTORY_RECORD *record = &step->records[i];
        if (record->kind == kind && record->target_size == target_size &&
            memcmp(record->target, target, target_size) == 0)
            return record;
    }
    return NULL;
}

// room for one more record
static bool step_reserve(HISTORY_STEP *step) {
    if (step->count < step->cap)
        return true;
    size_t cap = step->cap ? step->cap * 2 : 4;
    HISTORY_RECORD *records = realloc(step->records, cap * sizeof(*records));
    if (!records)
        return false;
    step->records = records;
    step->cap = cap;
    return true;
}

// held's image merged with image, held's kept on failure
static bool record_merge(HISTORY *history, HISTORY_RECORD *held,
                         const void *image, size_t size) {
    size_t merged_size = 0;
    void *merged = held->kind->merge(history->user_data, held->image,
                                     held->image_size, image, size,
                                     &merged_size);
    if (!merged || merged_size == 0) {
        free(merged);
        return false;
    }
    free(held->image);
    held->image = merged;
    held->image_size = merged_size;
    return true;
}

static HISTORY_STEP *stack_top(const HISTORY_STACK *stack) {
    return stack->count > 0 ? stack->steps[stack->count - 1] : NULL;
}

static void stack_drop_oldest(HISTORY *history, HISTORY_STACK *stack) {
    HISTORY_STEP *step = stack->steps[0];
    if (step == history->join_top)
        history->join_top = NULL;
    history->bytes -= step->bytes;
    step_free(step);
    stack->count--;
    memmove(stack->steps, stack->steps + 1,
            stack->count * sizeof(*stack->steps));
}

static void stack_clear(HISTORY *history, HISTORY_STACK *stack) {
    for (size_t i = 0; i < stack->count; i++) {
        history->bytes -= stack->steps[i]->bytes;
        step_free(stack->steps[i]);
    }
    stack->count = 0;
}

// the oldest steps go while both stacks weigh more than the budget. true
// when one went
static bool history_fit(HISTORY *history) {
    bool dropped = false;
    while (history->bytes > history->budget) {
        if (history->undo.count > 0)
            stack_drop_oldest(history, &history->undo);
        else if (history->redo.count > 0)
            stack_drop_oldest(history, &history->redo);
        else
            break;
        dropped = true;
    }
    return dropped;
}

// step goes on top of stack, then the oldest steps over the budget go. On
// failure step is freed
static void history_push(HISTORY *history, HISTORY_STACK *stack,
                         HISTORY_STEP *step) {
    if (stack->count == stack->cap) {
        size_t cap = stack->cap ? stack->cap * 2 : 16;
        HISTORY_STEP **steps = realloc(stack->steps, cap * sizeof(*steps));
        if (!steps) {
            step_free(step);
            return;
        }
        stack->steps = steps;
        stack->cap = cap;
    }
    step->bytes = step_bytes(step);
    stack->steps[stack->count++] = step;
    history->bytes += step->bytes;
    history_fit(history);
}

HISTORY *history_init(size_t budget, void *user_data) {
    HISTORY *history = calloc(1, sizeof(*history));
    if (!history)
        return NULL;
    history->budget = budget;
    history->user_data = user_data;
    return history;
}

void history_clean(HISTORY *history) {
    if (!history)
        return;
    history_clear(history);
    free(history->undo.steps);
    free(history->redo.steps);
    free(history);
}

void history_begin(HISTORY *history, const char *label, bool join) {
    if (!history || history->depth++ > 0)
        return;
    if (!label)
        label = "";
    str_utf8_copy(history->open.label, sizeof(history->open.label), label,
                  strlen(label));
    history->open_join = join;
}

// a step's weight after its records changed
static void step_reweigh(HISTORY *history, HISTORY_STEP *step) {
    history->bytes -= step->bytes;
    step->bytes = step_bytes(step);
    history->bytes += step->bytes;
}

static bool record_unchanged(HISTORY *history, const HISTORY_RECORD *record) {
    const HISTORY_KIND *kind = record->kind;
    if (kind->holds)
        return kind->holds(history->user_data, record->target,
                           record->target_size, record->image,
                           record->image_size);
    size_t size = 0;
    void *now =
        kind->capture(history->user_data, record->target, record->target_size,
                      record->image, record->image_size, &size);
    bool same = now && size == record->image_size &&
                memcmp(now, record->image, size) == 0;
    free(now);
    return same;
}

// the outermost end: what the open step keeps goes on the undo stack. A record
// that cannot go into the top step stays in a step of its own
static void history_commit(HISTORY *history) {
    HISTORY_STEP *open = &history->open;
    HISTORY_STEP *top = stack_top(&history->undo);
    bool join = history->open_join && top && top == history->join_top &&
                strcmp(top->label, open->label) == 0;
    bool changed = false;
    bool into_top = false;
    size_t kept = 0;
    for (size_t i = 0; i < open->count; i++) {
        HISTORY_RECORD *record = &open->records[i];
        if (record_unchanged(history, record)) {
            record_free(record);
            continue;
        }
        changed = true;
        HISTORY_RECORD *held =
            top && (join || record->kind->coalesce)
                ? step_find(top, record->kind, record->target,
                            record->target_size)
                : NULL;
        if (held && (!held->kind->merge ||
                     record_merge(history, held, record->image,
                                  record->image_size))) {
            record_free(record);
            into_top = true;
            continue;
        }
        if (!held && join && step_reserve(top)) {
            top->records[top->count++] = *record;
            into_top = true;
            continue;
        }
        open->records[kept++] = *record;
    }
    open->count = kept;
    if (into_top)
        step_reweigh(history, top);
    if (changed && history->redo.count > 0) {
        stack_clear(history, &history->redo);
        history->generation++;
    }
    if (changed && !history->open_join)
        history->join_top = NULL;
    HISTORY_STEP *step = kept > 0 ? malloc(sizeof(*step)) : NULL;
    if (step) {
        *step = *open;
        open->records = NULL;
        open->count = 0;
        open->cap = 0;
        history_push(history, &history->undo, step);
        history->join_top = history->open_join &&
                                    stack_top(&history->undo) == step
                                ? step
                                : NULL;
        history->generation++;
    }
    step_records_free(open);
    if (history_fit(history))
        history->generation++;
}

void history_end(HISTORY *history) {
    if (!history || history->depth == 0 || --history->depth > 0)
        return;
    history_commit(history);
}

void history_cut(HISTORY *history) {
    if (history)
        history->join_top = NULL;
}

int history_record(HISTORY *history, const HISTORY_KIND *kind,
                   const void *target, size_t target_size, const void *image,
                   size_t image_size) {
    if (!history || !kind || !kind->capture || !kind->restore || !target ||
        target_size == 0 || (image && image_size == 0))
        return -1;
    if (history->depth == 0 || history->applying)
        return 0;
    HISTORY_STEP *open = &history->open;
    HISTORY_RECORD *held = step_find(open, kind, target, target_size);
    if (held && !kind->merge)
        return 0;
    void *taken = NULL;
    if (!image) {
        image_size = 0;
        taken = kind->capture(history->user_data, target, target_size, NULL,
                              0, &image_size);
        if (!taken || image_size == 0) {
            free(taken);
            return -1;
        }
        image = taken;
    }
    if (held) {
        bool merged = record_merge(history, held, image, image_size);
        free(taken);
        return merged ? 0 : -1;
    }
    void *copy = taken;
    if (!copy && (copy = malloc(image_size)))
        memcpy(copy, image, image_size);
    void *target_copy = malloc(target_size);
    if (!copy || !target_copy || !step_reserve(open)) {
        free(copy);
        free(target_copy);
        return -1;
    }
    memcpy(target_copy, target, target_size);
    open->records[open->count++] = (HISTORY_RECORD){
        .kind = kind,
        .target = target_copy,
        .target_size = target_size,
        .image = copy,
        .image_size = image_size,
    };
    return 0;
}

static HistoryApply history_apply(HISTORY *history, bool redo) {
    if (!history)
        return HISTORY_NONE;
    HISTORY_STACK *from = redo ? &history->redo : &history->undo;
    HISTORY_STACK *to = redo ? &history->undo : &history->redo;
    if (from->count == 0 || history->open.count > 0 || history->applying)
        return HISTORY_NONE;
    HISTORY_STEP *step = from->steps[--from->count];
    history->join_top = NULL;
    history->bytes -= step->bytes;
    history->generation++;

    // reversed, so the moved step applies its records in the opposite order
    for (size_t i = 0; i < step->count / 2; i++) {
        HISTORY_RECORD swap = step->records[i];
        step->records[i] = step->records[step->count - 1 - i];
        step->records[step->count - 1 - i] = swap;
    }
    history->applying = true;
    size_t kept = 0;
    for (size_t i = 0; i < step->count; i++) {
        HISTORY_RECORD record = step->records[i];
        size_t size = 0;
        void *now = record.kind->capture(history->user_data, record.target,
                                         record.target_size, record.image,
                                         record.image_size, &size);
        if (!now || size == 0 ||
            !record.kind->restore(history->user_data, record.target,
                                  record.target_size, record.image,
                                  record.image_size)) {
            free(now);
            record_free(&record);
            continue;
        }
        free(record.image);
        record.image = now;
        record.image_size = size;
        step->records[kept++] = record;
    }
    history->applying = false;
    bool partial = kept < step->count;
    step->count = kept;
    if (kept == 0) {
        step_free(step);
        return HISTORY_STALE;
    }
    history_push(history, to, step);
    return partial ? HISTORY_PARTIAL : HISTORY_APPLIED;
}

HistoryApply history_undo(HISTORY *history) {
    return history_apply(history, false);
}

HistoryApply history_redo(HISTORY *history) {
    return history_apply(history, true);
}

const char *history_label(const HISTORY *history, bool redo) {
    if (!history)
        return NULL;
    const HISTORY_STEP *top = stack_top(redo ? &history->redo : &history->undo);
    return top ? top->label : NULL;
}

void history_clear(HISTORY *history) {
    if (!history)
        return;
    stack_clear(history, &history->undo);
    stack_clear(history, &history->redo);
    step_records_free(&history->open);
    history->join_top = NULL;
    history->generation++;
}

uint64_t history_generation(const HISTORY *history) {
    return history ? history->generation : 0;
}
