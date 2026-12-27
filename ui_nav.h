#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "ui_layer.h"
#include "ui_windowing.h"

// Reading and navigating contexts through ui_layer. Returns codes and data,
// never display text.
// Optional helper for ease of use: a UI can ignore it and call ui_layer directly.

typedef struct _ui_nav_context_info{
    const char *name; // borrowed
    size_t child_count;
    bool is_hidden; // hidden by the data layer
    const char *value; // borrowed, NULL when the context has no value
    uint32_t latency; // frames the context adds, 0 for none
} UI_NAV_CONTEXT_INFO;

// a context's children as a UI_WINDOWING_SOURCE: shown means visible
typedef struct _ui_nav_children{
    UI_LAYER *ui_layer;
    ContextId parent;
} UI_NAV_CHILDREN;

// false when context is not valid or has no name
bool ui_nav_context_info_get(UI_LAYER *ui_layer, ContextId context, UI_NAV_CONTEXT_INFO *info);

// a child is visible when ui_nav_context_info_get reads it and it is not
// hidden, so visible means "will be drawn". Reads only validity, name and
// hidden. out_child may be NULL
bool ui_nav_child_visible_at(UI_LAYER *ui_layer, ContextId parent, size_t idx,
                             ContextId *out_child);

// parent's children as a source. children is filled here and must outlive the
// returned source
UI_WINDOWING_SOURCE ui_nav_children_source(UI_LAYER *ui_layer, ContextId parent,
                                           UI_NAV_CHILDREN *children);

// A purpose is the (source, purpose) entry of a UI_STATE holding one context,
// e.g. the hovered child under its parent. Purpose values are the UI's own.

// CONTEXT_ID_INVALID when the entry is missing or empty
ContextId ui_nav_purpose_context(UI_STATE *state, ContextId source, UiPurpose purpose);

// make context the one saved for (source, purpose). false when the entry is
// missing or context is not valid
bool ui_nav_purpose_context_set(UI_LAYER *ui_layer, UI_STATE *state, ContextId source,
                                UiPurpose purpose, ContextId context);

// keep (parent, purpose) on a visible child of parent: the saved one while it
// is visible, else the nearest visible one. A missing entry is created with
// stale_policy for its context. Returns the child's index, parent's child count
// when there is no visible child
size_t ui_nav_purpose_context_ensure_visible(UI_LAYER *ui_layer, UI_STATE *state,
                                             ContextId parent, UiPurpose purpose,
                                             UiStalePolicy stale_policy);

// move (parent, purpose) steps visible children away from from_idx, as
// ui_windowing_step. Returns the child index it moved to, from_idx when it did
// not move
size_t ui_nav_purpose_step(UI_LAYER *ui_layer, UI_STATE *state, ContextId parent,
                           UiPurpose purpose, size_t from_idx, size_t steps, bool forward,
                           bool wrap);

// the current context is the one saved for (current_source, current_purpose).
// Enter makes its hovered_purpose child current when that child has children.
// Both return false when the current context did not change
bool ui_nav_context_enter(UI_LAYER *ui_layer, UI_STATE *state, ContextId current_source,
                          UiPurpose current_purpose, UiPurpose hovered_purpose);
// make the current context's parent current
bool ui_nav_context_exit(UI_LAYER *ui_layer, UI_STATE *state, ContextId current_source,
                         UiPurpose current_purpose);

// save the children of parent that slice holds under (source, purpose), so
// ui_layer_state_reconcile reports a change to any of them. Creates the entry,
// or resizes it when slice->capacity changed
bool ui_nav_shown_store(UI_LAYER *ui_layer, UI_STATE *state, ContextId source,
                        UiPurpose purpose, ContextId parent,
                        const UI_WINDOWING_SLICE *slice);

// fill out with the memo (ui_layer_state_memo_set) when it is exactly size
// bytes. false, out untouched, when it is not
bool ui_nav_memo_recall(UI_STATE *state, ContextId context, UiPurpose purpose, uint64_t key,
                        void *out, size_t size);

// most actions ui_nav_actions_gather reads from one context
#define UI_NAV_CONTEXT_ACTIONS_MAX 16

// an action and the context it acts on
typedef struct _ui_nav_action{
    ContextId context;
    DataAction action;
} UI_NAV_ACTION;

