#include "ui_nav.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

// NULL when context is not valid or has no name
static const char *ui_nav_valid_context_name(UI_LAYER *ui_layer, ContextId context){
    if (!ui_layer_context_valid(ui_layer, context))
        return NULL;
    return ui_layer_context_name_return(ui_layer, context);
}

bool ui_nav_context_info_get(UI_LAYER *ui_layer, ContextId context, UI_NAV_CONTEXT_INFO *info)
{
    if (!ui_layer)
        return false;

    if (!info)
        return false;

    const char *cx_name = ui_nav_valid_context_name(ui_layer, context);
    if (!cx_name)
        return false;

    info->name = cx_name;
    info->child_count = ui_layer_context_children_count(ui_layer, context);
    info->value = ui_layer_context_value_as_string(ui_layer, context);
    info->is_hidden = ui_layer_context_is_hidden(ui_layer, context);
    info->latency = ui_layer_context_latency(ui_layer, context);

    return true;
}

bool ui_nav_child_visible_at(UI_LAYER *ui_layer, ContextId parent, size_t idx,
                             ContextId *out_child){
    ContextId child = ui_layer_context_child_at(ui_layer, parent, idx);
    if(!ui_nav_valid_context_name(ui_layer, child))
        return false;
    if(ui_layer_context_is_hidden(ui_layer, child))
        return false;
    if(out_child)
        *out_child = child;
    return true;
}

static bool ui_nav_child_shown(void *user, size_t idx){
    UI_NAV_CHILDREN *children = user;
    return ui_nav_child_visible_at(children->ui_layer, children->parent, idx, NULL);
}

UI_WINDOWING_SOURCE ui_nav_children_source(UI_LAYER *ui_layer, ContextId parent,
                                           UI_NAV_CHILDREN *children){
    children->ui_layer = ui_layer;
    children->parent = parent;
    return (UI_WINDOWING_SOURCE){ui_layer_context_children_count(ui_layer, parent),
                                 ui_nav_child_shown, children};
}

ContextId ui_nav_purpose_context(UI_STATE *state, ContextId source, UiPurpose purpose){
    UI_TARGET_LIST *targets = ui_layer_nav_target_list_begin(state, source, purpose);
    if(!targets)
        return CONTEXT_ID_INVALID;
    ContextId context = ui_layer_nav_target_list_get(targets, 0);
    ui_layer_nav_target_list_end(state);
    return context;
}

bool ui_nav_purpose_context_set(UI_LAYER *ui_layer, UI_STATE *state, ContextId source,
                                UiPurpose purpose, ContextId context){
    if(!ui_layer_context_valid(ui_layer, context))
        return false;
    UI_TARGET_LIST *targets = ui_layer_nav_target_list_begin(state, source, purpose);
    if(!targets)
        return false;
    ui_layer_nav_target_list_clear(targets);
    bool added = ui_layer_nav_target_list_add(targets, context) == UI_TARGET_LIST_ADD_SUCCESS;
    ui_layer_nav_target_list_end(state);
    return added;
}

size_t ui_nav_purpose_context_ensure_visible(UI_LAYER *ui_layer, UI_STATE *state,
                                             ContextId parent, UiPurpose purpose,
                                             UiStalePolicy stale_policy){
    size_t child_count = ui_layer_context_children_count(ui_layer, parent);
    if(child_count == 0 || !ui_nav_valid_context_name(ui_layer, parent))
        return child_count;

    UI_TARGET_LIST *targets = ui_layer_nav_target_list_begin(state, parent, purpose);
    // begin does not borrow when it finds nothing, so entry_set is safe here
    if(!targets && ui_layer_state_entry_set(state, parent, purpose, 1)){
        targets = ui_layer_nav_target_list_begin(state, parent, purpose);
        ui_layer_target_list_set_stale_policy(targets, stale_policy);
    }
    if(!targets)
        return child_count;
    ContextId saved = ui_layer_nav_target_list_get(targets, 0);
    ui_layer_nav_target_list_end(state);

    // child_count when saved is not a child of parent (anymore)
    size_t saved_idx = child_count;
    for(size_t i = 0; i < child_count; i++){
        if(ui_layer_context_child_at(ui_layer, parent, i) == saved){
            saved_idx = i;
            break;
        }
    }

    UI_NAV_CHILDREN children;
    UI_WINDOWING_SOURCE source = ui_nav_children_source(ui_layer, parent, &children);
    size_t visible_idx = ui_windowing_nearest_shown(&source, saved_idx);
    if(visible_idx < child_count && visible_idx != saved_idx)
        ui_nav_purpose_context_set(ui_layer, state, parent, purpose,
                                   ui_layer_context_child_at(ui_layer, parent, visible_idx));
    return visible_idx;
}

size_t ui_nav_purpose_step(UI_LAYER *ui_layer, UI_STATE *state, ContextId parent,
                           UiPurpose purpose, size_t from_idx, size_t steps, bool forward,
                           bool wrap){
    if(!ui_nav_valid_context_name(ui_layer, parent))
        return from_idx;

    UI_NAV_CHILDREN children;
    UI_WINDOWING_SOURCE source = ui_nav_children_source(ui_layer, parent, &children);
    size_t to_idx = ui_windowing_step(&source, from_idx, steps, forward, wrap);
    if(to_idx >= source.count)
        return from_idx;
    if(!ui_nav_purpose_context_set(ui_layer, state, parent, purpose,
                                   ui_layer_context_child_at(ui_layer, parent, to_idx)))
        return from_idx;
    return to_idx;
}

bool ui_nav_context_enter(UI_LAYER *ui_layer, UI_STATE *state, ContextId current_source,
                          UiPurpose current_purpose, UiPurpose hovered_purpose){
    ContextId current = ui_nav_purpose_context(state, current_source, current_purpose);
    ContextId hovered = ui_nav_purpose_context(state, current, hovered_purpose);
    if(ui_layer_context_children_count(ui_layer, hovered) == 0)
        return false;
    return ui_nav_purpose_context_set(ui_layer, state, current_source, current_purpose, hovered);
}

bool ui_nav_context_exit(UI_LAYER *ui_layer, UI_STATE *state, ContextId current_source,
                         UiPurpose current_purpose){
    ContextId current = ui_nav_purpose_context(state, current_source, current_purpose);
    return ui_nav_purpose_context_set(ui_layer, state, current_source, current_purpose,
                                      ui_layer_context_parent_return(ui_layer, current));
}

bool ui_nav_shown_store(UI_LAYER *ui_layer, UI_STATE *state, ContextId source,
                        UiPurpose purpose, ContextId parent,
                        const UI_WINDOWING_SLICE *slice){
    if(!slice)
        return false;
    // a target list holds at least one
    size_t capacity = slice->capacity > 0 ? slice->capacity : 1;
    if(!ui_layer_state_entry_set(state, source, purpose, capacity))
        return false;
    UI_TARGET_LIST *targets = ui_layer_nav_target_list_begin(state, source, purpose);
    if(!targets)
        return false;

    ui_layer_nav_target_list_clear(targets);
    bool stored = ui_layer_nav_target_list_capacity(targets) == capacity ||
                  ui_layer_nav_target_list_resize(targets, capacity);
    for(size_t row = 0; row < slice->count; row++){
        ContextId child = ui_layer_context_child_at(ui_layer, parent, slice->items[row]);
        if(ui_layer_nav_target_list_add(targets, child) != UI_TARGET_LIST_ADD_SUCCESS)
            stored = false;
    }
    ui_layer_nav_target_list_end(state);
    return stored;
}

bool ui_nav_memo_recall(UI_STATE *state, ContextId context, UiPurpose purpose, uint64_t key,
                        void *out, size_t size){
    if(!out || size == 0 ||
       ui_layer_state_memo_get(state, context, purpose, key, NULL, 0) != size)
        return false;
    ui_layer_state_memo_get(state, context, purpose, key, out, size);
    return true;
}

size_t ui_nav_actions_gather(UI_LAYER *ui_layer, ContextId context, UI_NAV_ACTION *out,
                             size_t capacity){
    if(!out || !ui_layer_context_valid(ui_layer, context))
        return 0;
    DataAction actions[UI_NAV_CONTEXT_ACTIONS_MAX];
    size_t count = ui_layer_context_actions(
        ui_layer, context, actions,
        capacity < UI_NAV_CONTEXT_ACTIONS_MAX ? capacity : UI_NAV_CONTEXT_ACTIONS_MAX);
    for(size_t i = 0; i < count; i++)
        out[i] = (UI_NAV_ACTION){context, actions[i]};
    return count;
}

bool ui_nav_context_action_find(UI_LAYER *ui_layer, ContextId context,
                                DataActionType type, UI_NAV_ACTION *out){
    if(!out)
        return false;
    UI_NAV_ACTION actions[UI_NAV_CONTEXT_ACTIONS_MAX];
    size_t count = ui_nav_actions_gather(ui_layer, context, actions, UI_NAV_CONTEXT_ACTIONS_MAX);
    for(size_t i = 0; i < count; i++){
        if(actions[i].action.type == type){
            *out = actions[i];
            return true;
        }
    }
    return false;
}

UiNavInput ui_nav_action_input(UI_LAYER *ui_layer, const UI_NAV_ACTION *action,
                               DataArgSpec specs[UI_NAV_ACTION_ARGS_MAX]){
    if(!action || !specs)
        return UI_NAV_INPUT_UNSUPPORTED;
    DataActionType type = action->action.type;
    size_t arg_count = ui_layer_context_action_args(ui_layer, action->context, type,
                                                    action->action.id, specs,
                                                    UI_NAV_ACTION_ARGS_MAX);
    if(type == DATA_ACTION_CONNECT)
        return arg_count < 2 ? UI_NAV_INPUT_MISCONFIGURED : UI_NAV_INPUT_LIST_CONNECT;
    if(type == DATA_ACTION_ADJUST_VALUE)
        return arg_count < 1 ? UI_NAV_INPUT_MISCONFIGURED : UI_NAV_INPUT_STEPS;
    if(type == DATA_ACTION_SET_VALUE)
        return arg_count < 1 ? UI_NAV_INPUT_MISCONFIGURED : UI_NAV_INPUT_NUMBER;
    if(arg_count == 0)
        return UI_NAV_INPUT_NONE;
    if(arg_count == 1 && (specs[0].kind == DATA_ARG_PATH || specs[0].kind == DATA_ARG_STRING))
        return UI_NAV_INPUT_TEXT;
    if(arg_count == 1 && specs[0].kind == DATA_ARG_CHOICE)
        return UI_NAV_INPUT_LIST_CHOICE;
    if(arg_count == 1 && specs[0].kind == DATA_ARG_NUMBER)
        return UI_NAV_INPUT_NUMBER;
    return UI_NAV_INPUT_UNSUPPORTED;
}

