#pragma once
#include "backend/audio_backend.h"
#include "contexts/clap_plugins.h"
#include "contexts/plugins.h"
#include "contexts/sampler.h"
#include "contexts/sequencer.h"
#include "contexts/synth.h"
#include "engine/graph.h"
#include "engine/transport.h"
#include <stdint.h>

// The song file: the transport's, the synth's and the samples' param values,
// the loaded plugins with their own state, the sequencer's tracks with their
// clips and notes, the graph's edges and the exposed ports' links to other
// programs. A song is a folder, <name>/<name>.json with the plugin states in a
// states_<n> folder beside it. Only what is the same every run is saved - a
// plugin URI or CLAP id, a param key, a sample path, a port name, a track's
// place - never a session uid. Every problem is logged. [main-thread]

typedef struct _song SONG;

// a graph node's owner, as given to graph_node_add
typedef struct _song_owner {
    uint64_t tag;
    uint64_t uid;
} SONG_OWNER;

// what a song is made of
typedef struct _song_modules {
    GRAPH *graph;
    AUDIO_BACKEND *backend;
    TRANSPORT *transport;
    SYNTH_DATA *synth;
    SMP_INFO *smp;
    PLUG_INFO *lv2;
    CLAP_PLUG_INFO *clap;
    SEQUENCER *seq;
    // the owners of the nodes every run has: the exposed ports, the sampler
    // and the MIDI clock
    SONG_OWNER root;
    SONG_OWNER sampler;
    SONG_OWNER midi_clock;
    // the tags of the owners whose uid is their own: an oscillator's slot, a
    // plugin's or a track's uid
    uint64_t synth_osc_tag;
    uint64_t lv2_tag;
    uint64_t clap_tag;
    uint64_t seq_track_tag;
} SONG_MODULES;

typedef enum {
    SONG_OK,
    // the path names no song: it ends in '/', is relative with no song
    // folder, does not fit, or is "" with no current song and no song folder
    SONG_INVALID,
    // could not be written or read, or is not a song file
    SONG_FAILED,
} SONG_RESULT;

// song_dir: where a relative path goes, template_path: the song a start and
// song_new load. "" for none, both copied. NULL on failure
SONG *song_init(const SONG_MODULES *modules, const char *song_dir,
                const char *template_path);
// after the plugins are gone: removes the old states folders they may have used
void song_clean(SONG *song);

// save the song at path: a relative one under song_dir, ~ or absolute as it
// is. Its last part names the song folder and the file in it, a ".json" end
// dropped. "" is the current song, or a new dated one in song_dir when there
// is none. A failure leaves the song that was there. Becomes the current song.
// A running plugin may hold paths into the states folder it was loaded from or
// saved to, so those stay until song_load, song_new or song_clean
SONG_RESULT song_save(SONG *song, const char *path);
// replace the song with the one at path, a song folder as song_save takes it
// or its .json file. A file that is not a song changes nothing. Becomes the
// current song. Replacing waits, up to a second, for the audio thread to end
// the old song's notes, also those leaving through the exposed MIDI outputs
SONG_RESULT song_load(SONG *song, const char *path);
// load the template, or without one (or one that is not a song) empty the
// song: no plugins, samples, tracks or edges, the transport's and the synth's
// params at their defaults and the MIDI clock wired to the exposed
// AUDIO_BACKEND_MIDI_CLOCK_OUT. Leaves no current song. Waits as song_load
void song_new(SONG *song);
// lilv links an LV2 state in dir to the files outside of it. A link into a
// song's states folder, which goes with the plugins or a later save, is
// replaced by a copy of its file. false (logged) when a copy failed
bool song_links_copy(const char *dir);