// fill out with up to capacity of context's actions. Returns how many it wrote
size_t ui_nav_actions_gather(UI_LAYER *ui_layer, ContextId context, UI_NAV_ACTION *out,
                             size_t capacity);

// the first of context's actions with this type. false when it has none
bool ui_nav_context_action_find(UI_LAYER *ui_layer, ContextId context,
                                DataActionType type, UI_NAV_ACTION *out);

// most argument specs ui_nav_action_input reads for one action
#define UI_NAV_ACTION_ARGS_MAX 5

// the input an action needs, and the specs that describe it
typedef enum {
    UI_NAV_INPUT_NONE,
    UI_NAV_INPUT_STEPS,         // a step count, specs[0]
    UI_NAV_INPUT_NUMBER,        // specs[0]
    UI_NAV_INPUT_TEXT,          // a path or a string, specs[0]
    UI_NAV_INPUT_LIST_CHOICE,   // a row of specs[0]'s list
    UI_NAV_INPUT_LIST_CONNECT,  // a source from specs[0]'s list, then targets
                                // from specs[1]'s
    UI_NAV_INPUT_MISCONFIGURED, // fewer specs than the action needs
    UI_NAV_INPUT_UNSUPPORTED,   // specs no kind above takes, or no action
} UiNavInput;

// fill specs with action's argument specs and return what input it needs
UiNavInput ui_nav_action_input(UI_LAYER *ui_layer, const UI_NAV_ACTION *action,
                               DataArgSpec specs[UI_NAV_ACTION_ARGS_MAX]);

// Run an action with the input ui_nav_action_input says it needs. out_new gets
// the context the action created, if any, and may be NULL.
DataActionResult ui_nav_action_run(UI_LAYER *ui_layer, const UI_NAV_ACTION *action,
                                   ContextId *out_new);
DataActionResult ui_nav_action_run_adjust(UI_LAYER *ui_layer, const UI_NAV_ACTION *action,
                                          int steps, ContextId *out_new);
// value is a DATA_ACTION_SET_VALUE's value, else a notes action's amount
DataActionResult ui_nav_action_run_number(UI_LAYER *ui_layer, const UI_NAV_ACTION *action,
                                          double value, ContextId *out_new);
// text is the name to save under for DATA_ACTION_SAVE, the new name for
// DATA_ACTION_RENAME, else a path. Borrowed for the call only
DataActionResult ui_nav_action_run_text(UI_LAYER *ui_layer, const UI_NAV_ACTION *action,
                                        const char *text, ContextId *out_new);

// run the root's Undo, or its Redo. label (may be NULL) gets its label as it was
// before the run ("Undo Adjust Tempo"), "" when the root has none.
// ERR_NOT_ALLOWED, nothing changed, when there is nothing to take back or redo
DataActionResult ui_nav_history_run(UI_LAYER *ui_layer, bool redo, char *label,
                                    size_t label_cap);

// what narrows a list. The two parts compose
typedef struct _ui_nav_list_filter{
    uint64_t group;   // DataChoice.group_key to keep, 0 = every group
    bool linked_only; // keep only DATA_CHOICE_LINKED rows
} UI_NAV_LIST_FILTER;

// one level of an action argument's list. As a UI_WINDOWING_SOURCE, shown
// means the row passes filter
typedef struct _ui_nav_list_rows{
    UI_LAYER *ui_layer;
    ContextId context;
    DataListId list;               // from the argument's DataArgSpec
    const DataActionReq *partial;  // the request built so far
    uint64_t branch;               // level of the list, 0 = top
    const UI_NAV_LIST_FILTER *filter; // NULL shows every row
} UI_NAV_LIST_ROWS;

// false when there is no row idx
bool ui_nav_list_row_at(const UI_NAV_LIST_ROWS *rows, size_t idx, DataChoice *out_row);

// pages with ui_nav_list_row_at when the list answers 0 for an unknown count
size_t ui_nav_list_count(const UI_NAV_LIST_ROWS *rows);

// rows must outlive the returned source
UI_WINDOWING_SOURCE ui_nav_list_source(UI_NAV_LIST_ROWS *rows);

// 0 when there is no row idx
uint64_t ui_nav_list_value_at(const UI_NAV_LIST_ROWS *rows, size_t idx);

