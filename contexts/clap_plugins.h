#pragma once
#include <limits.h>
#include <stdbool.h>
#include "../engine/graph.h"
#include "../engine/transport.h"
#include "../structs.h"
#include "../util_funcs/tree_index.h"
#include "../window/host_window.h"
#include "params.h"

enum ClapPlugStatus {
    clap_plug_failed_malloc = -1,
};

typedef enum ClapPlugStatus clap_plug_status_t;

typedef struct _clap_plug_info
    CLAP_PLUG_INFO; // the struct that holds all the plugin info

// read the ui_to_rt messages on the [audio-thread] and call functions to stop
// or start processing the plugin or the whole clap context.
int clap_read_ui_to_rt_messages(CLAP_PLUG_INFO *plug_data);

// read the rt_to_ui messages on the [main-thread] and call functions to
// restart, activate, write to log and similar main thread functions. some of
// these called functions will block main-thread, to wait for the plugin or the
// whole process to stop.
int clap_read_rt_to_ui_messages(CLAP_PLUG_INFO *plug_data);

// epoll fd mirroring every plugin's registered posix-fd (read/error interest
// only - see clap_plug_ext_register_fd) and timer-support fds; -1 if it could
// not be made. Readable means a clap_read_rt_to_ui_messages call is due -
// never read this fd itself, the individual timerfds are drained there.
int clap_plug_wake_fd(CLAP_PLUG_INFO *plug_data);

// presets --------------------------------------------------
// A loaded plugin's presets from its preset-discovery factory, and the ones
// clap_plug_preset_save saved in a "User" category, browsed one level at a
// time: categories first (a location, then its sub directories), then
// presets. branch is 0 for the top level, or a category row's key. Built the
// first time it is browsed and kept until clap_plug_plugin_list_init or the
// plugin is removed - a preset save adds to it. A row's name is valid until
// then too.
size_t clap_plug_presets_level_count(void *plug, uint64_t branch);
bool clap_plug_presets_level_at(void *plug, uint64_t branch, size_t idx,
                                TREE_ROW *out);

// load the preset with this key (a preset row's key) through the plugin's
// preset-load extension, or its state extension for a preset the host saved.
// 0 on success, -1 when it failed to load, -2 when no preset has this key
int clap_plug_preset_load(void *plug, uint64_t key);

// [main-thread] the plugin has a state extension and there is a folder for
// the presets the host saves
bool clap_plug_preset_can_save(void *plug);

// [main-thread] the plugin has a state extension
bool clap_plug_state_available(void *plug);
// [main-thread] save the plugin's state for a project into a file at path,
// replacing a file there. 0 on success, -1 when the plugin has no state
// extension or it could not be saved (logged)
int clap_plug_state_save(void *plug, const char *path);
// [main-thread] load a state clap_plug_state_save saved at path. 0 on
// success, -1 when the plugin has no state extension, the file is not one of
// its states or it did not load (logged)
int clap_plug_state_load(void *plug, const char *path);
// [main-thread] the plugin's state for a project in a malloc'ed *data, NULL
// for an empty one. 0 on success, -1 when the plugin has no state extension or
// did not save (logged)
int clap_plug_state_get(void *plug, void **data, size_t *size);
// [main-thread] load a state clap_plug_state_get gave. 0 on success, -1 when
// the plugin has no state extension or did not load it
int clap_plug_state_set(void *plug, const void *data, size_t size);

// [main-thread] save the plugin's state as a preset named name, in the host's
// preset folder - it replaces the preset saved under the same name. Every
// instance of the plugin lists it under "User", a name like "keys/piano_1" in
// categories there. 0 on success, -1 when it could not be saved, -2 for an
// empty name or one ending in '/'
int clap_plug_preset_save(void *plug, const char *name);
//--------------------------------------------------

// initiate the main plugin data struct. A plugin is a node of graph, owned by
// (owner_tag, the plugin's uid). clap_process.transport follows transport.
// Plugin GUIs are shown with hwin. The host saves presets in preset_dir, a
// folder per plugin; NULL or "" saves none
CLAP_PLUG_INFO *clap_plug_init(uint32_t min_buffer_size,
                               uint32_t max_buffer_size, SAMPLE_T samplerate,
                               clap_plug_status_t *plug_error, GRAPH *graph,
                               TRANSPORT *transport, HWIN_SYS *hwin,
                               uint64_t owner_tag, const char *preset_dir);

