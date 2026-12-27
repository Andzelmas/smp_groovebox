#include "data_actions.h"
#include "data_object.h"
#include "ui_layer.h"
#include "ui_nav.h"
#include "ui_windowing.h"
#include <ctype.h>
#include <errno.h>
#include <limits.h>
#include <math.h>
#include <poll.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <termios.h>
#include <unistd.h>

// limit the display to 10 rows before and after the hovered context
#define VIEW_ROWS 21

#define STATES_COUNT 2 // how many states on this program
// digit 0: the focus, 1..9: root down the path to the view's current context
#define ACTION_LISTS_COUNT 10
// while waiting for a key, pull fresh data from the ui_layer this often (ms)
#define INPUT_WAIT_TICK_MS 30
// helper_input_wait result when the screen has to be drawn again - not a key
// (and not EOF, which is -1)
#define INPUT_WAIT_REDRAW (-2)

// the grid's size limits, whatever the terminal's
#define NOTES_ROWS_MAX 256
#define NOTES_COLUMNS_MAX 32

// the notes grid of one clip: rows of steps, columns of lanes and controllers
typedef struct _notes_view{
    bool active;
    UI_NAV_TRACKER tracker;
    size_t shown[NOTES_COLUMNS_MAX]; // the tracker's columns the frame draws
    size_t shown_count;
} NOTES_VIEW;

// the main view, a grid, then the action view, a list or the marks
#define MODES_MAX 3
// contexts the user can mark, the oldest drops off past it
#define MARKS_MAX 9

// the open views (Ui_Modes), the top one draws the frame and gets the keys
typedef struct _mode_stack{
    size_t modes[MODES_MAX];
    size_t depth;
} MODE_STACK;

// the views helper_input_wait keeps in step with the data while no key is
// pressed
typedef struct _views_sync{
    UI_LAYER *ui_layer;
    UI_STATE **states;
    size_t states_count;
    // ui_layer_wake_fd(ui_layer, INPUT_WAIT_TICK_MS), requested once at
    // startup; -1 if unavailable - helper_input_wait falls back to ticking
    int wake_fd;
    NOTES_VIEW *notes;
    const MODE_STACK *modes;
} VIEWS_SYNC;

// one context's actions and the key that picks each
typedef struct _action_list{
    ContextId context;
    UI_NAV_ACTION actions[UI_NAV_CONTEXT_ACTIONS_MAX];
    char keys[UI_NAV_CONTEXT_ACTIONS_MAX];
    size_t count;
} ACTION_LIST;

// every list of the focus's path, the shown one in full
typedef struct _action_view{
    ACTION_LIST lists[ACTION_LISTS_COUNT];
    size_t shown;
} ACTION_VIEW;

// what a view's frame leaves to the main loop
typedef enum{
    VIEW_STAY,
    VIEW_CLOSE,
    // helper_notes_open has opened the grid on its clip
    VIEW_OPEN_NOTES,
    VIEW_OPEN_ACTIONS,
    // closes, the list session it started opens instead
    VIEW_TO_LIST,
    VIEW_OPEN_MARKS,
    // every view over the main one closes
    VIEW_TO_MAIN,
} ViewNext;

struct termios orig_termios;
struct termios raw_termios;

static void disableRawMode() {
    tcsetattr(STDIN_FILENO, TCSAFLUSH, &orig_termios);
}
static void enableRawMode() {
    tcgetattr(STDIN_FILENO, &orig_termios);
    atexit(disableRawMode);
    raw_termios = orig_termios;
    raw_termios.c_lflag &= ~(ECHO | ICANON);
    tcsetattr(STDIN_FILENO, TCSAFLUSH, &raw_termios);
}
// toggle to cooked/echo mode for an action's argument prompts, then back to
// raw for the normal nav loop. Unlike enableRawMode these do not touch
// atexit - they are called once per resolved action, not once per program.
static void enterCookedMode() {
    tcsetattr(STDIN_FILENO, TCSAFLUSH, &orig_termios);
}
static void enterRawModeAgain() {
    tcsetattr(STDIN_FILENO, TCSAFLUSH, &raw_termios);
}

// a frame is drawn over the last one and sent in one write, each line erased
// after its text. A terminal that knows mode 2026 shows the frame at once
static char frame_buf[1 << 16];
static size_t frame_len;
// a newline goes out only once text follows it, so a frame as tall as the
// terminal does not scroll it
static bool frame_newline;

static void helper_frame_send(void) {
    fflush(stdout);
    size_t sent = 0;
    while (sent < frame_len) {
        ssize_t n = write(STDOUT_FILENO, frame_buf + sent, frame_len - sent);
        if (n < 0 && errno == EINTR)
            continue;
        if (n <= 0)
            break;
        sent += (size_t)n;
    }
    frame_len = 0;
}

static void helper_frame_put(const char *text, size_t len) {
    if (frame_len + len > sizeof(frame_buf))
        helper_frame_send();
    memcpy(frame_buf + frame_len, text, len);
    frame_len += len;
}

// printf into the frame, cut at 4 KB a call
__attribute__((format(printf, 1, 2))) static void helper_frame_printf(const char *fmt, ...) {
    char text[4096];
    va_list args;
    va_start(args, fmt);
    int len = vsnprintf(text, sizeof(text), fmt, args);
    va_end(args);
    if (len < 0)
        return;
    if ((size_t)len >= sizeof(text))
        len = sizeof(text) - 1;
    const char *from = text, *end = text + len;
    while (from < end) {
        if (frame_newline) {
            helper_frame_put("\e[K\n", 4);
            frame_newline = false;
        }
        const char *nl = memchr(from, '\n', (size_t)(end - from));
        helper_frame_put(from, (size_t)((nl ? nl : end) - from));
        if (!nl)
            break;
        frame_newline = true;
        from = nl + 1;
    }
}

static void helper_frame_begin(void) {
    frame_len = 0;
    frame_newline = false;
    helper_frame_printf("\e[?2026h\e[H");
}

static void helper_frame_flush(void) {
    frame_newline = false;
    helper_frame_printf("\e[J\e[?2026l");
    helper_frame_send();
}

enum UiPurpose{
    UI_PURPOSE_HOVERED = 1,
    UI_PURPOSE_SELECTED = 2,
    UI_PURPOSE_CURRENT = 3,
    // the rows drawn this frame, so a change to any of them - not only the
    // hovered one - makes reconcile report the view as changed
    UI_PURPOSE_SHOWN = 4,
    // the notes grid's clip: its edits redraw the grid, each clip keeps its grid
    UI_PURPOSE_NOTES = 5,
    // each action's list opens again as it was left
    UI_PURPOSE_LIST = 6,
    // the marked contexts under the root, oldest first
    UI_PURPOSE_MARKS = 7
};

// navigation modes, a view each
// standard - where standard hjkl navigation works
// action - the focus's actions, the shown list's letters run one
// list - an action's argument is being picked from a live list
// notes - a clip's notes grid, every key is the grid's
// marks - the marked contexts, a digit makes one current
enum Ui_Modes{
    UI_MODE_STANDARD = 1,
    UI_MODE_ACTION = 2,
    UI_MODE_LIST = 3,
    UI_MODE_NOTES = 4,
    UI_MODE_MARKS = 5
};

static size_t helper_mode_top(const MODE_STACK *stack) {
    return stack->modes[stack->depth - 1];
}

// mode's view opens over the top one, nothing when full
static void helper_mode_push(MODE_STACK *stack, size_t mode) {
    if (stack->depth < MODES_MAX)
        stack->modes[stack->depth++] = mode;
}

// the main view at the bottom stays
static void helper_mode_pop(MODE_STACK *stack) {
    if (stack->depth > 1)
        stack->depth--;
}


// the list's name, then whatever narrows it: "Connect to (system, connected)"
static void helper_list_title(const UI_NAV_LIST_ROWS *rows, const char *name,
                              char *out, size_t cap) {
    const char *group = NULL;
    uint64_t group_key = rows->filter->group;
    DataChoice first;
    if (group_key &&
        ui_nav_list_row_at(rows, ui_nav_list_group_first_row(rows, group_key),
                           &first))
        group = first.group_label ? first.group_label : "?";
    bool linked = rows->filter->linked_only;
    if (!group && !linked) {
        snprintf(out, cap, "%s", name);
        return;
    }
    snprintf(out, cap, "%s (%s%s%s)", name, group ? group : "",
             group && linked ? ", " : "", linked ? "connected" : "");
}

static void helper_list_render(UI_NAV_LIST_ROWS *rows, const char *header,
                               const char *status, size_t cursor_idx) {
    helper_frame_printf("-- %s --\n\n", header);

    UI_WINDOWING_SOURCE source = ui_nav_list_source(rows);
    size_t slice_items[VIEW_ROWS];
    UI_WINDOWING_SLICE slice = {.items = slice_items, .capacity = VIEW_ROWS};
    ui_windowing_fill_around_cursor(&source, cursor_idx, &slice);
    if (slice.count == 0)
        helper_frame_printf("(no options)\n");

    if (slice.more_before)
        helper_frame_printf("-...-\n");
    DataChoice row;
    for (size_t r = 0; r < slice.count; r++) {
        if (!ui_nav_list_row_at(rows, slice.items[r], &row))
            continue;
        // the group tells same-named rows apart until one group is shown
        bool grouped = rows->filter->group == 0 && row.group_key != 0;
        helper_frame_printf("%s%s%s%s%s%s\n", r == slice.cursor_slot ? ">" : "",
                            grouped ? (row.group_label ? row.group_label : "?") : "",
                            grouped ? ": " : "", row.label ? row.label : "?",
                            (row.flags & DATA_CHOICE_BRANCH) ? "/" : "",
                            (row.flags & DATA_CHOICE_LINKED) ? " [connected]" : "");
    }
    if (slice.more_after)
        helper_frame_printf("-...-\n");

    if (status && status[0])
        helper_frame_printf("\n%s\n\n", status);
}

