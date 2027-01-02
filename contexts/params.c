#include "params.h"
#include "../types.h"
#include "../util_funcs/intern_table.h"
#include "../util_funcs/log_funcs.h"
#include "../util_funcs/ring_buffer.h"
#include "../util_funcs/string_funcs.h"
#include <math.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

// max size for the ui<->rt parameter ring buffer messaging arrays
#define MAX_PARAM_RING_BUFFER_ARRAY_SIZE 1024

// what a ui_to_rt message sets, rt_to_ui ones are always a value
enum { PARAM_MSG_VALUE = 0, PARAM_MSG_RANGE, PARAM_MSG_COOKIE };

// message struct for the ui<->rt ring buffers - always "this param's value is
// now X" (or, ui_to_rt only, "its range / cookie is now ..."), never an
// operation to replay. Whichever side (rt/ui) originates a change computes the
// final, already-clamped result itself val_id (position in the container) uid
// rides along too, as a safety check: val_id alone is only a position, and
// add/remove resync can reuse a freed slot for a DIFFERENT param.
typedef struct _params_ring_data_bit {
    int val_id;
    uint32_t uid;
    union {
        PARAM_T param_value;
        struct {
            PARAM_T min_val;
            PARAM_T max_val;
        } range;
        void *cookie;
    };
    // ui_to_rt only: the value came from the owner (Operation_SyncValue), so
    // the rt side does not mark it changed
    bool from_owner;
    unsigned char kind; // a PARAM_MSG_*
} PARAM_RING_DATA_BIT;

// rt-side parameter - only what the audio thread actually touches. it only ever
// receives a final value to store (see param_msgs_process) or originates one
// itself (see param_set_value_rt)
typedef struct _params_param_rt {
    PARAM_T val;
    PARAM_T min_val;
    PARAM_T max_val;
    unsigned int val_changed;
    // owner-supplied stable identity, unique within this container - see
    // param_add_param's doc comment. Never a positional index.
    uint32_t uid;
    // owner-supplied secondary id, opaque to params.c
    uint32_t owner_id;
    // owner-supplied optional convenience pointer (e.g. a CLAP param cookie)
    //- borrowed, params.c never touches it. rt-only: nothing on the ui side
    // has ever needed a param's cookie. Replaced by param_set_cookie
    void *cookie;
    // val never reached the ui side (full rt_to_ui queue), see param_rt_resend
    bool resend;
    // the first of its sources in the container's played, -1 = none. val is
    // the base they play over
    int played;
    // the played value for the ui side, NaN = not played
    _Atomic(PARAM_T) ui_played;
} PRM_PARAM_RT;

// a source that plays a param
typedef struct _param_played {
    uint32_t source_tag;
    uint32_t source_uid;
    ControlKind kind;
    PARAM_T value;
    // the same param's next one in the order they started, or the next free
    // entry. -1 = the last
    int next;
} PRM_PLAYED;

// the user's values for one param, each in effect only with its paramUserSet
// bit in set
typedef struct _params_user_values {
    uint32_t set;
    // in the container's user_names
    uint64_t name;
    PARAM_T increment;
    PARAM_T def_val;
    bool hidden;
    uint32_t category_uid;
} PRM_USER_VALUES;

// ui-side parameter - everything the ui thread needs to present and edit a
// parameter.
typedef struct _params_param_ui {
    PARAM_T val;
    PARAM_T min_val;
    PARAM_T max_val;
    PARAM_T def_val; // default value
    // how much to increase or decrease the parameter
    PARAM_T inc_am;
    // display name - can change during the lifetime of the program
    //(Operation_ChangeName), unlike uid which never does
    char name[MAX_SHORT_NAME_LENGTH];
    uint32_t uid;
    // owner-supplied secondary id, opaque to params.c
    uint32_t owner_id;
    // in the container's keys, 0 = none
    uint64_t key;
    // bitmask of enum paramFlags
    uint32_t flags;
    // which category this param sits in, 0 = none (see param_category_
    // intern). A uid, not an index - so it survives anything that
    // renumbers, and a re-categorise is a single field write.
    uint32_t category_uid;
    // shown instead of the owner's name, inc_am, def_val, hidden flag and
    // category_uid above where set
    PRM_USER_VALUES user;
    // set once by param_add_param - lets param_get_handle/param_handle_
    // resolve turn this struct's own address into an opaque (container,
    // val_id) handle without exposing PRM_PARAM_UI itself outside params.c
    PRM_CONTAIN *self_container;
    int self_val_id;
    // value, name, flags or increment changed since param_changed_take last
    // returned it (or param_mark_changed marked it)
    bool changed;
    // what a full ui_to_rt queue refused, see param_ui_send. The value goes
    // with the from_owner of its latest store
    bool unsent_value;
    bool unsent_from_owner;
    bool unsent_range;
} PRM_PARAM_UI;

// one interned parameter category. Like PRM_PARAM_RT/UI each of these is its
// OWN malloc, for the same reason: the outer array is realloc'd on growth, and
// a handle handed out to the layer above must never move.
typedef struct _param_category {
    // set once at intern time - lets param_category_handle/param_category_
    // resolve turn this struct's own address into an opaque (container,
    // cat_id) handle, without exposing the struct itself outside params.c
    PRM_CONTAIN *self_container;
    int self_cat_id;
    uint32_t uid;
    // 0 = top level. The tree lives in THIS FIELD, not in the storage layout
    uint32_t parent_uid;
    // this category's own path segment only, never a whole path
    char name[MAX_CATEGORY_SEGMENT];
} PRM_PARAM_CATEGORY;

typedef struct _param_id_entry {
    uint32_t id;
    int val_id;
} PRM_ID_ENTRY;

// every alive param as id -> val_id, sorted by id then val_id for a binary
// search
typedef struct _param_id_index {
    PRM_ID_ENTRY *entries;
    unsigned int count;
    unsigned int max;
} PRM_ID_INDEX;

typedef struct _params_container {
    // the parameter arrays - each element is its OWN malloc'd PRM_PARAM_RT/UI.
    // That's deliberate: param_add_param grows these OUTER arrays with
    // realloc, which is only safe because they hold pointer VALUES. rt_params
    // should be touched only by the rt thread (but for ui_played), and the
    // ui_params only by the ui thread.
    PRM_PARAM_RT **rt_params;
    PRM_PARAM_UI **ui_params;
    // how many parameters are there
    unsigned int num_of_params_ui;
    unsigned int num_of_params_rt;
    // ring buffers for parameter manipulation/communication
    RING_BUFFER *param_rt_to_ui;
    RING_BUFFER *param_ui_to_rt;
    PRM_CONT_USER_DATA user_data;
    // bumped whenever the CX tree shape changes: a param added or freed, or
    // one moved to another category (Operation_SetCategory). Never by a
    // value/name/flag change - see param_container_changed.
    // generation_polled is the value the last param_container_changed call
    // saw, so "changed since you last asked" needs no state in the caller.
    uint32_t generation;
    uint32_t generation_polled;
    // any ui param has changed set - lets param_changed_take skip the scan
    bool any_changed;
    // any rt param has resend set - rt only, lets param_rt_resend skip the scan
    bool rt_resend;
    // any ui param has something unsent - lets param_ui_resend skip the scan
    bool ui_resend;
    // interned categories - own malloc each, outer array realloc'd (see
    // PRM_PARAM_CATEGORY). Never removed individually, so num_categories only
    // grows and every index below it is alive.
    PRM_PARAM_CATEGORY **categories;
    unsigned int num_categories;
    // for param_find_owner_id and param_find_uid. One index for both sides - a
    // param's ids and val_id are the same on both and never change. Changes
    // only where rt_params does (param_add_param, params_container_resync), so
    // the rt side reads it under the same rule.
    PRM_ID_INDEX owner_index;
    PRM_ID_INDEX uid_index;
    // PARAM_PLAYED_MAX entries, NULL without a control_in. Each is in its
    // param's list or in the free one - rt only
    PRM_PLAYED *played;
    int played_free;
    // written on [audio-thread], taken on [main-thread]
    atomic_uint played_refused;
    // every key ever added or given user values; the slot is the val_id of
    // the live param holding it, INTERN_SLOT_NONE when none does. ui-only
    INTERN_TABLE keys;
    // param_user_table_set's values, a key's at [key - 1]; a key past
    // user_count has none
    PRM_USER_VALUES *user_table;
    size_t user_count;
    // every user name ever set, kept so a name param_get_name returned
    // stays valid
    INTERN_TABLE user_names;
    // scratch buffer param_get_value_as_string formats into and returns a
    // pointer to - valid only until the next param_get_value_as_string call
    // on this container (any val_id)
    char value_string_scratch[MAX_STRING_MSG_LENGTH];
} PRM_CONTAIN;

