#pragma once
#include <stdbool.h>
#include <stddef.h>
#include "ids.h"
#include "data_actions.h"
#include "data_seq.h"

// The contract shared by the data layer (app_data.c) and the context layer
// (app_intrf.c). The data layer describes each piece of program state as a
// DataObject: an opaque handle plus a static table of operations. The context
// layer never switches on a type tag, it only calls through the ops table.
//
// This header depends only on ids.h (also dependency-free), so the context/ui
// layers can be reused with a different data layer.

typedef struct DataObject DataObject;
typedef struct DataOps DataOps;

// What a DataObject is able to do. Kept as an explicit bitmask (rather than
// only relying on which function pointers are non NULL) so the context/ui
// layers can ask "is this capable of X" cheaply, and so "capable but currently
// empty" stays distinguishable from "not capable".
typedef enum {
    DATA_CAP_NAME = 1 << 0,
    DATA_CAP_CHILDREN = 1 << 1,
    // action_list/action_args/list_count/list_at/action_do - see
    // data_actions.h. Per-action availability is DataAction.enabled, so
    // there is no separate DATA_CAP_RENAME or similar per-action cap.
    DATA_CAP_ACTIONS = 1 << 2,
    // value_as_string/value_range
    DATA_CAP_VALUE = 1 << 3,
    // is_hidden
    DATA_CAP_HIDDEN = 1 << 4,
    // group_key
    DATA_CAP_GROUP = 1 << 5,
    // latency
    DATA_CAP_LATENCY = 1 << 6,
    // seq_query/seq_edit - see data_seq.h
    DATA_CAP_SEQ_EVENTS = 1 << 7,
    // playhead
    DATA_CAP_PLAYHEAD = 1 << 8,
    // history_begin/history_end, on the root
    DATA_CAP_HISTORY = 1 << 9,
} DataCapabilities;

struct DataOps {
    // bitmask of DataCapabilities
    unsigned int capabilities;

    // MANDATORY (not capability-gated). Return this object's identity: stable
    // while the object lives, program-unique, and never reused for a different
    // object. Must not return CONTEXT_ID_NULL.
    ContextId (*id)(void *user_data);

    // DATA_CAP_CHILDREN
    // how many children this object currently has
    size_t (*child_count)(void *user_data);
    // fill *out with the child at idx. return false (and leave *out zeroed) if
    // idx is out of range.
    bool (*child_at)(void *user_data, size_t idx, DataObject *out);

    // DATA_CAP_NAME
    // return a display name for this object. The string is owned by the data
    // layer and stays valid while the object exists; callers that need to keep
    // it past that must copy. Navigation (main thread) use only. May return
    // NULL on error.
    const char *(*name)(void *user_data);

    // DATA_CAP_VALUE
    // return a display string for this object's current value. The string
    // is owned by the data layer and stays valid while the object exists -
    // same lifetime contract as name(). May return NULL on error.
    const char *(*value_as_string)(void *user_data);
    // fill the object's numeric range/step, if it has one. Returns false
    // (out-params untouched) if it doesn't or on error.
    bool (*value_range)(void *user_data, double *out_min, double *out_max,
                        double *out_inc);

    // DATA_CAP_HIDDEN
    // is this object currently hidden? A property of an already-existing object
    bool (*is_hidden)(void *user_data);

    // DATA_CAP_GROUP
    // the DataChoice.group_key this object stands for. 0 when it stands for
    // none
    uint64_t (*group_key)(void *user_data);

    // DATA_CAP_LATENCY
    // the processing latency this object adds, in frames. 0 for none
    uint32_t (*latency)(void *user_data);

    // DATA_CAP_SEQ_EVENTS
    // write up to cap of the events overlapping [from, to) whose kind is in
    // kinds (a mask of DATA_SEQ_KIND_BIT) and whose number is number (or
    // DATA_SEQ_NUMBER_ANY), in order - a length 0 counts as 1 tick. Return
    // how many match, however many were written. out may be NULL for cap 0
    size_t (*seq_query)(void *user_data, uint32_t from, uint32_t to,
                        uint32_t kinds, uint32_t number, DataSeqEvent *out,
                        size_t cap);
    // apply the edits in order, all or none; OK writes each INSERT's
    // event.id. ERR_STALE: an id the object does not have (or this batch
    // removed). ERR_INVALID: a kind, CC number or op not accepted. ERR_DATA:
    // out of memory
    DataActionResult (*seq_edit)(void *user_data, DataSeqEdit *edits,
                                 size_t count);