// a long label is cut, never the tail
static void helper_label_tail(char *msg, size_t cap, const char *label, const char *tail) {
    size_t tail_len = strlen(tail);
    int shown = cap > tail_len ? (int)(cap - tail_len - 1) : 0;
    snprintf(msg, cap, "%.*s%s", shown, label, tail);
}

static void helper_action_result_msg(DataActionResult result, const char *label,
                                     char *msg, size_t msg_cap) {
    const char *tail = NULL;
    switch (result) {
    case DATA_ACTION_OK:
        tail = ": done.";
        break;
    case DATA_ACTION_ERR_INVALID:
        tail = ": invalid request.";
        break;
    case DATA_ACTION_ERR_NOT_ALLOWED:
        tail = ": not allowed right now.";
        break;
    case DATA_ACTION_ERR_STALE:
        tail = ": choice no longer valid, try again.";
        break;
    case DATA_ACTION_ERR_DATA:
        tail = ": rejected (could not load or apply).";
        break;
    }
    if (tail)
        helper_label_tail(msg, msg_cap, label, tail);
}

static const char *helper_action_label(const DataAction *action) {
    return action->label ? action->label : "action";
}

// root's Undo, or its Redo: the z / Z keys
static void helper_history_key(UI_LAYER *ui_layer, bool redo, char *msg, size_t cap) {
    char label[160];
    DataActionResult result = ui_nav_history_run(ui_layer, redo, label, sizeof(label));
    // a label naming a step: there is one, it is off for now
    bool step = label[0] && strcmp(label, redo ? "Redo" : "Undo") != 0;
    if (result == DATA_ACTION_ERR_NOT_ALLOWED && step)
        helper_label_tail(msg, cap, label, ": not now.");
    else if (result == DATA_ACTION_ERR_NOT_ALLOWED)
        snprintf(msg, cap, "Nothing to %s.", redo ? "redo" : "undo");
    else if (result == DATA_ACTION_ERR_STALE)
        helper_label_tail(msg, cap, label, ": what is gone could not be restored.");
    else
        helper_action_result_msg(result, label, msg, cap);
}

// each action gets the first free letter of its label, else any free letter.
// Disabled actions keep theirs, so the other keys do not shift
static void helper_action_list_assign_keys(ACTION_LIST *list) {
    bool taken[26] = {false};
    for (size_t i = 0; i < list->count; i++) {
        char key = '\0';
        const char *label = list->actions[i].action.label;
        for (size_t j = 0; label && label[j] && !key; j++) {
            int c = tolower((unsigned char)label[j]);
            if (c >= 'a' && c <= 'z' && !taken[c - 'a'])
                key = (char)c;
        }
        for (int c = 'a'; c <= 'z' && !key; c++) {
            if (!taken[c - 'a'])
                key = (char)c;
        }
        if (key)
            taken[key - 'a'] = true;
        list->keys[i] = key;
    }
}

static void helper_action_list_fill(UI_LAYER *ui_layer, ContextId context,
                                    ACTION_LIST *list) {
    list->context = context;
    list->count = ui_nav_actions_gather(ui_layer, context, list->actions,
                                        UI_NAV_CONTEXT_ACTIONS_MAX);
    helper_action_list_assign_keys(list);
}

// lists[0] for focus, lists[1] for the root and on down to path_end. Levels
// deeper than the last digit get no list
static void helper_action_lists_gather(UI_LAYER *ui_layer, ContextId focus,
                                       ContextId path_end,
                                       ACTION_LIST lists[ACTION_LISTS_COUNT]) {
    for (size_t d = 0; d < ACTION_LISTS_COUNT; d++) {
        lists[d].context = CONTEXT_ID_INVALID;
        lists[d].count = 0;
    }
    helper_action_list_fill(ui_layer, focus, &lists[0]);

    size_t depth = 0;
    for (ContextId cx = path_end; ui_layer_context_valid(ui_layer, cx);
         cx = ui_layer_context_parent_return(ui_layer, cx))
        depth++;
    ContextId cx = path_end;
    for (size_t d = depth; d > 0; d--) {
        if (d < ACTION_LISTS_COUNT)
            helper_action_list_fill(ui_layer, cx, &lists[d]);
        cx = ui_layer_context_parent_return(ui_layer, cx);
    }
}

// the focus's list, even with no actions, and the others that have some
static bool helper_action_view_can_show(const ACTION_VIEW *view, size_t list) {
    return list == 0 || (list < ACTION_LISTS_COUNT && view->lists[list].count > 0);
}

// read the line typed for spec in cooked mode, without its newline. The whole
// line is always read, so none of it is left over as keys. false with msg set
// on EOF or when the line does not fit in line
static bool helper_prompt_line(const DataArgSpec *spec, const char *label, char *line,
                               size_t line_cap, char *msg, size_t msg_cap) {
    enterCookedMode();
    printf("%s: ", spec->label ? spec->label : spec->name);
    fflush(stdout);
    bool got_line = fgets(line, (int)line_cap, stdin) != NULL;
    size_t len = got_line ? strlen(line) : 0;
    bool whole = len > 0 && line[len - 1] == '\n';
    // a full buffer without the newline: drain the rest. Nothing left means
    // the line fit exactly, or was the last one before EOF
    bool too_long = false;
    if (got_line && !whole) {
        int c;
        while ((c = getchar()) != '\n' && c != EOF)
            too_long = true;
    }
    // a Ctrl-D ends the prompt, not the program. Input that really ended
    // reads EOF again in the main loop
    clearerr(stdin);
    enterRawModeAgain();
    if (!got_line) {
        snprintf(msg, msg_cap, "%s: cancelled.", label);
        return false;
    }
    if (too_long) {
        snprintf(msg, msg_cap, "%s: too long.", label);
        return false;
    }
    if (whole)
        line[len - 1] = '\0';
    return true;
}

// read one number typed for spec, spaces around it allowed. as_int: it has to
// fit an int. false with msg set when cancelled (also a blank line) or the
// line is not one number
static bool helper_prompt_number(const DataArgSpec *spec, const char *label, bool as_int,
                                 double *out, char *msg, size_t msg_cap) {
    char line[128];
    if (!helper_prompt_line(spec, label, line, sizeof(line), msg, msg_cap))
        return false;
    const char *start = line;
    while (isspace((unsigned char)*start))
        start++;
    if (*start == '\0') {
        snprintf(msg, msg_cap, "%s: cancelled.", label);
        return false;
    }
    char *end;
    bool in_range;
    errno = 0;
    if (as_int) {
        long value = strtol(start, &end, 10);
        in_range = errno != ERANGE && value >= INT_MIN && value <= INT_MAX;
        *out = (double)value;
    } else {
        *out = strtod(start, &end);
        in_range = !(errno == ERANGE && isinf(*out));
    }
    while (isspace((unsigned char)*end))
        end++;
    if (end == start || *end != '\0' || !in_range) {
        snprintf(msg, msg_cap, "%s: not a number.", label);
        return false;
    }
    return true;
}

// prompt for a step count, then adjust the value (of a parameter for example)
static void helper_action_do_adjust_value(UI_LAYER *ui_layer, const UI_NAV_ACTION *chosen,
                                          const DataArgSpec *spec, const char *label,
                                          char *msg, size_t msg_cap) {
    double steps;
    if (!helper_prompt_number(spec, label, true, &steps, msg, msg_cap))
        return;
    helper_action_result_msg(ui_nav_action_run_adjust(ui_layer, chosen, (int)steps, NULL),
                             label, msg, msg_cap);
}
// adjust value (of a parameter for example) directly, without opening an
// action list. msg stays as it was when context has no adjust action
static void helper_action_do_adjust_value_direct(UI_LAYER *ui_layer, ContextId context,
                                                 int adjust_value, char *msg,
                                                 size_t msg_cap) {
    UI_NAV_ACTION adjust;
    if (!ui_nav_context_action_find(ui_layer, context, DATA_ACTION_ADJUST_VALUE, &adjust))
        return;
    helper_action_result_msg(ui_nav_action_run_adjust(ui_layer, &adjust, adjust_value, NULL),
                             helper_action_label(&adjust.action), msg, msg_cap);
}

// prompt for the action's number (a parameter's value for example), then run it
static void helper_action_do_number(UI_LAYER *ui_layer, const UI_NAV_ACTION *chosen,
                                    const DataArgSpec *spec, const char *label, char *msg,
                                    size_t msg_cap) {
    double value;
    if (!helper_prompt_number(spec, label, false, &value, msg, msg_cap))
        return;
    helper_action_result_msg(ui_nav_action_run_number(ui_layer, chosen, value, NULL),
                             label, msg, msg_cap);
}

// single PATH (ADD_FILE_PATH) or STRING (SAVE, RENAME) arg: cooked-mode text entry.
static void helper_action_do_text(UI_LAYER *ui_layer, const UI_NAV_ACTION *chosen,
                                  const DataArgSpec *spec, const char *label, char *msg,
                                  size_t msg_cap) {
    char text_buf[512];
    if (!helper_prompt_line(spec, label, text_buf, sizeof(text_buf), msg, msg_cap))
        return;
    helper_action_result_msg(ui_nav_action_run_text(ui_layer, chosen, text_buf, NULL),
                             label, msg, msg_cap);
}

