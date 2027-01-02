#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "../structs.h"
#include "../util_funcs/control_buf.h"
#include "../util_funcs/midi_buf.h"

// The app's own routing: nodes, their ports and the edges between them. The
// edges never form a loop between nodes. Knows no backend. Every function here
// is [main-thread], except the *_rt ones.
// A MIDI edge that goes - disconnected, its source port or node removed -
// leaves no note on and no sustain pedal, pitch bend or channel pressure off
// rest at an input that stays: from the next plan's first cycle the input gets
// note-offs, CC64 0, a centred bend and pressure 0 for what arrived through
// the edge and was not ended. What another source of the input holds too ends
// with them.
// A control edge carries param records (control_buf.h). It remembers which
// {source, param} pairs it plays, GRAPH_CONTROL_PAIRS_MAX at most: the values
// of more do not pass, nor does a release of a pair it does not play. When it
// goes the input gets a CONTROL_RELEASE for each pair, in the same way; what
// other sources play goes on. A source reaches an input through one edge only.

// {source, param} pairs one control edge plays at a time
#define GRAPH_CONTROL_PAIRS_MAX 256

typedef struct _graph GRAPH;
typedef struct _graph_node GRAPH_NODE;
typedef struct _graph_port GRAPH_PORT;

// true = wrote its outputs this cycle, false = the plan zeroes / empties them
typedef bool (*GRAPH_PROCESS_FN)(void *user_data, NFRAMES_T nframes);
// gets a removed node's user_data, see graph_node_remove
typedef void (*GRAPH_RELEASE_FN)(void *user_data);

// what a node is to the graph. CAPTURE and PLAYBACK are the backend's
// endpoints: a capture node's outputs bring audio / MIDI in from outside the
// graph, a playback node's inputs take it out. A capture node has no inputs,
// a playback node no outputs
typedef enum {
    GRAPH_NODE_PLAIN = 0,
    GRAPH_NODE_CAPTURE,
    GRAPH_NODE_PLAYBACK,
} GraphNodeKind;

// frames, the shortest and the longest of the paths it covers
typedef struct {
    uint32_t min;
    uint32_t max;
} GraphLatencyRange;

// frames, over the paths it covers. Not reached: no path
typedef struct {
    GraphLatencyRange range;
    bool reached;
} GraphLatencyPath;

// which list to read. ALL is every audio and MIDI port; the others are the
// ports a source of the opposite flow and the same type can be connected to.
// The control ports are in their own lists only: what a user connects, a song
// saves and undo restores are ALL's
typedef enum {
    GRAPH_PORT_LIST_ALL = 0,
    GRAPH_PORT_LIST_OUT_AUDIO,
    GRAPH_PORT_LIST_OUT_MIDI,
    GRAPH_PORT_LIST_IN_AUDIO,
    GRAPH_PORT_LIST_IN_MIDI,
    GRAPH_PORT_LIST_OUT_CONTROL,
    GRAPH_PORT_LIST_IN_CONTROL,
    GRAPH_PORT_LIST_COUNT
} GraphPortList;

// one port. name is borrowed, valid until the port is renamed or removed
typedef struct _graph_port_info {
    const char *name;
    uint64_t key;      // minted per (owner, name): stable for the session, a
                       // port re-created under the same owner and name gets
                       // it back. Never saved
    unsigned int type; // PORT_TYPE_AUDIO, PORT_TYPE_MIDI or PORT_TYPE_CONTROL
    unsigned int flow; // PORT_FLOW_OUTPUT or PORT_FLOW_INPUT
    // the node's owner, as given to graph_node_add
    uint64_t owner_tag;
    uint64_t owner_uid;
} GraphPortInfo;

// max_buffer_size: frames an audio port's buffer holds. NULL on failure
GRAPH *graph_new(uint32_t max_buffer_size);
// graph_process_rt must not run any more
void graph_free(GRAPH *graph);

// bumped by every change to nodes (latency too), ports or edges
uint64_t graph_generation(const GRAPH *graph);

// new audio buffers of max_buffer_size frames for every port, used from the
// next plan on; the old ones are freed once no plan runs them. 0 on success,
// -1 on failure - nothing changed
int graph_max_buffer_size_set(GRAPH *graph, uint32_t max_buffer_size);

