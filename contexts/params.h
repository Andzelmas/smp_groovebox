#pragma once
#include "../structs.h"
#include "../types.h"
#include "../util_funcs/control_buf.h"
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
// operations param_set_value can apply to a parameter - the value ops
// (Decrease/Increase/SetValue/DefValue/SyncValue) clamp and may propagate to
// the rt side; the property ops (SetIncr/SetDefValue/ChangeName/SetFlags/
// SetCategory) only ever mutate the owner's ui-only fields (see param_set_
// value's own doc comment) - a user value (param_user_table_set) shows over
// them.
enum paramOperType {
    Operation_Nothing = 0x00,
    Operation_Decrease = 0x01,
    Operation_Increase = 0x02,
    Operation_SetValue = 0x03,
    // set the value of the parameter to the default value
    Operation_DefValue = 0x04,
    // set the increment of the parameter to this value
    Operation_SetIncr = 0x05,
    // set the default value to this value
    Operation_SetDefValue = 0x06,
    // change the name of the parameter
    Operation_ChangeName = 0x07,
    // replace the whole flags bitmask (see enum paramFlags) with set_to
    Operation_SetFlags = 0x08,
    // move the param into the category whose uid is set_to (0 = none). The
    // only property op that is STRUCTURAL - it changes which parent the param
    // hangs under, so it bumps the container generation
    Operation_SetCategory = 0x09,
    // set the value to set_to, reported by the owner (e.g. a CLAP plugin
    // rescan) - the rt side stores it without marking it changed, so it is
    // not sent back to the owner
    Operation_SyncValue = 0x0A
};

// per-parameter property bits, translated by the owner from its own flag
// source. 
enum paramFlags {
    PARAM_FLAG_HIDDEN   = 1 << 0,
    PARAM_FLAG_READONLY = 1 << 1,
    PARAM_FLAG_ENUM     = 1 << 2,
    // the value is not saved in a song, nor set when one loads
    PARAM_FLAG_NO_SAVE  = 1 << 3,
};

// buffer size of ONE parameter-category name segment (see param_category_
// intern), so a whole CLAP module path (CLAP_PATH_SIZE) fits in one segment
#define MAX_CATEGORY_SEGMENT 1024

// {param, source} pairs one container plays at a time, see param_control_rt
#define PARAM_PLAYED_MAX 128

// struct that holds the parameters
typedef struct _params_container PRM_CONTAIN;

// user data and functions supplied by the parameter's owner, per container.
// user_data is passed back to all callbacks unchanged.
// build_value: turns a param's raw stored value into the value param_get_
// value should return - curve mapping, interpolation, anything the owner
// wants. May be NULL, in which case param_get_value returns the raw value
// unchanged. rt_params tells the callback which side is asking
// val_to_string: writes a display string for a param's value - the owner
// decides the whole presentation (plain number, dB, True/False, a choice
// label, anything). May be NULL, in which case param_get_value_as_string
// formats the value as a plain number, decimals from the param's increment.
// Use only on [main-thread]
// control_in: the owner has a control in, whose records it gives to
// param_control_rt
typedef struct _params_cont_user_data {
    void *user_data;
    PARAM_T (*build_value)(const void *user_data, int val_id, PARAM_T raw_val,
                           unsigned int rt_params);
    unsigned int (*val_to_string)(const void *user_data, int val_id,
                                  PARAM_T value, char *ret_string,
                                  uint32_t string_len);
    bool control_in;
} PRM_CONT_USER_DATA;

// initializes an empty parameter container (0 params) with the given owner
// callbacks - add parameters to it with param_add_param.
PRM_CONTAIN *
params_init_param_container(const PRM_CONT_USER_DATA *user_data_per_container);

// appends one parameter to the container. Pass uid 0 for a genuinely new
// parameter and params.c mints one: unique program-wide (not merely within this
// container) Pass a non-zero uid only to re-add a parameter that already has
// one - in practice only params_container_resync does that, for a survivor.
// Fails (returns -1) if a caller-supplied uid already exists in this container
// (checked via param_find_uid) or on allocation failure. name is
// copied immediately, not borrowed past this call, cut to fit
// MAX_SHORT_NAME_LENGTH without splitting a UTF-8 character. key is the owner's
// persistent name for the param, the same every run (what a saved setting is
// matched by), copied too. NULL or "" = no key; a non-empty key must be unique
// among this container's live params, else the add fails. owner_id is a second,
// separate identifier, opaque to params.c - the OWNER's own name for this
// param, in whatever id space the owner uses (CLAP's clap_id, an index into
// the owner's own array, a module-private enum). 
// cookie is optional convenience storage for the owner (e.g. a CLAP param's
// cookie) - may be NULL, and is only ever readable from the rt side (see
// param_cookie_return_rt), replaced by param_set_cookie. flags is this param's
// initial paramFlags bitmask (0 if the owner has no flag source). category_uid
// is which category this param sits in (see param_category_intern), 0 for
// none. Reuses a freed slot if one exists, else grows the container. Returns
// the new val_id (same index on both the rt and ui side) on success.
int param_add_param(PRM_CONTAIN *param_container, const char *name,
                    const char *key, PARAM_T val, PARAM_T min, PARAM_T max,
                    PARAM_T inc, uint32_t uid, uint32_t owner_id,
                    uint32_t flags, uint32_t category_uid, void *cookie);