// req carries the input, the action's type and id are filled here
static DataActionResult ui_nav_action_req_run(UI_LAYER *ui_layer, const UI_NAV_ACTION *action,
                                              DataActionReq *req, ContextId *out_new){
    if(!action){
        if(out_new)
            *out_new = CONTEXT_ID_INVALID;
        return DATA_ACTION_ERR_INVALID;
    }
    req->type = action->action.type;
    req->id = action->action.id;
    return ui_layer_context_action_do(ui_layer, action->context, req, out_new);
}

DataActionResult ui_nav_action_run(UI_LAYER *ui_layer, const UI_NAV_ACTION *action,
                                   ContextId *out_new){
    DataActionReq req = {0};
    return ui_nav_action_req_run(ui_layer, action, &req, out_new);
}

DataActionResult ui_nav_action_run_adjust(UI_LAYER *ui_layer, const UI_NAV_ACTION *action,
                                          int steps, ContextId *out_new){
    DataActionReq req = {.adjust_value.step = steps};
    return ui_nav_action_req_run(ui_layer, action, &req, out_new);
}

DataActionResult ui_nav_action_run_number(UI_LAYER *ui_layer, const UI_NAV_ACTION *action,
                                          double value, ContextId *out_new){
    DataActionReq req = {0};
    if(action && action->action.type == DATA_ACTION_SET_VALUE)
        req.set_value.value = value;
    else
        req.notes.amount = value;
    return ui_nav_action_req_run(ui_layer, action, &req, out_new);
}

DataActionResult ui_nav_action_run_text(UI_LAYER *ui_layer, const UI_NAV_ACTION *action,
                                        const char *text, ContextId *out_new){
    DataActionReq req = {0};
    if(action && action->action.type == DATA_ACTION_SAVE)
        req.save.name = text;
    else if(action && action->action.type == DATA_ACTION_RENAME)
        req.rename.name = text;
    else
        req.add_file_path.path = text;
    return ui_nav_action_req_run(ui_layer, action, &req, out_new);
}

DataActionResult ui_nav_history_run(UI_LAYER *ui_layer, bool redo, char *label,
                                    size_t label_cap){
    if(label && label_cap)
        label[0] = '\0';
    UI_NAV_ACTION action;
    if(!ui_nav_context_action_find(ui_layer, ui_layer_state_root_return(ui_layer),
                                   redo ? DATA_ACTION_REDO : DATA_ACTION_UNDO, &action))
        return DATA_ACTION_ERR_NOT_ALLOWED;
    // its text changes once the history moves
    if(label)
        snprintf(label, label_cap, "%s", action.action.label ? action.action.label : "");
    if(!action.action.enabled)
        return DATA_ACTION_ERR_NOT_ALLOWED;
    return ui_nav_action_run(ui_layer, &action, NULL);
}

bool ui_nav_list_row_at(const UI_NAV_LIST_ROWS *rows, size_t idx, DataChoice *out_row){
    return ui_layer_context_list_at(rows->ui_layer, rows->context, rows->list, rows->partial,
                                    rows->branch, idx, out_row);
}

size_t ui_nav_list_count(const UI_NAV_LIST_ROWS *rows){
    size_t count = ui_layer_context_list_count(rows->ui_layer, rows->context, rows->list,
                                               rows->partial, rows->branch);
    if(count > 0)
        return count;
    DataChoice row;
    while(ui_nav_list_row_at(rows, count, &row))
        count++;
    return count;
}

static bool ui_nav_list_row_shown(void *user, size_t idx){
    const UI_NAV_LIST_ROWS *rows = user;
    DataChoice row;
    if(!ui_nav_list_row_at(rows, idx, &row))
        return false;
    if(rows->filter->group != 0 && row.group_key != rows->filter->group)
        return false;
    if(rows->filter->linked_only && !(row.flags & DATA_CHOICE_LINKED))
        return false;
    return true;
}

UI_WINDOWING_SOURCE ui_nav_list_source(UI_NAV_LIST_ROWS *rows){
    UI_WINDOWING_SOURCE source = {ui_nav_list_count(rows), NULL, rows};
    // unfiltered, every row list_at returns is shown
    const UI_NAV_LIST_FILTER *filter = rows->filter;
    if(filter && (filter->group != 0 || filter->linked_only))
        source.shown = ui_nav_list_row_shown;
    return source;
}

uint64_t ui_nav_list_value_at(const UI_NAV_LIST_ROWS *rows, size_t idx){
    DataChoice row;
    if(!ui_nav_list_row_at(rows, idx, &row))
        return 0;
    return row.value;
}

size_t ui_nav_list_find(const UI_NAV_LIST_ROWS *rows, uint64_t value, size_t hint_idx){
    if(value == 0)
        return SIZE_MAX;
    if(ui_nav_list_value_at(rows, hint_idx) == value)
        return hint_idx;
    DataChoice row;
    for(size_t i = 0; ui_nav_list_row_at(rows, i, &row); i++){
        if(row.value == value)
            return i;
    }
    return SIZE_MAX;
}

// idx must be shown
static void ui_nav_list_cursor_land(const UI_NAV_LIST_ROWS *rows, const UI_WINDOWING_SOURCE *source,
                                    UI_NAV_LIST_CURSOR *cursor, size_t idx){
    size_t near;
    bool more;
    cursor->idx = idx;
    cursor->value = ui_nav_list_value_at(rows, idx);
    cursor->prev = ui_windowing_collect_shown(source, idx, false, 1, &near, &more)
                       ? ui_nav_list_value_at(rows, near)
                       : 0;
    cursor->next = ui_windowing_collect_shown(source, idx, true, 1, &near, &more)
                       ? ui_nav_list_value_at(rows, near)
                       : 0;
}

bool ui_nav_list_cursor_set(UI_NAV_LIST_ROWS *rows, UI_NAV_LIST_CURSOR *cursor, size_t idx){
    UI_WINDOWING_SOURCE source = ui_nav_list_source(rows);
    if(!ui_windowing_is_shown(&source, idx))
        return false;
    ui_nav_list_cursor_land(rows, &source, cursor, idx);
    return true;
}

bool ui_nav_list_cursor_follow_row(UI_NAV_LIST_ROWS *rows, UI_NAV_LIST_CURSOR *cursor){
    UI_WINDOWING_SOURCE source = ui_nav_list_source(rows);
    size_t idx;
    size_t found = ui_nav_list_find(rows, cursor->value, cursor->idx);
    if(cursor->value == 0){
        idx = ui_windowing_nearest_shown(&source, 0);
    } else if(found < source.count){
        idx = ui_windowing_nearest_shown(&source, found);
    } else {
        // where the gone row would sit now, going by the rows it had around it
        size_t prev = ui_nav_list_find(rows, cursor->prev, cursor->idx - 1);
        size_t next = ui_nav_list_find(rows, cursor->next, cursor->idx);
        size_t pos = cursor->idx < source.count ? cursor->idx : source.count;
        if(prev < source.count)
            pos = prev + 1;
        else if(next < source.count)
            pos = next;
        idx = ui_windowing_last_shown_before(&source, pos);
    }
    if(idx >= source.count)
        return false;
    ui_nav_list_cursor_land(rows, &source, cursor, idx);
    return true;
}

bool ui_nav_list_cursor_step(UI_NAV_LIST_ROWS *rows, UI_NAV_LIST_CURSOR *cursor, size_t steps,
                             bool forward, bool wrap){
    UI_WINDOWING_SOURCE source = ui_nav_list_source(rows);
    size_t idx = ui_windowing_step(&source, cursor->idx, steps, forward, wrap);
    if(idx >= source.count)
        return false;
    ui_nav_list_cursor_land(rows, &source, cursor, idx);
    return true;
}

size_t ui_nav_list_group_first_row(const UI_NAV_LIST_ROWS *rows, uint64_t group){
    DataChoice row;
    for(size_t i = 0; ui_nav_list_row_at(rows, i, &row); i++){
        if(row.group_key == group)
            return i;
    }
    return SIZE_MAX;
}

uint64_t ui_nav_list_group_next(const UI_NAV_LIST_ROWS *rows, uint64_t current){
    bool passed = current == 0;
    DataChoice row;
    for(size_t i = 0; ui_nav_list_row_at(rows, i, &row); i++){
        uint64_t group = row.group_key;
        if(group == 0 || ui_nav_list_group_first_row(rows, group) != i)
            continue;
        if(passed)
            return group;
        if(group == current)
            passed = true;
    }
    return 0;
}

size_t ui_nav_list_group_count(const UI_NAV_LIST_ROWS *rows, size_t limit){
    size_t count = 0;
    DataChoice row;
    for(size_t i = 0; count < limit && ui_nav_list_row_at(rows, i, &row); i++){
        if(row.group_key != 0 && ui_nav_list_group_first_row(rows, row.group_key) == i)
            count++;
    }
    return count;
}

uint64_t ui_nav_list_group_of_context(const UI_NAV_LIST_ROWS *rows, ContextId context){
    for(ContextId cx = context; ui_layer_context_valid(rows->ui_layer, cx);
        cx = ui_layer_context_parent_return(rows->ui_layer, cx)){
        uint64_t group = ui_layer_context_group_key(rows->ui_layer, cx);
        if(group != 0 && ui_nav_list_group_first_row(rows, group) != SIZE_MAX)
            return group;
    }
    return 0;
}

static UI_NAV_LIST_ROWS ui_nav_list_session_rows_of(UI_LAYER *ui_layer,
                                                    const UI_NAV_LIST_SESSION *session,
                                                    size_t spec_idx){
    return (UI_NAV_LIST_ROWS){ui_layer,
                              session->action.context,
                              session->specs[spec_idx].list,
                              &session->partial,
                              ui_nav_list_session_branch(session, spec_idx),
                              &session->filters[spec_idx]};
}

static uint64_t ui_nav_list_memo_key(const UI_NAV_ACTION *action){
    return (uint64_t)(uint32_t)action->action.type << 32 | action->action.id;
}