// owner_tag/owner_uid name what the node belongs to - the graph interprets
// neither, it hands them back on its ports' GraphPortInfo. Both must be final,
// owner_tag non-zero. Nodes may share an owner. process may be NULL
GRAPH_NODE *graph_node_add(GRAPH *graph, uint64_t owner_tag,
                           uint64_t owner_uid, GraphNodeKind kind,
                           GRAPH_PROCESS_FN process, void *user_data);
// its ports and their edges go with it. The plan running may call process
// until a newer one is acked: release gets user_data on [main-thread] once
// none does, in graph_plan_update or graph_free. Without a release, stop the
// owner first and keep user_data valid
void graph_node_remove(GRAPH *graph, GRAPH_NODE *node,
                       GRAPH_RELEASE_FN release);
// the node's processing latency, 0 for a new node. A change bumps the
// generation
void graph_node_latency_set(GRAPH *graph, GRAPH_NODE *node, uint32_t frames);
// whether the edges get latency compensation delays, off for a new graph: the
// audio edges, the control edges, and the MIDI edges into a playback node. A
// change bumps the generation
void graph_compensation_set(GRAPH *graph, bool on);
// an endpoint port's latency outside the graph: a capture node output's since
// the audio interface, a playback node input's until it. Not reached (a new
// port's): linked to nothing outside, its paths count for no port. Only
// graph_port_latency_rt uses it. A change bumps the generation
void graph_endpoint_latency_set(GRAPH *graph, GRAPH_PORT *port,
                                GraphLatencyPath outside);

// type PORT_TYPE_AUDIO, PORT_TYPE_MIDI or PORT_TYPE_CONTROL, flow
// PORT_FLOW_INPUT or PORT_FLOW_OUTPUT. name is copied, unique among the ports
// of the node's owner. NULL on failure, a taken name or a flow the node's kind
// has not
GRAPH_PORT *graph_port_create(GRAPH *graph, GRAPH_NODE *node,
                              unsigned int type, unsigned int flow,
                              const char *name);
// its edges go with it. The owner stops reading it (graph_port_*_rt) first
void graph_port_remove(GRAPH *graph, GRAPH_PORT *port);
// keeps the key, unless the owner had a removed port of that name - then that
// port's key. 0 on success, -1 on failure or a taken name
int graph_port_rename(GRAPH *graph, GRAPH_PORT *port, const char *name);

size_t graph_port_count(const GRAPH *graph, GraphPortList list);
bool graph_port_at(const GRAPH *graph, GraphPortList list, size_t idx,
                   GraphPortInfo *out);
bool graph_port_by_key(const GRAPH *graph, uint64_t key, GraphPortInfo *out);
// the key of the owner's port of that name, 0 when there is none
uint64_t graph_port_find(const GRAPH *graph, uint64_t owner_tag,
                         uint64_t owner_uid, const char *name);
// ports the one named by key is connected to, in connection order
size_t graph_port_connection_count(const GRAPH *graph, uint64_t key);
bool graph_port_connection_at(const GRAPH *graph, uint64_t key, size_t idx,
                              GraphPortInfo *out);
bool graph_port_keys_connected(const GRAPH *graph, uint64_t key_a,
                               uint64_t key_b);
// whether graph_connect_keys takes the pair, true when already connected
bool graph_port_keys_connectable(const GRAPH *graph, uint64_t key_a,
                                 uint64_t key_b);
// the ports graph_connect_keys takes with the one named by source_key, linked
// ones included, in list order. Empty for an unknown source. One cached list,
// rebuilt when the source or the graph generation changes
size_t graph_peer_count(GRAPH *graph, uint64_t source_key);
bool graph_peer_at(GRAPH *graph, uint64_t source_key, size_t idx,
                   GraphPortInfo *out);
// an edge from an output to an input of the same type, either order. Refused
// when it closes a loop (a node feeding itself, directly or through others) or
// gives a MIDI input more than MIDI_BUF_MERGE_MAX or a control input more than
// CONTROL_BUF_MERGE_MAX sources. 0 on success or when already connected
int graph_connect_keys(GRAPH *graph, uint64_t key_a, uint64_t key_b);
// 0 when the edge was there
int graph_disconnect_keys(GRAPH *graph, uint64_t key_a, uint64_t key_b);