// [main-thread] the values plugins are activated with. Every activated plugin
// restarts with them. A plugin runs nothing for nframes outside [min, max].
// 0 on success, -1 when a plugin did not activate again
int clap_plug_audio_config_set(CLAP_PLUG_INFO *plug_data, SAMPLE_T sample_rate,
                               uint32_t min_buffer_size,
                               uint32_t max_buffer_size);

// Scans the clap paths and (re)builds the list of available plugins.
// Safe to call again while plugins are loaded. A plugin keeps its key across
// rebuilds. Loaded plugins read their presets again on the next browse
int clap_plug_plugin_list_init(CLAP_PLUG_INFO *plug_data);

// return how many plugins are in the catalogue built by
// clap_plug_plugin_list_init
unsigned int clap_plug_plugin_list_count(CLAP_PLUG_INFO *plug_data);

// get one item from the plugin_list
void *clap_plug_plugin_list_item_get(CLAP_PLUG_INFO *plug_data, unsigned int idx);

// return the display name of the plugin list item. The string is owned by
// the catalogue entry and stays valid until the next
// clap_plug_plugin_list_init. Returns NULL on error.
const char *clap_plug_plugin_list_item_name(void *plugin_item);

// key of the plugin list item, the same for the same plugin (descriptor id)
// across clap_plug_plugin_list_init calls. Never 0 for a listed item, 0 on
// error
uint64_t clap_plug_plugin_list_item_key(void *plugin_item);

// the listed item with this key, NULL when the current list has none
void *clap_plug_plugin_list_item_by_key(CLAP_PLUG_INFO *plug_data,
                                        uint64_t key);

// the listed plugin with this descriptor id, NULL when the current list has
// none
void *clap_plug_plugin_list_item_by_id(CLAP_PLUG_INFO *plug_data,
                                       const char *id);

// a place past every loaded plugin
#define CLAP_PLUG_PLACE_END UINT_MAX
// initiate and load plugin from the plugin_list_item. uid: 0 for a new one,
// else one handed out before that no loaded plugin has. num: its number among
// the loaded ones of its name, 0 or a used one gives the lowest free. place:
// its index in load order, past the last puts it last. On success returns its
// identity uid (always > 0, matching clap_plug_plugin_uid); on failure
// returns 0.
uint32_t clap_plug_load_and_activate(void *plugin_item, uint32_t uid,
                                     uint32_t num, unsigned int place);

// the idx-th loaded plugin in load order, NULL past the last
void *clap_plug_plugin_return(CLAP_PLUG_INFO *plug_data, unsigned int idx);

// the loaded plugin with this uid, NULL when none has it
void *clap_plug_plugin_find_uid(CLAP_PLUG_INFO *plug_data, uint32_t uid);

// return the plugin display name from user_data.
// the returned string is owned by the plugin and stays valid until the plugin
// is removed. returns NULL on error.
const char *clap_plug_plugin_name(void *plug);

// the number in its display name among the loaded ones of its name, from 1. 0
// on error
uint32_t clap_plug_plugin_num(void *plug);

// the plugin's descriptor id, the same every run. Valid until the plugin is
// removed, NULL on error
const char *clap_plug_plugin_id(void *plug);

// return the plugin's monotonic identity uid (0 on error). Assigned at load,
// a removed one's comes back only when a load is given it.
uint32_t clap_plug_plugin_uid(void *plug);

// [main-thread] the plugin's latency in frames, 0 for none or on error
uint32_t clap_plug_plugin_latency(void *plug);
// [main-thread] did the latency change since the last call
bool clap_plug_plugin_latency_changed(void *plug);

// [main-thread] the plugin has a GUI the host can show, known at load
bool clap_plug_plugin_gui_available(void *plug);
// [main-thread] its GUI is shown
bool clap_plug_plugin_gui_shown(void *plug);
// [main-thread] did the shown state change since the last call
bool clap_plug_plugin_gui_changed(void *plug);
// [main-thread] show the GUI, or hide a shown one. 0 on success, -1 on a
// failure (logged)
int clap_plug_plugin_gui_toggle(void *plug);

// return if the plugins array is dirty - if it changed
bool clap_plug_plugins_is_dirty(CLAP_PLUG_INFO *plug_data);

// return this plugin instance's own param container, NULL on error/none yet
PRM_CONTAIN *clap_plug_plugin_param_container(void *plug);

// the plugin's node process: process one plugin on the [audio-thread].
// true if it wrote its outputs this cycle (false: stopped, sleeping, error)
bool clap_plug_plugin_process_rt(void *plug, NFRAMES_T nframes);

// remove the clap plugin
int clap_plug_plug_stop_and_clean(void *plug);

// clean the plugin struct and free memory
void clap_plug_clean_memory(CLAP_PLUG_INFO *plug_data);