// the list's name, then every category opened in it: "Preset / Bank"
static void helper_list_path(const UI_NAV_LIST_SESSION *session, size_t which,
                             char *out, size_t cap) {
    const DataArgSpec *spec = &session->specs[which];
    size_t len = (size_t)snprintf(out, cap, "%s",
                                  spec->label ? spec->label : spec->name);
    for (size_t i = 0; i < session->depth[which] && len < cap; i++) {
        const UI_NAV_LIST_LEVEL *level = &session->levels[which][i];
        len += (size_t)snprintf(out + len, cap - len, " / %s",
                                level->has_label ? level->label : "?");
    }
}

// let each view react to the context events since the last call. Returns true
// when a view was touched and has to be drawn again
static bool helper_views_reconcile(const VIEWS_SYNC *sync) {
    bool redraw = false;
    for (size_t si = 0; si < sync->states_count; si++) {
        UiReconcileResult rr =
            ui_layer_state_reconcile(sync->ui_layer, sync->states[si]);
        if (rr != UI_RECONCILE_OK)
            redraw = true;
    }
    return redraw;
}

static bool helper_notes_changed(UI_LAYER *ui_layer, const NOTES_VIEW *view) {
    return view && view->active && ui_nav_note_session_changed(ui_layer, &view->tracker.notes);
}

// wait for a key, pulling fresh data meanwhile - woken by sync->wake_fd when
// it is available, else by polling every INPUT_WAIT_TICK_MS.
// Returns the key, EOF once stdin has ended, or INPUT_WAIT_REDRAW as soon as a
// view shows a change
static int helper_input_wait(const VIEWS_SYNC *sync) {
    helper_frame_flush();
    struct pollfd fds[2] = {{.fd = STDIN_FILENO, .events = POLLIN},
                            {.fd = sync->wake_fd, .events = POLLIN}};
    int nfds = sync->wake_fd >= 0 ? 2 : 1;
    // the wake fd's own armed timer covers the periodic tick now - no need
    // for poll() to also time out
    int timeout = sync->wake_fd >= 0 ? -1 : INPUT_WAIT_TICK_MS;
    while (1) {
        int ready = poll(fds, nfds, timeout);
        // a pipe whose writer is gone reports POLLHUP without POLLIN -
        // getchar then returns EOF instead of blocking
        if (ready > 0 &&
            (fds[0].revents & (POLLIN | POLLHUP | POLLERR | POLLNVAL)))
            return getchar();
        // poll itself failed - fall back to simply blocking for the key
        if (ready < 0 && errno != EINTR)
            return getchar();
        ui_layer_update_cycle(sync->ui_layer);
        if (helper_views_reconcile(sync))
            return INPUT_WAIT_REDRAW;
        // a covered grid is not laid out, so it would stay changed
        if (helper_mode_top(sync->modes) == UI_MODE_NOTES &&
            helper_notes_changed(sync->ui_layer, sync->notes))
            return INPUT_WAIT_REDRAW;
    }
}

// one frame of a list session: re-anchor, draw, read a key, act. The main loop
// drives it, so the list resyncs between keypresses. h closes a category first,
// then steps back from a connect's targets to its source list; ESC closes the
// list. VIEW_CLOSE once the session is over, its closing message in msg
static ViewNext helper_list_session_frame(UI_LAYER *ui_layer, UI_NAV_LIST_SESSION *session,
                                          const VIEWS_SYNC *sync, char *msg,
                                          size_t msg_cap) {
    const char *label = helper_action_label(&session->action.action);
    if (!ui_nav_list_session_sync(ui_layer, session)) {
        snprintf(msg, msg_cap, "%s: no longer available.", label);
        return VIEW_CLOSE;
    }

    size_t which = ui_nav_list_session_shown_spec(session);
    bool picking_targets = which == 1;
    UI_NAV_LIST_CURSOR *cur = &session->cursors[which];
    UI_NAV_LIST_ROWS rows = ui_nav_list_session_rows(ui_layer, session);

    char path[128];
    helper_list_path(session, which, path, sizeof(path));
    char title[192];
    helper_list_title(&rows, path, title, sizeof(title));
    char header[256];
    snprintf(header, sizeof(header),
             "%s (j/k move, l select, g group%s, h back, ESC close)", title,
             picking_targets ? ", c connected" : "");
    helper_list_render(&rows, header, msg, cur->idx);

    int input = helper_input_wait(sync);
    // the data changed - draw the list again, the message stays
    if (input == INPUT_WAIT_REDRAW)
        return VIEW_STAY;
    // a result is shown for exactly one frame
    msg[0] = '\0';
    // stdin ended - close the session, the main loop reads EOF again and quits
    if (input == EOF)
        return VIEW_CLOSE;

    if (input == 'h' && ui_nav_list_session_back(session) != UI_NAV_LIST_BACK_OVER)
        return VIEW_STAY;
    if (input == '\e' || input == 'h') {
        snprintf(msg, msg_cap, "%s: cancelled.", label);
        return VIEW_CLOSE;
    }
    if (input == 'j' || input == 'k') {
        ui_nav_list_cursor_step(&rows, cur, 1, input == 'j', true);
        return VIEW_STAY;
    }
    if (input == 'g') {
        ui_nav_list_session_next_group(ui_layer, session);
        return VIEW_STAY;
    }
    if (input == 'c') {
        ui_nav_list_session_toggle_linked(session);
        return VIEW_STAY;
    }
    if (input != 'l')
        return VIEW_STAY;

    DataActionResult result;
    switch (ui_nav_list_session_pick(ui_layer, session, cur->idx, &result, NULL)) {
    case UI_NAV_LIST_PICK_TOO_DEEP:
        snprintf(msg, msg_cap, "%s: categories nested too deep.", label);
        break;
    case UI_NAV_LIST_PICK_RAN:
        helper_action_result_msg(result, label, msg, msg_cap);
        break;
    case UI_NAV_LIST_PICK_NOTHING:
    case UI_NAV_LIST_PICK_OPENED_LEVEL:
    case UI_NAV_LIST_PICK_TO_TARGETS:
        break;
    }
    return VIEW_STAY;
}

// lines the notes frame prints around the grid's rows
#define NOTES_OVERHEAD 17
// a row's playhead mark and label: ">   1.1  "
#define NOTES_LABEL_W 9
// a lane's cell and the space after it: "C#4  100 +240*  "
#define NOTES_CELL_W 16
// a controller's: "-8192*   "
#define NOTES_CTL_W 9
// semitones up from the octave's C, one key each
static const char notes_piano[] = "q2w3er5t6y7ui9o0p";

static UI_NAV_TRACKER_CELL notes_cells[NOTES_ROWS_MAX * NOTES_COLUMNS_MAX];

static const struct {
    const char *name;
    const char *values;
} notes_kinds[] = {
    [DATA_SEQ_NOTE] = {"note", NULL},
    [DATA_SEQ_CC] = {"CC", "0 to 127"},
    [DATA_SEQ_PITCH_BEND] = {"bend", "-8192 to 8191, 0 is the centre"},
    [DATA_SEQ_PRESSURE] = {"pressure", "0 to 127"},
    [DATA_SEQ_PROGRAM] = {"program", "0 to 127"},
};

static void helper_term_size(unsigned *rows, unsigned *cols) {
    struct winsize ws;
    bool got = ioctl(STDOUT_FILENO, TIOCGWINSZ, &ws) == 0 && ws.ws_row && ws.ws_col;
    *rows = got ? ws.ws_row : 24;
    *cols = got ? ws.ws_col : 80;
}

// C4 is 60
static void helper_note_name(uint16_t pitch, char *out, size_t cap) {
    static const char *names[12] = {"C", "C#", "D", "D#", "E", "F",
                                    "F#", "G", "G#", "A", "A#", "B"};
    snprintf(out, cap, "%s%d", names[pitch % 12], pitch / 12 - 1);
}

static const char *helper_notes_state(uint32_t flags) {
    if (flags & DATA_SEQ_STOPPING)
        return "playing, stops next";
    if ((flags & DATA_SEQ_PLAYING) && (flags & DATA_SEQ_QUEUED))
        return "playing, starts over next";
    if (flags & DATA_SEQ_PLAYING)
        return "playing";
    if (flags & DATA_SEQ_QUEUED)
        return "queued";
    return "stopped";
}

static const char *helper_notes_rec_state(uint32_t flags) {
    if (flags & DATA_SEQ_REC_STOPPING)
        return ", recording, ends next";
    if (flags & DATA_SEQ_RECORDING)
        return ", recording";
    if (flags & DATA_SEQ_REC_QUEUED)
        return ", records next";
    return "";
}

static void helper_notes_length_text(uint32_t length, uint32_t step, char *out, size_t cap) {
    if (length % step == 0)
        snprintf(out, cap, "%u step%s", length / step, length == step ? "" : "s");
    else
        snprintf(out, cap, "%u ticks", length);
}

static void helper_notes_position(const UI_NAV_NOTE_FRAME *f, uint32_t tick, char *out,
                                  size_t cap) {
    UI_NAV_NOTE_POSITION at = ui_nav_note_position(f, tick);
    snprintf(out, cap, "%u.%u.%u", at.bar, at.beat, at.step);
}