// one parameter as the owner currently sees it, for params_container_resync.
// name and key are copied, don't need to outlive the call. A survivor keeps
// the key it was added with. uid: for a survivor,
// pass its EXISTING uid (via param_find_uid/param_get_uid) - resync matches
// by uid only, so a wrong value here drops the survivor instead of matching
// it. For a genuinely new param pass 0 and params.c mints one (see param_
// add_param) - the owner does the matching, since only it knows what "the
// same param" means for its own id space. flags only takes effect for a
// genuinely new param - a survivor's flags are left untouched by resync (see
// params_container_ resync's own doc comment), reconciling those is the owner's
// own job.
typedef struct _params_resync_item {
    char name[MAX_SHORT_NAME_LENGTH];
    char key[MAX_SHORT_NAME_LENGTH];
    PARAM_T val;
    PARAM_T min;
    PARAM_T max;
    PARAM_T inc;
    uint32_t uid;
    uint32_t owner_id;
    uint32_t flags;
    uint32_t category_uid;
    void *cookie;
} PARAM_RESYNC_ITEM;

// reconciles the container against new_params[], the owner's current full
// param list, matched by uid, not position:
//   - existing val_id whose uid is missing from new_params -> removed
//     (freed, slot set to NULL, never shifted). Nothing plays it any more
//   - new_params[] entry with no existing match -> added via param_add_
//     param.
//   - new_params[] entry that already exists -> left untouched (a
//     survivor); value/name refresh is the owner's own job.
// Only safe to call while nothing is concurrently reading/writing this
// container from the rt side.
void params_container_resync(PRM_CONTAIN *param_container,
                             const PARAM_RESYNC_ITEM *new_params,
                             unsigned int new_count);

// which values a PARAM_USER_ITEM sets
enum paramUserSet {
    PARAM_USER_NAME = 1 << 0,
    PARAM_USER_INCREMENT = 1 << 1,
    PARAM_USER_DEFAULT = 1 << 2,
    PARAM_USER_HIDDEN = 1 << 3,
    PARAM_USER_CATEGORY = 1 << 4,
};

// the user's values for the param with this key (see param_add_param). Each
// one in set shows instead of the owner's, the rest stay the owner's. key and
// name are copied. An empty name or a NaN increment/default counts as not set
typedef struct _params_user_item {
    const char *key;
    uint32_t set; // paramUserSet bits
    const char *name;
    PARAM_T increment;
    PARAM_T def_val;
    bool hidden;
    uint32_t category_uid; // 0 = top level
} PARAM_USER_ITEM;

// replaces the container's user values with items[] as a whole: a live param
// whose key is not in it shows the owner's values again, a param added later
// takes the item for its key. count 0 clears them. An item without a key is
// skipped, a key given twice keeps its last item. Marks a param changed, or
// bumps the generation, only where what the ui reads changes. -1 on
// allocation failure, the old values stay. [main-thread] only
int param_user_table_set(PRM_CONTAIN *param_container,
                         const PARAM_USER_ITEM *items, unsigned int count);

// opaque per-param handle, stable for exactly the param's own lifetime (same
// underlying storage as the param itself. NULL on error. ui-only.
void *param_get_handle(PRM_CONTAIN *param_container, int val_id);

// resolve a handle from param_get_handle back to its container/val_id.
// Returns false (leaving the out-params untouched) if handle is NULL.
bool param_handle_resolve(void *handle, PRM_CONTAIN **out_container,
                          int *out_val_id);

// return how many parameters are on the container, for whichever side
// rt_params selects (both sides always hold the same count - param_add_param
// grows them together
unsigned int param_return_num_params(PRM_CONTAIN *param_container,
                                     unsigned int rt_params);