    // DATA_CAP_PLAYHEAD
    // fill *out. Return false (*out zeroed) on error
    bool (*playhead)(void *user_data, DataSeqPlayhead *out);

    // DATA_CAP_HISTORY
    // what changes between a begin and its end is one undo step. They nest:
    // the outermost pair makes the step, its label (copied) names it
    void (*history_begin)(void *user_data, const char *label);
    void (*history_end)(void *user_data);

    // DATA_CAP_ACTIONS - see data_actions.h for the flow and struct docs.
    // action_list and action_do also get the DataObject's root_user_data.
    // fill *out with up to cap available actions for this object.
    size_t (*action_list)(void *user_data, void *root_user_data,
                          DataAction *out, size_t cap);
    // fill *out with up to cap argument specs the given action (type, id)
    // needs.
    size_t (*action_args)(void *user_data, DataActionType type, uint32_t id,
                          DataArgSpec *out, size_t cap);
    // how many options `list` currently has (list is a DataArgSpec.list value
    // returned by action_args - the caller forwards it unchanged). `partial`
    // is the request as filled in so far (earlier args may already carry a
    // value), so a list's content can depend on an earlier arg - e.g. a
    // CONNECT action's target list is filtered by the chosen source.
    // `branch` is which level of the list: 0 for the top, otherwise the value
    // of one of its DATA_CHOICE_BRANCH rows. An unknown branch is empty. May
    // return 0 to mean "unknown, page with list_at until it returns false"
    // instead of "empty".
    size_t (*list_count)(void *user_data, DataListId list,
                         const DataActionReq *partial, uint64_t branch);
    // fill *out with option idx of `list` at `branch`. return false (and
    // leave *out zeroed) if idx is out of range.
    bool (*list_at)(void *user_data, DataListId list,
                    const DataActionReq *partial, uint64_t branch, size_t idx,
                    DataChoice *out);
    // execute the action. On success that creates a new object, *out_new is
    // set to its ContextId; otherwise *out_new is left untouched.
    DataActionResult (*action_do)(void *user_data, void *root_user_data,
                                  const DataActionReq *req, ContextId *out_new);
};

struct DataObject {
    // operation table for this object, like a vtable. One shared immutable
    // DataOps instance per data kind, so comparing ops by pointer identifies
    // the kind.
    const DataOps *ops;
    // opaque handle owned by the data layer. The context layer only borrows it
    // and must never free or modify it.
    void *user_data;
    // the root object's handle, the same on every object of the tree
    // (data_child_at copies it down). Same rules as user_data.
    void *root_user_data;
};

static inline bool data_obj_valid(const DataObject *obj) {
    return obj && obj->ops;
}

static inline bool data_obj_has(const DataObject *obj, DataCapabilities cap) {
    return data_obj_valid(obj) && (obj->ops->capabilities & (unsigned int)cap);
}

static inline size_t data_child_count(const DataObject *obj) {
    if (!data_obj_has(obj, DATA_CAP_CHILDREN) || !obj->ops->child_count)
        return 0;
    return obj->ops->child_count(obj->user_data);
}

static inline bool data_child_at(const DataObject *obj, size_t idx,
                                 DataObject *out) {
    if (!out)
        return false;
    out->ops = NULL;
    out->user_data = NULL;
    out->root_user_data = NULL;
    if (!data_obj_has(obj, DATA_CAP_CHILDREN) || !obj->ops->child_at)
        return false;
    if (!obj->ops->child_at(obj->user_data, idx, out))
        return false;
    out->root_user_data = obj->root_user_data;
    return true;
}

static inline const char *data_name(const DataObject *obj) {
    if (!data_obj_has(obj, DATA_CAP_NAME) || !obj->ops->name)
        return NULL;
    return obj->ops->name(obj->user_data);
}

static inline const char *data_value_as_string(const DataObject *obj) {
    if (!data_obj_has(obj, DATA_CAP_VALUE) || !obj->ops->value_as_string)
        return NULL;
    return obj->ops->value_as_string(obj->user_data);
}

static inline bool data_value_range(const DataObject *obj, double *out_min,
                                    double *out_max, double *out_inc) {
    if (!data_obj_has(obj, DATA_CAP_VALUE) || !obj->ops->value_range)
        return false;
    return obj->ops->value_range(obj->user_data, out_min, out_max, out_inc);
}