// open the grid on clip as it was left there, at first with lane 1 and what the
// clip uses. false when clip has no playhead
static bool helper_notes_open(UI_LAYER *ui_layer, UI_STATE *state, NOTES_VIEW *view,
                              ContextId clip) {
    UI_NAV_TRACKER *tr = &view->tracker;
    view->active = ui_nav_tracker_open(ui_layer, state, UI_PURPOSE_NOTES, tr, clip);
    if (view->active && tr->column_count == 0) {
        ui_nav_tracker_column_open(tr, (UI_NAV_COLUMN){.kind = DATA_SEQ_NOTE}, 0);
        ui_nav_tracker_columns_open_used(ui_layer, tr, DATA_SEQ_KINDS_ALL);
    }
    return view->active;
}

static void helper_notes_close(UI_LAYER *ui_layer, UI_STATE *state, NOTES_VIEW *view) {
    view->active = false;
    ui_nav_tracker_close(ui_layer, state, UI_PURPOSE_NOTES, &view->tracker);
}

static void helper_notes_column_name(const UI_NAV_COLUMN *column, char *out, size_t cap) {
    if (column->kind == DATA_SEQ_NOTE)
        snprintf(out, cap, "lane %u", column->lane + 1u);
    else if (column->kind == DATA_SEQ_CC)
        snprintf(out, cap, "CC %u", (unsigned)column->number);
    else
        snprintf(out, cap, "%s", notes_kinds[column->kind].name);
}

// prompt for a column and open it right of the cursor
static void helper_notes_column_open(UI_NAV_TRACKER *tr, char *msg, size_t cap) {
    const DataArgSpec spec = {.label = "note, CC number (0-119), bend, pressure or program"};
    char line[32];
    if (!helper_prompt_line(&spec, "Column", line, sizeof(line), msg, cap))
        return;
    if (line[0] == '\0') {
        snprintf(msg, cap, "Column: cancelled.");
        return;
    }
    UI_NAV_COLUMN column = {.kind = DATA_SEQ_CC};
    unsigned number;
    char rest;
    if (sscanf(line, "%u %c", &number, &rest) == 1) {
        column.number = number < DATA_SEQ_CCS ? (uint16_t)number : DATA_SEQ_CCS;
    } else {
        size_t kinds = sizeof(notes_kinds) / sizeof(notes_kinds[0]);
        for (column.kind = 0; column.kind < kinds; column.kind++)
            if (column.kind != DATA_SEQ_CC && strcmp(line, notes_kinds[column.kind].name) == 0)
                break;
    }
    // the lowest lane not open
    while (column.kind == DATA_SEQ_NOTE && ui_nav_tracker_column_find(tr, column) != SIZE_MAX)
        column.lane++;
    if (column.kind == DATA_SEQ_NOTE && column.lane == DATA_SEQ_LANES)
        snprintf(msg, cap, "Column: every lane is open.");
    else if (!ui_nav_tracker_column_open(tr, column, tr->cursor_column + 1))
        snprintf(msg, cap, "Column: not one a clip holds.");
}

// close the cursor's column, a lane only when it is empty
static void helper_notes_column_close(UI_LAYER *ui_layer, UI_NAV_TRACKER *tr, char *msg,
                                      size_t cap) {
    const UI_NAV_COLUMN *column = ui_nav_tracker_cursor_column(tr);
    if (!column)
        return;
    char name[16];
    helper_notes_column_name(column, name, sizeof(name));
    if (column->kind == DATA_SEQ_NOTE &&
        ui_nav_column_events(ui_layer, tr->notes.clip, *column) > 0)
        snprintf(msg, cap, "Column: %s has notes, not closed.", name);
    else if (!ui_nav_tracker_column_close(tr, tr->cursor_column))
        snprintf(msg, cap, "Column: %s is the only one, not closed.", name);
}

// prompt for a value in the cursor's row of a controller
static void helper_notes_value(UI_LAYER *ui_layer, UI_NAV_TRACKER *tr, char *msg, size_t cap) {
    const UI_NAV_COLUMN *column = ui_nav_tracker_cursor_column(tr);
    if (!column || column->kind == DATA_SEQ_NOTE) {
        snprintf(msg, cap, "Value: only in a controller's column, c opens one.");
        return;
    }
    char label[64];
    char name[16];
    helper_notes_column_name(column, name, sizeof(name));
    snprintf(label, sizeof(label), "%s, %s", name, notes_kinds[column->kind].values);
    const DataArgSpec spec = {.label = label};
    double value;
    if (!helper_prompt_number(&spec, "Value", true, &value, msg, cap))
        return;
    DataActionResult result = ui_nav_tracker_enter_value(ui_layer, tr, (float)value);
    if (result != DATA_ACTION_OK)
        helper_action_result_msg(result, "Value", msg, cap);
}

static bool helper_notes_is_lane(void *user, size_t idx) {
    const UI_NAV_TRACKER *tr = user;
    return tr->columns[idx].kind == DATA_SEQ_NOTE;
}

static bool helper_notes_is_ctl(void *user, size_t idx) {
    return !helper_notes_is_lane(user, idx);
}

// mark in drawn up to cap of the columns shown lets through, around the cursor
// or the last one before it
static void helper_notes_columns_pick(UI_NAV_TRACKER *tr, bool (*shown)(void *, size_t),
                                      size_t cap, bool *drawn) {
    UI_WINDOWING_SOURCE source = {.count = tr->column_count, .shown = shown, .user = tr};
    size_t cursor = tr->cursor_column;
    if (!ui_windowing_is_shown(&source, cursor))
        cursor = ui_windowing_last_shown_before(&source, cursor);
    size_t items[NOTES_COLUMNS_MAX];
    UI_WINDOWING_SLICE slice = {.items = items, .capacity = cap};
    ui_windowing_fill_around_cursor(&source, cursor, &slice);
    for (size_t i = 0; i < slice.count; i++)
        drawn[items[i]] = true;
}

// how many cells fit in width, at least one
static size_t helper_notes_fit(unsigned width, unsigned cell, size_t max) {
    size_t fit = width / cell;
    return fit < 1 ? 1 : fit > max ? max : fit;
}

// choose the columns drawn in width: every controller that leaves room for a
// lane, the rest is for lanes
static void helper_notes_columns_choose(NOTES_VIEW *view, unsigned width) {
    UI_NAV_TRACKER *tr = &view->tracker;
    size_t ctls = 0;
    for (size_t i = 0; i < tr->column_count; i++)
        ctls += helper_notes_is_ctl(tr, i);
    unsigned lane_w = ctls < tr->column_count ? NOTES_CELL_W : 0;
    size_t fit = helper_notes_fit(width > lane_w ? width - lane_w : 0, NOTES_CTL_W,
                                  NOTES_COLUMNS_MAX - 1);
    if (ctls > fit)
        ctls = fit;
    unsigned ctls_w = (unsigned)ctls * NOTES_CTL_W;
    size_t lanes = helper_notes_fit(width > ctls_w ? width - ctls_w : 0, NOTES_CELL_W,
                                    NOTES_COLUMNS_MAX - ctls);

    bool drawn[UI_NAV_COLUMNS_MAX] = {0};
    helper_notes_columns_pick(tr, helper_notes_is_ctl, ctls, drawn);
    helper_notes_columns_pick(tr, helper_notes_is_lane, lanes, drawn);
    view->shown_count = 0;
    for (size_t i = 0; i < tr->column_count; i++)
        if (drawn[i])
            view->shown[view->shown_count++] = i;
}

// as many rows and columns as the terminal fits. false when the clip is gone
static bool helper_notes_layout(UI_LAYER *ui_layer, NOTES_VIEW *view) {
    unsigned term_rows, term_cols;
    helper_term_size(&term_rows, &term_cols);
    uint32_t rows = term_rows >= NOTES_OVERHEAD + 4 ? term_rows - NOTES_OVERHEAD : 4;
    if (rows > NOTES_ROWS_MAX)
        rows = NOTES_ROWS_MAX;
    UI_NAV_TRACKER *tr = &view->tracker;
    ui_nav_tracker_columns_open_used(ui_layer, tr, DATA_SEQ_KIND_BIT(DATA_SEQ_NOTE));
    if (!ui_nav_tracker_layout(ui_layer, tr, rows))
        return false;
    helper_notes_columns_choose(view, term_cols > NOTES_LABEL_W ? term_cols - NOTES_LABEL_W : 0);
    return ui_nav_tracker_cells(ui_layer, tr, view->shown, view->shown_count, notes_cells);
}

static void helper_notes_cell_text(const UI_NAV_TRACKER_CELL *cell, const UI_NAV_NOTE_WINDOW *w,
                                   char *out, size_t cap) {
    const DataSeqEvent *ev = &cell->first;
    if (!ev->id) {
        snprintf(out, cap, "  %c", cell->sounds ? '|' : '.');
        return;
    }
    char name[8];
    helper_note_name(ev->number, name, sizeof(name));
    uint32_t offset = 0;
    ui_nav_note_window_row(w, ev->start, NULL, &offset);
    int len = snprintf(out, cap, "%-4s %3d", name, (int)ev->value);
    if (offset && len >= 0 && (size_t)len < cap)
        len += snprintf(out + len, cap - (size_t)len, " +%u", offset);
    if (cell->more && len >= 0 && (size_t)len < cap)
        snprintf(out + len, cap - (size_t)len, "*");
}

static void helper_notes_ctl_cell_text(const UI_NAV_TRACKER_CELL *cell, char *out, size_t cap) {
    if (cell->first.id)
        snprintf(out, cap, "%5d%s", (int)cell->first.value, cell->more ? "*" : "");
    else
        snprintf(out, cap, "    .");
}