// index of the row holding value, trying hint_idx first. SIZE_MAX when value is
// 0 or no row holds it
size_t ui_nav_list_find(const UI_NAV_LIST_ROWS *rows, uint64_t value, size_t hint_idx);

// a list's cursor and the row it is on, so it can follow that row when the list
// changes. prev / next are the shown rows around it, to place it when its row
// goes away. Zeroed, it lands on the first shown row
typedef struct _ui_nav_list_cursor{
    size_t idx;
    uint64_t value; // 0 until the cursor has landed on a row
    uint64_t prev;  // 0 when there is none
    uint64_t next;  // 0 when there is none
} UI_NAV_LIST_CURSOR;

// The cursor functions return false when the cursor did not land on a shown row
// and was left as it was.

// put the cursor on row idx, e.g. a tapped one
bool ui_nav_list_cursor_set(UI_NAV_LIST_ROWS *rows, UI_NAV_LIST_CURSOR *cursor, size_t idx);

// put the cursor back on its row, wherever the list moved it. A row the filter
// now hides passes it to the next shown row (wrapping), a row that is gone to
// the shown row before where it was
bool ui_nav_list_cursor_follow_row(UI_NAV_LIST_ROWS *rows, UI_NAV_LIST_CURSOR *cursor);

// move the cursor steps shown rows from cursor->idx, as ui_windowing_step
bool ui_nav_list_cursor_step(UI_NAV_LIST_ROWS *rows, UI_NAV_LIST_CURSOR *cursor, size_t steps,
                             bool forward, bool wrap);

// A list's groups are its rows' DataChoice.group_key values other than 0, in
// the order they first appear. The group functions read every row, rows->filter
// is not applied.

// index of the first row in group. SIZE_MAX when no row is in it
size_t ui_nav_list_group_first_row(const UI_NAV_LIST_ROWS *rows, uint64_t group);

// the group after current, the first one when current is 0. 0 (every group)
// after the last one, and when no row is in current
uint64_t ui_nav_list_group_next(const UI_NAV_LIST_ROWS *rows, uint64_t current);

// how many groups the list has, counting no further than limit
size_t ui_nav_list_group_count(const UI_NAV_LIST_ROWS *rows, size_t limit);

// the group of the nearest context, from context up through its parents, that
// declares one the list has. 0 when none does
uint64_t ui_nav_list_group_of_context(const UI_NAV_LIST_ROWS *rows, ContextId context);

// how many categories deep a session's list can be opened
#define UI_NAV_LIST_DEPTH_MAX 16
// the lists one session browses, a connect's source and targets
#define UI_NAV_LIST_SESSION_SPECS 2

// one opened category of a list (a DATA_CHOICE_BRANCH row): its value is the
// branch listed, parent_cursor is the level above's, given back on close
typedef struct _ui_nav_list_level{
    uint64_t branch;
    UI_NAV_LIST_CURSOR parent_cursor;
    bool has_label;
    char label[64]; // copied, a row's label is borrowed
} UI_NAV_LIST_LEVEL;

typedef enum {
    UI_NAV_CONNECT_PICK_SOURCE,
    UI_NAV_CONNECT_PICK_TARGETS,
} UiNavConnectPick;

// an action whose argument is picked from a live list, kept between frames.
// A choice browses specs[0]'s list and runs the action per picked row. A
// connect picks a source from specs[0]'s list, then links to targets from
// specs[1]'s. A category row is opened, never picked. The arrays are per spec
typedef struct _ui_nav_list_session{
    UI_NAV_ACTION action;
    UiNavInput input; // UI_NAV_INPUT_LIST_CHOICE or UI_NAV_INPUT_LIST_CONNECT
    DataArgSpec specs[UI_NAV_LIST_SESSION_SPECS];
    UiNavConnectPick connect_pick;
    // the request built so far: connect.source is set while picking targets
    DataActionReq partial;
    UI_NAV_LIST_CURSOR cursors[UI_NAV_LIST_SESSION_SPECS]; // of the innermost level
    UI_NAV_LIST_FILTER filters[UI_NAV_LIST_SESSION_SPECS]; // for every level
    UI_NAV_LIST_LEVEL levels[UI_NAV_LIST_SESSION_SPECS][UI_NAV_LIST_DEPTH_MAX];
    size_t depth[UI_NAV_LIST_SESSION_SPECS]; // opened levels per spec
    uint64_t narrowed; // the group start narrowed specs[0]'s list to
} UI_NAV_LIST_SESSION;

