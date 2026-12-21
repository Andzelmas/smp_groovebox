#pragma once
#include "../engine/graph.h"
#include "../engine/transport.h"
#include "../structs.h"
#include "../util_funcs/tree_index.h"
#include "../window/host_window.h"
#include "params.h"
#include <limits.h>
#include <stdbool.h>
#include <stdlib.h>

enum PlugStatus { plug_failed_malloc, plug_failed_world_init };
// enum that holds the error statutes of the plugin
typedef enum PlugStatus plug_status_t;
// plugin port
typedef struct _plug_port PLUG_PORT;
// the single plugin that has plugin instance and plugin data
typedef struct _plug_plug PLUG_PLUG;
// the plugin object, that will holds the lilv world etc.
typedef struct _plug_info PLUG_INFO;
// the event buffer struct for atom sequences
typedef struct _plug_evbuf_impl PLUG_EVBUF;
// the event iterator for PLUG_EVBUF
typedef struct _plug_evbuf_iterator_impl PLUG_EVBUF_ITERATOR;

// inititialize the plugin host data. A plugin is a node of graph, owned by
// (owner_tag, the plugin's uid). time:Position follows transport. Plugin UIs
// are shown with hwin
PLUG_INFO *plug_init(uint32_t block_length, SAMPLE_T samplerate,
                     plug_status_t *plug_errors, GRAPH *graph,
                     TRANSPORT *transport, HWIN_SYS *hwin,
                     uint64_t owner_tag);

// Scans the installed plugins and (re)builds the list of them on plug_data.
// Safe to call again while plugins are loaded. A plugin keeps its key across
// rebuilds; lilv does not forget an uninstalled one, so it stays listed.
// Loaded plugins read their presets again on the next browse
int plug_plugin_list_init(PLUG_INFO *plug_data);

// return how many plugins are in the catalogue built by plug_plugin_list_init
unsigned int plug_plugin_list_count(PLUG_INFO *plug_data);

// return an item from the the plugin list, it can be used to load a plugin
void *plug_plugin_list_item_get(PLUG_INFO *plug_data, unsigned int idx);

// return the display name of the plugin list item. The string is owned by
// the catalogue entry and stays valid until the next plug_plugin_list_init.
// Returns NULL on error.
const char *plug_plugin_list_item_name(void *plug_list_item);

// key of the plugin list item, the same for the same plugin across
// plug_plugin_list_init calls. Never 0 for a listed item, 0 on error
uint64_t plug_plugin_list_item_key(void *plug_list_item);

// the listed item with this key, NULL when the current list has none
void *plug_plugin_list_item_by_key(PLUG_INFO *plug_data, uint64_t key);

// the listed plugin with this URI, NULL when the current list has none
void *plug_plugin_list_item_by_uri(PLUG_INFO *plug_data, const char *uri);

// presets --------------------------------------------------
// A loaded plugin's presets, browsed one level at a time: categories first -
// "User" with the ones plug_plugin_preset_save saved, then banks - then the
// presets outside any. branch is 0 for the top level, or a category row's
// key. Built the first time it is browsed and kept until
// plug_plugin_list_init, a preset save or the plugin is removed. A row's name
// is valid until then too.
size_t plug_plugin_presets_level_count(void *plug, uint64_t branch);
bool plug_plugin_presets_level_at(void *plug, uint64_t branch, size_t idx,
                                  TREE_ROW *out);

// load the preset with this key (a preset row's key). 0 on success, -1 when
// it failed to load, -2 when no preset has this key
int plug_plugin_preset_load(void *plug, uint64_t key);

// save the plugin's current state as a preset named name, a bundle in ~/.lv2
// - it replaces the preset saved under the same name. Every instance of the
// plugin lists it under "User", a name like "keys/piano_1" in categories
// there. 0 on success with the bundle's path in out_dir, -1 when it failed to
// save, -2 for an empty name or one ending in '/'
int plug_plugin_preset_save(void *plug, const char *name,
                            char out_dir[MAX_PATH_STRING]);
//--------------------------------------------------