// "bar.beat" on a beat's first row, ".step" on the others
static void helper_notes_row_label(const UI_NAV_NOTE_FRAME *f, uint32_t tick, char *out,
                                   size_t cap) {
    UI_NAV_NOTE_POSITION at = ui_nav_note_position(f, tick);
    if (at.step == 1)
        snprintf(out, cap, "%4u.%-2u", at.bar, at.beat);
    else
        snprintf(out, cap, "    .%-2u", at.step);
}

static void helper_notes_render(UI_LAYER *ui_layer, const NOTES_VIEW *view, const char *msg) {
    const UI_NAV_TRACKER *tr = &view->tracker;
    const UI_NAV_NOTE_SESSION *s = &tr->notes;
    const UI_NAV_NOTE_FRAME *f = &s->frame;
    const DataSeqPlayhead *ph = &f->playhead;
    const UI_NAV_NOTE_WINDOW *w = &s->window;
    const char *clip_name = ui_layer_context_name_return(ui_layer, s->clip);
    const char *track_name = ui_layer_context_name_return(
        ui_layer, ui_layer_context_parent_return(ui_layer, s->clip));
    helper_frame_printf("----| Notes: %s / %s |----\n", track_name ? track_name : "?",
                        clip_name ? clip_name : "?");

    uint32_t bars = ph->length / f->bar;
    uint32_t steps = ui_nav_note_session_steps(s);
    helper_frame_printf("%u/%u, %u bar%s, %u step%s a beat | %s%s", f->bar / f->beat,
                        4 * DATA_SEQ_PPQ / f->beat, bars, bars == 1 ? "" : "s", steps,
                        steps == 1 ? "" : "s", helper_notes_state(ph->flags),
                        helper_notes_rec_state(ph->flags));
    if (ph->flags & DATA_SEQ_PLAYING) {
        char at[32];
        helper_notes_position(f, ph->tick, at, sizeof(at));
        helper_frame_printf(" %s", at);
    }
    if (s->follow)
        helper_frame_printf(", follow");
    if (f->past_end)
        helper_frame_printf(" | %zu past the end", f->past_end);
    char length[32];
    helper_notes_length_text(s->length, f->step, length, sizeof(length));
    helper_frame_printf("\nNew notes: octave %d, velocity %d, length %s", view->tracker.octave,
                        (int)s->velocity, length);
    uint32_t jump = ui_nav_note_session_jump_steps(s);
    helper_frame_printf("\n");
    if (jump)
        helper_frame_printf("jump %u step%s", jump, jump == 1 ? "" : "s");
    else
        helper_frame_printf("jump a bar");
    if (tr->enter_jumps || tr->delete_jumps)
        helper_frame_printf(", after %s%s%s", tr->enter_jumps ? "notes" : "",
                            tr->enter_jumps && tr->delete_jumps ? " and " : "",
                            tr->delete_jumps ? "deletes" : "");
    helper_frame_printf("\n%*s", NOTES_LABEL_W, "");
    char name[16];
    for (size_t c = 0; c < view->shown_count; c++) {
        const UI_NAV_COLUMN *column = &tr->columns[view->shown[c]];
        helper_notes_column_name(column, name, sizeof(name));
        helper_frame_printf("%-*s", column->kind == DATA_SEQ_NOTE ? NOTES_CELL_W : NOTES_CTL_W,
                            name);
    }
    helper_frame_printf("\n%s\n", w->first > 0 ? "    ..." : "");

    UI_NAV_TRACKER_CELL under = {0};
    for (uint32_t r = 0; r < f->rows; r++) {
        uint32_t tick = w->first + r * f->step;
        char label[16];
        helper_notes_row_label(f, tick, label, sizeof(label));
        bool bar_row = tick % f->bar == 0;
        helper_frame_printf("%c%s%s%s ", f->play_row == tick / f->step ? '>' : ' ',
                            bar_row ? "\e[1m" : "", label, bar_row ? "\e[22m" : "");
        for (size_t c = 0; c < view->shown_count; c++) {
            const UI_NAV_TRACKER_CELL *cell = &notes_cells[r * view->shown_count + c];
            bool lane = tr->columns[view->shown[c]].kind == DATA_SEQ_NOTE;
            bool cursor = r == f->cursor_row && view->shown[c] == tr->cursor_column;
            char text[32];
            if (lane)
                helper_notes_cell_text(cell, w, text, sizeof(text));
            else
                helper_notes_ctl_cell_text(cell, text, sizeof(text));
            if (cursor)
                under = *cell;
            helper_frame_printf("%s%-*s%s ", cursor ? "\e[7m" : "",
                                (lane ? NOTES_CELL_W : NOTES_CTL_W) - 1, text,
                                cursor ? "\e[27m" : "");
        }
        helper_frame_printf("\n");
    }
    bool to_end = w->first + (f->rows - 1) * f->step == f->last_row;
    helper_frame_printf("%s\n", to_end ? "    -- end --" : "    ...");

    char at[32];
    helper_notes_position(f, w->first + f->cursor_row * f->step, at, sizeof(at));
    helper_notes_column_name(&tr->columns[tr->cursor_column], name, sizeof(name));
    helper_frame_printf("\nCursor %s, %s: ", at, name);
    if (!under.first.id) {
        helper_frame_printf("empty\n");
    } else if (!f->at.id) {
        helper_frame_printf("%d%s", (int)under.first.value, under.more ? ", more follow" : "");
        if (under.first.start % f->step)
            helper_frame_printf(", %u ticks after the row", under.first.start % f->step);
        helper_frame_printf("\n");
    } else {
        const DataSeqEvent *ev = &f->at;
        helper_note_name(ev->number, name, sizeof(name));
        helper_notes_length_text(ev->length ? ev->length : 1, f->step, length,
                                 sizeof(length));
        helper_frame_printf("%s, velocity %d, length %s", name, (int)ev->value, length);
        if (ev->start % f->step)
            helper_frame_printf(", %u ticks after the row", ev->start % f->step);
        helper_frame_printf("\n");
    }
    helper_frame_printf(
        "\nq2w3er5t6y7u i9o0p note  hjkl move  J/K jump  g/G first/last  </> octave\n"
        "[/] steps a beat  ;/' jump  -/+ velocity  ,/. length  x/BS delete  f follow\n"
        "SPACE launch/stop  Tab actions  m mark  ` marks  ESC back  c/C add/close column\n"
        "\" jump after notes  : jump after deletes (BS up)  z undo  Z redo  v value\n");
    helper_frame_printf("\nMessages:\n");
    if (msg[0])
        helper_frame_printf("%s\n", msg);
}

static void helper_notes_launch_stop(UI_LAYER *ui_layer, const NOTES_VIEW *view, char *msg,
                                     size_t cap) {
    UI_NAV_ACTION action;
    if (!ui_nav_clip_toggle_action(ui_layer, view->tracker.notes.clip, &action)) {
        snprintf(msg, cap, "Launch / stop: not here.");
        return;
    }
    helper_action_result_msg(ui_nav_action_run(ui_layer, &action, NULL),
                             helper_action_label(&action.action), msg, cap);
}

// mark context, or unmark it when it is marked
static void helper_mark_toggle(UI_LAYER *ui_layer, UI_STATE *state, ContextId context,
                               char *msg, size_t cap) {
    UI_NAV_CONTEXT_INFO info;
    if (!ui_nav_context_info_get(ui_layer, context, &info))
        return;
    ContextId root = ui_layer_state_root_return(ui_layer);
    UI_TARGET_LIST *marks = ui_layer_nav_target_list_begin(state, root, UI_PURPOSE_MARKS);
    if (!marks) {
        snprintf(msg, cap, "Mark: not available.");
        return;
    }
    if (ui_layer_target_list_remove_id(marks, context) > 0) {
        snprintf(msg, cap, "%s unmarked.", info.name);
    } else {
        UI_NAV_CONTEXT_INFO dropped = {.name = NULL};
        if (ui_layer_nav_target_list_count(marks) >= ui_layer_nav_target_list_capacity(marks)) {
            ui_nav_context_info_get(ui_layer, ui_layer_nav_target_list_get(marks, 0), &dropped);
            ui_layer_nav_target_list_remove(marks, 0);
        }
        if (ui_layer_nav_target_list_add(marks, context) != UI_TARGET_LIST_ADD_SUCCESS)
            snprintf(msg, cap, "Mark: not available.");
        else if (dropped.name)
            snprintf(msg, cap, "%s marked as %zu, %s dropped.", info.name,
                     ui_layer_nav_target_list_count(marks), dropped.name);
        else
            snprintf(msg, cap, "%s marked as %zu.", info.name,
                     ui_layer_nav_target_list_count(marks));
    }
    ui_layer_nav_target_list_end(state);
}