// start a session for action, with the input and specs ui_nav_action_input
// gave it, specs[0]'s list narrowed to the group of from (as
// ui_nav_list_group_of_context). When ui_nav_list_session_end kept the same
// action's lists in state under purpose, narrowed to the same group, their
// cursors, opened categories and filters come back; a connect picks its
// source again. false, session untouched, when input is not a list
bool ui_nav_list_session_start(UI_LAYER *ui_layer, UI_STATE *state, UiPurpose purpose,
                               UI_NAV_LIST_SESSION *session, const UI_NAV_ACTION *action,
                               UiNavInput input, const DataArgSpec *specs, ContextId from);

// keep session's lists for its action, see start
void ui_nav_list_session_end(UI_LAYER *ui_layer, UI_STATE *state, UiPurpose purpose,
                             const UI_NAV_LIST_SESSION *session);

// the branch spec_idx's list shows, 0 = its top level
uint64_t ui_nav_list_session_branch(const UI_NAV_LIST_SESSION *session, size_t spec_idx);

// open category row in spec_idx's list, its cursor starts over. false when
// already UI_NAV_LIST_DEPTH_MAX deep
bool ui_nav_list_session_open(UI_NAV_LIST_SESSION *session, size_t spec_idx,
                              const DataChoice *row);

// close the innermost opened category of spec_idx's list, the cursor goes back
// onto its row. false at the top level
bool ui_nav_list_session_close(UI_NAV_LIST_SESSION *session, size_t spec_idx);

// the spec whose list is shown: 1 while a connect picks targets, else 0
size_t ui_nav_list_session_shown_spec(const UI_NAV_LIST_SESSION *session);

// the shown list at its innermost opened level, with its filter. The rows
// point into session
UI_NAV_LIST_ROWS ui_nav_list_session_rows(UI_LAYER *ui_layer,
                                          const UI_NAV_LIST_SESSION *session);

// once per frame, before reading the rows: drop a group no row is in any more
// from the filter, and let the cursor follow its row. false when the action's
// context is gone, the session is over
bool ui_nav_list_session_sync(UI_LAYER *ui_layer, UI_NAV_LIST_SESSION *session);

typedef enum {
    UI_NAV_LIST_PICK_NOTHING,      // idx is not a shown row
    UI_NAV_LIST_PICK_OPENED_LEVEL, // opened a category row
    UI_NAV_LIST_PICK_TOO_DEEP,     // a category row, already UI_NAV_LIST_DEPTH_MAX deep
    UI_NAV_LIST_PICK_TO_TARGETS,   // picked a connect's source, its targets are shown
    UI_NAV_LIST_PICK_RAN,          // ran the action with the row
} UiNavListPick;

// put the shown list's cursor on row idx, e.g. a tapped one, and pick that row.
// Nothing changes for UI_NAV_LIST_PICK_NOTHING. out_result is set for
// UI_NAV_LIST_PICK_RAN only, out_new gets the context the action created, if
// any. Either may be NULL
UiNavListPick ui_nav_list_session_pick(UI_LAYER *ui_layer, UI_NAV_LIST_SESSION *session,
                                       size_t idx, DataActionResult *out_result,
                                       ContextId *out_new);

typedef enum {
    UI_NAV_LIST_BACK_CLOSED_LEVEL, // closed the innermost opened category
    UI_NAV_LIST_BACK_TO_SOURCE,    // a connect is picking its source again
    UI_NAV_LIST_BACK_OVER,         // nothing to go back to, the session is over
} UiNavListBack;

// step back once in the shown list
UiNavListBack ui_nav_list_session_back(UI_NAV_LIST_SESSION *session);

// narrow the shown list to its next group, as ui_nav_list_group_next. With
// fewer than two groups it goes back to every group. false when the filter
// did not change
bool ui_nav_list_session_next_group(UI_LAYER *ui_layer, UI_NAV_LIST_SESSION *session);

// show only the targets linked to the picked source, or all of them again.
// false unless a connect is picking targets
bool ui_nav_list_session_toggle_linked(UI_NAV_LIST_SESSION *session);