bool ui_nav_list_session_start(UI_LAYER *ui_layer, UI_STATE *state, UiPurpose purpose,
                               UI_NAV_LIST_SESSION *session, const UI_NAV_ACTION *action,
                               UiNavInput input, const DataArgSpec *specs, ContextId from){
    size_t spec_count = input == UI_NAV_INPUT_LIST_CONNECT ? 2
                        : input == UI_NAV_INPUT_LIST_CHOICE ? 1
                                                            : 0;
    if(!session || !action || !specs || spec_count == 0)
        return false;
    *session = (UI_NAV_LIST_SESSION){
        .action = *action,
        .input = input,
        .connect_pick = UI_NAV_CONNECT_PICK_SOURCE,
        .partial = {.type = action->action.type, .id = action->action.id}};
    for(size_t i = 0; i < spec_count; i++)
        session->specs[i] = specs[i];
    UI_NAV_LIST_ROWS rows = ui_nav_list_session_rows_of(ui_layer, session, 0);
    session->narrowed = ui_nav_list_group_of_context(&rows, from);
    session->filters[0].group = session->narrowed;

    UI_NAV_LIST_SESSION kept;
    if(!ui_nav_memo_recall(state, action->context, purpose, ui_nav_list_memo_key(action),
                           &kept, sizeof(kept)) ||
       kept.input != input || kept.narrowed != session->narrowed)
        return true;
    for(size_t i = 0; i < spec_count; i++)
        if(kept.specs[i].list != specs[i].list)
            return true;
    memcpy(session->filters, kept.filters, sizeof(kept.filters));
    session->cursors[0] = kept.cursors[0];
    memcpy(session->levels[0], kept.levels[0], sizeof(kept.levels[0]));
    session->depth[0] = kept.depth[0];
    return true;
}

void ui_nav_list_session_end(UI_LAYER *ui_layer, UI_STATE *state, UiPurpose purpose,
                             const UI_NAV_LIST_SESSION *session){
    if(session)
        ui_layer_state_memo_set(ui_layer, state, session->action.context, purpose,
                                ui_nav_list_memo_key(&session->action), session,
                                sizeof(*session));
}

uint64_t ui_nav_list_session_branch(const UI_NAV_LIST_SESSION *session, size_t spec_idx){
    if(spec_idx >= UI_NAV_LIST_SESSION_SPECS)
        return 0;
    size_t depth = session->depth[spec_idx];
    return depth ? session->levels[spec_idx][depth - 1].branch : 0;
}

bool ui_nav_list_session_open(UI_NAV_LIST_SESSION *session, size_t spec_idx,
                              const DataChoice *row){
    if(spec_idx >= UI_NAV_LIST_SESSION_SPECS ||
       session->depth[spec_idx] == UI_NAV_LIST_DEPTH_MAX)
        return false;
    UI_NAV_LIST_LEVEL *level = &session->levels[spec_idx][session->depth[spec_idx]++];
    level->branch = row->value;
    level->parent_cursor = session->cursors[spec_idx];
    level->has_label = row->label != NULL;
    snprintf(level->label, sizeof(level->label), "%s", row->label ? row->label : "");
    session->cursors[spec_idx] = (UI_NAV_LIST_CURSOR){0};
    return true;
}

bool ui_nav_list_session_close(UI_NAV_LIST_SESSION *session, size_t spec_idx){
    if(spec_idx >= UI_NAV_LIST_SESSION_SPECS || session->depth[spec_idx] == 0)
        return false;
    session->depth[spec_idx]--;
    session->cursors[spec_idx] = session->levels[spec_idx][session->depth[spec_idx]].parent_cursor;
    return true;
}

static bool ui_nav_list_session_picking_targets(const UI_NAV_LIST_SESSION *session){
    return session->input == UI_NAV_INPUT_LIST_CONNECT &&
           session->connect_pick == UI_NAV_CONNECT_PICK_TARGETS;
}

size_t ui_nav_list_session_shown_spec(const UI_NAV_LIST_SESSION *session){
    return ui_nav_list_session_picking_targets(session) ? 1 : 0;
}

UI_NAV_LIST_ROWS ui_nav_list_session_rows(UI_LAYER *ui_layer,
                                          const UI_NAV_LIST_SESSION *session){
    return ui_nav_list_session_rows_of(ui_layer, session,
                                       ui_nav_list_session_shown_spec(session));
}

bool ui_nav_list_session_sync(UI_LAYER *ui_layer, UI_NAV_LIST_SESSION *session){
    if(!ui_layer_context_valid(ui_layer, session->action.context))
        return false;
    size_t spec_idx = ui_nav_list_session_shown_spec(session);
    UI_NAV_LIST_ROWS rows = ui_nav_list_session_rows_of(ui_layer, session, spec_idx);
    UI_NAV_LIST_FILTER *filter = &session->filters[spec_idx];
    if(filter->group != 0 && ui_nav_list_group_first_row(&rows, filter->group) == SIZE_MAX)
        filter->group = 0;
    ui_nav_list_cursor_follow_row(&rows, &session->cursors[spec_idx]);
    return true;
}

UiNavListPick ui_nav_list_session_pick(UI_LAYER *ui_layer, UI_NAV_LIST_SESSION *session,
                                       size_t idx, DataActionResult *out_result,
                                       ContextId *out_new){
    if(out_new)
        *out_new = CONTEXT_ID_INVALID;
    size_t spec_idx = ui_nav_list_session_shown_spec(session);
    UI_NAV_LIST_ROWS rows = ui_nav_list_session_rows_of(ui_layer, session, spec_idx);
    DataChoice row;
    if(!ui_nav_list_row_at(&rows, idx, &row) ||
       !ui_nav_list_cursor_set(&rows, &session->cursors[spec_idx], idx))
        return UI_NAV_LIST_PICK_NOTHING;

    if(row.flags & DATA_CHOICE_BRANCH)
        return ui_nav_list_session_open(session, spec_idx, &row) ? UI_NAV_LIST_PICK_OPENED_LEVEL
                                                                 : UI_NAV_LIST_PICK_TOO_DEEP;

    bool connect = session->input == UI_NAV_INPUT_LIST_CONNECT;
    if(connect && spec_idx == 0){
        session->partial.connect.source = row.value;
        session->connect_pick = UI_NAV_CONNECT_PICK_TARGETS;
        // a new source has its own target list
        session->cursors[1] = (UI_NAV_LIST_CURSOR){0};
        session->depth[1] = 0;
        return UI_NAV_LIST_PICK_TO_TARGETS;
    }

    DataActionReq req = {0};
    if(connect){
        req.connect.source = session->partial.connect.source;
        req.connect.targets = &row.value;
        req.connect.target_count = 1;
    } else {
        req.add_choice.choice_value = row.value;
    }
    DataActionResult result = ui_nav_action_req_run(ui_layer, &session->action, &req, out_new);
    if(out_result)
        *out_result = result;
    return UI_NAV_LIST_PICK_RAN;
}

UiNavListBack ui_nav_list_session_back(UI_NAV_LIST_SESSION *session){
    if(ui_nav_list_session_close(session, ui_nav_list_session_shown_spec(session)))
        return UI_NAV_LIST_BACK_CLOSED_LEVEL;
    if(ui_nav_list_session_picking_targets(session)){
        session->connect_pick = UI_NAV_CONNECT_PICK_SOURCE;
        session->partial.connect.source = 0;
        return UI_NAV_LIST_BACK_TO_SOURCE;
    }
    return UI_NAV_LIST_BACK_OVER;
}

bool ui_nav_list_session_next_group(UI_LAYER *ui_layer, UI_NAV_LIST_SESSION *session){
    size_t spec_idx = ui_nav_list_session_shown_spec(session);
    UI_NAV_LIST_ROWS rows = ui_nav_list_session_rows_of(ui_layer, session, spec_idx);
    UI_NAV_LIST_FILTER *filter = &session->filters[spec_idx];
    uint64_t group = ui_nav_list_group_count(&rows, 2) >= 2
                         ? ui_nav_list_group_next(&rows, filter->group)
                         : 0;
    if(group == filter->group)
        return false;
    filter->group = group;
    return true;
}

bool ui_nav_list_session_toggle_linked(UI_NAV_LIST_SESSION *session){
    if(!ui_nav_list_session_picking_targets(session))
        return false;
    session->filters[1].linked_only = !session->filters[1].linked_only;
    return true;
}

#define UI_NAV_PITCH_MAX 127
#define UI_NAV_VELOCITY_MAX 127

// a length 0 counts as 1
static uint32_t ui_nav_note_length(const DataSeqEvent *ev){
    return ev->length ? ev->length : 1;
}

static uint32_t ui_nav_note_velocity(const DataSeqEvent *ev){
    return ev->value < 1 ? 1 : ev->value > UI_NAV_VELOCITY_MAX ? UI_NAV_VELOCITY_MAX
                                                                : (uint32_t)ev->value;
}

// the clip's length in ticks, UINT32_MAX when it has none
static uint32_t ui_nav_clip_ticks(UI_LAYER *ui_layer, ContextId clip){
    DataSeqPlayhead playhead;
    return ui_layer_context_playhead(ui_layer, clip, &playhead) && playhead.length
               ? playhead.length
               : UINT32_MAX;
}

// one past the last tick ev sounds
static uint64_t ui_nav_note_end(const DataSeqEvent *ev){
    return (uint64_t)ev->start + ui_nav_note_length(ev);
}

void ui_nav_event_iter_init(UI_NAV_EVENT_ITER *it, UI_LAYER *ui_layer, ContextId clip,
                            uint32_t from, uint32_t to, uint32_t kinds, uint32_t number){
    if(!it)
        return;
    it->ui_layer = ui_layer;
    it->clip = clip;
    it->kinds = kinds;
    it->number = number;
    it->to = to;
    it->page_from = from < to ? from : to;
    it->span = to - it->page_from;
    it->last_start = 0;
    it->last_id = 0;
    it->count = 0;
    it->at = 0;
}