// act on one key of the grid
static ViewNext helper_notes_key(UI_LAYER *ui_layer, UI_STATE *state, NOTES_VIEW *view,
                                 int input, char *msg, size_t cap) {
    UI_NAV_TRACKER *tr = &view->tracker;
    UI_NAV_NOTE_SESSION *s = &tr->notes;
    const char *piano = input > 0 && input < 128 ? strchr(notes_piano, input) : NULL;
    if (piano) {
        const UI_NAV_COLUMN *column = ui_nav_tracker_cursor_column(tr);
        if (!column || column->kind != DATA_SEQ_NOTE) {
            snprintf(msg, cap, "Note: only in a lane, h / l move to one.");
            return VIEW_STAY;
        }
        int pitch = (tr->octave + 1) * 12 + (int)(piano - notes_piano);
        if (pitch > 127) {
            snprintf(msg, cap, "Note: out of range, change the octave.");
            return VIEW_STAY;
        }
        DataActionResult result = ui_nav_tracker_enter(ui_layer, tr, (uint16_t)pitch);
        if (result != DATA_ACTION_OK)
            helper_action_result_msg(result, "Note", msg, cap);
        return VIEW_STAY;
    }
    DataActionResult result = DATA_ACTION_OK;
    const char *what = "";
    switch (input) {
    case '\e':
        return VIEW_CLOSE;
    case '\t':
        return VIEW_OPEN_ACTIONS;
    case '`':
        return VIEW_OPEN_MARKS;
    case 'm':
        helper_mark_toggle(ui_layer, state, s->clip, msg, cap);
        return VIEW_STAY;
    case 'h':
    case 'l':
        ui_nav_tracker_column_go(tr, (int64_t)tr->cursor_column + (input == 'h' ? -1 : 1));
        break;
    case 'j':
    case 'k':
        ui_nav_note_session_move(s, input == 'j' ? 1 : -1, 0);
        break;
    case 'J':
    case 'K':
        ui_nav_note_session_move(s, 0, input == 'J' ? 1 : -1);
        break;
    case 'g':
    case 'G':
        ui_nav_note_session_go(s, input == 'g' ? 0 : INT64_MAX);
        break;
    case '<':
    case '>':
        ui_nav_tracker_octave(tr, input == '<' ? -1 : 1);
        break;
    case '[':
    case ']':
        ui_nav_note_session_zoom(s, input == '[' ? -1 : 1);
        break;
    case ';':
    case '\'':
        ui_nav_note_session_jump(s, input == ';' ? -1 : 1);
        break;
    case 'c':
        helper_notes_column_open(tr, msg, cap);
        return VIEW_STAY;
    case 'C':
        helper_notes_column_close(ui_layer, tr, msg, cap);
        return VIEW_STAY;
    case 'v':
        helper_notes_value(ui_layer, tr, msg, cap);
        return VIEW_STAY;
    case '"':
        tr->enter_jumps = !tr->enter_jumps;
        break;
    case ':':
        tr->delete_jumps = !tr->delete_jumps;
        break;
    case '-':
    case '+':
    case '=':
        what = "Velocity";
        result = ui_nav_note_session_velocity(ui_layer, s, input == '-' ? -1 : 1);
        break;
    case ',':
    case '.':
        what = "Length";
        result = ui_nav_tracker_length(ui_layer, tr, input == '.');
        break;
    case 'x':
    case '\b':
    case 127:
        what = "Delete";
        result = ui_nav_tracker_delete(ui_layer, tr, input != 'x');
        break;
    case ' ':
        helper_notes_launch_stop(ui_layer, view, msg, cap);
        break;
    case 'f':
        s->follow = !s->follow;
        break;
    case 'z':
    case 'Z':
        helper_history_key(ui_layer, input == 'Z', msg, cap);
        return VIEW_STAY;
    }
    if (result != DATA_ACTION_OK)
        helper_action_result_msg(result, what, msg, cap);
    return VIEW_STAY;
}

// one frame of the notes grid, as helper_list_session_frame. Closing, its
// message is in msg
static ViewNext helper_notes_frame(UI_LAYER *ui_layer, UI_STATE *state, NOTES_VIEW *view,
                                   const VIEWS_SYNC *sync, char *msg, size_t msg_cap) {
    if (!helper_notes_layout(ui_layer, view)) {
        snprintf(msg, msg_cap, "Notes: the clip is gone.");
        return VIEW_CLOSE;
    }
    helper_notes_render(ui_layer, view, msg);
    int input = helper_input_wait(sync);
    if (input == INPUT_WAIT_REDRAW)
        return VIEW_STAY;
    msg[0] = '\0';
    if (input == EOF)
        return VIEW_CLOSE;
    return helper_notes_key(ui_layer, state, view, input, msg, msg_cap);
}

// dispatch to the function that knows how to collect that action's arguments.
// Returns true when that is a list: the session is set up in *session and the
// main loop drives it from then on. scope_from is where the user is - a list
// opens narrowed to it when it can be
static bool helper_action_resolve(UI_LAYER *ui_layer, UI_STATE *state,
                                  const UI_NAV_ACTION *chosen, ContextId scope_from,
                                  UI_NAV_LIST_SESSION *session, char *msg, size_t msg_cap) {
    if (!msg || msg_cap == 0)
        return false;
    msg[0] = '\0';
    if (!ui_layer || !chosen || !session)
        return false;

    const char *label = helper_action_label(&chosen->action);

    DataArgSpec specs[UI_NAV_ACTION_ARGS_MAX];
    UiNavInput input = ui_nav_action_input(ui_layer, chosen, specs);
    switch (input) {
    case UI_NAV_INPUT_NONE:
        helper_action_result_msg(ui_nav_action_run(ui_layer, chosen, NULL), label,
                                 msg, msg_cap);
        return false;
    case UI_NAV_INPUT_STEPS:
        helper_action_do_adjust_value(ui_layer, chosen, &specs[0], label, msg,
                                      msg_cap);
        return false;
    case UI_NAV_INPUT_NUMBER:
        helper_action_do_number(ui_layer, chosen, &specs[0], label, msg, msg_cap);
        return false;
    case UI_NAV_INPUT_TEXT:
        printf("\n-- %s --\n", label);
        helper_action_do_text(ui_layer, chosen, &specs[0], label, msg, msg_cap);
        return false;
    case UI_NAV_INPUT_LIST_CHOICE:
    case UI_NAV_INPUT_LIST_CONNECT:
        ui_nav_list_session_start(ui_layer, state, UI_PURPOSE_LIST, session, chosen, input,
                                  specs, scope_from);
        return true;
    case UI_NAV_INPUT_MISCONFIGURED:
        snprintf(msg, msg_cap, "%s: misconfigured.", label);
        return false;
    case UI_NAV_INPUT_UNSUPPORTED:
        break;
    }
    snprintf(msg, msg_cap, "%s: unsupported arguments.", label);
    return false;
}

// bytes of text that fit in cols columns, whole UTF-8 characters only
static int helper_text_fit(const char *text, int cols) {
    int bytes = 0;
    for (int n = 0; text[bytes] && n < cols; n++) {
        bytes++;
        while (((unsigned char)text[bytes] & 0xC0) == 0x80)
            bytes++;
    }
    return bytes;
}

// the shown list a row per action, its tooltip cut to the terminal's width,
// then the lists a digit shows
static void helper_action_view_render(UI_LAYER *ui_layer, const ACTION_VIEW *view,
                                      const char *msg) {
    const ACTION_LIST *list = &view->lists[view->shown];
    UI_NAV_CONTEXT_INFO info;
    if (ui_nav_context_info_get(ui_layer, list->context, &info))
        helper_frame_printf("----| Actions: %s |----\n\n", info.name);
    else
        helper_frame_printf("----| Actions |----\n\n");
    if (list->count == 0)
        helper_frame_printf("(no actions)\n");

    char names[UI_NAV_CONTEXT_ACTIONS_MAX][64];
    int name_w = 0;
    for (size_t i = 0; i < list->count; i++) {
        const DataAction *action = &list->actions[i].action;
        snprintf(names[i], sizeof(names[i]), "%s%s%s%s", helper_action_label(action),
                 action->style == DATA_ACTION_STYLE_DANGEROUS ? " !" : "",
                 action->active ? " (on)" : "", action->enabled ? "" : " (disabled)");
        int len = (int)strlen(names[i]);
        if (len > name_w)
            name_w = len;
    }
    unsigned term_rows, term_cols;
    helper_term_size(&term_rows, &term_cols);
    // "  c  " before the name, two spaces after it, the last column left free
    int tip_cols = (int)term_cols - name_w - 8;
    for (size_t i = 0; i < list->count; i++) {
        const DataAction *action = &list->actions[i].action;
        const char *tip = action->tooltip ? action->tooltip : "";
        helper_frame_printf("%s  %c  %-*s  %.*s%s\n", action->enabled ? "" : "\e[2m", list->keys[i],
                            name_w, names[i], tip_cols > 0 ? helper_text_fit(tip, tip_cols) : 0,
                            tip, action->enabled ? "" : "\e[22m");
    }

    helper_frame_printf("\n");
    for (size_t d = 0; d < ACTION_LISTS_COUNT; d++) {
        if (!helper_action_view_can_show(view, d) ||
            !ui_nav_context_info_get(ui_layer, view->lists[d].context, &info))
            continue;
        bool shown = d == view->shown;
        helper_frame_printf("%s%zu %s%s   ", shown ? "\e[7m" : "", d, info.name,
                            shown ? "\e[27m" : "");
    }
    helper_frame_printf(
        "\n\nPick an action with its letter, another list with 0-9, Tab or ESC back\n");
    helper_frame_printf("\nMessages:\n");
    if (msg[0])
        helper_frame_printf("%s\n", msg);
}