// builds a new plan when the graph changed since the last one and hands it to
// graph_process_rt; frees old plans and removed ports once it no longer runs
// them. Call regularly. -1 when the build failed - the old plan stays, the
// next call retries
int graph_plan_update(GRAPH *graph);
// whether a cycle has run the newest plan through, and the MIDI and control
// edges dropped up to it have ended what they left on. True without a plan
bool graph_plan_ran(const GRAPH *graph);
// how many cycles ran a plan through, wraps
unsigned int graph_cycles(const GRAPH *graph);

// as of the newest plan: the node latencies and the edges' compensation delays
// summed along each path from `from`, a capture node's output, to `to`, a
// playback node's input - the nodes between them. from NULL: the paths
// starting at a node without connected inputs that is no capture node, that
// node counted; to NULL: the paths ending at one without connected outputs
// that is no playback node, counted too. Unconnected ports and control edges
// join no path. false when there is none
bool graph_latency_path(const GRAPH *graph, const GRAPH_PORT *from,
                        const GRAPH_PORT *to, GraphLatencyRange *out);

// widen path to cover range, or start it with range
void graph_latency_join(GraphLatencyPath *path, GraphLatencyRange range);

// [audio-thread] one cycle of the newest plan: the nodes in edge order, each
// once its inputs are ready. Runs nothing for nframes > the max_buffer_size
// the plan was built with
void graph_process_rt(GRAPH *graph, NFRAMES_T nframes);

// fn gets each MIDI port whose buffer dropped events since the last call; an
// input also for the compensation delays of its edges
typedef void (*GRAPH_DROPS_FN)(void *arg, const GraphPortInfo *port,
                               uint32_t dropped);
void graph_midi_drops_take(GRAPH *graph, GRAPH_DROPS_FN fn, void *arg);
// the same for the control ports' records
void graph_control_drops_take(GRAPH *graph, GRAPH_DROPS_FN fn, void *arg);
// fn gets each control edge that had a value for a pair past
// GRAPH_CONTROL_PAIRS_MAX, once per edge
typedef void (*GRAPH_REFUSED_FN)(void *arg, const GraphPortInfo *from,
                                 const GraphPortInfo *to);
void graph_control_refused_take(GRAPH *graph, GRAPH_REFUSED_FN fn, void *arg);

// fn gets each edge of a newly built plan whose latency compensation delay was
// clamped: needed frames, held at max. Once per plan, after graph_plan_update
typedef void (*GRAPH_CLAMPS_FN)(void *arg, const GraphPortInfo *from,
                                const GraphPortInfo *to, uint32_t needed,
                                uint32_t max);
void graph_delay_clamps_take(GRAPH *graph, GRAPH_CLAMPS_FN fn, void *arg);

// [audio-thread] inside its node's process: the port's buffer this cycle,
// NULL for the other types. An input's is read-only: silence / empty without
// sources, the source's own with one undelayed, else their sum - a source
// through its edge's compensation delay. A MIDI input's messages for a removed
// edge come first, at frame 0, in the room its sources leave - the rest in the
// next cycles. A control input's releases come before its sources' records, at
// frame 0. A MIDI or control output is cleared for nframes before the node runs
SAMPLE_T *graph_port_audio_rt(const GRAPH_PORT *port);
MIDI_BUF *graph_port_midi_rt(const GRAPH_PORT *port);
CONTROL_BUF *graph_port_control_rt(const GRAPH_PORT *port);
// [audio-thread] inside its node's process, as of the plan running: an input's
// latency since the audio interface, an output's until it - the endpoints'
// outside latency + the node latencies and compensation delays on the way. A
// path from (to) a node without connected inputs (outputs) that is no endpoint
// starts (ends) at 0. Control edges count for the control ports only. {0, 0}
// without a path
GraphLatencyRange graph_port_latency_rt(const GRAPH_PORT *port);
// [audio-thread] inside its node's process, as of the plan running: the
// largest compensation delay on the port's edges, frames
uint32_t graph_port_delay_rt(const GRAPH_PORT *port);
// [audio-thread] inside its node's process, on a MIDI output: its edges'
// compensation delays drop the events they hold, this cycle's go through
// undelayed. A MIDI delay keeps what it holds across a change of it; this
// drops it
void graph_port_midi_flush_rt(GRAPH_PORT *port);