// read the next page. false when none is left. A full page holds the first
// events in order: the next starts at the last one read, spanning the ticks
// this one filled
static bool ui_nav_event_iter_page(UI_NAV_EVENT_ITER *it){
    uint32_t from = it->page_from;
    if(from >= it->to)
        return false;
    uint32_t to = it->to - from > it->span ? from + it->span : it->to;
    size_t total = ui_layer_context_seq_query(it->ui_layer, it->clip, from, to,
                                              it->kinds, it->number, it->page,
                                              UI_NAV_EVENT_PAGE);
    it->at = 0;
    if(total <= UI_NAV_EVENT_PAGE){
        it->count = total;
        it->page_from = to;
        if(total < UI_NAV_EVENT_PAGE / 2 && it->span <= UINT32_MAX / 2)
            it->span *= 2;
        return true;
    }
    it->count = UI_NAV_EVENT_PAGE;
    uint32_t last_start = it->page[UI_NAV_EVENT_PAGE - 1].start;
    if(last_start > from){
        it->page_from = last_start;
        it->span = last_start - from;
    } else {
        // more events overlap from than the store lets: the rest are skipped
        it->page_from = from + 1;
        it->span = 1;
    }
    return true;
}

const DataSeqEvent *ui_nav_event_iter_next(UI_NAV_EVENT_ITER *it){
    if(!it)
        return NULL;
    for(;;){
        while(it->at < it->count){
            const DataSeqEvent *ev = &it->page[it->at++];
            // a page starts with events an earlier one gave
            if(ev->start < it->last_start ||
               (ev->start == it->last_start && ev->id <= it->last_id))
                continue;
            it->last_start = ev->start;
            it->last_id = ev->id;
            return ev;
        }
        if(!ui_nav_event_iter_page(it))
            return NULL;
    }
}

// ui_nav_event_iter_init over the notes
static void ui_nav_notes_walk(UI_NAV_EVENT_ITER *it, UI_LAYER *ui_layer, ContextId clip,
                              uint32_t from, uint32_t to){
    ui_nav_event_iter_init(it, ui_layer, clip, from, to, DATA_SEQ_KIND_BIT(DATA_SEQ_NOTE),
                           DATA_SEQ_NUMBER_ANY);
}

static uint32_t ui_nav_note_window_step(const UI_NAV_NOTE_WINDOW *window){
    return window->step ? window->step : 1;
}

uint32_t ui_nav_note_window_end(const UI_NAV_NOTE_WINDOW *window){
    uint64_t end = window->first + (uint64_t)window->rows * ui_nav_note_window_step(window);
    return end < UINT32_MAX ? (uint32_t)end : UINT32_MAX;
}

bool ui_nav_note_window_row(const UI_NAV_NOTE_WINDOW *window, uint32_t tick,
                            uint32_t *out_row, uint32_t *out_offset){
    if(tick < window->first || tick >= ui_nav_note_window_end(window))
        return false;
    uint32_t step = ui_nav_note_window_step(window);
    if(out_row)
        *out_row = (tick - window->first) / step;
    if(out_offset)
        *out_offset = (tick - window->first) % step;
    return true;
}

void ui_nav_note_window_show(UI_NAV_NOTE_WINDOW *window, uint32_t tick, uint16_t pitch){
    uint32_t step = ui_nav_note_window_step(window);
    uint32_t row_tick = tick - tick % step;
    window->first -= window->first % step;
    if(row_tick < window->first)
        window->first = row_tick;
    else if(window->rows > 0 && row_tick >= ui_nav_note_window_end(window))
        window->first = row_tick - (uint32_t)((uint64_t)(window->rows - 1) * step);

    if(window->high > UI_NAV_PITCH_MAX)
        window->high = UI_NAV_PITCH_MAX;
    if(window->low > window->high)
        window->low = window->high;
    if(pitch > UI_NAV_PITCH_MAX)
        pitch = UI_NAV_PITCH_MAX;
    uint16_t size = window->high - window->low;
    if(pitch < window->low){
        window->low = pitch;
        window->high = pitch + size;
    } else if(pitch > window->high){
        window->high = pitch;
        window->low = pitch - size;
    }
}

static bool ui_nav_note_window_shows(const UI_NAV_NOTE_WINDOW *window, const DataSeqEvent *ev){
    uint32_t end = ui_nav_note_window_end(window);
    return window->first < end && ev->start < end && ui_nav_note_end(ev) > window->first &&
           ev->number >= window->low && ev->number <= window->high;
}

size_t ui_nav_note_window_notes(UI_LAYER *ui_layer, ContextId clip,
                                const UI_NAV_NOTE_WINDOW *window, DataSeqEvent *out,
                                size_t cap){
    if(!window || (cap > 0 && !out))
        return 0;
    UI_NAV_EVENT_ITER it;
    ui_nav_notes_walk(&it, ui_layer, clip, window->first, ui_nav_note_window_end(window));
    size_t total = 0;
    for(const DataSeqEvent *ev; (ev = ui_nav_event_iter_next(&it));){
        if(!ui_nav_note_window_shows(window, ev))
            continue;
        if(total < cap)
            out[total] = *ev;
        total++;
    }
    return total;
}

// where each lane's last note ends, fed notes in order
typedef struct {
    uint64_t end[DATA_SEQ_LANES];
} UI_NAV_LANES;

static uint16_t ui_nav_lane_take(UI_NAV_LANES *lanes, const DataSeqEvent *ev){
    uint16_t lane = ev->lane < DATA_SEQ_LANES ? ev->lane : DATA_SEQ_LANES - 1;
    if(lanes->end[lane] > ev->start){
        // none is free only when more notes overlap than the store lets
        for(uint16_t i = 0; i < DATA_SEQ_LANES; i++){
            if(lanes->end[i] <= ev->start){
                lane = i;
                break;
            }
        }
    }
    lanes->end[lane] = ui_nav_note_end(ev);
    return lane;
}

size_t ui_nav_note_lanes(UI_LAYER *ui_layer, ContextId clip, const UI_NAV_NOTE_WINDOW *window,
                         UI_NAV_NOTE_LANE *out, size_t cap){
    if(!window || (cap > 0 && !out))
        return 0;
    UI_NAV_LANES lanes = {0};
    UI_NAV_EVENT_ITER it;
    ui_nav_notes_walk(&it, ui_layer, clip, 0, ui_nav_note_window_end(window));
    size_t total = 0;
    for(const DataSeqEvent *ev; (ev = ui_nav_event_iter_next(&it));){
        uint16_t lane = ui_nav_lane_take(&lanes, ev);
        if(!ui_nav_note_window_shows(window, ev))
            continue;
        if(total < cap)
            out[total] = (UI_NAV_NOTE_LANE){*ev, lane};
        total++;
    }
    return total;
}

bool ui_nav_note_cursor_follow(UI_LAYER *ui_layer, ContextId clip, UI_NAV_NOTE_CURSOR *cursor){
    if(!cursor || cursor->id == 0)
        return false;
    UI_NAV_LANES lanes = {0};
    UI_NAV_EVENT_ITER it;
    ui_nav_notes_walk(&it, ui_layer, clip, 0, UINT32_MAX);
    for(const DataSeqEvent *ev; (ev = ui_nav_event_iter_next(&it));){
        uint16_t lane = ui_nav_lane_take(&lanes, ev);
        if(ev->id != cursor->id)
            continue;
        cursor->tick = ev->start;
        cursor->pitch = ev->number;
        cursor->lane = lane;
        return true;
    }
    cursor->id = 0;
    return false;
}

static int ui_nav_edit_id_cmp(const void *a, const void *b){
    uint32_t x = ((const DataSeqEdit *)a)->event.id;
    uint32_t y = ((const DataSeqEdit *)b)->event.id;
    return (x > y) - (x < y);
}

static int ui_nav_edit_place_cmp(const void *a, const void *b){
    const DataSeqEvent *x = &((const DataSeqEdit *)a)->event;
    const DataSeqEvent *y = &((const DataSeqEdit *)b)->event;
    if(x->start != y->start)
        return x->start < y->start ? -1 : 1;
    return (x->number > y->number) - (x->number < y->number);
}

static DataSeqEdit *ui_nav_edit_find(DataSeqEdit *edits, size_t count, const DataSeqEvent *ev,
                                     int (*cmp)(const void *, const void *)){
    DataSeqEdit key = {.event = *ev};
    return count ? bsearch(&key, edits, count, sizeof(DataSeqEdit), cmp) : NULL;
}

// the least and greatest of some values
typedef struct {
    uint32_t min;
    uint32_t max;
} UI_NAV_SPAN;

static void ui_nav_span_add(UI_NAV_SPAN *span, uint32_t v){
    if(v < span->min)
        span->min = v;
    if(v > span->max)
        span->max = v;
}

// v limited to [lo, hi]
static int64_t ui_nav_clamp(int64_t v, int64_t lo, int64_t hi){
    return v < lo ? lo : v > hi ? hi : v;
}

// how far values from min to max (max <= top) may move and stay within [0, top]
static int64_t ui_nav_shift_limit(int64_t want, int64_t min, int64_t max, int64_t top){
    return ui_nav_clamp(want, -min, top - max);
}

// the selected notes found in the clip starting before ticks, sorted by id,
// once each. edits[i].op is REMOVE until its note is found
static size_t ui_nav_notes_read(UI_LAYER *ui_layer, ContextId clip, const uint32_t *ids,
                                size_t count, uint32_t ticks, DataSeqEdit *edits){
    for(size_t i = 0; i < count; i++)
        edits[i] = (DataSeqEdit){.op = DATA_SEQ_EDIT_REMOVE, .event.id = ids[i]};
    qsort(edits, count, sizeof(DataSeqEdit), ui_nav_edit_id_cmp);
    UI_NAV_EVENT_ITER it;
    ui_nav_notes_walk(&it, ui_layer, clip, 0, ticks);
    for(const DataSeqEvent *ev; (ev = ui_nav_event_iter_next(&it));){
        DataSeqEdit *edit = ui_nav_edit_find(edits, count, ev, ui_nav_edit_id_cmp);
        if(edit)
            *edit = (DataSeqEdit){DATA_SEQ_EDIT_SET, *ev};
    }
    // the clip gives a note once, so one of an id's copies is found
    size_t found = 0;
    for(size_t i = 0; i < count; i++){
        if(edits[i].op == DATA_SEQ_EDIT_SET)
            edits[found++] = edits[i];
    }
    return found;
}

