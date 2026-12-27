#pragma once
#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>
#include "ids.h"

// Actions contract shared by the data layer (app_data.c) and the context
// layer (app_intrf.c). Dependency-free (only ids.h), included by
// data_object.h since DataOps references these types.
//
// Flow: nav_cx_actions (menu) -> nav_cx_action_args (per-action DataArgSpec)
// -> for CHOICE/MULTI_CHOICE args, nav_cx_list_count/nav_cx_list_at (pass the
// half-filled DataActionReq as `partial` so one arg's list can depend on an
// earlier arg's value, and the `branch` being browsed - see
// DATA_CHOICE_BRANCH) -> nav_cx_action_do. Every buffer here is caller-owned
// (stack array or a single struct); nothing in this interface allocates.

// Opaque, namespaced like ContextId (composed with MAKE_LIST_ID in
// app_data.c). Identifies which enumerable list a CHOICE/MULTI_CHOICE arg
// draws its options from. List kinds are static (compile-time constants),
// not counter-allocated - there is exactly one "LV2 catalogue" list etc. for
// the life of the program.
typedef uint64_t DataListId;
#define DATA_LIST_NONE ((DataListId)0)

typedef enum {
    DATA_ACTION_REMOVE,
    DATA_ACTION_ADD_CHOICE,
    DATA_ACTION_ADD_FILE_PATH,
    DATA_ACTION_CONNECT,      // generic bipartite toggle-connect: one source,
                               // many targets, both drawn from named lists.
    DATA_ACTION_SET_VALUE,    // set to an absolute numeric value
    DATA_ACTION_ADJUST_VALUE, // move by a signed step COUNT, not a raw value
    DATA_ACTION_SET_CHOICE,   // set to a value picked from a named list
    DATA_ACTION_REFRESH,      // refresh the context (for example refresh contexts lists)
    DATA_ACTION_COMMAND,      // do it now, no payload - the (type, id) pair
                               // says what (Play, Stop)
    DATA_ACTION_SAVE,         // save the context's state under a name
    DATA_ACTION_LOAD,         // replace the context's state with one from a
                               // path
    DATA_ACTION_LAUNCH,       // start playing the context (a clip)
    DATA_ACTION_STOP,         // stop what the context plays (a track)
    DATA_ACTION_QUANTIZE,     // move the context's notes onto a grid
    DATA_ACTION_TRANSPOSE,    // move the context's notes' pitches
    DATA_ACTION_VELOCITY_SCALE, // scale the context's notes' velocities
    DATA_ACTION_CLEAR,        // remove what the context holds (a clip's events)
    DATA_ACTION_DUPLICATE,    // a copy of the context, out_new
    DATA_ACTION_RENAME,       // give the context another name, "" for its
                               // default one
    DATA_ACTION_RECORD,       // record into the context (a clip), a toggle
    DATA_ACTION_UNDO,         // take back the last step, labelled with it.
                               // ERR_STALE: what some of it changed is gone,
                               // the rest is taken back
    DATA_ACTION_REDO,         // do again the last step taken back, ERR_STALE
                               // as for Undo
} DataActionType;

typedef enum {
    DATA_ARG_STRING,
    DATA_ARG_PATH,
    DATA_ARG_CHOICE,
    DATA_ARG_MULTI_CHOICE,
    DATA_ARG_NUMBER,
} DataArgKind;

typedef enum {
    DATA_ACTION_STYLE_NORMAL,
    DATA_ACTION_STYLE_DANGEROUS,
} DataActionStyle;

typedef enum {
    DATA_ACTION_OK = 0,
    DATA_ACTION_ERR_INVALID,      // bad context / action / args, or a choice
                                   // value that isn't from the arg's list
    DATA_ACTION_ERR_NOT_ALLOWED,  // action exists but isn't enabled right now
    DATA_ACTION_ERR_STALE,        // choice value was valid, its item is gone
                                   // now - caller should re-pull the list
    DATA_ACTION_ERR_DATA,         // module rejected the request (bad file,
                                   // load failed, link failed, ...)
} DataActionResult;

// one entry in a context's action menu
typedef struct {
    DataActionType type;
    // tells apart actions of one type on one context, 0 when there is one.
    // Opaque to the caller, which hands it back with the type
    uint32_t id;
    // borrowed, static in the data layer. Its text may change at the
    // context's next action list (Undo / Redo's do): copy it to keep it
    const char *label;
    const char *tooltip;
    bool enabled;
    // a toggle that is on, false for any other action
    bool active;
    DataActionStyle style;
} DataAction;

// one input an action needs
typedef struct {
    const char *name;       // "path", "source", "targets" - borrowed, static
    const char *label;
    DataArgKind kind;
    bool required;
    DataListId list;        // set iff kind is CHOICE / MULTI_CHOICE, else
                             // DATA_LIST_NONE
} DataArgSpec;

#define DATA_CHOICE_LINKED (1u << 0)
// the row is a category of the list, not an option. Picking it opens it: the
// caller lists again with this row's value as `branch`. Never an action value
#define DATA_CHOICE_BRANCH (1u << 1)

// one option for a CHOICE / MULTI_CHOICE arg
typedef struct {
    uint64_t value;          // MAKE_ID(list_namespace, stable item key) -
                              // never a positional index
    const char *label;       // borrowed, valid while the module's list lives
    uint32_t flags;          // DATA_CHOICE_LINKED: already linked to
                              // partial->connect.source (connect lists only).
                              // DATA_CHOICE_BRANCH: a category row.
    // which group this row belongs to, for a view that wants to filter by one.
    // Stable and comparable within this list; matches the group an object
    // declares through DataOps.group_key, if one does. 0 when the list has no
    // grouping, in which case group_label is NULL too. group_label is borrowed
    // on the same terms as label
    uint64_t group_key;
    const char *group_label;
} DataChoice;

// the filled-in request to execute an action. Strings and the targets[]
// array are borrowed for the duration of the action_do call only - the
// module copies whatever it needs to keep past the call.
typedef struct {
    DataActionType type;
    uint32_t id; // the DataAction's
    union {
        struct {
            uint64_t choice_value; // also used by DATA_ACTION_SET_CHOICE -
                                   // same shape, "a value picked from a list"
        } add_choice;
        struct {
            const char *path;
        } add_file_path;
        struct {
            uint64_t source;           // MAKE_ID(domain_namespace, key)
            const uint64_t *targets;   // MAKE_ID(domain_namespace, key) each
            size_t target_count;
        } connect;
        struct {
            double value;
        } set_value;
        struct {
            int step; // signed step count, sign maps to Increase/Decrease
        } adjust_value;
        struct {
            const char *name;
        } save;
        struct {
            const char *name;
        } rename;
        // QUANTIZE: steps a beat, TRANSPOSE: semitones, VELOCITY_SCALE:
        // percent
        struct {
            double amount;
        } notes;
        // DATA_ACTION_REMOVE, DATA_ACTION_REFRESH, DATA_ACTION_COMMAND,
        // DATA_ACTION_LAUNCH, DATA_ACTION_STOP, DATA_ACTION_CLEAR,
        // DATA_ACTION_DUPLICATE, DATA_ACTION_RECORD, DATA_ACTION_UNDO,
        // DATA_ACTION_REDO: no payload
    };
} DataActionReq;