// save the plugin's current state into the folder dir, made when missing.
// Files the plugin saves land there, other files it uses are linked there. 0
// on success, -1 on failure (logged)
int plug_plugin_state_save(void *plug, const char *dir);
// restore a state plug_plugin_state_save saved in dir, the plugin paused
// meanwhile. 0 on success, -1 when it could not be read or is another
// plugin's
int plug_plugin_state_load(void *plug, const char *dir);
// the plugin's current state as text in a malloc'ed *data, its NUL counted in
// *size. The files it uses stay as the paths it gives, one it would make for
// the state is left out. 0 on success, -1 on failure
int plug_plugin_state_get(void *plug, void **data, size_t *size);
// restore a state plug_plugin_state_get gave, the plugin paused meanwhile. 0
// on success, -1 when it can not be read or is another plugin's
int plug_plugin_state_set(void *plug, const void *data, size_t size);

// read the main-thread audio-thread comm messages and launch apropriate
// functions (stop, start processes etc.)
int plug_read_rt_to_ui_messages(PLUG_INFO *plug_data);
int plug_read_ui_to_rt_messages(PLUG_INFO *plug_data);

// a place past every loaded plugin
#define PLUG_PLACE_END UINT_MAX
// initialize a plugin instance. uid: 0 for a new one, else one handed out
// before that no loaded plugin has. num: its number among the loaded ones of
// its name, 0 or a used one gives the lowest free. place: its index in load
// order, past the last puts it last. On success returns its identity uid
// (always > 0, matching plug_plugin_uid); on failure returns 0.
uint32_t plug_load_and_activate(void *plugin_item, uint32_t uid, uint32_t num,
                                unsigned int place);

// the idx-th loaded plugin in load order, NULL past the last
void *plug_plugin_return(PLUG_INFO *plug_data, unsigned int idx);

// the loaded plugin with this uid, NULL when none has it
void *plug_plugin_find_uid(PLUG_INFO *plug_data, uint32_t uid);

// return the plugin display name from user_data.
// the returned string is owned by the plugin and stays valid until the plugin
// is removed. returns NULL on error.
const char *plug_plugin_name(void *plug);

// the number in its display name among the loaded ones of its name, from 1. 0
// on error
uint32_t plug_plugin_num(void *plug);

// the plugin's URI, the same every run. Valid until the plugin is removed,
// NULL on error
const char *plug_plugin_uri(void *plug);

// return the plugin's monotonic identity uid (0 on error). Assigned at load,
// a removed one's comes back only when a load is given it.
uint32_t plug_plugin_uid(void *plug);

// [main-thread] the plugin's latency in frames, 0 for none or on error
uint32_t plug_plugin_latency(void *plug);
// [main-thread] did the latency change since the last call
bool plug_plugin_latency_changed(void *plug);

// [main-thread] the plugin has a UI the host can show, known at load
bool plug_plugin_gui_available(void *plug);
// [main-thread] its UI is shown
bool plug_plugin_gui_shown(void *plug);
// [main-thread] did the shown state change since the last call
bool plug_plugin_gui_changed(void *plug);
// [main-thread] show the UI, or hide a shown one. 0 on success, -1 on a
// failure (logged)
int plug_plugin_gui_toggle(void *plug);

// return this plugin instance's own param container, NULL on error/none yet
PRM_CONTAIN *plug_plugin_param_container(void *plug);

// check if the plugins array changed (became dirty)
bool plug_plugins_is_dirty(PLUG_INFO *plug_data);

// [main-thread] the values plugins are instantiated with. Every loaded plugin
// gets a new instance, its state carried over; one that fails is removed.
// A plugin runs nothing for nframes != block_length. 0 on success, -1 when a
// plugin was removed
int plug_audio_config_set(PLUG_INFO *plug_data, SAMPLE_T sample_rate,
                          uint32_t block_length);

// the plugin's node process: connect the ports, run one plugin for nframes
// and update its output ports, on [audio-thread]. true if it wrote its
// outputs this cycle (false: stopped)
bool plug_plugin_process_rt(void *plug, NFRAMES_T nframes);

// stop processing the plugin and remove it.
// plugin will be stopped on [audio-thread], if there is no [audio-thread] this
// can result in an infinite loop
int plug_stop_and_remove_plug(void *plug);

// clean the plug_data memory
void plug_clean_memory(PLUG_INFO *plug_data);