// REMOVEs after the n moved notes for the notes outside them at their new
// start and pitch. Returns how many
static size_t ui_nav_notes_replaced(UI_LAYER *ui_layer, ContextId clip, DataSeqEdit *edits,
                                    size_t n){
    DataSeqEdit *places = edits + n;
    for(size_t i = 0; i < n; i++)
        places[i] = edits[i];
    qsort(places, n, sizeof(DataSeqEdit), ui_nav_edit_place_cmp);
    UI_NAV_EVENT_ITER it;
    ui_nav_notes_walk(&it, ui_layer, clip, 0, UINT32_MAX);
    for(const DataSeqEvent *ev; (ev = ui_nav_event_iter_next(&it));){
        if(ui_nav_edit_find(edits, n, ev, ui_nav_edit_id_cmp))
            continue;
        // one note at most has a place
        DataSeqEdit *place = ui_nav_edit_find(places, n, ev, ui_nav_edit_place_cmp);
        if(place){
            place->op = DATA_SEQ_EDIT_REMOVE;
            place->event.id = ev->id;
        }
    }
    size_t removes = 0;
    for(size_t i = 0; i < n; i++){
        if(places[i].op == DATA_SEQ_EDIT_REMOVE)
            places[removes++] = places[i];
    }
    return removes;
}

DataActionResult ui_nav_notes_shift(UI_LAYER *ui_layer, ContextId clip, const uint32_t *ids,
                                    size_t count, UI_NAV_NOTE_SHIFT *shift, DataSeqEdit *edits){
    if(!shift)
        return DATA_ACTION_ERR_INVALID;
    UI_NAV_NOTE_SHIFT want = *shift;
    *shift = (UI_NAV_NOTE_SHIFT){0};
    if((count > 0 && (!ids || !edits)) || !ui_layer_context_valid(ui_layer, clip))
        return DATA_ACTION_ERR_INVALID;
    uint32_t ticks = ui_nav_clip_ticks(ui_layer, clip);
    size_t n = count ? ui_nav_notes_read(ui_layer, clip, ids, count, ticks, edits) : 0;
    if(n == 0)
        return DATA_ACTION_OK;

    UI_NAV_SPAN starts = {UINT32_MAX, 0};
    UI_NAV_SPAN lengths = starts;
    UI_NAV_SPAN pitches = starts;
    UI_NAV_SPAN lanes = starts;
    UI_NAV_SPAN velocities = starts;
    for(size_t i = 0; i < n; i++){
        const DataSeqEvent *ev = &edits[i].event;
        ui_nav_span_add(&starts, ev->start);
        ui_nav_span_add(&lengths, ui_nav_note_length(ev));
        ui_nav_span_add(&pitches, ev->number);
        ui_nav_span_add(&lanes, ev->lane);
        ui_nav_span_add(&velocities, ui_nav_note_velocity(ev));
    }
    UI_NAV_NOTE_SHIFT applied = {
        .ticks = ui_nav_shift_limit(want.ticks, starts.min, starts.max, (int64_t)ticks - 1),
        // lengths stay at least 1
        .length = ui_nav_shift_limit(want.length, lengths.min - 1, lengths.max, UINT32_MAX),
        .pitch = (int32_t)ui_nav_shift_limit(want.pitch, pitches.min, pitches.max,
                                             UI_NAV_PITCH_MAX),
        .lane = (int32_t)ui_nav_shift_limit(want.lane, lanes.min, lanes.max,
                                            DATA_SEQ_LANES - 1),
        // velocities stay at least 1
        .velocity = (int32_t)ui_nav_shift_limit(want.velocity, velocities.min - 1,
                                                velocities.max - 1, UI_NAV_VELOCITY_MAX - 1),
    };
    if(!applied.ticks && !applied.length && !applied.pitch && !applied.lane &&
       !applied.velocity)
        return DATA_ACTION_OK;
    for(size_t i = 0; i < n; i++){
        DataSeqEvent *ev = &edits[i].event;
        ev->start = (uint32_t)(ev->start + applied.ticks);
        if(applied.length)
            ev->length = (uint32_t)(ui_nav_note_length(ev) + applied.length);
        ev->number = (uint16_t)(ev->number + applied.pitch);
        ev->lane = (uint16_t)(ev->lane + applied.lane);
        if(applied.velocity)
            ev->value = (int32_t)ui_nav_note_velocity(ev) + applied.velocity;
    }
    size_t removes = applied.ticks || applied.pitch ? ui_nav_notes_replaced(ui_layer, clip, edits, n)
                                                    : 0;
    DataActionResult result = ui_layer_context_seq_edit(ui_layer, clip, edits, n + removes);
    if(result == DATA_ACTION_OK)
        *shift = applied;
    return result;
}

// what a lane holds around a tick
typedef struct {
    DataSeqEvent sounding; // started before the tick, sounds at it. id 0 for none
    DataSeqEvent at;       // starts at the tick. id 0 for none
    uint32_t next;         // where the first one after the tick starts
} UI_NAV_LANE_SCAN;

// rehint gets up to cap SETs giving the other notes starting at tick the lanes
// they are shown in as their own. Returns how many
static size_t ui_nav_lane_scan(UI_LAYER *ui_layer, ContextId clip, uint16_t lane, uint32_t tick,
                               UI_NAV_LANE_SCAN *scan, DataSeqEdit *rehint, size_t cap){
    *scan = (UI_NAV_LANE_SCAN){.next = UINT32_MAX};
    size_t n = 0;
    UI_NAV_LANES lanes = {0};
    UI_NAV_EVENT_ITER it;
    ui_nav_notes_walk(&it, ui_layer, clip, 0, UINT32_MAX);
    for(const DataSeqEvent *ev; (ev = ui_nav_event_iter_next(&it));){
        uint16_t shown = ui_nav_lane_take(&lanes, ev);
        if(ev->start > tick){
            if(shown != lane)
                continue;
            scan->next = ev->start;
            break;
        }
        if(ev->start < tick){
            // a lane's notes never overlap, so only its last one can sound
            if(shown == lane)
                scan->sounding = *ev;
        } else if(shown == lane){
            scan->at = *ev;
        } else if(shown != ev->lane && n < cap){
            rehint[n] = (DataSeqEdit){DATA_SEQ_EDIT_SET, *ev};
            rehint[n++].event.lane = shown;
        }
    }
    if(scan->sounding.id && ui_nav_note_end(&scan->sounding) <= tick)
        scan->sounding.id = 0;
    return n;
}

uint32_t ui_nav_note_lane_next(UI_LAYER *ui_layer, ContextId clip, uint16_t lane,
                               uint32_t tick){
    UI_NAV_LANE_SCAN scan;
    ui_nav_lane_scan(ui_layer, clip, lane, tick, &scan, NULL, 0);
    return scan.next;
}

DataActionResult ui_nav_note_lane_insert(UI_LAYER *ui_layer, ContextId clip, DataSeqEvent *note){
    if(!note || note->lane >= DATA_SEQ_LANES || !ui_layer_context_valid(ui_layer, clip) ||
       note->start >= ui_nav_clip_ticks(ui_layer, clip))
        return DATA_ACTION_ERR_INVALID;
    // the rehints, a cut, a removal and the insert
    DataSeqEdit edits[DATA_SEQ_LANES + 2];
    UI_NAV_LANE_SCAN scan;
    size_t n = ui_nav_lane_scan(ui_layer, clip, note->lane, note->start, &scan, edits,
                                DATA_SEQ_LANES - 1);
    if(scan.sounding.id){
        edits[n] = (DataSeqEdit){DATA_SEQ_EDIT_SET, scan.sounding};
        edits[n++].event.length = note->start - scan.sounding.start;
    }
    if(scan.at.id)
        edits[n++] = (DataSeqEdit){DATA_SEQ_EDIT_REMOVE, scan.at};
    DataSeqEvent *ins = &edits[n].event;
    edits[n] = (DataSeqEdit){DATA_SEQ_EDIT_INSERT, *note};
    ins->id = 0;
    ins->kind = DATA_SEQ_NOTE;
    ins->length = ui_nav_note_length(ins);
    if(ins->length > scan.next - ins->start)
        ins->length = scan.next - ins->start;
    DataActionResult result = ui_layer_context_seq_edit(ui_layer, clip, edits, n + 1);
    if(result == DATA_ACTION_OK){
        note->id = ins->id;
        note->length = ins->length;
    }
    return result;
}

bool ui_nav_clip_toggle_action(UI_LAYER *ui_layer, ContextId clip, UI_NAV_ACTION *out){
    DataSeqPlayhead playhead;
    if(!ui_layer_context_playhead(ui_layer, clip, &playhead))
        return false;
    bool on = (playhead.flags & (DATA_SEQ_PLAYING | DATA_SEQ_QUEUED)) &&
              !(playhead.flags & DATA_SEQ_STOPPING);
    if(on)
        return ui_nav_context_action_find(ui_layer, ui_layer_context_parent_return(ui_layer, clip),
                                          DATA_ACTION_STOP, out);
    return ui_nav_context_action_find(ui_layer, clip, DATA_ACTION_LAUNCH, out);
}

static const uint32_t ui_nav_note_steps[] = {1, 2, 3, 4, 6, 8, 12, 16};
#define UI_NAV_NOTE_ZOOMS (sizeof(ui_nav_note_steps) / sizeof(ui_nav_note_steps[0]))
#define UI_NAV_NOTE_ZOOM_FIRST 3
// 0 is a bar
static const uint32_t ui_nav_note_jumps[] = {1, 2, 3, 4, 6, 8, 12, 16, 0};
#define UI_NAV_NOTE_JUMPS (sizeof(ui_nav_note_jumps) / sizeof(ui_nav_note_jumps[0]))
#define UI_NAV_NOTE_JUMP_FIRST (UI_NAV_NOTE_JUMPS - 1)
#define UI_NAV_VELOCITY_FIRST 100

// *at by places, kept in 0..count - 1. false when it did not change
static bool ui_nav_place_by(uint32_t *at, int by, size_t count){
    int64_t to = ui_nav_clamp((int64_t)*at + by, 0, (int64_t)count - 1);
    if(to == *at)
        return false;
    *at = (uint32_t)to;
    return true;
}

uint32_t ui_nav_note_session_steps(const UI_NAV_NOTE_SESSION *session){
    return ui_nav_note_steps[session && session->zoom < UI_NAV_NOTE_ZOOMS ? session->zoom
                                                                          : UI_NAV_NOTE_ZOOM_FIRST];
}

bool ui_nav_note_session_zoom(UI_NAV_NOTE_SESSION *session, int by){
    return session && ui_nav_place_by(&session->zoom, by, UI_NAV_NOTE_ZOOMS);
}