// A clip's notes through ui_layer_context_seq_query / _seq_edit / _playhead
// (data_seq.h), NOTE events only. Nothing here keeps a note: they are read
// again on each call, and a note is followed by its id.

// notes a page holds: twice the most that overlap a tick (one per pitch), so
// at least half are new
#define UI_NAV_EVENT_PAGE 256

// walks a clip's events overlapping a tick range in order, reading them a page
// of queries at a time. Fields are private
typedef struct _ui_nav_event_iter{
    UI_LAYER *ui_layer;
    ContextId clip;
    uint32_t kinds;
    uint32_t number;
    uint32_t to;
    uint32_t page_from;
    uint32_t span;
    uint32_t last_start;
    uint32_t last_id;
    size_t count;
    size_t at;
    DataSeqEvent page[UI_NAV_EVENT_PAGE];
} UI_NAV_EVENT_ITER;

// the events overlapping [from, to) of kinds and number, as one
// ui_layer_context_seq_query would give them
void ui_nav_event_iter_init(UI_NAV_EVENT_ITER *it, UI_LAYER *ui_layer, ContextId clip,
                            uint32_t from, uint32_t to, uint32_t kinds, uint32_t number);
// the next event, NULL past the last. Valid until the next call
const DataSeqEvent *ui_nav_event_iter_next(UI_NAV_EVENT_ITER *it);

// what a note view shows: rows of step ticks from first, pitches low to high
typedef struct _ui_nav_note_window{
    uint32_t first;
    uint32_t step; // 0 counts as 1
    uint32_t rows;
    uint16_t low;
    uint16_t high;
} UI_NAV_NOTE_WINDOW;

// one past the last tick the rows cover, at most UINT32_MAX
uint32_t ui_nav_note_window_end(const UI_NAV_NOTE_WINDOW *window);

// the row holding tick, and how far into the row it is. false when no row
// holds it. Either out may be NULL
bool ui_nav_note_window_row(const UI_NAV_NOTE_WINDOW *window, uint32_t tick,
                            uint32_t *out_row, uint32_t *out_offset);

// scroll by whole rows and pitches as little as it takes to show tick and
// pitch, first onto a multiple of step
void ui_nav_note_window_show(UI_NAV_NOTE_WINDOW *window, uint32_t tick, uint16_t pitch);

// the clip's notes the window shows, in order: how many, up to cap written
size_t ui_nav_note_window_notes(UI_LAYER *ui_layer, ContextId clip,
                                const UI_NAV_NOTE_WINDOW *window, DataSeqEvent *out,
                                size_t cap);

// a note and the lane it is shown in
typedef struct _ui_nav_note_lane{
    DataSeqEvent note;
    uint16_t lane;
} UI_NAV_NOTE_LANE;

// the window's notes as ui_nav_note_window_notes, with their lanes. From the
// clip's first note on, each takes its own lane (DataSeqEvent.lane) when no
// earlier note sounds there at its start, else the lowest such lane. So
// scrolling never moves a lane, only an edit does
size_t ui_nav_note_lanes(UI_LAYER *ui_layer, ContextId clip, const UI_NAV_NOTE_WINDOW *window,
                         UI_NAV_NOTE_LANE *out, size_t cap);

// a note view's cursor: the row holding tick, in a lane or at a pitch as the
// view lays notes out, and the note on it
typedef struct _ui_nav_note_cursor{
    uint32_t tick;
    uint16_t pitch;
    uint16_t lane;
    uint32_t id; // 0 when on no note
} UI_NAV_NOTE_CURSOR;

// put the cursor back on its note, wherever an edit moved it: tick, pitch and
// lane become the note's start, pitch and lane as ui_nav_note_lanes shows it.
// A note that is gone leaves the cursor where it was, on no note. false when
// it is on no note
bool ui_nav_note_cursor_follow(UI_LAYER *ui_layer, ContextId clip, UI_NAV_NOTE_CURSOR *cursor);

// how a selection of notes changes
typedef struct _ui_nav_note_shift{
    int64_t ticks;  // added to the starts
    int64_t length; // to the lengths
    int32_t pitch;
    int32_t lane;
    int32_t velocity;
} UI_NAV_NOTE_SHIFT;