// clamps val into [min_val, max_val].
static PARAM_T param_clamp(PARAM_T val, PARAM_T min_val, PARAM_T max_val) {
    if (val < min_val)
        return min_val;
    if (val > max_val)
        return max_val;
    return val;
}

// mark a ui param as changed for param_changed_take
static void param_ui_mark_changed(PRM_CONTAIN *param_container,
                                  PRM_PARAM_UI *cur_param) {
    cur_param->changed = true;
    param_container->any_changed = true;
}

// what the ui reads: the user's value where set, else the owner's
static const char *param_ui_name(const PRM_CONTAIN *param_container,
                                 const PRM_PARAM_UI *cur_param) {
    if (cur_param->user.set & PARAM_USER_NAME)
        return intern_name(&param_container->user_names, cur_param->user.name);
    return cur_param->name;
}

static PARAM_T param_ui_increment(const PRM_PARAM_UI *cur_param) {
    if (cur_param->user.set & PARAM_USER_INCREMENT)
        return cur_param->user.increment;
    return cur_param->inc_am;
}

static PARAM_T param_ui_default(const PRM_PARAM_UI *cur_param) {
    if (cur_param->user.set & PARAM_USER_DEFAULT)
        return cur_param->user.def_val;
    return cur_param->def_val;
}

// of the flags only hidden is the user's
static uint32_t param_ui_flags(const PRM_PARAM_UI *cur_param) {
    if (!(cur_param->user.set & PARAM_USER_HIDDEN))
        return cur_param->flags;
    if (cur_param->user.hidden)
        return cur_param->flags | PARAM_FLAG_HIDDEN;
    return cur_param->flags & ~(uint32_t)PARAM_FLAG_HIDDEN;
}

static uint32_t param_ui_category(const PRM_PARAM_UI *cur_param) {
    if (cur_param->user.set & PARAM_USER_CATEGORY)
        return cur_param->user.category_uid;
    return cur_param->category_uid;
}

// table's values for key, none set when it has none
static PRM_USER_VALUES param_user_find(const PRM_USER_VALUES *table,
                                       size_t count, uint64_t key) {
    if (key == 0 || key > count)
        return (PRM_USER_VALUES){0};
    return table[key - 1];
}

// position of the first entry not below (id, val_id)
static unsigned int param_index_lower(const PRM_ID_INDEX *index, uint32_t id,
                                      int val_id) {
    unsigned int low = 0;
    unsigned int high = index->count;
    while (low < high) {
        unsigned int mid = low + (high - low) / 2;
        const PRM_ID_ENTRY *entry = &index->entries[mid];
        if (entry->id < id || (entry->id == id && entry->val_id < val_id))
            low = mid + 1;
        else
            high = mid;
    }
    return low;
}

// id's lowest val_id, -1 if not found
static int param_index_find(const PRM_ID_INDEX *index, uint32_t id) {
    // val_ids are never negative, so -1 lands on the lowest one
    unsigned int pos = param_index_lower(index, id, -1);
    if (pos >= index->count || index->entries[pos].id != id)
        return -1;
    return index->entries[pos].val_id;
}

// room for one more entry, so the insert itself cannot fail. false on
// allocation failure
static bool param_index_reserve(PRM_ID_INDEX *index) {
    if (index->count < index->max)
        return true;
    unsigned int new_max = index->max ? index->max * 2 : 32;
    PRM_ID_ENTRY *grown =
        realloc(index->entries, new_max * sizeof(PRM_ID_ENTRY));
    if (!grown)
        return false;
    index->entries = grown;
    index->max = new_max;
    return true;
}

// needs param_index_reserve first
static void param_index_insert(PRM_ID_INDEX *index, uint32_t id, int val_id) {
    unsigned int pos = param_index_lower(index, id, val_id);
    PRM_ID_ENTRY *entries = index->entries;
    memmove(&entries[pos + 1], &entries[pos],
            (index->count - pos) * sizeof(PRM_ID_ENTRY));
    entries[pos] = (PRM_ID_ENTRY){.id = id, .val_id = val_id};
    index->count++;
}

static void param_index_remove(PRM_ID_INDEX *index, uint32_t id, int val_id) {
    unsigned int pos = param_index_lower(index, id, val_id);
    if (pos >= index->count)
        return;
    PRM_ID_ENTRY *entries = index->entries;
    if (entries[pos].id != id || entries[pos].val_id != val_id)
        return;
    index->count--;
    memmove(&entries[pos], &entries[pos + 1],
            (index->count - pos) * sizeof(PRM_ID_ENTRY));
}

// takes the source at *link out of its param's list
static void param_played_unlink(PRM_CONTAIN *param_container, int *link) {
    int idx = *link;
    *link = param_container->played[idx].next;
    param_container->played[idx].next = param_container->played_free;
    param_container->played_free = idx;
}

// what the rt side plays, the base when no source does
static PARAM_T param_played_value(const PRM_CONTAIN *param_container,
                                  const PRM_PARAM_RT *cur_param) {
    if (cur_param->played < 0)
        return cur_param->val;
    PARAM_T val = cur_param->val;
    PARAM_T offsets = 0;
    for (int i = cur_param->played; i >= 0;
         i = param_container->played[i].next) {
        const PRM_PLAYED *source = &param_container->played[i];
        if (source->kind == CONTROL_SET)
            val = source->value;
        else
            offsets += source->value;
    }
    return param_clamp(val + offsets, cur_param->min_val, cur_param->max_val);
}

// after a change to a played param: the ui side sees its value, and it is
// marked for the owner unless that is what the owner has
static void param_played_update(const PRM_CONTAIN *param_container,
                                PRM_PARAM_RT *cur_param, PARAM_T owner_has) {
    PARAM_T val = param_played_value(param_container, cur_param);
    if (val != owner_has)
        cur_param->val_changed = 1;
    // relaxed: the ui reads nothing else with it
    atomic_store_explicit(&cur_param->ui_played,
                          cur_param->played < 0 ? NAN : val,
                          memory_order_relaxed);
}