uint32_t ui_nav_note_session_jump_steps(const UI_NAV_NOTE_SESSION *session){
    return ui_nav_note_jumps[session && session->jump < UI_NAV_NOTE_JUMPS ? session->jump
                                                                          : UI_NAV_NOTE_JUMP_FIRST];
}

bool ui_nav_note_session_jump(UI_NAV_NOTE_SESSION *session, int by){
    return session && ui_nav_place_by(&session->jump, by, UI_NAV_NOTE_JUMPS);
}

static uint32_t ui_nav_beat_ticks(const DataSeqPlayhead *playhead){
    return playhead->beat ? playhead->beat : DATA_SEQ_PPQ;
}

// ticks a row spans in a beat of beat ticks
static uint32_t ui_nav_note_session_step(const UI_NAV_NOTE_SESSION *session, uint32_t beat){
    uint32_t step = beat / ui_nav_note_session_steps(session);
    return step ? step : 1;
}

static uint32_t ui_nav_play_row(const UI_NAV_NOTE_SESSION *session,
                                const DataSeqPlayhead *playhead){
    if(!(playhead->flags & DATA_SEQ_PLAYING))
        return UINT32_MAX;
    return playhead->tick / ui_nav_note_session_step(session, ui_nav_beat_ticks(playhead));
}

static uint32_t ui_nav_frame_step(const UI_NAV_NOTE_FRAME *frame){
    return frame->step ? frame->step : 1;
}

static uint32_t ui_nav_cursor_row_tick(const UI_NAV_NOTE_SESSION *session){
    return session->cursor.tick - session->cursor.tick % ui_nav_frame_step(&session->frame);
}

// one past the last tick of the cursor's row
static uint32_t ui_nav_cursor_row_end(const UI_NAV_NOTE_SESSION *session){
    uint32_t from = ui_nav_cursor_row_tick(session);
    uint32_t step = ui_nav_frame_step(&session->frame);
    return from < UINT32_MAX - step ? from + step : UINT32_MAX;
}

bool ui_nav_note_session_open(UI_LAYER *ui_layer, UI_NAV_NOTE_SESSION *session,
                              ContextId clip){
    DataSeqPlayhead playhead;
    if(!session || !ui_layer_context_playhead(ui_layer, clip, &playhead))
        return false;
    *session = (UI_NAV_NOTE_SESSION){.clip = clip,
                                     .window = {.high = UI_NAV_PITCH_MAX},
                                     .zoom = UI_NAV_NOTE_ZOOM_FIRST,
                                     .jump = UI_NAV_NOTE_JUMP_FIRST,
                                     .velocity = UI_NAV_VELOCITY_FIRST};
    session->length = ui_nav_note_session_step(session, ui_nav_beat_ticks(&playhead));
    return true;
}

static size_t ui_nav_notes_past(UI_LAYER *ui_layer, ContextId clip, uint32_t length){
    UI_NAV_EVENT_ITER it;
    ui_nav_notes_walk(&it, ui_layer, clip, length, UINT32_MAX);
    size_t count = 0;
    for(const DataSeqEvent *ev; (ev = ui_nav_event_iter_next(&it));)
        count += ev->start >= length;
    return count;
}

bool ui_nav_note_session_layout(UI_LAYER *ui_layer, UI_NAV_NOTE_SESSION *session,
                                uint32_t rows){
    DataSeqPlayhead playhead;
    if(!session || !ui_layer_context_valid(ui_layer, session->clip) ||
       !ui_layer_context_playhead(ui_layer, session->clip, &playhead))
        return false;
    UI_NAV_NOTE_FRAME *f = &session->frame;
    *f = (UI_NAV_NOTE_FRAME){.playhead = playhead};
    f->beat = ui_nav_beat_ticks(&playhead);
    f->bar = playhead.bar ? playhead.bar : 4 * f->beat;
    uint32_t step = ui_nav_note_session_step(session, f->beat);
    uint32_t length = playhead.length ? playhead.length : 1;
    f->step = step;
    f->last_row = (length - 1) / step * step;
    f->play_row = ui_nav_play_row(session, &playhead);
    f->past_end = ui_nav_notes_past(ui_layer, session->clip, length);

    UI_NAV_NOTE_CURSOR *cur = &session->cursor;
    if(session->follow && (playhead.flags & DATA_SEQ_PLAYING)){
        cur->tick = playhead.tick;
        cur->id = 0;
    }
    if(cur->id)
        ui_nav_note_cursor_follow(ui_layer, session->clip, cur);
    if(cur->tick >= length){
        cur->tick = f->last_row;
        cur->id = 0;
    }
    uint32_t row_tick = cur->tick - cur->tick % step;
    if(!cur->id)
        cur->tick = row_tick;

    if(rows == 0)
        rows = 1;
    UI_NAV_NOTE_WINDOW *w = &session->window;
    w->step = step;
    w->rows = rows;
    ui_nav_note_window_show(w, row_tick, w->low);
    uint64_t span = (uint64_t)(rows - 1) * step;
    if(w->first + span > f->last_row)
        w->first = f->last_row > span ? f->last_row - (uint32_t)span : 0;
    f->rows = (f->last_row - w->first) / step + 1;
    if(f->rows > rows)
        f->rows = rows;
    f->cursor_row = (row_tick - w->first) / step;
    return true;
}

bool ui_nav_note_session_changed(UI_LAYER *ui_layer, const UI_NAV_NOTE_SESSION *session){
    if(!session)
        return false;
    DataSeqPlayhead now;
    if(!ui_layer_context_playhead(ui_layer, session->clip, &now))
        return true;
    const DataSeqPlayhead *was = &session->frame.playhead;
    return now.flags != was->flags || now.length != was->length || now.bar != was->bar ||
           now.beat != was->beat || ui_nav_play_row(session, &now) != session->frame.play_row;
}

void ui_nav_note_session_go(UI_NAV_NOTE_SESSION *session, int64_t tick){
    if(!session)
        return;
    UI_NAV_NOTE_FRAME *f = &session->frame;
    uint32_t to = (uint32_t)ui_nav_clamp(tick, 0, f->last_row);
    session->cursor.tick = to - to % ui_nav_frame_step(f);
    session->cursor.id = 0;
    session->follow = false;
    f->at = (DataSeqEvent){0};
}

// count units in ticks, no further than a clip can reach
static int64_t ui_nav_ticks_of(int64_t count, uint32_t unit){
    int64_t most = UINT32_MAX / unit + 1;
    return ui_nav_clamp(count, -most, most) * unit;
}

// ticks a jump spans, at most UINT32_MAX
static uint32_t ui_nav_note_jump_ticks(const UI_NAV_NOTE_SESSION *session){
    const UI_NAV_NOTE_FRAME *f = &session->frame;
    uint32_t steps = ui_nav_note_session_jump_steps(session);
    if(!steps)
        return f->bar ? f->bar : 4 * DATA_SEQ_PPQ;
    uint64_t ticks = (uint64_t)steps * ui_nav_frame_step(f);
    return ticks < UINT32_MAX ? (uint32_t)ticks : UINT32_MAX;
}

void ui_nav_note_session_move(UI_NAV_NOTE_SESSION *session, int64_t rows, int64_t jumps){
    if(!session)
        return;
    const UI_NAV_NOTE_FRAME *f = &session->frame;
    uint32_t step = ui_nav_frame_step(f);
    uint32_t row_tick = session->cursor.tick - session->cursor.tick % step;
    ui_nav_note_session_go(session, (int64_t)row_tick + ui_nav_ticks_of(rows, step) +
                                        ui_nav_ticks_of(jumps, ui_nav_note_jump_ticks(session)));
}

DataActionResult ui_nav_note_session_velocity(UI_LAYER *ui_layer,
                                              UI_NAV_NOTE_SESSION *session, int32_t by){
    if(!session)
        return DATA_ACTION_ERR_INVALID;
    DataSeqEvent *at = &session->frame.at;
    if(!at->id){
        session->velocity = (int32_t)ui_nav_clamp((int64_t)session->velocity + by, 1,
                                                  UI_NAV_VELOCITY_MAX);
        return DATA_ACTION_OK;
    }
    UI_NAV_NOTE_SHIFT shift = {.velocity = by};
    DataSeqEdit edits[2];
    DataActionResult result = ui_nav_notes_shift(ui_layer, session->clip, &at->id, 1, &shift,
                                                 edits);
    if(result == DATA_ACTION_OK){
        session->velocity = (int32_t)ui_nav_note_velocity(at) + shift.velocity;
        at->value = session->velocity;
    }
    return result;
}

// one step longer, or shorter but not below a step, onto whole steps
static uint32_t ui_nav_length_by_step(uint32_t length, uint32_t step, bool longer){
    if(longer){
        uint32_t add = step - length % step;
        return length > UINT32_MAX - add ? length : length + add;
    }
    uint32_t shorter = length % step ? length - length % step : length - step;
    return shorter >= step ? shorter : length;
}

DataActionResult ui_nav_note_session_length(UI_LAYER *ui_layer, UI_NAV_NOTE_SESSION *session,
                                            bool longer, uint32_t until){
    if(!session)
        return DATA_ACTION_ERR_INVALID;
    uint32_t step = ui_nav_frame_step(&session->frame);
    DataSeqEvent *at = &session->frame.at;
    if(!at->id){
        session->length = ui_nav_length_by_step(session->length ? session->length : 1, step,
                                                longer);
        return DATA_ACTION_OK;
    }
    uint32_t length = ui_nav_note_length(at);
    uint32_t want = ui_nav_length_by_step(length, step, longer);
    uint32_t room = until > at->start ? until - at->start : 0;
    if(longer && want > room)
        want = room > length ? room : length;
    if(want == length)
        return DATA_ACTION_OK;
    UI_NAV_NOTE_SHIFT shift = {.length = (int64_t)want - length};
    DataSeqEdit edits[2];
    DataActionResult result = ui_nav_notes_shift(ui_layer, session->clip, &at->id, 1, &shift,
                                                 edits);
    if(result == DATA_ACTION_OK){
        at->length = (uint32_t)(length + shift.length);
        session->length = at->length;
    }
    return result;
}

DataActionResult ui_nav_note_session_delete(UI_LAYER *ui_layer, UI_NAV_NOTE_SESSION *session){
    if(!session)
        return DATA_ACTION_ERR_INVALID;
    if(!session->frame.at.id)
        return DATA_ACTION_OK;
    DataSeqEdit remove = {.op = DATA_SEQ_EDIT_REMOVE, .event.id = session->frame.at.id};
    DataActionResult result = ui_layer_context_seq_edit(ui_layer, session->clip, &remove, 1);
    if(result == DATA_ACTION_OK){
        session->frame.at = (DataSeqEvent){0};
        session->cursor.id = 0;
    }
    return result;
}