// change the clip's notes whose ids are in ids as one batch, all or none. Each
// part of shift is limited so that every note stays in range and the
// selection keeps its shape: starts in the clip, lengths at least 1, pitches
// 0-127, lanes below DATA_SEQ_LANES, velocities 1-127. shift gets what was
// applied, all 0 unless the result is OK. A moved note replaces the note
// outside the selection at its new start and pitch. Skipped: an id the clip
// does not have, a note starting at or past the clip's end (kept, not
// played). edits is scratch room for 2 * count
DataActionResult ui_nav_notes_shift(UI_LAYER *ui_layer, ContextId clip, const uint32_t *ids,
                                    size_t count, UI_NAV_NOTE_SHIFT *shift, DataSeqEdit *edits);

// A lane as a tracker column: one note at a time, as ui_nav_note_lanes lays
// the notes out.

// where the first note in lane starting after tick starts. UINT32_MAX when
// none does
uint32_t ui_nav_note_lane_next(UI_LAYER *ui_layer, ContextId clip, uint16_t lane,
                               uint32_t tick);

// insert note into its lane: the note sounding there at its start ends there,
// one starting there goes, and note ends by the lane's next one. The other
// notes at its start keep the lanes they are shown in. One batch, all or none;
// note gets the new id and the length it was given. ERR_INVALID for a lane
// past the last or a start at or past the clip's end
DataActionResult ui_nav_note_lane_insert(UI_LAYER *ui_layer, ContextId clip,
                                         DataSeqEvent *note);

// the action that starts or stops clip: its track's DATA_ACTION_STOP while
// the clip plays or is queued and is not stopping, else the clip's
// DATA_ACTION_LAUNCH. false when that one is not there
bool ui_nav_clip_toggle_action(UI_LAYER *ui_layer, ContextId clip, UI_NAV_ACTION *out);

// A note session: what every view of one clip's notes as rows of steps
// shares - the window, a cursor, the play state, the new notes' settings.
// A view's own part (UI_NAV_TRACKER) lays out its columns on top and picks
// the note under the cursor, and its open / close keep it per clip. A UI maps
// its input to the calls below and draws what a layout gives.

// what the last layout found
typedef struct _ui_nav_note_frame{
    DataSeqPlayhead playhead;
    uint32_t beat;       // ticks, the clip's meter or a default
    uint32_t bar;
    uint32_t step;       // ticks a row spans
    uint32_t last_row;   // the first tick of the clip's last row
    uint32_t rows;       // shown from window.first, none past the clip's end
    uint32_t cursor_row; // among those
    uint32_t play_row;   // the playhead's, counted from the clip's start.
                         // UINT32_MAX while not playing
    size_t past_end;     // notes starting at or past the clip's end, not played
    DataSeqEvent at;     // the note under the cursor, id 0 for none
} UI_NAV_NOTE_FRAME;

typedef struct _ui_nav_note_session{
    ContextId clip;
    UI_NAV_NOTE_WINDOW window;
    UI_NAV_NOTE_CURSOR cursor;
    uint32_t zoom; // see ui_nav_note_session_steps
    uint32_t jump; // see ui_nav_note_session_jump_steps
    bool follow;   // the cursor moves with the playhead
    // what a new note gets: the last note entered or edited's
    int32_t velocity;
    uint32_t length;
    UI_NAV_NOTE_FRAME frame;
} UI_NAV_NOTE_SESSION;

// on clip, at 4 steps a beat, a jump of a bar, velocity 100, a step long.
// false when clip has no playhead
bool ui_nav_note_session_open(UI_LAYER *ui_layer, UI_NAV_NOTE_SESSION *session,
                              ContextId clip);

// read the playhead and lay out up to rows rows: while following and playing
// the cursor goes to the playhead, else it stays on its note; it stays in the
// clip. The window shows the cursor's row and no row past the clip's end
// while earlier ones are hidden. frame.at is the view's to set. false when
// the clip is gone
bool ui_nav_note_session_layout(UI_LAYER *ui_layer, UI_NAV_NOTE_SESSION *session,
                                uint32_t rows);

// the play state, the clip's length or meter, or the playhead's row is not
// what the last layout found
bool ui_nav_note_session_changed(UI_LAYER *ui_layer, const UI_NAV_NOTE_SESSION *session);