// one frame of the action view, as helper_list_session_frame, over the lists
// helper_view_focus gives for the view below it
static ViewNext helper_action_view_frame(UI_LAYER *ui_layer, UI_STATE *state,
                                         ACTION_VIEW *view, ContextId focus, ContextId path_end,
                                         UI_NAV_LIST_SESSION *session, const VIEWS_SYNC *sync,
                                         char *msg, size_t msg_cap) {
    helper_action_lists_gather(ui_layer, focus, path_end, view->lists);
    if (!helper_action_view_can_show(view, view->shown))
        view->shown = 0;
    helper_action_view_render(ui_layer, view, msg);

    int input = helper_input_wait(sync);
    if (input == INPUT_WAIT_REDRAW)
        return VIEW_STAY;
    msg[0] = '\0';
    if (input == EOF || input == '\e' || input == '\t')
        return VIEW_CLOSE;
    if (input >= '0' && input <= '9') {
        if (helper_action_view_can_show(view, (size_t)(input - '0')))
            view->shown = (size_t)(input - '0');
        return VIEW_STAY;
    }
    const ACTION_LIST *list = &view->lists[view->shown];
    for (size_t i = 0; i < list->count; i++) {
        if (list->keys[i] != input)
            continue;
        const UI_NAV_ACTION *chosen = &list->actions[i];
        if (!chosen->action.enabled) {
            snprintf(msg, msg_cap, "%s: disabled.", helper_action_label(&chosen->action));
            return VIEW_STAY;
        }
        ContextId scope_from = ui_layer_context_valid(ui_layer, focus) ? focus : path_end;
        return helper_action_resolve(ui_layer, state, chosen, scope_from, session, msg, msg_cap)
                   ? VIEW_TO_LIST
                   : VIEW_CLOSE;
    }
    return VIEW_STAY;
}

// context's parents below the root, outermost first: "Sequencer / Track_1"
static void helper_context_path(UI_LAYER *ui_layer, ContextId context, char *out, size_t cap) {
    ContextId root = ui_layer_state_root_return(ui_layer);
    ContextId chain[16];
    size_t n = 0;
    for (ContextId p = ui_layer_context_parent_return(ui_layer, context);
         n < 16 && p != root && ui_layer_context_valid(ui_layer, p);
         p = ui_layer_context_parent_return(ui_layer, p))
        chain[n++] = p;
    out[0] = '\0';
    size_t len = 0;
    while (n-- > 0) {
        UI_NAV_CONTEXT_INFO info;
        if (!ui_nav_context_info_get(ui_layer, chain[n], &info))
            continue;
        int w = snprintf(out + len, cap - len, "%s%s", len ? " / " : "", info.name);
        if (w < 0 || (size_t)w >= cap - len)
            break;
        len += (size_t)w;
    }
}

// a row per mark, the one you are in highlighted, its path cut to the terminal's width
static void helper_marks_view_render(UI_LAYER *ui_layer, const ContextId *marks, size_t count,
                                     ContextId here, const char *msg) {
    helper_frame_printf("----| Marks |----\n\n");
    if (count == 0)
        helper_frame_printf("(no marks)\n");

    const char *names[MARKS_MAX];
    int name_w = 0;
    for (size_t i = 0; i < count; i++) {
        UI_NAV_CONTEXT_INFO info;
        names[i] = ui_nav_context_info_get(ui_layer, marks[i], &info) ? info.name : "?";
        int len = (int)strlen(names[i]);
        if (len > name_w)
            name_w = len;
    }
    unsigned term_rows, term_cols;
    helper_term_size(&term_rows, &term_cols);
    // "n  " before the name, two spaces after it, the last column left free
    int path_cols = (int)term_cols - name_w - 6;
    for (size_t i = 0; i < count; i++) {
        char path[256];
        helper_context_path(ui_layer, marks[i], path, sizeof(path));
        bool at = marks[i] == here;
        helper_frame_printf("%s%zu  %-*s%s  %.*s\n", at ? "\e[7m" : "", i + 1, name_w, names[i],
                            at ? "\e[27m" : "",
                            path_cols > 0 ? helper_text_fit(path, path_cols) : 0, path);
    }
    helper_frame_printf(
        "\nJump to a mark with 1-9, m marks or unmarks where you are, ` or ESC back\n");
    helper_frame_printf("\nMessages:\n");
    if (msg[0])
        helper_frame_printf("%s\n", msg);
}

// one frame of the marks view, as helper_list_session_frame. here is where the
// view below it is
static ViewNext helper_marks_view_frame(UI_LAYER *ui_layer, UI_STATE *state, ContextId here,
                                        const VIEWS_SYNC *sync, char *msg, size_t msg_cap) {
    ContextId root = ui_layer_state_root_return(ui_layer);
    ContextId marks[MARKS_MAX];
    size_t count = 0;
    UI_TARGET_LIST *list = ui_layer_nav_target_list_begin(state, root, UI_PURPOSE_MARKS);
    if (list) {
        for (; count < MARKS_MAX && count < ui_layer_nav_target_list_count(list); count++)
            marks[count] = ui_layer_nav_target_list_get(list, count);
        ui_layer_nav_target_list_end(state);
    }
    helper_marks_view_render(ui_layer, marks, count, here, msg);

    int input = helper_input_wait(sync);
    if (input == INPUT_WAIT_REDRAW)
        return VIEW_STAY;
    msg[0] = '\0';
    if (input == EOF || input == '\e' || input == '`')
        return VIEW_CLOSE;
    if (input == 'm')
        helper_mark_toggle(ui_layer, state, here, msg, msg_cap);
    else if (input >= '1' && input <= '9' && (size_t)(input - '1') < count &&
             ui_nav_purpose_context_set(ui_layer, state, root, UI_PURPOSE_CURRENT,
                                        marks[input - '1']))
        return VIEW_TO_MAIN;
    return VIEW_STAY;
}

static void helper_program_destroy(UI_LAYER* ui_layer, UI_STATE** states, size_t states_capacity){
    ui_layer_destroy(ui_layer, states, states_capacity);

    printf("\nCleaned everything, closing the app\n");
    disableRawMode();
}

// the lists the action view shows over a view: focus first, then root on
// down to path_end. false for a view with none
static bool helper_view_focus(UI_LAYER *ui_layer, size_t mode, UI_STATE *state,
                              ContextId id_root, const NOTES_VIEW *notes, ContextId *focus,
                              ContextId *path_end) {
    switch (mode) {
    case UI_MODE_STANDARD:
        *path_end = ui_nav_purpose_context(state, id_root, UI_PURPOSE_CURRENT);
        *focus = ui_nav_purpose_context(state, *path_end, UI_PURPOSE_HOVERED);
        return true;
    case UI_MODE_NOTES:
        *focus = notes->tracker.notes.clip;
        *path_end = ui_layer_context_parent_return(ui_layer, *focus);
        return ui_layer_context_valid(ui_layer, *focus);
    }
    return false;
}

static void helper_view_close_top(UI_LAYER *ui_layer, UI_STATE *state, MODE_STACK *modes,
                                  NOTES_VIEW *notes, UI_NAV_LIST_SESSION *session) {
    if (helper_mode_top(modes) == UI_MODE_NOTES)
        helper_notes_close(ui_layer, state, notes);
    else if (helper_mode_top(modes) == UI_MODE_LIST)
        ui_nav_list_session_end(ui_layer, state, UI_PURPOSE_LIST, session);
    helper_mode_pop(modes);
}

// do what the top view's frame asked
static void helper_view_next(UI_LAYER *ui_layer, UI_STATE *state, MODE_STACK *modes,
                             ViewNext next, NOTES_VIEW *notes, UI_NAV_LIST_SESSION *session,
                             ACTION_VIEW *actions) {
    switch (next) {
    case VIEW_STAY:
        break;
    case VIEW_CLOSE:
        helper_view_close_top(ui_layer, state, modes, notes, session);
        break;
    case VIEW_TO_MAIN:
        while (modes->depth > 1)
            helper_view_close_top(ui_layer, state, modes, notes, session);
        break;
    case VIEW_OPEN_NOTES:
        helper_mode_push(modes, UI_MODE_NOTES);
        break;
    case VIEW_OPEN_ACTIONS:
        actions->shown = 0;
        helper_mode_push(modes, UI_MODE_ACTION);
        break;
    case VIEW_TO_LIST:
        helper_mode_pop(modes);
        helper_mode_push(modes, UI_MODE_LIST);
        break;
    case VIEW_OPEN_MARKS:
        helper_mode_push(modes, UI_MODE_MARKS);
        break;
    }
}