PRM_CONTAIN *
params_init_param_container(const PRM_CONT_USER_DATA *user_data_per_container) {
    PRM_CONTAIN *param_container = (PRM_CONTAIN *)malloc(sizeof(PRM_CONTAIN));
    if (!param_container)
        return NULL;
    param_container->param_rt_to_ui = NULL;
    param_container->param_ui_to_rt = NULL;
    param_container->num_of_params_rt = 0;
    param_container->num_of_params_ui = 0;
    param_container->rt_params = NULL;
    param_container->ui_params = NULL;
    param_container->generation = 0;
    param_container->generation_polled = 0;
    param_container->any_changed = false;
    param_container->rt_resend = false;
    param_container->ui_resend = false;
    param_container->categories = NULL;
    param_container->num_categories = 0;
    param_container->owner_index = (PRM_ID_INDEX){0};
    param_container->uid_index = (PRM_ID_INDEX){0};
    param_container->played = NULL;
    param_container->played_free = -1;
    atomic_init(&param_container->played_refused, 0);
    param_container->keys = (INTERN_TABLE){0};
    param_container->user_table = NULL;
    param_container->user_count = 0;
    param_container->user_names = (INTERN_TABLE){0};
    param_container->user_data.user_data = NULL;
    param_container->user_data.build_value = NULL;
    param_container->user_data.val_to_string = NULL;
    param_container->user_data.control_in = false;
    if (user_data_per_container) {
        param_container->user_data.user_data =
            user_data_per_container->user_data;
        param_container->user_data.build_value =
            user_data_per_container->build_value;
        param_container->user_data.val_to_string =
            user_data_per_container->val_to_string;
        param_container->user_data.control_in =
            user_data_per_container->control_in;
    }

    param_container->param_rt_to_ui = ring_buffer_init(
        sizeof(PARAM_RING_DATA_BIT), MAX_PARAM_RING_BUFFER_ARRAY_SIZE);
    param_container->param_ui_to_rt = ring_buffer_init(
        sizeof(PARAM_RING_DATA_BIT), MAX_PARAM_RING_BUFFER_ARRAY_SIZE);
    if (!param_container->param_rt_to_ui || !param_container->param_ui_to_rt) {
        param_clean_param_container(param_container);
        return NULL;
    }
    if (param_container->user_data.control_in) {
        param_container->played = malloc(PARAM_PLAYED_MAX * sizeof(PRM_PLAYED));
        if (!param_container->played) {
            param_clean_param_container(param_container);
            return NULL;
        }
        for (int i = 0; i < PARAM_PLAYED_MAX; i++)
            param_container->played[i].next =
                i + 1 < PARAM_PLAYED_MAX ? i + 1 : -1;
        param_container->played_free = 0;
    }

    return param_container;
}

// monotonic counter for every param's uid, across every container, never
// reset - so a uid identifies a param program-wide, not just within its own
// container. Only param_add_param touches this, and that is [main-thread] only
// (it mallocs).
static uint32_t next_param_uid = 0;

int param_add_param(PRM_CONTAIN *param_container, const char *name,
                    const char *key, PARAM_T val, PARAM_T min, PARAM_T max,
                    PARAM_T inc, uint32_t uid, uint32_t owner_id,
                    uint32_t flags, uint32_t category_uid, void *cookie) {
    if (!param_container)
        return -1;
    if (!name)
        return -1;
    if (uid == 0) {
        // "genuinely new, mint one" - the owner matches survivors by its own
        // key and passes their existing uid back (see params_container_
        // resync), it never invents a number itself
        uid = ++next_param_uid;
    }
    // a caller-supplied uid must stay unique within this container - fail
    // loudly here rather than silently corrupting the CX layer later (see
    // param_get_uid's doc). A minted one is unique by construction.
    else if (param_find_uid(param_container, uid) != -1)
        return -1;
    uint64_t key_id = 0;
    if (key && key[0] != '\0') {
        if (param_find_key(param_container, key) != -1)
            return -1;
        // a failed add below leaves the entry with no slot, harmless
        key_id = intern_add(&param_container->keys, key);
        if (key_id == 0)
            return -1;
    }

    PRM_PARAM_RT *new_rt_param = malloc(sizeof(PRM_PARAM_RT));
    if (!new_rt_param)
        return -1;
    PRM_PARAM_UI *new_ui_param = malloc(sizeof(PRM_PARAM_UI));
    if (!new_ui_param) {
        free(new_rt_param);
        return -1;
    }
    if (!param_index_reserve(&param_container->owner_index) ||
        !param_index_reserve(&param_container->uid_index)) {
        free(new_rt_param);
        free(new_ui_param);
        return -1;
    }

    // reuse a freed slot before growing; ui_params is NULL at the same
    // index, so checking rt_params alone is enough
    int reuse_idx = -1;
    for (unsigned int i = 0; i < param_container->num_of_params_rt; i++) {
        if (!param_container->rt_params[i]) {
            reuse_idx = (int)i;
            break;
        }
    }

    unsigned int idx;
    if (reuse_idx != -1) {
        idx = (unsigned int)reuse_idx;
    } else {
        unsigned int new_count = param_container->num_of_params_rt + 1;
        // growing this outer pointer array is always safe to realloc - it
        // only ever moves pointer VALUES, never the structs they point at
        PRM_PARAM_RT **new_rt_array = realloc(
            param_container->rt_params, new_count * sizeof(PRM_PARAM_RT *));
        if (!new_rt_array) {
            free(new_rt_param);
            free(new_ui_param);
            return -1;
        }
        param_container->rt_params = new_rt_array;
        PRM_PARAM_UI **new_ui_array = realloc(
            param_container->ui_params, new_count * sizeof(PRM_PARAM_UI *));
        if (!new_ui_array) {
            free(new_rt_param);
            free(new_ui_param);
            return -1;
        }
        param_container->ui_params = new_ui_array;

        idx = param_container->num_of_params_rt;
        param_container->num_of_params_rt = new_count;
        param_container->num_of_params_ui = new_count;
    }

    param_container->rt_params[idx] = new_rt_param;
    param_container->ui_params[idx] = new_ui_param;
    param_index_insert(&param_container->owner_index, owner_id, (int)idx);
    param_index_insert(&param_container->uid_index, uid, (int)idx);
    intern_set_slot(&param_container->keys, key_id, idx);

    new_rt_param->val = val;
    new_rt_param->min_val = min;
    new_rt_param->max_val = max;
    new_rt_param->val_changed = 0;
    new_rt_param->uid = uid;
    new_rt_param->owner_id = owner_id;
    new_rt_param->cookie = cookie;
    new_rt_param->resend = false;
    new_rt_param->played = -1;
    atomic_init(&new_rt_param->ui_played, NAN);

    new_ui_param->val = val;
    new_ui_param->min_val = min;
    new_ui_param->max_val = max;
    new_ui_param->def_val = val;
    new_ui_param->inc_am = inc;
    str_utf8_copy(new_ui_param->name, sizeof(new_ui_param->name), name,
                  strlen(name));
    new_ui_param->uid = uid;
    new_ui_param->owner_id = owner_id;
    new_ui_param->key = key_id;
    new_ui_param->flags = flags;
    new_ui_param->category_uid = category_uid;
    new_ui_param->user = param_user_find(param_container->user_table,
                                         param_container->user_count, key_id);
    new_ui_param->self_container = param_container;
    new_ui_param->self_val_id = (int)idx;
    new_ui_param->changed = false;
    new_ui_param->unsent_value = false;
    new_ui_param->unsent_from_owner = false;
    new_ui_param->unsent_range = false;

    param_container->generation++;

    return (int)idx;
}