// steps a beat at the session's zoom: 1, 2, 3, 4, 6, 8, 12 or 16
uint32_t ui_nav_note_session_steps(const UI_NAV_NOTE_SESSION *session);

// by places along those. false when it did not change
bool ui_nav_note_session_zoom(UI_NAV_NOTE_SESSION *session, int by);

// steps a jump spans: 1, 2, 3, 4, 6, 8, 12 or 16, 0 for a bar
uint32_t ui_nav_note_session_jump_steps(const UI_NAV_NOTE_SESSION *session);

// by places along those. false when it did not change
bool ui_nav_note_session_jump(UI_NAV_NOTE_SESSION *session, int by);

// The moves and edits below work on what the last layout found. A move puts
// the cursor on no note until the next layout.

// the cursor to the row holding tick, kept in the clip; following stops
void ui_nav_note_session_go(UI_NAV_NOTE_SESSION *session, int64_t tick);

// the cursor rows and jumps on from its row (back when negative), as go
void ui_nav_note_session_move(UI_NAV_NOTE_SESSION *session, int64_t rows, int64_t jumps);

// the note under the cursor's velocity by by, or the new notes' when on
// none; 1-127
DataActionResult ui_nav_note_session_velocity(UI_LAYER *ui_layer,
                                              UI_NAV_NOTE_SESSION *session, int32_t by);

// the note under the cursor a step longer or shorter, onto whole steps and
// never below one; a longer one ends by until at most (UINT32_MAX: no
// limit). The new notes' length when on none
DataActionResult ui_nav_note_session_length(UI_LAYER *ui_layer, UI_NAV_NOTE_SESSION *session,
                                            bool longer, uint32_t until);

// remove the note under the cursor. OK on none
DataActionResult ui_nav_note_session_delete(UI_LAYER *ui_layer, UI_NAV_NOTE_SESSION *session);

// a controller's points in the cursor's row go, and unless value is NULL one
// with it comes at the row's start. number: a CC's, else 0. OK on none,
// ERR_INVALID for no controller
DataActionResult ui_nav_note_session_point_set(UI_LAYER *ui_layer,
                                               const UI_NAV_NOTE_SESSION *session,
                                               uint16_t kind, uint16_t number,
                                               const float *value);

// a tick's bar, beat and step in the frame's meter and step, each from 1
typedef struct _ui_nav_note_position{
    uint32_t bar;
    uint32_t beat;
    uint32_t step;
} UI_NAV_NOTE_POSITION;

UI_NAV_NOTE_POSITION ui_nav_note_position(const UI_NAV_NOTE_FRAME *frame, uint32_t tick);

// A tracker: a note session laid out in columns the UI opens and closes. A
// column shows one lane's notes, as ui_nav_note_lanes lays them out, or one
// controller's points.

typedef struct _ui_nav_column{
    uint16_t kind;   // DATA_SEQ_NOTE for a lane, else the points' kind
    uint16_t number; // a CC's number, else 0
    uint16_t lane;   // a lane's, else 0
} UI_NAV_COLUMN;

// every column a clip can have
#define UI_NAV_COLUMNS_MAX (DATA_SEQ_LANES + DATA_SEQ_CCS + 3)

typedef struct _ui_nav_tracker{
    UI_NAV_NOTE_SESSION notes;
    UI_NAV_COLUMN columns[UI_NAV_COLUMNS_MAX]; // the open ones, left to right, each once
    size_t column_count;
    size_t cursor_column; // index in columns
    int octave;           // of note keys: its C is pitch (octave + 1) * 12, -1..9
    bool enter_jumps;     // enter moves the cursor a jump, not a row
    bool delete_jumps;    // delete moves the cursor a jump
} UI_NAV_TRACKER;

typedef struct _ui_nav_tracker_cell{
    DataSeqEvent first; // the first event starting in it, id 0 for none
    bool more;          // more start in it
    bool sounds;        // a note from an earlier row sounds on in it
} UI_NAV_TRACKER_CELL;

// open tracker on clip after closing the clip it holds. The tracker kept for
// clip comes back, else a new one: ui_nav_note_session_open, octave 4, no
// columns. (clip, purpose) becomes an entry of state, so reconcile reports
// clip's changes. false, tracker untouched, when clip has no playhead; false,
// tracker closed, when out of memory
bool ui_nav_tracker_open(UI_LAYER *ui_layer, UI_STATE *state, UiPurpose purpose,
                         UI_NAV_TRACKER *tracker, ContextId clip);