// process ring_buffers - apply value messages that crossed from the other
// side. Each message is already the final, clamped value (see
// PARAM_RING_DATA_BIT) - this just stores it, no operation is replayed. The
// rt side also takes a new range or cookie (param_set_range / _cookie). The
// ui side then sends again the values and ranges a full ui_to_rt queue
// refused - the latest of each, a range before its value.
void param_msgs_process(PRM_CONTAIN *param_container, unsigned int rt_params);

// rt-side value setter, for values that come from the owner (a plugin output,
// the JACK transport). Always a direct "set to this value" if the clamped
// result actually changed, sends that final value across to the ui side. Does
// not mark the param changed, so the owner is not sent its own value back.
// While a source plays the param this sets the base (see param_control_rt) and
// marks it, so the owner is sent the played value again.
// Returns -1 on error, including a full rt_to_ui queue - the rt side still
// has the value then, and param_rt_resend sends it later.
int param_set_value_rt(PRM_CONTAIN *param_container, int val_id,
                       PARAM_T set_to);

// [audio-thread] send the rt value to the ui side even though it did not
// change - for an owner whose ui value an older message may have overwritten
// (a ui edit the owner applied as is). -1 on error or a full queue, which
// param_rt_resend sends later
int param_send_value_rt(PRM_CONTAIN *param_container, int val_id);

// [audio-thread] send the values a full rt_to_ui queue refused, once there is
// room. Call once per cycle from an owner that cannot ask its source for the
// values again - CLAP asks the plugin instead (clap_plug_params_sync_values)
void param_rt_resend(PRM_CONTAIN *param_container);

// ui-side value/property setter. param_op is a paramOperType (above) to
// apply - unlike the rt side, every operation is meaningful here, since the
// ui struct holds inc_am/def_val/name/is_hidden. The value operations
//(Increase/Decrease/SetValue/DefValue/SyncValue) clamp and, if the result
// changed, propagate the final value to the rt side; Increase/Decrease/
// DefValue use the effective increment/default (the user's if set). The
// property operations set the owner's value, which shows only where the user
// has none. Returns -1 on error.
int param_set_value(PRM_CONTAIN *param_container, int val_id, PARAM_T set_to,
                    const char *set_string_to, unsigned char param_op);

// ui-side range setter: both sides take [min, max], the value is clamped into
// it and, if that changed it, sent on like a SetValue - or, from_owner, like a
// SyncValue (the owner has its own value, it is not sent back). Marks the
// param changed. -1 on error (min > max or NaN included)
int param_set_range(PRM_CONTAIN *param_container, int val_id, PARAM_T min,
                    PARAM_T max, bool from_owner);

// ui-side: the rt side takes the owner's new cookie (see param_add_param).
// -1 on error or a full ui_to_rt queue
int param_set_cookie(PRM_CONTAIN *param_container, int val_id, void *cookie);

// return the cookie stored for this param (see param_add_param) - rt-side
// only, NULL if none/on error.
void *param_cookie_return_rt(PRM_CONTAIN *param_container, int val_id);

// return this param's owner-supplied uid (see param_add_param) for whichever
// side rt_params selects, 0 on error.
uint32_t param_get_uid(PRM_CONTAIN *param_container, int val_id,
                       unsigned int rt_params);

// find the val_id whose uid matches, -1 if not found. A binary search, safe on
// either side, as param_find_owner_id
int param_find_uid(PRM_CONTAIN *param_container, uint32_t uid);

// find the val_id whose owner_id matches, -1 if not found. The lowest val_id
// if several share it. 0 is a valid owner_id (CLAP's clap_id 0). A binary
// search, safe on either side - the val_id is the same on both. On the rt path
// still cache the val_id for params read every cycle.
int param_find_owner_id(PRM_CONTAIN *param_container, uint32_t owner_id);

// return this param's owner_id (see param_add_param) for whichever side
// rt_params selects, 0 on error. Opaque to params.c - meaningless without
// knowing what the owner put there (e.g. CLAP's clap_id). 
uint32_t param_get_owner_id(PRM_CONTAIN *param_container, int val_id,
                            unsigned int rt_params);

// this param's key (see param_add_param), "" if it has none, NULL on error.
// Owned by the container, valid for its whole life. ui-only
const char *param_get_key(PRM_CONTAIN *param_container, int val_id);

// the val_id of the live param with this key, -1 if none - an empty key never
// matches. ui-only
int param_find_key(PRM_CONTAIN *param_container, const char *key);

// return the parameter increment amount (by how much the parameter value
// increases or decreases per Operation_Increase/Decrease), the user's if set
// - ui-only, the rt struct has no inc_am.
PARAM_T param_get_increment(PRM_CONTAIN *param_container, int val_id);