void params_container_resync(PRM_CONTAIN *param_container,
                             const PARAM_RESYNC_ITEM *new_params,
                             unsigned int new_count) {
    if (!param_container)
        return;
    if (!new_params && new_count > 0)
        return;

    // pass 1: free and NULL any alive slot whose uid is no longer in
    // new_params - never shift survivors 
    for (unsigned int val_id = 0; val_id < param_container->num_of_params_rt;
        val_id++) {
        if (!param_container->rt_params[val_id])
            continue;
        uint32_t cur_uid = param_container->rt_params[val_id]->uid;
        unsigned int still_present = 0;
        for (unsigned int i = 0; i < new_count; i++) {
            if (new_params[i].uid == cur_uid) {
                still_present = 1;
                break;
            }
        }
        if (still_present)
            continue;
        PRM_PARAM_RT *gone = param_container->rt_params[val_id];
        param_index_remove(&param_container->owner_index, gone->owner_id,
                           (int)val_id);
        param_index_remove(&param_container->uid_index, cur_uid, (int)val_id);
        while (gone->played >= 0)
            param_played_unlink(param_container, &gone->played);
        intern_set_slot(&param_container->keys,
                        param_container->ui_params[val_id]->key,
                        INTERN_SLOT_NONE);
        free(gone);
        param_container->rt_params[val_id] = NULL;
        free(param_container->ui_params[val_id]);
        param_container->ui_params[val_id] = NULL;
        param_container->generation++;
    }

    // pass 2: add anything not already alive via param_add_param (reuses a
    // freed slot if pass 1 left one). A survivor is left untouched -
    // value/name refresh is the owner's own job. An item carrying uid 0
    // ("new, mint it") never matches here, since no live param can hold 0.
    for (unsigned int i = 0; i < new_count; i++) {
        if (param_find_uid(param_container, new_params[i].uid) != -1)
            continue;
        param_add_param(param_container, new_params[i].name, new_params[i].key,
                        new_params[i].val, new_params[i].min, new_params[i].max,
                        new_params[i].inc, new_params[i].uid,
                        new_params[i].owner_id, new_params[i].flags,
                        new_params[i].category_uid, new_params[i].cookie);
    }
}

// cur_param shows user from now on
static void param_user_apply(PRM_CONTAIN *param_container,
                             PRM_PARAM_UI *cur_param, PRM_USER_VALUES user) {
    const char *shown_name = param_ui_name(param_container, cur_param);
    PARAM_T shown_inc = param_ui_increment(cur_param);
    uint32_t shown_flags = param_ui_flags(cur_param);
    uint32_t shown_category = param_ui_category(cur_param);
    cur_param->user = user;
    if (strcmp(shown_name, param_ui_name(param_container, cur_param)) != 0 ||
        shown_inc != param_ui_increment(cur_param) ||
        shown_flags != param_ui_flags(cur_param))
        param_ui_mark_changed(param_container, cur_param);
    if (shown_category != param_ui_category(cur_param))
        param_container->generation++;
}

int param_user_table_set(PRM_CONTAIN *param_container,
                         const PARAM_USER_ITEM *items, unsigned int count) {
    if (!param_container)
        return -1;
    if (!items && count > 0)
        return -1;
    // the table is indexed by key, so every key is interned first
    size_t table_count = 0;
    for (unsigned int i = 0; i < count; i++) {
        if (!items[i].key || items[i].key[0] == '\0')
            continue;
        uint64_t key = intern_add(&param_container->keys, items[i].key);
        if (key == 0)
            return -1;
        if (key > table_count)
            table_count = (size_t)key;
    }
    PRM_USER_VALUES *table = NULL;
    if (table_count > 0) {
        table = calloc(table_count, sizeof(PRM_USER_VALUES));
        if (!table)
            return -1;
    }
    for (unsigned int i = 0; i < count; i++) {
        const PARAM_USER_ITEM *item = &items[i];
        if (!item->key || item->key[0] == '\0')
            continue;
        PRM_USER_VALUES *user =
            &table[intern_find(&param_container->keys, item->key) - 1];
        *user = (PRM_USER_VALUES){0};
        if ((item->set & PARAM_USER_NAME) && item->name &&
            item->name[0] != '\0') {
            user->name = intern_add(&param_container->user_names, item->name);
            if (user->name == 0) {
                free(table);
                return -1;
            }
            user->set |= PARAM_USER_NAME;
        }
        if ((item->set & PARAM_USER_INCREMENT) && !isnan(item->increment)) {
            user->increment = item->increment;
            user->set |= PARAM_USER_INCREMENT;
        }
        if ((item->set & PARAM_USER_DEFAULT) && !isnan(item->def_val)) {
            user->def_val = item->def_val;
            user->set |= PARAM_USER_DEFAULT;
        }
        user->hidden = item->hidden;
        user->category_uid = item->category_uid;
        user->set |= item->set & (PARAM_USER_HIDDEN | PARAM_USER_CATEGORY);
    }

    for (unsigned int i = 0; i < param_container->num_of_params_ui; i++) {
        PRM_PARAM_UI *cur_param = param_container->ui_params[i];
        if (!cur_param)
            continue;
        param_user_apply(param_container, cur_param,
                         param_user_find(table, table_count, cur_param->key));
    }
    free(param_container->user_table);
    param_container->user_table = table;
    param_container->user_count = table_count;
    return 0;
}

// false, and a retry by param_ui_resend, when the ui_to_rt queue is full
static bool param_ui_write(PRM_CONTAIN *param_container,
                           const PARAM_RING_DATA_BIT *send_bit) {
    if (ring_buffer_write(param_container->param_ui_to_rt, send_bit,
                          sizeof(*send_bit)) == 1)
        return true;
    param_container->ui_resend = true;
    return false;
}

// send the rt side what it has not got of this param: its range, then its
// value, so a value never overtakes an unsent range. What the queue refuses
// stays marked. false when refused
static bool param_ui_send(PRM_CONTAIN *param_container, int val_id,
                          PRM_PARAM_UI *cur_param) {
    if (cur_param->unsent_range) {
        PARAM_RING_DATA_BIT send_bit = {
            .val_id = val_id,
            .uid = cur_param->uid,
            .range = {.min_val = cur_param->min_val,
                      .max_val = cur_param->max_val},
            .kind = PARAM_MSG_RANGE};
        if (!param_ui_write(param_container, &send_bit))
            return false;
        cur_param->unsent_range = false;
    }
    if (cur_param->unsent_value) {
        PARAM_RING_DATA_BIT send_bit = {
            .val_id = val_id,
            .uid = cur_param->uid,
            .param_value = cur_param->val,
            .from_owner = cur_param->unsent_from_owner};
        if (!param_ui_write(param_container, &send_bit))
            return false;
        cur_param->unsent_value = false;
    }
    return true;
}

// send what a full ui_to_rt queue refused, once there is room
static void param_ui_resend(PRM_CONTAIN *param_container) {
    if (!param_container->ui_resend)
        return;
    // a send that does not fit sets it again
    param_container->ui_resend = false;
    for (unsigned int i = 0; i < param_container->num_of_params_ui; i++) {
        PRM_PARAM_UI *cur_param = param_container->ui_params[i];
        if (!cur_param ||
            !(cur_param->unsent_value || cur_param->unsent_range))
            continue;
        // still full - the rest wait for the next call
        if (!param_ui_send(param_container, (int)i, cur_param))
            return;
    }
}

void param_msgs_process(PRM_CONTAIN *param_container, unsigned int rt_params) {
    if (!param_container)
        return;

    RING_BUFFER *ring_buffer = NULL;
    if (!rt_params)
        ring_buffer = param_container->param_rt_to_ui;
    if (rt_params)
        ring_buffer = param_container->param_ui_to_rt;
    if (!ring_buffer)
        return;

    unsigned int cur_items = ring_buffer_return_items(ring_buffer);
    for (unsigned int i = 0; i < cur_items; i++) {
        PARAM_RING_DATA_BIT cur_bit;
        int read_buffer =
            ring_buffer_read(ring_buffer, &cur_bit, sizeof(cur_bit));
        if (read_buffer <= 0)
            continue;
        //  NULL/uid checks reject a message targeting a freed or
        //  freed-and-reused slot.
        if (rt_params) {
            if ((unsigned int)cur_bit.val_id >=
                param_container->num_of_params_rt)
                continue;
            PRM_PARAM_RT *cur_param =
                param_container->rt_params[cur_bit.val_id];
            if (!cur_param || cur_param->uid != cur_bit.uid)
                continue;
            if (cur_bit.kind == PARAM_MSG_COOKIE) {
                cur_param->cookie = cur_bit.cookie;
                continue;
            }
            bool played = cur_param->played >= 0;
            PARAM_T owner_has = param_played_value(param_container, cur_param);
            if (cur_bit.kind == PARAM_MSG_RANGE) {
                // val kept inside it - the ui's clamped value, if it changed,
                // follows as its own message
                cur_param->min_val = cur_bit.range.min_val;
                cur_param->max_val = cur_bit.range.max_val;
                cur_param->val = param_clamp(cur_param->val, cur_param->min_val,
                                             cur_param->max_val);
            } else if (cur_bit.from_owner) {
                // a ui change not yet sent to the owner wins over the older
                // value the owner reported. Of a played param the mark can be
                // the sources', so there the last one counts
                if (played || cur_param->val_changed == 0)
                    cur_param->val = cur_bit.param_value;
                owner_has = cur_bit.param_value;
            } else {
                cur_param->val = cur_bit.param_value;
                if (!played)
                    cur_param->val_changed = 1;
            }
            if (played)
                param_played_update(param_container, cur_param, owner_has);
        } else {
            if ((unsigned int)cur_bit.val_id >=
                param_container->num_of_params_ui)
                continue;
            PRM_PARAM_UI *cur_param = param_container->ui_params[cur_bit.val_id];
            if (!cur_param || cur_param->uid != cur_bit.uid)
                continue;
            if (cur_param->val != cur_bit.param_value)
                param_ui_mark_changed(param_container, cur_param);
            cur_param->val = cur_bit.param_value;
            // the rt side has the value this side now shows
            cur_param->unsent_value = false;
        }
    }
    if (!rt_params)
        param_ui_resend(param_container);
}