// keep tracker as clip's memo under (purpose, 0), drop the entry and zero it.
// A zeroed tracker holds no clip, closing it does nothing
void ui_nav_tracker_close(UI_LAYER *ui_layer, UI_STATE *state, UiPurpose purpose,
                          UI_NAV_TRACKER *tracker);

// index of column among the open ones. SIZE_MAX when it is not open
size_t ui_nav_tracker_column_find(const UI_NAV_TRACKER *tracker, UI_NAV_COLUMN column);

// the column the cursor is in, NULL when none is open
const UI_NAV_COLUMN *ui_nav_tracker_cursor_column(const UI_NAV_TRACKER *tracker);

// open column at index at (at the end when past it) and put the cursor in it.
// One already open stays where it is and takes the cursor. false for one a
// clip can not have
bool ui_nav_tracker_column_open(UI_NAV_TRACKER *tracker, UI_NAV_COLUMN column, size_t at);

// close the column at index at, its events stay in the clip. The cursor in it
// goes to the next column, or the previous when it was the last. false for the
// only column or when there is no such index
bool ui_nav_tracker_column_close(UI_NAV_TRACKER *tracker, size_t at);

// the cursor to the column at index at, kept among the open ones, as
// ui_nav_note_session_go
void ui_nav_tracker_column_go(UI_NAV_TRACKER *tracker, int64_t at);

// open a column for everything of kinds (DATA_SEQ_KIND_BIT) that starts
// before the clip's end: a lane after the next lower one, a controller before
// the first lane. The cursor stays in its column
void ui_nav_tracker_columns_open_used(UI_LAYER *ui_layer, UI_NAV_TRACKER *tracker,
                                      uint32_t kinds);

// how many events starting before clip's end column shows, open or not
size_t ui_nav_column_events(UI_LAYER *ui_layer, ContextId clip, UI_NAV_COLUMN column);

// lay the session out in up to rows rows. The cursor's column becomes the one
// its note is shown in; when that one is not open the cursor leaves the note.
// frame.at is the cursor's note, else the first one starting in its row and
// column. false when the clip is gone or rows is 0
bool ui_nav_tracker_layout(UI_LAYER *ui_layer, UI_NAV_TRACKER *tracker, uint32_t rows);

// fill the cells of the columns at the indexes in shown, each once, for the
// rows of the last layout: cells[row * shown_count + i] is shown[i]'s, with
// room for frame.rows rows. false, cells untouched, when an index has no
// column
bool ui_nav_tracker_cells(UI_LAYER *ui_layer, const UI_NAV_TRACKER *tracker,
                          const size_t *shown, size_t shown_count, UI_NAV_TRACKER_CELL *cells);

// octave up by octaves (down when negative), kept in -1..9. false when it did
// not change
bool ui_nav_tracker_octave(UI_NAV_TRACKER *tracker, int by);

// a note key: the note under the cursor takes pitch, else a new note with the
// session's velocity and length goes in at the cursor's row and lane
// (ui_nav_note_lane_insert). Then a row down (a jump with enter_jumps), unless
// following. ERR_INVALID for a pitch past 127 or outside a lane
DataActionResult ui_nav_tracker_enter(UI_LAYER *ui_layer, UI_NAV_TRACKER *tracker,
                                      uint16_t pitch);

// ui_nav_note_session_point_set in the cursor's column, then the cursor moves
// as in ui_nav_tracker_enter. ERR_INVALID outside a controller's column
DataActionResult ui_nav_tracker_enter_value(UI_LAYER *ui_layer, UI_NAV_TRACKER *tracker,
                                            float value);

// ui_nav_note_session_length, a longer note ending by the next one in its lane
DataActionResult ui_nav_tracker_length(UI_LAYER *ui_layer, UI_NAV_TRACKER *tracker,
                                       bool longer);

// remove the note under the cursor, in a controller's column the row's points.
// Then with delete_jumps a jump down (up when back), on nothing too, unless
// following
DataActionResult ui_nav_tracker_delete(UI_LAYER *ui_layer, UI_NAV_TRACKER *tracker, bool back);