// a column's index among all a clip can have: the lanes, the CCs, the other
// controllers. UI_NAV_COLUMNS_MAX for one it can not have
static size_t ui_nav_column_slot(UI_NAV_COLUMN column){
    size_t slot = UI_NAV_COLUMNS_MAX;
    if(column.kind == DATA_SEQ_NOTE){
        if(column.lane < DATA_SEQ_LANES && column.number == 0)
            slot = column.lane;
    } else if(column.kind == DATA_SEQ_CC){
        if(column.number < DATA_SEQ_CCS && column.lane == 0)
            slot = (size_t)DATA_SEQ_LANES + column.number;
    } else if(column.kind <= DATA_SEQ_PROGRAM && column.number == 0 && column.lane == 0)
        slot = (size_t)DATA_SEQ_LANES + DATA_SEQ_CCS + (column.kind - DATA_SEQ_PITCH_BEND);
    return slot;
}

static UI_NAV_COLUMN ui_nav_column_of_slot(size_t slot){
    if(slot < DATA_SEQ_LANES)
        return (UI_NAV_COLUMN){.kind = DATA_SEQ_NOTE, .lane = (uint16_t)slot};
    slot -= DATA_SEQ_LANES;
    if(slot < DATA_SEQ_CCS)
        return (UI_NAV_COLUMN){.kind = DATA_SEQ_CC, .number = (uint16_t)slot};
    return (UI_NAV_COLUMN){.kind = (uint16_t)(DATA_SEQ_PITCH_BEND + slot - DATA_SEQ_CCS)};
}

DataActionResult ui_nav_note_session_point_set(UI_LAYER *ui_layer,
                                               const UI_NAV_NOTE_SESSION *session,
                                               uint16_t kind, uint16_t number,
                                               const float *value){
    UI_NAV_COLUMN column = {.kind = kind, .number = number};
    if(!session || kind == DATA_SEQ_NOTE || ui_nav_column_slot(column) == UI_NAV_COLUMNS_MAX)
        return DATA_ACTION_ERR_INVALID;
    ContextId clip = session->clip;
    uint32_t from = ui_nav_cursor_row_tick(session);
    uint32_t to = ui_nav_cursor_row_end(session);
    size_t count = ui_layer_context_seq_query(ui_layer, clip, from, to, DATA_SEQ_KIND_BIT(kind),
                                              number, NULL, 0);
    DataSeqEdit *edits = malloc((count + 1) * sizeof(DataSeqEdit));
    if(!edits)
        return DATA_ACTION_ERR_DATA;
    UI_NAV_EVENT_ITER it;
    ui_nav_event_iter_init(&it, ui_layer, clip, from, to, DATA_SEQ_KIND_BIT(kind), number);
    size_t n = 0;
    for(const DataSeqEvent *ev; n < count && (ev = ui_nav_event_iter_next(&it));)
        edits[n++] = (DataSeqEdit){DATA_SEQ_EDIT_REMOVE, *ev};
    if(value)
        edits[n++] = (DataSeqEdit){.op = DATA_SEQ_EDIT_INSERT,
                                   .event = {.start = from,
                                             .kind = kind,
                                             .number = number,
                                             .value = *value}};
    DataActionResult result = DATA_ACTION_OK;
    if(n > 0)
        result = ui_layer_context_seq_edit(ui_layer, clip, edits, n);
    free(edits);
    return result;
}

UI_NAV_NOTE_POSITION ui_nav_note_position(const UI_NAV_NOTE_FRAME *frame, uint32_t tick){
    uint32_t beat = frame->beat ? frame->beat : DATA_SEQ_PPQ;
    uint32_t bar = frame->bar ? frame->bar : 4 * beat;
    return (UI_NAV_NOTE_POSITION){tick / bar + 1, tick % bar / beat + 1,
                                  tick % beat / ui_nav_frame_step(frame) + 1};
}

#define UI_NAV_OCTAVE_FIRST 4
#define UI_NAV_OCTAVE_LOW (-1)
#define UI_NAV_OCTAVE_HIGH 9

bool ui_nav_tracker_open(UI_LAYER *ui_layer, UI_STATE *state, UiPurpose purpose,
                         UI_NAV_TRACKER *tracker, ContextId clip){
    UI_NAV_TRACKER opened = {.octave = UI_NAV_OCTAVE_FIRST};
    if(!tracker || !state || !ui_nav_note_session_open(ui_layer, &opened.notes, clip))
        return false;
    ui_nav_tracker_close(ui_layer, state, purpose, tracker);
    if(!ui_layer_state_entry_set(state, clip, purpose, 1))
        return false;
    ui_nav_memo_recall(state, clip, purpose, 0, &opened, sizeof(opened));
    *tracker = opened;
    return true;
}

void ui_nav_tracker_close(UI_LAYER *ui_layer, UI_STATE *state, UiPurpose purpose,
                          UI_NAV_TRACKER *tracker){
    if(!tracker || tracker->notes.clip == CONTEXT_ID_INVALID)
        return;
    // the next layout makes it again
    tracker->notes.frame = (UI_NAV_NOTE_FRAME){0};
    ContextId clip = tracker->notes.clip;
    ui_layer_state_memo_set(ui_layer, state, clip, purpose, 0, tracker, sizeof(*tracker));
    ui_layer_state_entry_remove(state, clip, purpose);
    *tracker = (UI_NAV_TRACKER){0};
}

size_t ui_nav_tracker_column_find(const UI_NAV_TRACKER *tracker, UI_NAV_COLUMN column){
    for(size_t i = 0; tracker && i < tracker->column_count; i++){
        const UI_NAV_COLUMN *open = &tracker->columns[i];
        if(open->kind == column.kind && open->number == column.number &&
           open->lane == column.lane)
            return i;
    }
    return SIZE_MAX;
}

const UI_NAV_COLUMN *ui_nav_tracker_cursor_column(const UI_NAV_TRACKER *tracker){
    return tracker && tracker->cursor_column < tracker->column_count
               ? &tracker->columns[tracker->cursor_column]
               : NULL;
}

// the cursor in the column at index at, on no note until the next layout
static void ui_nav_tracker_cursor_put(UI_NAV_TRACKER *tracker, size_t at){
    tracker->cursor_column = at;
    tracker->notes.cursor.id = 0;
    tracker->notes.frame.at = (DataSeqEvent){0};
}

// column is not open and one a clip can have, so there is room for it
static void ui_nav_tracker_column_insert(UI_NAV_TRACKER *tracker, UI_NAV_COLUMN column,
                                         size_t at){
    UI_NAV_COLUMN *place = &tracker->columns[at];
    memmove(place + 1, place, (tracker->column_count - at) * sizeof(*place));
    *place = column;
    if(tracker->column_count++ > 0 && at <= tracker->cursor_column)
        tracker->cursor_column++;
}

bool ui_nav_tracker_column_open(UI_NAV_TRACKER *tracker, UI_NAV_COLUMN column, size_t at){
    if(!tracker || ui_nav_column_slot(column) == UI_NAV_COLUMNS_MAX)
        return false;
    size_t open = ui_nav_tracker_column_find(tracker, column);
    if(open == SIZE_MAX){
        open = at < tracker->column_count ? at : tracker->column_count;
        ui_nav_tracker_column_insert(tracker, column, open);
    }
    ui_nav_tracker_cursor_put(tracker, open);
    return true;
}

bool ui_nav_tracker_column_close(UI_NAV_TRACKER *tracker, size_t at){
    if(!tracker || at >= tracker->column_count || tracker->column_count == 1)
        return false;
    UI_NAV_COLUMN *place = &tracker->columns[at];
    tracker->column_count--;
    memmove(place, place + 1, (tracker->column_count - at) * sizeof(*place));
    if(at < tracker->cursor_column)
        tracker->cursor_column--;
    else if(at == tracker->cursor_column)
        ui_nav_tracker_cursor_put(tracker, at < tracker->column_count ? at : at - 1);
    return true;
}

void ui_nav_tracker_column_go(UI_NAV_TRACKER *tracker, int64_t at){
    if(!tracker || tracker->column_count == 0)
        return;
    ui_nav_tracker_cursor_put(tracker,
                              (size_t)ui_nav_clamp(at, 0, (int64_t)tracker->column_count - 1));
    ui_nav_note_session_move(&tracker->notes, 0, 0);
}

// where ui_nav_tracker_columns_open_used opens column
static size_t ui_nav_tracker_column_place(const UI_NAV_TRACKER *tracker, UI_NAV_COLUMN column){
    size_t first_lane = tracker->column_count;
    size_t lower = SIZE_MAX;
    for(size_t i = 0; i < tracker->column_count; i++){
        const UI_NAV_COLUMN *open = &tracker->columns[i];
        if(open->kind != DATA_SEQ_NOTE)
            continue;
        if(first_lane == tracker->column_count)
            first_lane = i;
        // a controller's lane is 0, so none is lower
        if(open->lane < column.lane &&
           (lower == SIZE_MAX || open->lane > tracker->columns[lower].lane))
            lower = i;
    }
    return lower == SIZE_MAX ? first_lane : lower + 1;
}

void ui_nav_tracker_columns_open_used(UI_LAYER *ui_layer, UI_NAV_TRACKER *tracker,
                                      uint32_t kinds){
    if(!tracker)
        return;
    ContextId clip = tracker->notes.clip;
    bool used[UI_NAV_COLUMNS_MAX + 1] = {0}; // the last for what no column shows
    UI_NAV_LANES lanes = {0};
    UI_NAV_EVENT_ITER it;
    ui_nav_event_iter_init(&it, ui_layer, clip, 0, ui_nav_clip_ticks(ui_layer, clip), kinds,
                           DATA_SEQ_NUMBER_ANY);
    for(const DataSeqEvent *ev; (ev = ui_nav_event_iter_next(&it));){
        UI_NAV_COLUMN column = {.kind = ev->kind};
        if(ev->kind == DATA_SEQ_NOTE)
            column.lane = ui_nav_lane_take(&lanes, ev);
        else
            column.number = ev->number;
        used[ui_nav_column_slot(column)] = true;
    }
    for(size_t slot = 0; slot < UI_NAV_COLUMNS_MAX; slot++){
        UI_NAV_COLUMN column = ui_nav_column_of_slot(slot);
        if(used[slot] && ui_nav_tracker_column_find(tracker, column) == SIZE_MAX)
            ui_nav_tracker_column_insert(tracker, column,
                                         ui_nav_tracker_column_place(tracker, column));
    }
}