// send an rt param's value to the ui side. A full queue marks it for
// param_rt_resend instead. false when it did not fit
static bool param_rt_send(PRM_CONTAIN *param_container, int val_id,
                          PRM_PARAM_RT *cur_param) {
    PARAM_RING_DATA_BIT send_bit = {
        .val_id = val_id, .uid = cur_param->uid, .param_value = cur_param->val};
    cur_param->resend = ring_buffer_write(param_container->param_rt_to_ui,
                                          &send_bit, sizeof(send_bit)) != 1;
    if (cur_param->resend)
        param_container->rt_resend = true;
    return !cur_param->resend;
}

int param_set_value_rt(PRM_CONTAIN *param_container, int val_id,
                       PARAM_T set_to) {
    if (!param_container)
        return -1;
    if (isnan(set_to))
        return -1;
    if (val_id < 0 || (unsigned int)val_id >= param_container->num_of_params_rt)
        return -1;
    PRM_PARAM_RT *cur_param = param_container->rt_params[val_id];
    if (!cur_param)
        return -1;

    PARAM_T prev_val = cur_param->val;
    PARAM_T new_val =
        param_clamp(set_to, cur_param->min_val, cur_param->max_val);
    cur_param->val = new_val;
    if (cur_param->played >= 0)
        param_played_update(param_container, cur_param, new_val);
    // only send the change to the other side if the value actually changed.
    // val_changed stays as is - this value came from the owner
    if (new_val != prev_val &&
        !param_rt_send(param_container, val_id, cur_param))
        return -1;
    return 0;
}

int param_send_value_rt(PRM_CONTAIN *param_container, int val_id) {
    if (!param_container)
        return -1;
    if (val_id < 0 || (unsigned int)val_id >= param_container->num_of_params_rt)
        return -1;
    PRM_PARAM_RT *cur_param = param_container->rt_params[val_id];
    if (!cur_param)
        return -1;
    return param_rt_send(param_container, val_id, cur_param) ? 0 : -1;
}

void param_rt_resend(PRM_CONTAIN *param_container) {
    if (!param_container || !param_container->rt_resend)
        return;
    // a send that does not fit sets it again
    param_container->rt_resend = false;
    for (unsigned int i = 0; i < param_container->num_of_params_rt; i++) {
        PRM_PARAM_RT *cur_param = param_container->rt_params[i];
        if (!cur_param || !cur_param->resend)
            continue;
        // still full - the rest wait for the next call
        if (!param_rt_send(param_container, (int)i, cur_param))
            return;
    }
}

int param_control_rt(PRM_CONTAIN *param_container, const CONTROL_REC *rec) {
    if (!param_container || !param_container->played || !rec)
        return -1;
    if (rec->kind != CONTROL_RELEASE && !isfinite(rec->value))
        return -1;
    int val_id = param_find_uid(param_container, rec->param);
    if (val_id == -1)
        return -1;
    PRM_PARAM_RT *cur_param = param_container->rt_params[val_id];
    PRM_PLAYED *played = param_container->played;
    PARAM_T owner_has = param_played_value(param_container, cur_param);

    // the source's entry, or the list's end
    int *link = &cur_param->played;
    while (*link >= 0 && (played[*link].source_tag != rec->source_tag ||
                          played[*link].source_uid != rec->source_uid))
        link = &played[*link].next;
    if (rec->kind == CONTROL_RELEASE) {
        if (*link < 0)
            return -1;
        param_played_unlink(param_container, link);
    } else {
        if (*link < 0) {
            int idx = param_container->played_free;
            if (idx < 0) {
                atomic_fetch_add(&param_container->played_refused, 1);
                return -1;
            }
            param_container->played_free = played[idx].next;
            played[idx] = (PRM_PLAYED){.source_tag = rec->source_tag,
                                       .source_uid = rec->source_uid,
                                       .next = -1};
            *link = idx;
        }
        played[*link].kind = rec->kind;
        played[*link].value = rec->value;
    }
    param_played_update(param_container, cur_param, owner_has);
    return val_id;
}

bool param_get_played(PRM_CONTAIN *param_container, int val_id, PARAM_T *out) {
    if (!param_container || val_id < 0 ||
        (unsigned int)val_id >= param_container->num_of_params_ui)
        return false;
    if (!param_container->rt_params[val_id])
        return false;
    PARAM_T val = atomic_load_explicit(
        &param_container->rt_params[val_id]->ui_played, memory_order_relaxed);
    if (isnan(val))
        return false;
    if (out)
        *out = val;
    return true;
}

uint32_t param_played_refused_take(PRM_CONTAIN *param_container) {
    if (!param_container)
        return 0;
    return atomic_exchange(&param_container->played_refused, 0);
}

// store a ui param's new value; if it changed, mark it. Then send the rt side
// what it has not got
static void param_ui_value_store(PRM_CONTAIN *param_container, int val_id,
                                 PRM_PARAM_UI *cur_param, PARAM_T new_val,
                                 bool from_owner) {
    if (new_val != cur_param->val) {
        cur_param->val = new_val;
        param_ui_mark_changed(param_container, cur_param);
        cur_param->unsent_value = true;
        cur_param->unsent_from_owner = from_owner;
    }
    param_ui_send(param_container, val_id, cur_param);
}

