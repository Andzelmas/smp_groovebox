#pragma once
#include "backend/audio_backend.h"
#include "contexts/clap_plugins.h"
#include "contexts/params.h"
#include "contexts/plugins.h"
#include "contexts/sequencer.h"
#include "contexts/synth.h"
#include "engine/graph.h"
#include "engine/transport.h"
#include "util_funcs/history.h"
#include <stdbool.h>
#include <stdint.h>

// The app's undo: a history and the kinds of its records. app_intrf.c brackets
// each call from a UI through the root; app_data.c, before it changes
// something, records the target - a clip's notes after, as the sequencer
// reports them. A restore calls the module functions an action calls.
// [main-thread]

typedef struct _app_undo APP_UNDO;

// an owner, as it names its graph node
typedef struct _undo_owner {
    uint64_t tag;
    uint64_t uid;
} UNDO_OWNER;

typedef struct _undo_modules {
    GRAPH *graph;
    AUDIO_BACKEND *backend;
    TRANSPORT *transport;
    SYNTH_DATA *synth;
    PLUG_INFO *lv2;
    CLAP_PLUG_INFO *clap;
    SEQUENCER *seq;
    // the transport's params
    UNDO_OWNER trk;
    // the tags of the owners whose uid is their own: an oscillator's slot, a
    // plugin's, a track's or a clip's uid
    uint64_t synth_osc_tag;
    uint64_t lv2_tag;
    uint64_t clap_tag;
    uint64_t seq_track_tag;
    uint64_t seq_clip_tag;
    // a restore gave owner another name
    void (*renamed)(void *arg, UNDO_OWNER owner);
    // a restore added owner back
    void (*restored)(void *arg, UNDO_OWNER owner);
    void *arg;
} UNDO_MODULES;

// budget: the bytes the history may hold. Once it is full, each new step drops
// the oldest by moving the whole step array, O(steps); a ring of steps would
// make that constant
APP_UNDO *app_undo_init(const UNDO_MODULES *modules, size_t budget);
void app_undo_clean(APP_UNDO *undo);

// see history_begin, history_cut
void app_undo_begin(APP_UNDO *undo, const char *label, bool join);
void app_undo_end(APP_UNDO *undo);
void app_undo_cut(APP_UNDO *undo);
void app_undo_clear(APP_UNDO *undo);
HistoryApply app_undo_apply(APP_UNDO *undo, bool redo);
// there is a step to undo / redo
bool app_undo_can(const APP_UNDO *undo, bool redo);
// "Undo <step>" / "Redo <step>", without a step "Undo" / "Redo". Valid until
// the next call for the same side
const char *app_undo_label(APP_UNDO *undo, bool redo);
// see history_generation
uint64_t app_undo_generation(const APP_UNDO *undo);

// Records, each before the change. A param's raw value: only a kept one
// (param_is_kept) of an owner above
void app_undo_param(APP_UNDO *undo, PRM_CONTAIN *container, int val_id);
// a track's or a clip's name, or that it has the default one
void app_undo_name(APP_UNDO *undo, UNDO_OWNER owner);
// whether two graph ports / two backend ports are linked
void app_undo_graph_link(APP_UNDO *undo, uint64_t key_a, uint64_t key_b);
void app_undo_backend_link(APP_UNDO *undo, uint64_t key_a, uint64_t key_b);
// what a change of a clip's events touched, as seq_events_watch reports it -
// after the change
void app_undo_notes(APP_UNDO *undo, uint32_t clip_uid,
                    const SEQ_TOUCHED *touched, size_t count);
// a track, a clip or a plugin, with all it holds: before its Remove, or after
// its Add with added - it was not there before
void app_undo_existence(APP_UNDO *undo, UNDO_OWNER owner, bool added);

typedef struct _undo_state {
    void *image;
    size_t size;
} UNDO_STATE;
// a plugin's state around a preset load: taken before it, then recorded when
// it loaded - freed either way
UNDO_STATE app_undo_state_take(APP_UNDO *undo, UNDO_OWNER owner);
void app_undo_state(APP_UNDO *undo, UNDO_OWNER owner, UNDO_STATE state,
                    bool loaded);