int main() {
    enableRawMode();
    // unbuffered, so a key poll() reports is not already sitting in stdio's
    // buffer - and a key in that buffer is never missed by poll()
    setvbuf(stdin, NULL, _IONBF, 0);
    UI_LAYER* ui_layer = ui_layer_init();

    if (!ui_layer) {
        printf("\nCould not start the ui_layer\n");
        exit(1);
    }

    // create the various states
    // this state will always stay on the root context
    UI_STATE* state_root = ui_layer_state_init(ui_layer);
    ContextId id_root = ui_layer_state_root_return(ui_layer);

    // main ui state, for general program navigation
    UI_STATE* state_main = ui_layer_state_init(ui_layer);
    // which idx in the state_main_context_current children array is the UI_PURPOSE_HOVERED
    // this will be set to an actual value later - idx 0 can be hidden.
    size_t state_main_hovered_idx = 0;

    // this array will contain all of the states
    UI_STATE* states_all[STATES_COUNT] = {state_main, state_root};

    // state_main's current context, saved under id_root + UI_PURPOSE_CURRENT
    UI_TARGET_LIST* current_list = NULL;
    if (ui_layer_state_entry_set(state_main, id_root, UI_PURPOSE_CURRENT, 1))
        current_list = ui_layer_nav_target_list_begin(state_main, id_root,
                                                      UI_PURPOSE_CURRENT);
    if (!current_list) {
        printf("\nCould not create the current context entry\n");
        helper_program_destroy(ui_layer, states_all, STATES_COUNT);
        return 1;
    }
    // removals arrive children first, so a removed current climbs to its
    // closest surviving ancestor
    ui_layer_target_list_set_stale_policy(
        current_list, (UiStalePolicy){.mode = UI_STALE_TO_SOURCE});
    ui_layer_nav_target_list_add(current_list, id_root);
    ui_layer_nav_target_list_end(state_main);
    ui_layer_state_entry_set(state_main, id_root, UI_PURPOSE_MARKS, MARKS_MAX);

    MODE_STACK modes = {.modes = {UI_MODE_STANDARD}, .depth = 1};
    ACTION_VIEW action_view = {0};
    // result of the last resolved action, shown once at the top of the frame
    char action_status_msg[128] = {0};
    // the list browsed in UI_MODE_LIST
    UI_NAV_LIST_SESSION list_session = {0};
    // the grid shown in UI_MODE_NOTES
    NOTES_VIEW notes_view = {0};
    // what the input wait keeps up to date while no key is pressed
    const VIEWS_SYNC views_sync = {ui_layer, states_all, STATES_COUNT,
                                   ui_layer_wake_fd(ui_layer, INPUT_WAIT_TICK_MS),
                                   &notes_view, &modes};

    while (1) {
        helper_frame_begin();

        // update the ui_layer - it updates the data underneath
        ui_layer_update_cycle(ui_layer);

        // let each view react to contexts that appeared / were removed
        helper_views_reconcile(&views_sync);

        ContextId state_main_context_current =
            ui_nav_purpose_context(state_main, id_root, UI_PURPOSE_CURRENT);
        // if the state_main_context_current does not have any children
        // the state_main_context_current will be its parent
        if(ui_layer_context_children_count(ui_layer, state_main_context_current) == 0){
            ContextId curr_parent = ui_layer_context_parent_return(ui_layer, state_main_context_current);
            // if the state_main_context_current is not valid or does not have a
            // parent it will jump to the root
            if (!ui_layer_context_valid(ui_layer, curr_parent)) {
                curr_parent = id_root;
            }
            state_main_context_current = curr_parent;
            ui_nav_purpose_context_set(ui_layer, state_main, id_root, UI_PURPOSE_CURRENT, state_main_context_current);
        }

        state_main_hovered_idx = ui_nav_purpose_context_ensure_visible(
            ui_layer, state_main, state_main_context_current, UI_PURPOSE_HOVERED,
            (UiStalePolicy){.mode = UI_STALE_PREV_SIBLING});

        helper_frame_printf("\e[22m");
        // a view other than the main one owns the whole frame; it runs after
        // the update cycle above, so it always draws the data as it is now
        size_t mode = helper_mode_top(&modes);
        if (mode != UI_MODE_STANDARD) {
            ViewNext next = VIEW_CLOSE;
            if (mode == UI_MODE_NOTES) {
                next = helper_notes_frame(ui_layer, state_main, &notes_view, &views_sync,
                                          action_status_msg, sizeof(action_status_msg));
            } else if (mode == UI_MODE_LIST) {
                next = helper_list_session_frame(ui_layer, &list_session, &views_sync,
                                                 action_status_msg, sizeof(action_status_msg));
            } else if (mode == UI_MODE_ACTION) {
                ContextId focus, path_end;
                if (helper_view_focus(ui_layer, modes.modes[modes.depth - 2], state_main,
                                      id_root, &notes_view, &focus, &path_end))
                    next = helper_action_view_frame(
                        ui_layer, state_main, &action_view, focus, path_end, &list_session,
                        &views_sync, action_status_msg, sizeof(action_status_msg));
            } else if (mode == UI_MODE_MARKS) {
                ContextId here = modes.modes[modes.depth - 2] == UI_MODE_NOTES
                                     ? notes_view.tracker.notes.clip
                                     : state_main_context_current;
                next = helper_marks_view_frame(ui_layer, state_main, here, &views_sync,
                                               action_status_msg, sizeof(action_status_msg));
            }
            helper_view_next(ui_layer, state_main, &modes, next, &notes_view, &list_session,
                             &action_view);
            continue;
        }
        ContextId state_current_context_hovered = ui_nav_purpose_context(
            state_main, state_main_context_current, UI_PURPOSE_HOVERED);

        UI_NAV_CONTEXT_INFO state_main_current_info;
        if (ui_nav_context_info_get(ui_layer, state_main_context_current,
                                    &state_main_current_info)) {
            helper_frame_printf("----| %s |----\n\n", state_main_current_info.name);

            // the window of children that fits on screen around the hovered
            // one. The builder owns the hidden/limit geometry, so all that is
            // left here is drawing rows
            UI_NAV_CHILDREN children;
            UI_WINDOWING_SOURCE source = ui_nav_children_source(
                ui_layer, state_main_context_current, &children);
            size_t slice_items[VIEW_ROWS];
            UI_WINDOWING_SLICE slice = {.items = slice_items, .capacity = VIEW_ROWS};
            ui_windowing_fill_around_cursor(&source, state_main_hovered_idx, &slice);
            // store all the row ContextIds so the ui_layer_state_reconcile
            // checks these for any changes, not only the
            // state_main_context_current, root and others
            ui_nav_shown_store(ui_layer, state_main, id_root, UI_PURPOSE_SHOWN,
                               state_main_context_current, &slice);

            if (slice.more_before)
                helper_frame_printf("-...-\n");
            for (size_t row = 0; row < slice.count; row++) {
                ContextId child = ui_layer_context_child_at(
                    ui_layer, state_main_context_current, slice.items[row]);
                UI_NAV_CONTEXT_INFO child_info;
                if (!ui_nav_context_info_get(ui_layer, child, &child_info))
                    continue;
                if (row == slice.cursor_slot)
                    helper_frame_printf(">%s", child_info.name);
                else
                    helper_frame_printf("%s", child_info.name);
                if (child_info.latency > 0)
                    helper_frame_printf(" (latency %u)", child_info.latency);
                child_info.value ? helper_frame_printf(" --- %s\n", child_info.value)
                                 : helper_frame_printf("\n");
            }
            if (slice.more_after)
                helper_frame_printf("-...-\n");
        }

        // system messages
        helper_frame_printf("\nNavigate with h,j,k,l.\nChange param values with -/+.\n"
                            "Open actions with Tab. Edit a clip's notes with e\n"
                            "Mark where you are with m, see the marks with `\n"
                            "Undo with z, redo with Z\n");
        helper_frame_printf("\nMessages:\n");
        if (action_status_msg[0])
            helper_frame_printf("%s\n", action_status_msg);

        // get user inputs - or draw again when the data changed what is shown
        int input = helper_input_wait(&views_sync);
        if (input == INPUT_WAIT_REDRAW)
            continue;
        // stdin ended (closed pipe, end of a redirected file) - quit like q
        if (input == EOF)
            break;
        unsigned int exit = 0;

        if (input == '\e') {
            action_status_msg[0] = '\0';
        } else {
            switch (input) {
            case '\t':
                helper_view_next(ui_layer, state_main, &modes, VIEW_OPEN_ACTIONS, &notes_view,
                                 &list_session, &action_view);
                break;
            case '`':
                helper_view_next(ui_layer, state_main, &modes, VIEW_OPEN_MARKS, &notes_view,
                                 &list_session, &action_view);
                break;
            case 'm':
                helper_mark_toggle(ui_layer, state_main, state_main_context_current,
                                   action_status_msg, sizeof(action_status_msg));
                break;
            case '-':
                helper_action_do_adjust_value_direct(
                    ui_layer, state_current_context_hovered, -1,
                    action_status_msg, sizeof(action_status_msg));
                break;
            case '+':
                helper_action_do_adjust_value_direct(
                    ui_layer, state_current_context_hovered, 1,
                    action_status_msg, sizeof(action_status_msg));
                break;

            case 'j':
                state_main_hovered_idx = ui_nav_purpose_step(
                    ui_layer, state_main, state_main_context_current,
                    UI_PURPOSE_HOVERED, state_main_hovered_idx, 1, true, true);
                break;
            case 'k':
                state_main_hovered_idx = ui_nav_purpose_step(
                    ui_layer, state_main, state_main_context_current,
                    UI_PURPOSE_HOVERED, state_main_hovered_idx, 1, false, true);
                break;
            case 'l':
                ui_nav_context_enter(ui_layer, state_main, id_root,
                                     UI_PURPOSE_CURRENT, UI_PURPOSE_HOVERED);
                break;
            case 'h':
                ui_nav_context_exit(ui_layer, state_main, id_root,
                                    UI_PURPOSE_CURRENT);
                break;
            case 'e': {
                // the hovered clip, else the one the cursor is in
                ContextId clip = state_current_context_hovered;
                DataSeqPlayhead playhead;
                if (!ui_layer_context_playhead(ui_layer, clip, &playhead))
                    clip = state_main_context_current;
                if (helper_notes_open(ui_layer, state_main, &notes_view, clip)) {
                    helper_view_next(ui_layer, state_main, &modes, VIEW_OPEN_NOTES, &notes_view,
                                     &list_session, &action_view);
                    action_status_msg[0] = '\0';
                } else
                    snprintf(action_status_msg, sizeof(action_status_msg),
                             "Notes: hover a clip or go into one.");
                break;
            }
            case 'z':
            case 'Z':
                helper_history_key(ui_layer, input == 'Z', action_status_msg,
                                   sizeof(action_status_msg));
                break;
            case 'q':
                exit = 1;
                break;
            }
        }

        if (exit == 1)
            break;
    }

    helper_program_destroy(ui_layer, states_all, STATES_COUNT);

    return 0;
}