int param_set_value(PRM_CONTAIN *param_container, int val_id, PARAM_T set_to,
                    const char *set_string_to, unsigned char param_op) {
    if (!param_container)
        return -1;
    if (isnan(set_to))
        return -1;
    if (val_id < 0 || (unsigned int)val_id >= param_container->num_of_params_ui)
        return -1;
    PRM_PARAM_UI *cur_param = param_container->ui_params[val_id];
    if (!cur_param)
        return -1;

    // property-only operations - mutate the owner's ui-only fields, nothing to
    // clamp or propagate to the rt side, which has no matching fields. Marked
    // only when what the ui reads changes - a user value may stand over it
    PARAM_T shown_inc = param_ui_increment(cur_param);
    uint32_t shown_flags = param_ui_flags(cur_param);
    uint32_t shown_category = param_ui_category(cur_param);
    switch (param_op) {
    case Operation_SetIncr:
        cur_param->inc_am = set_to;
        if (param_ui_increment(cur_param) != shown_inc)
            param_ui_mark_changed(param_container, cur_param);
        return 0;
    case Operation_SetDefValue:
        cur_param->def_val = set_to;
        return 0;
    case Operation_ChangeName: {
        if (!set_string_to)
            return 0;
        // compared as stored, so the same long name is no change
        char new_name[MAX_SHORT_NAME_LENGTH];
        size_t new_len = str_utf8_copy(new_name, sizeof(new_name),
                                       set_string_to, strlen(set_string_to));
        if (strcmp(cur_param->name, new_name) != 0) {
            memcpy(cur_param->name, new_name, new_len + 1);
            if (!(cur_param->user.set & PARAM_USER_NAME))
                param_ui_mark_changed(param_container, cur_param);
        }
        return 0;
    }
    case Operation_SetFlags:
        cur_param->flags = (uint32_t)set_to;
        if (param_ui_flags(cur_param) != shown_flags)
            param_ui_mark_changed(param_container, cur_param);
        return 0;
    case Operation_SetCategory:
        // structural: the param hangs under a different parent afterwards, so
        // the generation has to move even though the param SET is unchanged.
        // Only when it actually differs - a rescan re-reporting the same
        // category must not trigger a resync.
        cur_param->category_uid = (uint32_t)set_to;
        if (param_ui_category(cur_param) != shown_category)
            param_container->generation++;
        return 0;
    default:
        break;
    }

    // value operations - compute the new value, clamp it, and if it
    // actually changed send that final value to the rt side
    PARAM_T prev_val = cur_param->val;
    PARAM_T new_val = prev_val;
    switch (param_op) {
    case Operation_Decrease:
        new_val = prev_val - set_to * param_ui_increment(cur_param);
        break;
    case Operation_Increase:
        new_val = prev_val + set_to * param_ui_increment(cur_param);
        break;
    case Operation_SetValue:
    case Operation_SyncValue:
        new_val = set_to;
        break;
    case Operation_DefValue:
        new_val = param_ui_default(cur_param);
        break;
    default:
        return -1;
    }
    new_val = param_clamp(new_val, cur_param->min_val, cur_param->max_val);
    param_ui_value_store(param_container, val_id, cur_param, new_val,
                         param_op == Operation_SyncValue);
    return 0;
}

int param_set_range(PRM_CONTAIN *param_container, int val_id, PARAM_T min,
                    PARAM_T max, bool from_owner) {
    if (!param_container)
        return -1;
    if (isnan(min) || isnan(max) || min > max)
        return -1;
    if (val_id < 0 || (unsigned int)val_id >= param_container->num_of_params_ui)
        return -1;
    PRM_PARAM_UI *cur_param = param_container->ui_params[val_id];
    if (!cur_param)
        return -1;
    if (cur_param->min_val == min && cur_param->max_val == max)
        return 0;
    cur_param->min_val = min;
    cur_param->max_val = max;
    param_ui_mark_changed(param_container, cur_param);
    // param_ui_send sends it before the clamped value
    cur_param->unsent_range = true;
    param_ui_value_store(param_container, val_id, cur_param,
                         param_clamp(cur_param->val, min, max), from_owner);
    return 0;
}

int param_set_cookie(PRM_CONTAIN *param_container, int val_id, void *cookie) {
    if (!param_container)
        return -1;
    if (val_id < 0 || (unsigned int)val_id >= param_container->num_of_params_ui)
        return -1;
    PRM_PARAM_UI *cur_param = param_container->ui_params[val_id];
    if (!cur_param)
        return -1;
    PARAM_RING_DATA_BIT send_bit = {.val_id = val_id,
                                    .uid = cur_param->uid,
                                    .cookie = cookie,
                                    .kind = PARAM_MSG_COOKIE};
    return ring_buffer_write(param_container->param_ui_to_rt, &send_bit,
                             sizeof(send_bit)) == 1
               ? 0
               : -1;
}

void *param_cookie_return_rt(PRM_CONTAIN *param_container, int val_id) {
    if (!param_container)
        return NULL;
    if (val_id < 0 || (unsigned int)val_id >= param_container->num_of_params_rt)
        return NULL;
    if (!param_container->rt_params[val_id])
        return NULL;
    return param_container->rt_params[val_id]->cookie;
}

uint32_t param_get_uid(PRM_CONTAIN *param_container, int val_id,
                       unsigned int rt_params) {
    if (!param_container)
        return 0;
    if (rt_params) {
        if (val_id < 0 ||
            (unsigned int)val_id >= param_container->num_of_params_rt)
            return 0;
        if (!param_container->rt_params[val_id])
            return 0;
        return param_container->rt_params[val_id]->uid;
    }
    if (val_id < 0 || (unsigned int)val_id >= param_container->num_of_params_ui)
        return 0;
    if (!param_container->ui_params[val_id])
        return 0;
    return param_container->ui_params[val_id]->uid;
}

uint32_t param_get_owner_id(PRM_CONTAIN *param_container, int val_id,
                            unsigned int rt_params) {
    if (!param_container)
        return 0;
    if (rt_params) {
        if (val_id < 0 ||
            (unsigned int)val_id >= param_container->num_of_params_rt)
            return 0;
        if (!param_container->rt_params[val_id])
            return 0;
        return param_container->rt_params[val_id]->owner_id;
    }
    if (val_id < 0 || (unsigned int)val_id >= param_container->num_of_params_ui)
        return 0;
    if (!param_container->ui_params[val_id])
        return 0;
    return param_container->ui_params[val_id]->owner_id;
}

int param_find_uid(PRM_CONTAIN *param_container, uint32_t uid) {
    if (!param_container)
        return -1;
    return param_index_find(&param_container->uid_index, uid);
}

int param_find_owner_id(PRM_CONTAIN *param_container, uint32_t owner_id) {
    if (!param_container)
        return -1;
    return param_index_find(&param_container->owner_index, owner_id);
}

const char *param_get_key(PRM_CONTAIN *param_container, int val_id) {
    if (!param_container)
        return NULL;
    if (val_id < 0 || (unsigned int)val_id >= param_container->num_of_params_ui)
        return NULL;
    if (!param_container->ui_params[val_id])
        return NULL;
    const char *key = intern_name(&param_container->keys,
                                  param_container->ui_params[val_id]->key);
    return key ? key : "";
}

int param_find_key(PRM_CONTAIN *param_container, const char *key) {
    if (!param_container)
        return -1;
    size_t slot = intern_slot(&param_container->keys,
                              intern_find(&param_container->keys, key));
    if (slot == INTERN_SLOT_NONE)
        return -1;
    return (int)slot;
}

PARAM_T param_get_increment(PRM_CONTAIN *param_container, int val_id) {
    if (!param_container)
        return -1;
    if (val_id < 0 || (unsigned int)val_id >= param_container->num_of_params_ui)
        return -1;
    if (!param_container->ui_params[val_id])
        return -1;
    return param_ui_increment(param_container->ui_params[val_id]);
}

PARAM_T param_get_min(PRM_CONTAIN *param_container, int val_id) {
    if (!param_container)
        return -1;
    if (val_id < 0 || (unsigned int)val_id >= param_container->num_of_params_ui)
        return -1;
    if (!param_container->ui_params[val_id])
        return -1;
    return param_container->ui_params[val_id]->min_val;
}

PARAM_T param_get_max(PRM_CONTAIN *param_container, int val_id) {
    if (!param_container)
        return -1;
    if (val_id < 0 || (unsigned int)val_id >= param_container->num_of_params_ui)
        return -1;
    if (!param_container->ui_params[val_id])
        return -1;
    return param_container->ui_params[val_id]->max_val;
}