static inline bool data_is_hidden(const DataObject *obj) {
    if (!data_obj_has(obj, DATA_CAP_HIDDEN) || !obj->ops->is_hidden)
        return false;
    return obj->ops->is_hidden(obj->user_data);
}

static inline uint64_t data_group_key(const DataObject *obj) {
    if (!data_obj_has(obj, DATA_CAP_GROUP) || !obj->ops->group_key)
        return 0;
    return obj->ops->group_key(obj->user_data);
}

static inline uint32_t data_latency(const DataObject *obj) {
    if (!data_obj_has(obj, DATA_CAP_LATENCY) || !obj->ops->latency)
        return 0;
    return obj->ops->latency(obj->user_data);
}
static inline size_t data_seq_query(const DataObject *obj, uint32_t from,
                                    uint32_t to, uint32_t kinds,
                                    uint32_t number, DataSeqEvent *out,
                                    size_t cap) {
    if (!data_obj_has(obj, DATA_CAP_SEQ_EVENTS) || !obj->ops->seq_query)
        return 0;
    return obj->ops->seq_query(obj->user_data, from, to, kinds, number, out,
                               cap);
}

static inline DataActionResult data_seq_edit(const DataObject *obj,
                                             DataSeqEdit *edits,
                                             size_t count) {
    if (!data_obj_has(obj, DATA_CAP_SEQ_EVENTS) || !obj->ops->seq_edit)
        return DATA_ACTION_ERR_INVALID;
    return obj->ops->seq_edit(obj->user_data, edits, count);
}

static inline bool data_playhead(const DataObject *obj,
                                 DataSeqPlayhead *out) {
    if (!out)
        return false;
    *out = (DataSeqPlayhead){0};
    if (!data_obj_has(obj, DATA_CAP_PLAYHEAD) || !obj->ops->playhead)
        return false;
    return obj->ops->playhead(obj->user_data, out);
}

static inline void data_history_begin(const DataObject *obj,
                                      const char *label) {
    if (data_obj_has(obj, DATA_CAP_HISTORY) && obj->ops->history_begin)
        obj->ops->history_begin(obj->user_data, label);
}

static inline void data_history_end(const DataObject *obj) {
    if (data_obj_has(obj, DATA_CAP_HISTORY) && obj->ops->history_end)
        obj->ops->history_end(obj->user_data);
}

static inline ContextId data_id(const DataObject *obj) {
    if (!data_obj_valid(obj) || !obj->ops->id)
        return CONTEXT_ID_NULL;
    return obj->ops->id(obj->user_data);
}

static inline size_t data_action_list(const DataObject *obj, DataAction *out,
                                      size_t cap) {
    if (!data_obj_has(obj, DATA_CAP_ACTIONS) || !obj->ops->action_list)
        return 0;
    return obj->ops->action_list(obj->user_data, obj->root_user_data, out, cap);
}

static inline size_t data_action_args(const DataObject *obj,
                                      DataActionType type, uint32_t id,
                                      DataArgSpec *out, size_t cap) {
    if (!data_obj_has(obj, DATA_CAP_ACTIONS) || !obj->ops->action_args)
        return 0;
    return obj->ops->action_args(obj->user_data, type, id, out, cap);
}

static inline size_t data_list_count(const DataObject *obj, DataListId list,
                                     const DataActionReq *partial,
                                     uint64_t branch) {
    if (!data_obj_has(obj, DATA_CAP_ACTIONS) || !obj->ops->list_count)
        return 0;
    return obj->ops->list_count(obj->user_data, list, partial, branch);
}

static inline bool data_list_at(const DataObject *obj, DataListId list,
                                const DataActionReq *partial, uint64_t branch,
                                size_t idx, DataChoice *out) {
    if (!out)
        return false;
    out->value = 0;
    out->label = NULL;
    out->flags = 0;
    out->group_key = 0;
    out->group_label = NULL;
    if (!data_obj_has(obj, DATA_CAP_ACTIONS) || !obj->ops->list_at)
        return false;
    return obj->ops->list_at(obj->user_data, list, partial, branch, idx, out);
}

static inline DataActionResult data_action_do(const DataObject *obj,
                                               const DataActionReq *req,
                                               ContextId *out_new) {
    if (out_new)
        *out_new = CONTEXT_ID_NULL;
    if (!data_obj_has(obj, DATA_CAP_ACTIONS) || !obj->ops->action_do || !req)
        return DATA_ACTION_ERR_INVALID;
    return obj->ops->action_do(obj->user_data, obj->root_user_data, req,
                               out_new);
}
