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

static bool step_holds(const HISTORY_STEP *step, const HISTORY_KIND *kind,
                       const void *target, size_t target_size) {
    for (size_t i = 0; i < step->count; i++) {
        const HISTORY_RECORD *record = &step->records[i];
        if (record->kind == kind && record->target_size == target_size &&
            memcmp(record->target, target, target_size) == 0)
            return true;
    }
    return false;
}

static HISTORY_STEP *stack_top(const HISTORY_STACK *stack) {
    return stack->count > 0 ? stack->steps[stack->count - 1] : NULL;
}

static void stack_drop_oldest(HISTORY *history, HISTORY_STACK *stack) {
    HISTORY_STEP *step = stack->steps[0];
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
    while (history->bytes > history->budget) {
        if (history->undo.count > 0)
            stack_drop_oldest(history, &history->undo);
        else if (history->redo.count > 0)
            stack_drop_oldest(history, &history->redo);
        else
            break;
    }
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

void history_begin(HISTORY *history, const char *label) {
    if (!history || history->depth++ > 0)
        return;
    if (!label)
        label = "";
    str_utf8_copy(history->open.label, sizeof(history->open.label), label,
                  strlen(label));
}

// the outermost end: what the open step keeps goes on the undo stack
static void history_commit(HISTORY *history) {
    HISTORY_STEP *open = &history->open;
    const HISTORY_STEP *top = stack_top(&history->undo);
    bool changed = false;
    size_t kept = 0;
    for (size_t i = 0; i < open->count; i++) {
        HISTORY_RECORD *record = &open->records[i];
        size_t size = 0;
        void *now = record->kind->capture(history->user_data, record->target,
                                          record->target_size, &size);
        bool same = now && size == record->image_size &&
                    memcmp(now, record->image, size) == 0;
        free(now);
        if (same) {
            record_free(record);
            continue;
        }
        changed = true;
        if (record->kind->coalesce && top &&
            step_holds(top, record->kind, record->target,
                       record->target_size)) {
            record_free(record);
            continue;
        }
        open->records[kept++] = *record;
    }
    open->count = kept;
    if (changed && history->redo.count > 0) {
        stack_clear(history, &history->redo);
        history->generation++;
    }
    if (kept == 0) {
        step_records_free(open);
        return;
    }
    HISTORY_STEP *step = malloc(sizeof(*step));
    if (!step) {
        step_records_free(open);
        return;
    }
    *step = *open;
    open->records = NULL;
    open->count = 0;
    open->cap = 0;
    history_push(history, &history->undo, step);
    history->generation++;
}

void history_end(HISTORY *history) {
    if (!history || history->depth == 0 || --history->depth > 0)
        return;
    history_commit(history);
}

int history_record(HISTORY *history, const HISTORY_KIND *kind,
                   const void *target, size_t target_size) {
    if (!history || !kind || !kind->capture || !kind->restore || !target ||
        target_size == 0)
        return -1;
    if (history->depth == 0 || history->applying ||
        step_holds(&history->open, kind, target, target_size))
        return 0;
    HISTORY_STEP *open = &history->open;
    if (open->count == open->cap) {
        size_t cap = open->cap ? open->cap * 2 : 4;
        HISTORY_RECORD *records =
            realloc(open->records, cap * sizeof(*records));
        if (!records)
            return -1;
        open->records = records;
        open->cap = cap;
    }
    HISTORY_RECORD record = {.kind = kind, .target_size = target_size};
    record.target = malloc(target_size);
    if (record.target) {
        memcpy(record.target, target, target_size);
        record.image = kind->capture(history->user_data, target, target_size,
                                     &record.image_size);
    }
    if (!record.image || record.image_size == 0) {
        record_free(&record);
        return -1;
    }
    open->records[open->count++] = record;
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
                                         record.target_size, &size);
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
    history->generation++;
}

uint64_t history_generation(const HISTORY *history) {
    return history ? history->generation : 0;
}