PARAM_T param_get_value(PRM_CONTAIN *param_container, int val_id,
                        unsigned int rt_params) {
    if (!param_container)
        return -1;
    if (rt_params) {
        if (val_id < 0 ||
            (unsigned int)val_id >= param_container->num_of_params_rt)
            return -1;
        PRM_PARAM_RT *cur_param = param_container->rt_params[val_id];
        if (!cur_param)
            return -1;
        // when returning the value we mark this param as no longer changed -
        // only the rt side tracks this (see PRM_PARAM_RT's doc comment)
        cur_param->val_changed = 0;
        PARAM_T raw_val = param_played_value(param_container, cur_param);
        if (param_container->user_data.build_value)
            return param_container->user_data.build_value(
                param_container->user_data.user_data, val_id, raw_val,
                rt_params);
        return raw_val;
    }
    if (val_id < 0 || (unsigned int)val_id >= param_container->num_of_params_ui)
        return -1;
    if (!param_container->ui_params[val_id])
        return -1;
    PARAM_T raw_val = param_container->ui_params[val_id]->val;
    if (param_container->user_data.build_value)
        return param_container->user_data.build_value(
            param_container->user_data.user_data, val_id, raw_val, rt_params);
    return raw_val;
}

// smallest decimal count d where inc*10^d is (within an epsilon) a whole
// number, capped at 6 - inc=1 -> 0 decimals, inc=0.001 -> 3.
static int param_decimals_for_inc(PARAM_T inc) {
    if (inc <= 0)
        return 2;
    PARAM_T abs_inc = fabs(inc);
    for (int d = 0; d <= 6; d++) {
        PARAM_T scaled = abs_inc * pow(10, d);
        if (fabs(scaled - round(scaled)) < 1e-6)
            return d;
    }
    return 6;
}

PARAM_T param_get_raw_value(PRM_CONTAIN *param_container, int val_id) {
    if (!param_container || val_id < 0 ||
        (unsigned int)val_id >= param_container->num_of_params_ui)
        return -1;
    if (!param_container->ui_params[val_id])
        return -1;
    return param_container->ui_params[val_id]->val;
}

const char *param_get_value_as_string(PRM_CONTAIN *param_container,
                                      int val_id, PARAM_T value) {
    if (!param_container)
        return NULL;
    // no owner-supplied formatter - format the given value as a plain number,
    // decimal count derived from this param's own increment
    if (!param_container->user_data.user_data ||
        !param_container->user_data.val_to_string) {
        if (val_id < 0 ||
            (unsigned int)val_id >= param_container->num_of_params_ui)
            return NULL;
        if (!param_container->ui_params[val_id])
            return NULL;
        int decimals = param_decimals_for_inc(
            param_ui_increment(param_container->ui_params[val_id]));
        snprintf(param_container->value_string_scratch,
                sizeof(param_container->value_string_scratch), "%.*f",
                decimals, value);
        return param_container->value_string_scratch;
    }

    unsigned int wrote = param_container->user_data.val_to_string(
        param_container->user_data.user_data, val_id, value,
        param_container->value_string_scratch,
        sizeof(param_container->value_string_scratch));
    if (!wrote)
        return NULL;
    return param_container->value_string_scratch;
}

int param_get_if_changed_rt(PRM_CONTAIN *param_container, int val_id) {
    if (!param_container)
        return -1;
    if (val_id < 0 || (unsigned int)val_id >= param_container->num_of_params_rt)
        return -1;
    if (!param_container->rt_params[val_id])
        return -1;
    return param_container->rt_params[val_id]->val_changed;
}

int param_get_if_any_changed_rt(PRM_CONTAIN *param_container) {
    if (!param_container)
        return -1;
    unsigned int num_params = param_container->num_of_params_rt;
    if (num_params == 0)
        return -1;
    for (unsigned int i = 0; i < num_params; i++) {
        if (!param_container->rt_params[i])
            continue;
        if (param_container->rt_params[i]->val_changed == 1)
            return 1;
    }
    return 0;
}

uint32_t param_get_flags(PRM_CONTAIN *param_container, int val_id) {
    if (!param_container)
        return 0;
    if (val_id < 0 || (unsigned int)val_id >= param_container->num_of_params_ui)
        return 0;
    if (!param_container->ui_params[val_id])
        return 0;
    return param_container->ui_params[val_id]->flags;
}

unsigned int param_is_hidden(PRM_CONTAIN *param_container, int val_id) {
    if (!param_container)
        return 0;
    if (val_id < 0 || (unsigned int)val_id >= param_container->num_of_params_ui)
        return 0;
    if (!param_container->ui_params[val_id])
        return 0;
    return (param_ui_flags(param_container->ui_params[val_id]) &
            PARAM_FLAG_HIDDEN) != 0;
}

unsigned int param_is_readonly(PRM_CONTAIN *param_container, int val_id) {
    if (!param_container)
        return 0;
    if (val_id < 0 || (unsigned int)val_id >= param_container->num_of_params_ui)
        return 0;
    if (!param_container->ui_params[val_id])
        return 0;
    return (param_container->ui_params[val_id]->flags & PARAM_FLAG_READONLY) != 0;
}

bool param_is_kept(PRM_CONTAIN *param_container, int val_id) {
    const char *key = param_get_key(param_container, val_id);
    return key && key[0] != '\0' && !param_is_readonly(param_container, val_id) &&
           (param_get_flags(param_container, val_id) & PARAM_FLAG_NO_SAVE) == 0;
}

unsigned int param_is_enum(PRM_CONTAIN *param_container, int val_id) {
    if (!param_container)
        return 0;
    if (val_id < 0 || (unsigned int)val_id >= param_container->num_of_params_ui)
        return 0;
    if (!param_container->ui_params[val_id])
        return 0;
    return (param_container->ui_params[val_id]->flags & PARAM_FLAG_ENUM) != 0;
}

const char *param_get_name(PRM_CONTAIN *param_container, int val_id) {
    if (!param_container)
        return NULL;
    if (val_id < 0 || (unsigned int)val_id >= param_container->num_of_params_ui)
        return NULL;
    if (!param_container->ui_params[val_id])
        return NULL;
    return param_ui_name(param_container, param_container->ui_params[val_id]);
}

bool param_get_owner_values(PRM_CONTAIN *param_container, int val_id,
                            PARAM_USER_ITEM *out) {
    if (!param_container || !out)
        return false;
    if (val_id < 0 || (unsigned int)val_id >= param_container->num_of_params_ui)
        return false;
    const PRM_PARAM_UI *cur_param = param_container->ui_params[val_id];
    if (!cur_param)
        return false;
    const char *key = intern_name(&param_container->keys, cur_param->key);
    *out = (PARAM_USER_ITEM){
        .key = key ? key : "",
        .set = PARAM_USER_NAME | PARAM_USER_INCREMENT | PARAM_USER_DEFAULT |
               PARAM_USER_HIDDEN | PARAM_USER_CATEGORY,
        .name = cur_param->name,
        .increment = cur_param->inc_am,
        .def_val = cur_param->def_val,
        .hidden = (cur_param->flags & PARAM_FLAG_HIDDEN) != 0,
        .category_uid = cur_param->category_uid,
    };
    return true;
}

void *param_get_handle(PRM_CONTAIN *param_container, int val_id) {
    if (!param_container)
        return NULL;
    if (val_id < 0 || (unsigned int)val_id >= param_container->num_of_params_ui)
        return NULL;
    if (!param_container->ui_params[val_id])
        return NULL;
    return (void *)param_container->ui_params[val_id];
}

bool param_handle_resolve(void *handle, PRM_CONTAIN **out_container,
                          int *out_val_id) {
    if (!handle)
        return false;
    PRM_PARAM_UI *ui = (PRM_PARAM_UI *)handle;
    if (out_container)
        *out_container = ui->self_container;
    if (out_val_id)
        *out_val_id = ui->self_val_id;
    return true;
}

// monotonic counter for every interned category's uid, across every
// container, never reset - so a category uid is unique program-wide the same
// way a param uid is. 
static uint32_t next_category_uid = 0;