size_t ui_nav_column_events(UI_LAYER *ui_layer, ContextId clip, UI_NAV_COLUMN column){
    if(ui_nav_column_slot(column) == UI_NAV_COLUMNS_MAX)
        return 0;
    uint32_t ticks = ui_nav_clip_ticks(ui_layer, clip);
    if(column.kind != DATA_SEQ_NOTE)
        return ui_layer_context_seq_query(ui_layer, clip, 0, ticks,
                                          DATA_SEQ_KIND_BIT(column.kind), column.number, NULL, 0);
    size_t count = 0;
    UI_NAV_LANES lanes = {0};
    UI_NAV_EVENT_ITER it;
    ui_nav_notes_walk(&it, ui_layer, clip, 0, ticks);
    for(const DataSeqEvent *ev; (ev = ui_nav_event_iter_next(&it));)
        count += ui_nav_lane_take(&lanes, ev) == column.lane;
    return count;
}

// the note starting in the cursor's row and lane: the cursor's own, else the
// first. id 0 for none
static DataSeqEvent ui_nav_cursor_note(UI_LAYER *ui_layer, const UI_NAV_NOTE_SESSION *session){
    const UI_NAV_NOTE_CURSOR *cur = &session->cursor;
    uint32_t from = ui_nav_cursor_row_tick(session);
    DataSeqEvent at = {0};
    UI_NAV_LANES lanes = {0};
    UI_NAV_EVENT_ITER it;
    ui_nav_notes_walk(&it, ui_layer, session->clip, 0, ui_nav_cursor_row_end(session));
    for(const DataSeqEvent *ev; (ev = ui_nav_event_iter_next(&it));){
        uint16_t lane = ui_nav_lane_take(&lanes, ev);
        if(lane == cur->lane && ev->start >= from && (!at.id || ev->id == cur->id))
            at = *ev;
    }
    return at;
}

bool ui_nav_tracker_layout(UI_LAYER *ui_layer, UI_NAV_TRACKER *tracker, uint32_t rows){
    if(!tracker || rows == 0 || !ui_nav_note_session_layout(ui_layer, &tracker->notes, rows))
        return false;
    UI_NAV_NOTE_SESSION *s = &tracker->notes;
    UI_NAV_NOTE_CURSOR *cur = &s->cursor;
    if(cur->id){
        UI_NAV_COLUMN shown_in = {.kind = DATA_SEQ_NOTE, .lane = cur->lane};
        size_t at = ui_nav_tracker_column_find(tracker, shown_in);
        if(at != SIZE_MAX)
            tracker->cursor_column = at;
    }
    const UI_NAV_COLUMN *column = ui_nav_tracker_cursor_column(tracker);
    if(column && column->kind == DATA_SEQ_NOTE){
        cur->lane = column->lane;
        s->frame.at = ui_nav_cursor_note(ui_layer, s);
    }
    cur->id = s->frame.at.id;
    cur->tick = cur->id ? s->frame.at.start : ui_nav_cursor_row_tick(s);
    return true;
}

static void ui_nav_cell_add(UI_NAV_TRACKER_CELL *cell, const DataSeqEvent *ev){
    if(cell->first.id)
        cell->more = true;
    else
        cell->first = *ev;
}

bool ui_nav_tracker_cells(UI_LAYER *ui_layer, const UI_NAV_TRACKER *tracker,
                          const size_t *shown, size_t shown_count, UI_NAV_TRACKER_CELL *cells){
    if(!tracker || (shown_count > 0 && (!shown || !cells)))
        return false;
    for(size_t i = 0; i < shown_count; i++)
        if(shown[i] >= tracker->column_count)
            return false;
    const UI_NAV_NOTE_WINDOW *w = &tracker->notes.window;
    const UI_NAV_NOTE_FRAME *f = &tracker->notes.frame;
    ContextId clip = tracker->notes.clip;
    uint32_t end = ui_nav_note_window_end(w);
    for(size_t i = 0; i < f->rows * shown_count; i++)
        cells[i] = (UI_NAV_TRACKER_CELL){0};

    UI_NAV_TRACKER_CELL *lane_cells[DATA_SEQ_LANES] = {0}; // each shown lane's first row
    UI_NAV_EVENT_ITER it;
    for(size_t i = 0; i < shown_count; i++){
        UI_NAV_COLUMN column = tracker->columns[shown[i]];
        if(column.kind == DATA_SEQ_NOTE){
            lane_cells[column.lane] = &cells[i];
            continue;
        }
        ui_nav_event_iter_init(&it, ui_layer, clip, w->first, end,
                               DATA_SEQ_KIND_BIT(column.kind), column.number);
        uint32_t row;
        for(const DataSeqEvent *ev; (ev = ui_nav_event_iter_next(&it));)
            if(ui_nav_note_window_row(w, ev->start, &row, NULL) && row < f->rows)
                ui_nav_cell_add(&cells[row * shown_count + i], ev);
    }

    UI_NAV_LANES lanes = {0};
    ui_nav_notes_walk(&it, ui_layer, clip, 0, end);
    for(const DataSeqEvent *ev; (ev = ui_nav_event_iter_next(&it));){
        UI_NAV_TRACKER_CELL *cell = lane_cells[ui_nav_lane_take(&lanes, ev)];
        if(!cell)
            continue;
        // a note starting above the window sounds on from its first row
        uint32_t row = 0;
        if(ui_nav_note_window_row(w, ev->start, &row, NULL)){
            if(row < f->rows)
                ui_nav_cell_add(&cell[row * shown_count], ev);
            row++;
        }
        for(; row < f->rows && w->first + (uint64_t)row * f->step < ui_nav_note_end(ev); row++)
            cell[row * shown_count].sounds = true;
    }
    return true;
}

bool ui_nav_tracker_octave(UI_NAV_TRACKER *tracker, int by){
    if(!tracker)
        return false;
    int octave = (int)ui_nav_clamp((int64_t)tracker->octave + by, UI_NAV_OCTAVE_LOW,
                                   UI_NAV_OCTAVE_HIGH);
    if(octave == tracker->octave)
        return false;
    tracker->octave = octave;
    return true;
}

// after an entry the cursor goes a row down, or a jump
static void ui_nav_tracker_entered(UI_NAV_TRACKER *tracker){
    UI_NAV_NOTE_SESSION *s = &tracker->notes;
    if(!s->follow)
        ui_nav_note_session_move(s, tracker->enter_jumps ? 0 : 1, tracker->enter_jumps ? 1 : 0);
}

DataActionResult ui_nav_tracker_enter(UI_LAYER *ui_layer, UI_NAV_TRACKER *tracker,
                                      uint16_t pitch){
    const UI_NAV_COLUMN *column = ui_nav_tracker_cursor_column(tracker);
    if(!column || column->kind != DATA_SEQ_NOTE || pitch > UI_NAV_PITCH_MAX)
        return DATA_ACTION_ERR_INVALID;
    UI_NAV_NOTE_SESSION *s = &tracker->notes;
    DataSeqEvent *at = &s->frame.at;
    DataActionResult result;
    if(at->id){
        UI_NAV_NOTE_SHIFT shift = {.pitch = (int32_t)pitch - at->number};
        DataSeqEdit edits[2];
        result = ui_nav_notes_shift(ui_layer, s->clip, &at->id, 1, &shift, edits);
        if(result == DATA_ACTION_OK){
            at->number = (uint16_t)(at->number + shift.pitch);
            s->velocity = (int32_t)ui_nav_note_velocity(at);
            s->length = ui_nav_note_length(at);
        }
    } else {
        DataSeqEvent note = {.start = ui_nav_cursor_row_tick(s),
                             .length = s->length,
                             .kind = DATA_SEQ_NOTE,
                             .number = pitch,
                             .value = s->velocity,
                             .lane = column->lane};
        result = ui_nav_note_lane_insert(ui_layer, s->clip, &note);
        if(result == DATA_ACTION_OK){
            *at = note;
            s->cursor.id = note.id;
        }
    }
    if(result == DATA_ACTION_OK)
        ui_nav_tracker_entered(tracker);
    return result;
}

DataActionResult ui_nav_tracker_enter_value(UI_LAYER *ui_layer, UI_NAV_TRACKER *tracker,
                                            float value){
    const UI_NAV_COLUMN *column = ui_nav_tracker_cursor_column(tracker);
    if(!column)
        return DATA_ACTION_ERR_INVALID;
    DataActionResult result = ui_nav_note_session_point_set(ui_layer, &tracker->notes,
                                                            column->kind, column->number, &value);
    if(result == DATA_ACTION_OK)
        ui_nav_tracker_entered(tracker);
    return result;
}

DataActionResult ui_nav_tracker_length(UI_LAYER *ui_layer, UI_NAV_TRACKER *tracker,
                                       bool longer){
    if(!tracker)
        return DATA_ACTION_ERR_INVALID;
    UI_NAV_NOTE_SESSION *s = &tracker->notes;
    const DataSeqEvent *at = &s->frame.at;
    uint32_t until = at->id && longer
                         ? ui_nav_note_lane_next(ui_layer, s->clip, s->cursor.lane, at->start)
                         : UINT32_MAX;
    return ui_nav_note_session_length(ui_layer, s, longer, until);
}

DataActionResult ui_nav_tracker_delete(UI_LAYER *ui_layer, UI_NAV_TRACKER *tracker, bool back){
    if(!tracker)
        return DATA_ACTION_ERR_INVALID;
    UI_NAV_NOTE_SESSION *s = &tracker->notes;
    const UI_NAV_COLUMN *column = ui_nav_tracker_cursor_column(tracker);
    DataActionResult result =
        column && column->kind != DATA_SEQ_NOTE
            ? ui_nav_note_session_point_set(ui_layer, s, column->kind, column->number, NULL)
            : ui_nav_note_session_delete(ui_layer, s);
    if(result == DATA_ACTION_OK && tracker->delete_jumps && !s->follow)
        ui_nav_note_session_move(s, 0, back ? -1 : 1);
    return result;
}