// return the parameter's min/max range - ui-only, mirrors param_get_
// increment. -1 on error (a real min/max of -1 is indistinguishable from
// that; callers needing to tell them apart should check val_id validity
// themselves first).
PARAM_T param_get_min(PRM_CONTAIN *param_container, int val_id);
PARAM_T param_get_max(PRM_CONTAIN *param_container, int val_id);

// get the parameter value for whichever side rt_params selects, run through
// the owner's build_value callback if one is registered (see
// PRM_CONT_USER_DATA), otherwise the raw stored value. The rt side's is the
// played value, the ui side's always the base (see param_control_rt).
// Also clears "was this parameter changed".
PARAM_T param_get_value(PRM_CONTAIN *param_container, int val_id,
                        unsigned int rt_params);

// the ui side's stored value, before the owner's build_value - what a
// SetValue sets. -1 on error. ui-only
PARAM_T param_get_raw_value(PRM_CONTAIN *param_container, int val_id);

// return a display string for `value` on this param, via the owner's
// val_to_string callback. return the value with a default format if no callback
// is provided. The string is owned by the container and valid only until the
// next param_get_value_as_string call on it (any val_id) - callers that need to
// keep it must copy on [main-thread] - there is no rt variant.
const char *param_get_value_as_string(PRM_CONTAIN *param_container,
                                      int val_id, PARAM_T value);

// check if the ui side or a source that plays it (param_control_rt) changed
// this param's value since param_get_value(..., 1) last read it - rt-only.
// Used to decide whether an external protocol (a CLAP/LV2 event, a JACK
// transport update) still needs to be told about this param. Values from the
// owner itself (param_set_value_rt, Operation_SyncValue) mark it only when a
// source plays another one.
int param_get_if_changed_rt(PRM_CONTAIN *param_container, int val_id);
// check if any parameter's rt-side value has changed - see
// param_get_if_changed_rt.
int param_get_if_any_changed_rt(PRM_CONTAIN *param_container);

// PLAYED VALUES
// --------------------------------------------------------------------------
// A param's own value, set by the user or the owner, is its base. Sources
// (CONTROL_REC.source_*) can play the param over it: the played value is the
// set that started last, or the base without one, + every offset, kept in the
// param's range. Only the rt side reads it; the ui, songs and undo keep the
// base. A new base is heard at once under offsets, under a set once that one is
// released.

// [audio-thread] take one record of the owner's control in, in frame order. Its
// source starts to play the param with its first set or offset, keeps its place
// with the later ones and ends with a release. Marks the param changed if the
// played value did. Returns the param's val_id, -1 when nothing was taken: a
// param of another container, a release of what the source does not play, a
// value that is not finite, no control_in, or a source past PARAM_PLAYED_MAX
int param_control_rt(PRM_CONTAIN *param_container, const CONTROL_REC *rec);

// whether a source plays the param, and its played value to out (may be NULL):
// raw, as param_get_raw_value. Of the last cycle the owner ran, so polled and
// never a change for param_changed_take. [main-thread] only
bool param_get_played(PRM_CONTAIN *param_container, int val_id, PARAM_T *out);

// records refused since the last call because PARAM_PLAYED_MAX pairs play
// already, for the owner to log. [main-thread] only
uint32_t param_played_refused_take(PRM_CONTAIN *param_container);
// --------------------------------------------------------------------------

// return the owner's whole flags bitmask (see enum paramFlags), 0 on error -
// ui-only. A user hidden is not in it, see param_is_hidden
uint32_t param_get_flags(PRM_CONTAIN *param_container, int val_id);

// get if parameter is hidden or not (PARAM_FLAG_HIDDEN), the user's if set -
// ui-only, the rt struct has no flags.
unsigned int param_is_hidden(PRM_CONTAIN *param_container, int val_id);

// get if the parameter can't be changed (PARAM_FLAG_READONLY) - ui-only,
// mirrors param_is_hidden.
unsigned int param_is_readonly(PRM_CONTAIN *param_container, int val_id);

// a param a song keeps and an undo restores: one with a key the user can
// set, not the playhead. ui-only
bool param_is_kept(PRM_CONTAIN *param_container, int val_id);

// get if the parameter represents an enumerated value (PARAM_FLAG_ENUM) -
// ui-only, mirrors param_is_hidden.
unsigned int param_is_enum(PRM_CONTAIN *param_container, int val_id);

// get the parameter's current display name, the user's if set - ui-only, the
// rt struct has no name. The string is owned by the container and stays valid
// while the param exists (renamed by Operation_ChangeName, never freed out
// from under a caller);
// callers that need to keep it past that must copy,  Returns NULL on error. Use
// only on [main-thread].
const char *param_get_name(PRM_CONTAIN *param_container, int val_id);