uint32_t param_category_intern(PRM_CONTAIN *param_container,
                               uint32_t parent_uid, const char *name) {
    if (!param_container || !name || name[0] == '\0')
        return 0;
    // compared as stored, so a long name finds the category it made before
    char segment[MAX_CATEGORY_SEGMENT];
    size_t segment_len =
        str_utf8_copy(segment, sizeof(segment), name, strlen(name));
    // the parent must already be here, so a parent chain only goes down in
    // uid and always ends at the top level
    bool parent_found = parent_uid == 0;
    for (unsigned int i = 0; i < param_container->num_categories; i++) {
        PRM_PARAM_CATEGORY *cat = param_container->categories[i];
        if (!cat)
            continue;
        if (cat->uid == parent_uid)
            parent_found = true;
        if (cat->parent_uid == parent_uid && strcmp(cat->name, segment) == 0)
            return cat->uid;
    }
    if (!parent_found)
        return 0;

    unsigned int idx = param_container->num_categories;
    // growing this outer pointer array is safe to realloc for the same reason
    // rt_params/ui_params are - it only moves pointer VALUES
    PRM_PARAM_CATEGORY **grown =
        realloc(param_container->categories,
                (idx + 1) * sizeof(PRM_PARAM_CATEGORY *));
    if (!grown)
        return 0;
    param_container->categories = grown;

    PRM_PARAM_CATEGORY *cat = malloc(sizeof(PRM_PARAM_CATEGORY));
    if (!cat)
        return 0;
    memcpy(cat->name, segment, segment_len + 1);
    cat->parent_uid = parent_uid;
    cat->uid = ++next_category_uid;
    cat->self_container = param_container;
    cat->self_cat_id = (int)idx;

    param_container->categories[idx] = cat;
    param_container->num_categories = idx + 1;
    // no generation bump here: a category nothing points at yet is not
    // enumerated, so nothing is visible until a param is added into it or
    // moved into it - and both of those bump it themselves
    return cat->uid;
}

uint32_t param_category_intern_path(PRM_CONTAIN *param_container,
                                    const char *path, char sep) {
    if (!param_container || !path)
        return 0;
    uint32_t parent_uid = 0;
    size_t pos = 0;
    const char *seg;
    size_t len;
    while (str_segment_next(path, sep, &pos, &seg, &len)) {
        char name[MAX_CATEGORY_SEGMENT];
        str_utf8_copy(name, sizeof(name), seg, len);
        uint32_t uid = param_category_intern(param_container, parent_uid, name);
        if (uid == 0)
            return parent_uid;
        parent_uid = uid;
    }
    return parent_uid;
}

unsigned int param_return_num_categories(PRM_CONTAIN *param_container) {
    if (!param_container)
        return 0;
    return param_container->num_categories;
}

// shared bounds check - categories are never freed individually, so a valid
// index always yields a live entity
static PRM_PARAM_CATEGORY *param_category_at(PRM_CONTAIN *param_container,
                                             int cat_id) {
    if (!param_container)
        return NULL;
    if (cat_id < 0 || (unsigned int)cat_id >= param_container->num_categories)
        return NULL;
    return param_container->categories[cat_id];
}

uint32_t param_category_uid(PRM_CONTAIN *param_container, int cat_id) {
    PRM_PARAM_CATEGORY *cat = param_category_at(param_container, cat_id);
    return cat ? cat->uid : 0;
}

uint32_t param_category_parent(PRM_CONTAIN *param_container, int cat_id) {
    PRM_PARAM_CATEGORY *cat = param_category_at(param_container, cat_id);
    return cat ? cat->parent_uid : 0;
}

const char *param_category_name(PRM_CONTAIN *param_container, int cat_id) {
    PRM_PARAM_CATEGORY *cat = param_category_at(param_container, cat_id);
    return cat ? cat->name : NULL;
}

int param_category_find_uid(PRM_CONTAIN *param_container, uint32_t uid) {
    if (!param_container || uid == 0)
        return -1;
    for (unsigned int i = 0; i < param_container->num_categories; i++) {
        PRM_PARAM_CATEGORY *cat = param_container->categories[i];
        if (cat && cat->uid == uid)
            return (int)i;
    }
    return -1;
}

void *param_category_handle(PRM_CONTAIN *param_container, int cat_id) {
    return (void *)param_category_at(param_container, cat_id);
}

bool param_category_resolve(void *handle, PRM_CONTAIN **out_container,
                            int *out_cat_id) {
    if (!handle)
        return false;
    PRM_PARAM_CATEGORY *cat = (PRM_PARAM_CATEGORY *)handle;
    if (out_container)
        *out_container = cat->self_container;
    if (out_cat_id)
        *out_cat_id = cat->self_cat_id;
    return true;
}

uint32_t param_get_category_uid(PRM_CONTAIN *param_container, int val_id) {
    if (!param_container)
        return 0;
    if (val_id < 0 || (unsigned int)val_id >= param_container->num_of_params_ui)
        return 0;
    if (!param_container->ui_params[val_id])
        return 0;
    return param_ui_category(param_container->ui_params[val_id]);
}

void param_mark_changed(PRM_CONTAIN *param_container, int val_id) {
    if (!param_container)
        return;
    if (val_id >= 0) {
        if ((unsigned int)val_id >= param_container->num_of_params_ui)
            return;
        if (param_container->ui_params[val_id])
            param_ui_mark_changed(param_container,
                                  param_container->ui_params[val_id]);
        return;
    }
    for (unsigned int i = 0; i < param_container->num_of_params_ui; i++) {
        if (param_container->ui_params[i])
            param_ui_mark_changed(param_container, param_container->ui_params[i]);
    }
}

size_t param_changed_take(PRM_CONTAIN *param_container, int *val_ids,
                          size_t cap) {
    if (!param_container || !val_ids || cap == 0)
        return 0;
    if (!param_container->any_changed)
        return 0;
    size_t taken = 0;
    for (unsigned int i = 0; i < param_container->num_of_params_ui; i++) {
        PRM_PARAM_UI *cur_param = param_container->ui_params[i];
        if (!cur_param || !cur_param->changed)
            continue;
        // out of room - the rest stay marked for the next call
        if (taken == cap)
            return taken;
        cur_param->changed = false;
        val_ids[taken++] = (int)i;
    }
    param_container->any_changed = false;
    return taken;
}

bool param_container_changed(PRM_CONTAIN *param_container) {
    if (!param_container)
        return false;
    if (param_container->generation == param_container->generation_polled)
        return false;
    param_container->generation_polled = param_container->generation;
    return true;
}

unsigned int param_return_num_params(PRM_CONTAIN *param_container,
                                     unsigned int rt_params) {
    if (!param_container)
        return 0;
    if (rt_params)
        return param_container->num_of_params_rt;
    return param_container->num_of_params_ui;
}

void param_clean_param_container(PRM_CONTAIN *param_container) {
    if (!param_container)
        return;
    ring_buffer_clean(param_container->param_rt_to_ui);
    ring_buffer_clean(param_container->param_ui_to_rt);
    if (param_container->rt_params) {
        for (unsigned int i = 0; i < param_container->num_of_params_rt; i++)
            if (param_container->rt_params[i])
                free(param_container->rt_params[i]);
        free(param_container->rt_params);
    }
    if (param_container->ui_params) {
        for (unsigned int i = 0; i < param_container->num_of_params_ui; i++)
            if (param_container->ui_params[i])
                free(param_container->ui_params[i]);
        free(param_container->ui_params);
    }
    if (param_container->categories) {
        for (unsigned int i = 0; i < param_container->num_categories; i++)
            if (param_container->categories[i])
                free(param_container->categories[i]);
        free(param_container->categories);
    }
    free(param_container->owner_index.entries);
    free(param_container->uid_index.entries);
    free(param_container->played);
    intern_clean(&param_container->keys);
    free(param_container->user_table);
    intern_clean(&param_container->user_names);

    free(param_container);
}