// the owner's own name, increment, default, hidden and category_uid, whatever
// the user set over them - all bits in set. key ("" if none) and name are
// owned by the container, valid like param_get_key / param_get_name. false on
// error. ui-only
bool param_get_owner_values(PRM_CONTAIN *param_container, int val_id,
                            PARAM_USER_ITEM *out);

// PARAMETER CATEGORIES
// --------------------------------------------------------------------------
// A category is a real entity with its own minted, program-unique uid.
// Nesting is the parent_uid FIELD below, never nesting in storage - which is
// what lets a param (or a whole category) move by writing one field instead
// of relocating anything. Categories are
// interned per container: one entity per distinct (parent, name), so
// "Osc/Set" and "Osc/Basic" share a single "Osc" parent rather than
// repeating it. They are never individually removed, so a cat_id stays valid
// for the container's whole life - there is no tombstone case, unlike params.
// All [main-thread] only.

// find-or-create ONE category by (parent_uid, name) and return its uid, 0 for
// an empty name, a parent_uid that is not a category of this container, or on
// error. name is a single segment - params.c has no
// concept of a path or of any separator, because that is the OWNER's
// convention, not the parameter model's (CLAP uses "/", another owner may
// not). An owner with a nested grouping walks its own syntax and calls this
// once per level, passing the previous level's uid as parent_uid; passing 0
// creates a top-level category. A name too long for MAX_CATEGORY_SEGMENT is
// cut without splitting a UTF-8 character.
uint32_t param_category_intern(PRM_CONTAIN *param_container,
                               uint32_t parent_uid, const char *name);

// param_category_intern for every segment of path split at the owner's sep,
// each under the one before. An empty segment is skipped ("a//b" is "a/b"), a
// long one cut like param_category_intern's name. Returns the last segment's uid, 0
// for a path with no segment; on error the deepest one interned.
uint32_t param_category_intern_path(PRM_CONTAIN *param_container,
                                    const char *path, char sep);

// how many categories this container has interned. Every index in
// [0, count) is valid - categories are never freed individually.
unsigned int param_return_num_categories(PRM_CONTAIN *param_container);

// this category's own minted uid / its parent's uid (0 = top level) / its own
// path SEGMENT, not a full path. 0 / 0 / NULL on error.
uint32_t param_category_uid(PRM_CONTAIN *param_container, int cat_id);
uint32_t param_category_parent(PRM_CONTAIN *param_container, int cat_id);
const char *param_category_name(PRM_CONTAIN *param_container, int cat_id);

// find the cat_id whose uid matches, -1 if not found.
int param_category_find_uid(PRM_CONTAIN *param_container, uint32_t uid);

// opaque per-category handle and its resolve, exactly mirroring param_get_
// handle/param_handle_resolve - so the layer above can hold a category the
// same way it holds a param, without seeing either struct.
void *param_category_handle(PRM_CONTAIN *param_container, int cat_id);
bool param_category_resolve(void *handle, PRM_CONTAIN **out_container,
                            int *out_cat_id);

// which category this param sits in (see param_add_param), the user's if set,
// 0 if none/on error - ui-only, mirrors param_get_name.
uint32_t param_get_category_uid(PRM_CONTAIN *param_container, int val_id);
// --------------------------------------------------------------------------

// has the SET of parameters on this container changed (one added, freed or
// moved to another category) since the last call? Check-and-clear.
// Owner-agnostic on purpose: params.c bumps its own counter from param_add_
// param/params_container_resync/the category setters, so no owner has to
// remember to raise a flag. A value, name or flag change is NOT a change here
// - nothing structural moved.
// [main-thread] only.
// NOTE: a container is "changed" from the moment its first param is added,
// so the first call after an owner populates it returns true even though no
// watcher could have seen an earlier state. That costs one no-op resync per
// container and then settles.
bool param_container_changed(PRM_CONTAIN *param_container);

// mark a param as changed for param_changed_take without its value, name or
// flags changing - e.g. the owner reports its value text now reads
// differently. val_id -1 marks every param. [main-thread] only.
void param_mark_changed(PRM_CONTAIN *param_container, int val_id);

// write up to cap val_ids of the params whose value, name, flags or increment
// changed on the ui side (from any source - the ui, the owner, a rescan, the
// user values) since they were last taken, and clear them. Returns how many
// were written - call again until it returns 0. The presentation counterpart
// of param_container_changed. [main-thread] only.
size_t param_changed_take(PRM_CONTAIN *param_container, int *val_ids,
                          size_t cap);

// cleans the parameter container
void param_clean_param_container(PRM_CONTAIN *param_container);
