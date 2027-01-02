#include "graph.h"
#include "../types.h"
#include "../util_funcs/control_buf.h"
#include "../util_funcs/intern_table.h"
#include "../util_funcs/midi_buf.h"
#include <inttypes.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

// frames, the longest delay an edge gets
#define COMP_MAX (1U << 18)
// bytes an event line holds. A short message takes 16: the fastest clock (400 a
// second, 500 bpm in halves) over COMP_MAX frames fits down to 6.4 kHz, a full
// cycle's buffer on top. Of param records, 40 bytes each, some 6700
#define LINE_BYTES (COMP_MAX + 2 * MIDI_PORT_BUF_SIZE)
// an event line's records start on it
#define LINE_REC_ALIGN 8
// a record's size: the rest of the ring is unused, the next is at 0
#define LINE_REC_SKIP UINT32_MAX
// a bit per (channel, pitch)
#define HELD_WORDS (16 * 128 / 64)

// heap record, never moves while it exists
struct _graph_port {
    GRAPH_NODE *node;
    char *name;
    uint64_t key;
    unsigned int type;
    unsigned int flow;
    // by type. An output's, written by its node; an input's from its 2nd
    // source or a delayed one on (control: from its 1st), the sum
    SAMPLE_T *buffer;         // max_buffer_size frames
    MIDI_BUF *midi_buf;       // MIDI_PORT_BUF_SIZE bytes
    CONTROL_BUF *control_buf; // CONTROL_PORT_BUF_RECS records
    // [audio-thread] the cycle's buffer, by type, set by the plan before the
    // node runs - what graph_port_*_rt return
    SAMPLE_T *rt_buffer;
    MIDI_BUF *rt_midi_buf;
    CONTROL_BUF *rt_control_buf;
    // [audio-thread] the plan's latency and largest edge delay for it, set
    // with the rt buffer; a MIDI output's, whether its lines flush this cycle
    GraphLatencyRange rt_latency;
    uint32_t rt_delay;
    bool rt_flush;
    // an endpoint's latency outside the graph, see graph_endpoint_latency_set
    GraphLatencyPath outside;
    // the other end of each edge, in connection order
    GRAPH_PORT **peers;
    size_t peer_count;
    size_t peer_max;
    // removed: freed once the ack reaches free_at
    GRAPH_PORT *retired_next;
    unsigned int free_at;
    // latency_walk scratch: the paths it counts that reach here
    GraphLatencyPath walk;
    // its index in a plan's ports: plan_lines_build sets the newest plan's,
    // plan_delays_build and plan_latency_build the one they build
    size_t plan_index;
};

struct _graph_node {
    uint64_t owner_tag;
    uint64_t owner_uid;
    GraphNodeKind kind;
    GRAPH_PROCESS_FN process;
    void *user_data;
    uint32_t latency; // frames
    bool visited;     // node_reaches scratch, false between calls
    size_t pending;   // plan_build scratch: in edges not ordered yet
    GRAPH_PORT **ports;
    size_t port_count;
    size_t port_max;
    // removed with a release: released once the ack reaches free_at
    GRAPH_RELEASE_FN release;
    GRAPH_NODE *retired_next;
    unsigned int free_at;
};

// one port of a plan node, its buffers copied from the GRAPH_PORT
typedef struct {
    GRAPH_PORT *port; // [audio-thread] sets only its rt slot
    unsigned int type;
    SAMPLE_T *buffer;
    MIDI_BUF *midi_buf;
    CONTROL_BUF *control_buf;
    // an input's sources in connection order, into GRAPH_PLAN.audio_srcs or
    // event_srcs by type
    size_t src_first;
    size_t src_count;
    // frames: an input's since the audio interface, an output's until it
    GraphLatencyRange latency;
    // frames, the largest delay on its edges
    uint32_t delay;
    // a MIDI or control input's dropped edges to end, into GRAPH_PLAN.ends
    size_t end_first;
    size_t end_count;
} PLAN_PORT;

typedef struct {
    GRAPH_PROCESS_FN process;
    void *user_data;
    size_t port_first; // into GRAPH_PLAN.ports: the inputs, then the outputs
    size_t in_count;
    size_t out_count;
} PLAN_NODE;

// an edge whose delay was clamped at COMP_MAX
typedef struct {
    GRAPH_PORT *from;
    GRAPH_PORT *to;
    uint32_t needed; // frames
} PLAN_CLAMP;

// an audio edge's delay, shared by the plans that keep the edge with it. Only
// one of them runs at a time
typedef struct {
    const GRAPH_PORT *from; // the edge's source
    uint32_t delay;         // frames, > 0
    uint32_t len;           // frames buf holds, delay + max_frames at least
    unsigned int plans;     // [main-thread] holding it, freed at 0
    uint32_t pos;           // [audio-thread] where the next frame goes
    SAMPLE_T buf[];         // [audio-thread]
} DELAY_LINE;

// a held event in an EVENT_LINE's ring, its bytes right after it
typedef struct {
    uint32_t due;  // the line's frame it goes out at
    uint32_t size; // or LINE_REC_SKIP
} LINE_REC;

// a MIDI or control edge's delay, shared by the plans that keep the edge, at
// any delay - what it holds goes out at the delay it was pushed with. Only one
// of the plans runs at a time
typedef struct {
    const GRAPH_PORT *from; // the edge's source
    unsigned int plans;     // [main-thread] holding it, freed at 0
    // [audio-thread] the cycle's due events, by the edge's type
    MIDI_BUF *midi_out;
    CONTROL_BUF *control_out;
    // events the full ring refused: [audio-thread] counts, [main-thread] takes
    atomic_uint dropped;
    // [audio-thread]: frames run (wraps), the ring's oldest record, where the
    // next goes, bytes in use
    uint32_t now;
    uint32_t head;
    uint32_t tail;
    uint32_t used;
    uint8_t ring[]; // LINE_BYTES
} EVENT_LINE;

// a param its source plays through a control edge
typedef struct {
    uint32_t param;
    uint32_t source_tag;
    uint32_t source_uid;
    bool owed; // its release found no room yet
} CONTROL_PAIR;

// what a full table of pairs did: [audio-thread] refuses, [main-thread] tells
enum { REFUSED_NONE = 0, REFUSED_SOME, REFUSED_TOLD };

// the notes a MIDI edge left on and the controllers it left off rest at its
// input, or the pairs a control edge plays there, past its delay. Shared by the
// plans that keep the edge; the plans after it is dropped end them there
typedef struct {
    const GRAPH_PORT *from; // the edge's source, compared only
    unsigned int plans;     // [main-thread] holding it, freed at 0
    // [audio-thread] (channel, pitch) on, controllers off rest
    uint64_t notes[HELD_WORDS];
    MIDI_CTL_HELD ctls;
    // [audio-thread] pairs in use, where the next search starts
    uint32_t pair_count;
    uint32_t pair_next;
    atomic_uint refused; // REFUSED_*
    // [audio-thread] -> [main-thread]: dropped, all ended. Carried into the
    // next plan until then
    atomic_bool ended;
    CONTROL_PAIR pairs[]; // a control edge's, GRAPH_CONTROL_PAIRS_MAX
} EDGE_HELD;

// a MIDI or control output's buffer, by its type
typedef union {
    MIDI_BUF *midi;
    CONTROL_BUF *control;
} EVENT_BUF;

// what graph_process_rt runs, never changed once published. Buffers are
// copied in, [audio-thread] touches no GRAPH_PORT field but the rt slot
typedef struct _graph_plan GRAPH_PLAN;
struct _graph_plan {
    unsigned int gen;
    uint32_t max_frames; // what its audio buffers hold
    PLAN_NODE *nodes;    // edge order
    size_t node_count;
    PLAN_PORT *ports;
    size_t port_count;
    SAMPLE_T **audio_srcs;
    size_t audio_src_count;
    // frames, per audio_srcs entry: lines the source up with its node's
    // latest audio edge
    uint32_t *audio_delays;
    // per audio_srcs entry, NULL without a delay. [audio-thread] feeds them
    DELAY_LINE **audio_lines;
    // the MIDI and control edges
    EVENT_BUF *event_srcs;
    size_t event_src_count;
    // per event_srcs entry: a MIDI edge into a playback node and every control
    // edge leaves with the node's latest audio edge
    uint32_t *event_delays;
    // per event_srcs entry, NULL without a delay or a line kept for the edge
    EVENT_LINE **event_lines;
    // per event_srcs entry
    EDGE_HELD **event_held;
    // the dropped edges' tables still to end, by input
    EDGE_HELD **ends;
    size_t end_count;
    // what an input without sources reads
    SAMPLE_T *silence;
    MIDI_BUF *midi_empty;
    CONTROL_BUF *control_empty;
    // [main-thread] only: the capture nodes' outputs, the playback nodes'
    // inputs and the paths between them - ep_from_count + 1 rows of
    // ep_to_count + 1, the last row from no capture port, the last column to
    // no playback port
    GRAPH_PORT **ep_from;
    size_t ep_from_count;
    GRAPH_PORT **ep_to;
    size_t ep_to_count;
    GraphLatencyPath *ep_paths;
    // [main-thread] only
    PLAN_CLAMP *clamps;
    size_t clamp_count;
    // [main-thread], once replaced: freed when the ack reaches free_at
    GRAPH_PLAN *retired_next;
    unsigned int free_at;
};

// the audio buffers one resize replaced, freed when the ack reaches free_at
typedef struct _retired_bufs RETIRED_BUFS;
struct _retired_bufs {
    RETIRED_BUFS *retired_next;
    unsigned int free_at;
    size_t count;
    SAMPLE_T *bufs[];
};

struct _graph {
    uint32_t max_buffer_size;
    // read-only, for inputs without sources
    SAMPLE_T *silence;
    MIDI_BUF *midi_empty;
    CONTROL_BUF *control_empty;
    GRAPH_NODE **nodes;
    size_t node_count;
    size_t node_max;
    // every port, grouped by GraphPortList (each a run at list_first), nodes
    // in add order within a run. Rebuilt on every port add/remove
    GRAPH_PORT **view;
    size_t view_count;
    size_t view_max;
    size_t list_first[GRAPH_PORT_LIST_COUNT];
    size_t list_count[GRAPH_PORT_LIST_COUNT];
    // one name per (owner, port name) seen this session. The slot is the
    // port's view index
    INTERN_TABLE idents;
    uint64_t generation;
    // latency compensation: off, every edge delay is 0
    bool compensate;
    // graph_peer_*: the ports connect takes with peer_view_source, as of
    // peer_view_generation. Source 0 = nothing built
    GRAPH_PORT **peer_view;
    size_t peer_view_count;
    size_t peer_view_max;
    uint64_t peer_view_source;
    uint64_t peer_view_generation;
    // the newest plan and the gens [audio-thread] last started and finished a
    // cycle with
    _Atomic(GRAPH_PLAN *) plan;
    atomic_uint ack;
    atomic_uint ran;
    atomic_uint cycles;       // graph_cycles, written on [audio-thread]
    unsigned int plan_gen;    // the newest plan's, 0 = none yet
    uint64_t plan_built_from; // generation it was built from
    GRAPH_PLAN *retired_plans;
    GRAPH_PORT *retired_ports;
    RETIRED_BUFS *retired_bufs;
    GRAPH_NODE *retired_nodes;
    // the plan gen graph_delay_clamps_take last reported
    unsigned int clamps_taken;
};

// grow a port array to hold one more, false on allocation failure
static bool ports_reserve(GRAPH_PORT ***arr, size_t count, size_t *max) {
    if (count < *max)
        return true;
    size_t new_max = *max ? *max * 2 : 8;
    GRAPH_PORT **grown = realloc(*arr, sizeof(GRAPH_PORT *) * new_max);
    if (!grown)
        return false;
    *arr = grown;
    *max = new_max;
    return true;
}

// drop one entry, keeping the order
static void ports_remove(GRAPH_PORT **arr, size_t *count,
                         const GRAPH_PORT *port) {
    for (size_t i = 0; i < *count; i++) {
        if (arr[i] != port)
            continue;
        memmove(&arr[i], &arr[i + 1], sizeof(GRAPH_PORT *) * (*count - i - 1));
        (*count)--;
        return;
    }
}

static GraphPortList port_list(unsigned int type, unsigned int flow) {
    if (type == PORT_TYPE_CONTROL)
        return flow == PORT_FLOW_OUTPUT ? GRAPH_PORT_LIST_OUT_CONTROL
                                        : GRAPH_PORT_LIST_IN_CONTROL;
    if (flow == PORT_FLOW_OUTPUT)
        return type == PORT_TYPE_MIDI ? GRAPH_PORT_LIST_OUT_MIDI
                                      : GRAPH_PORT_LIST_OUT_AUDIO;
    return type == PORT_TYPE_MIDI ? GRAPH_PORT_LIST_IN_MIDI
                                  : GRAPH_PORT_LIST_IN_AUDIO;
}

// the interned name of a port, malloced. '/' never occurs in the hex fields,
// so it is unique per (owner, name)
static char *port_ident(uint64_t owner_tag, uint64_t owner_uid,
                        const char *name) {
    int len = snprintf(NULL, 0, "%" PRIx64 "/%" PRIx64 "/%s", owner_tag,
                       owner_uid, name);
    if (len < 0)
        return NULL;
    char *ident = malloc((size_t)len + 1);
    if (!ident)
        return NULL;
    snprintf(ident, (size_t)len + 1, "%" PRIx64 "/%" PRIx64 "/%s", owner_tag,
             owner_uid, name);
    return ident;
}

static bool ident_present(const GRAPH *graph, const char *ident) {
    uint64_t key = intern_find(&graph->idents, ident);
    return key && intern_slot(&graph->idents, key) != INTERN_SLOT_NONE;
}

// view_max must already hold every port
static void view_rebuild(GRAPH *graph) {
    intern_detach_all(&graph->idents);
    size_t n = 0;
    for (size_t l = GRAPH_PORT_LIST_ALL + 1; l < GRAPH_PORT_LIST_COUNT; l++) {
        graph->list_first[l] = n;
        for (size_t i = 0; i < graph->node_count; i++) {
            GRAPH_NODE *node = graph->nodes[i];
            for (size_t p = 0; p < node->port_count; p++) {
                GRAPH_PORT *port = node->ports[p];
                if (port_list(port->type, port->flow) != l)
                    continue;
                intern_set_slot(&graph->idents, port->key, n);
                graph->view[n++] = port;
            }
        }
        graph->list_count[l] = n - graph->list_first[l];
    }
    graph->view_count = n;
    // the control lists come last
    graph->list_first[GRAPH_PORT_LIST_ALL] = 0;
    graph->list_count[GRAPH_PORT_LIST_ALL] =
        graph->list_first[GRAPH_PORT_LIST_OUT_CONTROL];
}

static GRAPH_PORT *port_by_key(const GRAPH *graph, uint64_t key) {
    size_t slot = intern_slot(&graph->idents, key);
    if (slot >= graph->view_count)
        return NULL;
    return graph->view[slot];
}

static void port_info_fill(const GRAPH_PORT *port, GraphPortInfo *out) {
    out->name = port->name;
    out->key = port->key;
    out->type = port->type;
    out->flow = port->flow;
    out->owner_tag = port->node->owner_tag;
    out->owner_uid = port->node->owner_uid;
}

// remove the port from its peers' edges
static void port_detach(GRAPH_PORT *port) {
    for (size_t i = 0; i < port->peer_count; i++) {
        GRAPH_PORT *peer = port->peers[i];
        ports_remove(peer->peers, &peer->peer_count, port);
    }
    port->peer_count = 0;
}

static void port_free(GRAPH_PORT *port) {
    if (!port)
        return;
    free(port->name);
    free(port->buffer);
    midi_buf_free(port->midi_buf);
    control_buf_free(port->control_buf);
    free(port->peers);
    free(port);
}

// a removed port: a published plan may still hold its buffer, the next one
// does not
static void port_retire(GRAPH *graph, GRAPH_PORT *port) {
    if (graph->plan_gen == 0) {
        port_free(port);
        return;
    }
    port->free_at = graph->plan_gen + 1;
    port->retired_next = graph->retired_ports;
    graph->retired_ports = port;
}

static void node_release(GRAPH_NODE *node) {
    if (node->release)
        node->release(node->user_data);
    free(node);
}

// a removed node: a published plan may still run its process, the next one
// does not
static void node_retire(GRAPH *graph, GRAPH_NODE *node) {
    if (graph->plan_gen == 0 || !node->release) {
        node_release(node);
        return;
    }
    node->free_at = graph->plan_gen + 1;
    node->retired_next = graph->retired_nodes;
    graph->retired_nodes = node;
}

static void line_release(DELAY_LINE *line) {
    if (line && --line->plans == 0)
        free(line);
}

static EVENT_LINE *event_line_new(const GRAPH_PORT *from) {
    EVENT_LINE *line = calloc(1, sizeof(EVENT_LINE) + LINE_BYTES);
    if (!line)
        return NULL;
    if (from->type == PORT_TYPE_MIDI)
        line->midi_out = midi_buf_new(MIDI_PORT_BUF_SIZE);
    else
        line->control_out = control_buf_new(CONTROL_PORT_BUF_RECS);
    if (!line->midi_out && !line->control_out) {
        free(line);
        return NULL;
    }
    line->from = from;
    atomic_init(&line->dropped, 0U);
    return line;
}

static void event_line_release(EVENT_LINE *line) {
    if (!line || --line->plans != 0)
        return;
    midi_buf_free(line->midi_out);
    control_buf_free(line->control_out);
    free(line);
}

static EDGE_HELD *held_new(const GRAPH_PORT *from) {
    size_t pairs =
        from->type == PORT_TYPE_CONTROL ? GRAPH_CONTROL_PAIRS_MAX : 0;
    EDGE_HELD *held =
        calloc(1, sizeof(EDGE_HELD) + sizeof(CONTROL_PAIR) * pairs);
    if (!held)
        return NULL;
    held->from = from;
    atomic_init(&held->refused, REFUSED_NONE);
    atomic_init(&held->ended, false);
    return held;
}

static void held_release(EDGE_HELD *held) {
    if (held && --held->plans == 0)
        free(held);
}

static void plan_free(GRAPH_PLAN *plan) {
    if (!plan)
        return;
    for (size_t i = 0; plan->audio_lines && i < plan->audio_src_count; i++)
        line_release(plan->audio_lines[i]);
    for (size_t i = 0; plan->event_lines && i < plan->event_src_count; i++)
        event_line_release(plan->event_lines[i]);
    for (size_t i = 0; plan->event_held && i < plan->event_src_count; i++)
        held_release(plan->event_held[i]);
    for (size_t i = 0; i < plan->end_count; i++)
        held_release(plan->ends[i]);
    free(plan->nodes);
    free(plan->ports);
    free(plan->audio_srcs);
    free(plan->audio_delays);
    free(plan->audio_lines);
    free(plan->event_srcs);
    free(plan->event_delays);
    free(plan->event_lines);
    free(plan->event_held);
    free(plan->ends);
    free(plan->ep_from);
    free(plan->ep_to);
    free(plan->ep_paths);
    free(plan->clamps);
    free(plan);
}

static void retired_bufs_free(RETIRED_BUFS *old) {
    for (size_t i = 0; i < old->count; i++)
        free(old->bufs[i]);
    free(old);
}

// free what [audio-thread] can not run any more
static void retired_reclaim(GRAPH *graph) {
    unsigned int ack = atomic_load(&graph->ack);
    for (GRAPH_PLAN **p = &graph->retired_plans; *p;) {
        GRAPH_PLAN *plan = *p;
        if (plan->free_at > ack) {
            p = &plan->retired_next;
            continue;
        }
        *p = plan->retired_next;
        plan_free(plan);
    }
    for (GRAPH_PORT **p = &graph->retired_ports; *p;) {
        GRAPH_PORT *port = *p;
        if (port->free_at > ack) {
            p = &port->retired_next;
            continue;
        }
        *p = port->retired_next;
        port_free(port);
    }
    for (RETIRED_BUFS **p = &graph->retired_bufs; *p;) {
        RETIRED_BUFS *old = *p;
        if (old->free_at > ack) {
            p = &old->retired_next;
            continue;
        }
        *p = old->retired_next;
        retired_bufs_free(old);
    }
    for (GRAPH_NODE **p = &graph->retired_nodes; *p;) {
        GRAPH_NODE *node = *p;
        if (node->free_at > ack) {
            p = &node->retired_next;
            continue;
        }
        *p = node->retired_next;
        node_release(node);
    }
}

GRAPH *graph_new(uint32_t max_buffer_size) {
    GRAPH *graph = calloc(1, sizeof(GRAPH));
    if (!graph)
        return NULL;
    graph->max_buffer_size = max_buffer_size;
    graph->silence = calloc(max_buffer_size, sizeof(SAMPLE_T));
    graph->midi_empty = midi_buf_new(MIDI_PORT_BUF_SIZE);
    graph->control_empty = control_buf_new(0);
    if (!graph->silence || !graph->midi_empty || !graph->control_empty) {
        free(graph->silence);
        midi_buf_free(graph->midi_empty);
        control_buf_free(graph->control_empty);
        free(graph);
        return NULL;
    }
    atomic_init(&graph->plan, NULL);
    atomic_init(&graph->ack, 0U);
    atomic_init(&graph->ran, 0U);
    atomic_init(&graph->cycles, 0U);
    return graph;
}

void graph_free(GRAPH *graph) {
    if (!graph)
        return;
    for (size_t i = 0; i < graph->node_count; i++) {
        GRAPH_NODE *node = graph->nodes[i];
        for (size_t p = 0; p < node->port_count; p++)
            port_free(node->ports[p]);
        free(node->ports);
        free(node);
    }
    free(graph->nodes);
    free(graph->view);
    free(graph->peer_view);
    intern_clean(&graph->idents);
    plan_free(atomic_load(&graph->plan));
    while (graph->retired_plans) {
        GRAPH_PLAN *next = graph->retired_plans->retired_next;
        plan_free(graph->retired_plans);
        graph->retired_plans = next;
    }
    while (graph->retired_ports) {
        GRAPH_PORT *next = graph->retired_ports->retired_next;
        port_free(graph->retired_ports);
        graph->retired_ports = next;
    }
    while (graph->retired_bufs) {
        RETIRED_BUFS *next = graph->retired_bufs->retired_next;
        retired_bufs_free(graph->retired_bufs);
        graph->retired_bufs = next;
    }
    while (graph->retired_nodes) {
        GRAPH_NODE *next = graph->retired_nodes->retired_next;
        node_release(graph->retired_nodes);
        graph->retired_nodes = next;
    }
    free(graph->silence);
    midi_buf_free(graph->midi_empty);
    control_buf_free(graph->control_empty);
    free(graph);
}

uint64_t graph_generation(const GRAPH *graph) {
    return graph ? graph->generation : 0;
}

int graph_max_buffer_size_set(GRAPH *graph, uint32_t max_buffer_size) {
    if (!graph || max_buffer_size == 0)
        return -1;
    if (max_buffer_size == graph->max_buffer_size)
        return 0;
    // every port's audio buffer, then the silence
    size_t port_total = graph->list_count[GRAPH_PORT_LIST_ALL];
    size_t count = 1;
    for (size_t i = 0; i < port_total; i++) {
        if (graph->view[i]->buffer)
            count++;
    }
    RETIRED_BUFS *old =
        malloc(sizeof(RETIRED_BUFS) + sizeof(SAMPLE_T *) * count);
    if (!old)
        return -1;
    // holds the new buffers until all are made, then the ones they replace
    old->count = 0;
    for (size_t i = 0; i < count; i++) {
        SAMPLE_T *buf = calloc(max_buffer_size, sizeof(SAMPLE_T));
        if (!buf) {
            retired_bufs_free(old);
            return -1;
        }
        old->bufs[old->count++] = buf;
    }
    size_t b = 0;
    for (size_t i = 0; i < port_total; i++) {
        GRAPH_PORT *port = graph->view[i];
        if (!port->buffer)
            continue;
        SAMPLE_T *prev = port->buffer;
        port->buffer = old->bufs[b];
        old->bufs[b++] = prev;
    }
    SAMPLE_T *prev = graph->silence;
    graph->silence = old->bufs[b];
    old->bufs[b] = prev;
    graph->max_buffer_size = max_buffer_size;
    graph->generation++;
    // the published plan runs them until the next one is acked. An rt slot
    // set at create may point at one too - only read by its node's process,
    // which the next plan gives the new buffer first
    if (graph->plan_gen == 0) {
        retired_bufs_free(old);
        return 0;
    }
    old->free_at = graph->plan_gen + 1;
    old->retired_next = graph->retired_bufs;
    graph->retired_bufs = old;
    return 0;
}

GRAPH_NODE *graph_node_add(GRAPH *graph, uint64_t owner_tag,
                           uint64_t owner_uid, GraphNodeKind kind,
                           GRAPH_PROCESS_FN process, void *user_data) {
    if (!graph || owner_tag == 0 || kind > GRAPH_NODE_PLAYBACK)
        return NULL;
    if (graph->node_count == graph->node_max) {
        size_t new_max = graph->node_max ? graph->node_max * 2 : 8;
        GRAPH_NODE **grown =
            realloc(graph->nodes, sizeof(GRAPH_NODE *) * new_max);
        if (!grown)
            return NULL;
        graph->nodes = grown;
        graph->node_max = new_max;
    }
    GRAPH_NODE *node = calloc(1, sizeof(GRAPH_NODE));
    if (!node)
        return NULL;
    node->owner_tag = owner_tag;
    node->owner_uid = owner_uid;
    node->kind = kind;
    node->process = process;
    node->user_data = user_data;
    graph->nodes[graph->node_count++] = node;
    graph->generation++;
    return node;
}

void graph_node_remove(GRAPH *graph, GRAPH_NODE *node,
                       GRAPH_RELEASE_FN release) {
    if (!graph || !node)
        return;
    node->release = release;
    for (size_t p = 0; p < node->port_count; p++) {
        port_detach(node->ports[p]);
        port_retire(graph, node->ports[p]);
    }
    free(node->ports);
    for (size_t i = 0; i < graph->node_count; i++) {
        if (graph->nodes[i] != node)
            continue;
        memmove(&graph->nodes[i], &graph->nodes[i + 1],
                sizeof(GRAPH_NODE *) * (graph->node_count - i - 1));
        graph->node_count--;
        break;
    }
    node_retire(graph, node);
    view_rebuild(graph);
    graph->generation++;
}

void graph_node_latency_set(GRAPH *graph, GRAPH_NODE *node, uint32_t frames) {
    if (!graph || !node || node->latency == frames)
        return;
    node->latency = frames;
    graph->generation++;
}

void graph_compensation_set(GRAPH *graph, bool on) {
    if (!graph || graph->compensate == on)
        return;
    graph->compensate = on;
    graph->generation++;
}

void graph_endpoint_latency_set(GRAPH *graph, GRAPH_PORT *port,
                                GraphLatencyPath outside) {
    // an endpoint's ports have the one flow it takes outside
    if (!graph || !port || port->node->kind == GRAPH_NODE_PLAIN)
        return;
    if (!outside.reached)
        outside.range = (GraphLatencyRange){0, 0};
    if (outside.reached == port->outside.reached &&
        outside.range.min == port->outside.range.min &&
        outside.range.max == port->outside.range.max)
        return;
    port->outside = outside;
    graph->generation++;
}

// the port's own buffer by its type, kept once made
static bool port_buf_reserve(const GRAPH *graph, GRAPH_PORT *port) {
    if (port->buffer || port->midi_buf || port->control_buf)
        return true;
    if (port->type == PORT_TYPE_AUDIO)
        port->buffer = calloc(graph->max_buffer_size, sizeof(SAMPLE_T));
    else if (port->type == PORT_TYPE_MIDI)
        port->midi_buf = midi_buf_new(MIDI_PORT_BUF_SIZE);
    else
        port->control_buf = control_buf_new(CONTROL_PORT_BUF_RECS);
    return port->buffer || port->midi_buf || port->control_buf;
}

GRAPH_PORT *graph_port_create(GRAPH *graph, GRAPH_NODE *node,
                              unsigned int type, unsigned int flow,
                              const char *name) {
    if (!graph || !node || !name)
        return NULL;
    if (type != PORT_TYPE_AUDIO && type != PORT_TYPE_MIDI &&
        type != PORT_TYPE_CONTROL)
        return NULL;
    if (flow != PORT_FLOW_INPUT && flow != PORT_FLOW_OUTPUT)
        return NULL;
    if ((node->kind == GRAPH_NODE_CAPTURE && flow == PORT_FLOW_INPUT) ||
        (node->kind == GRAPH_NODE_PLAYBACK && flow == PORT_FLOW_OUTPUT))
        return NULL;
    char *ident = port_ident(node->owner_tag, node->owner_uid, name);
    if (!ident)
        return NULL;
    uint64_t key = 0;
    if (!ident_present(graph, ident))
        key = intern_add(&graph->idents, ident);
    free(ident);
    if (!key)
        return NULL;
    if (!ports_reserve(&node->ports, node->port_count, &node->port_max))
        return NULL;
    if (!ports_reserve(&graph->view, graph->view_count, &graph->view_max))
        return NULL;

    GRAPH_PORT *port = calloc(1, sizeof(GRAPH_PORT));
    if (!port)
        return NULL;
    port->node = node;
    port->key = key;
    port->type = type;
    port->flow = flow;
    port->name = strdup(name);
    if (!port->name ||
        (flow == PORT_FLOW_OUTPUT && !port_buf_reserve(graph, port))) {
        port_free(port);
        return NULL;
    }
    // until a plan has the port
    if (type == PORT_TYPE_AUDIO)
        port->rt_buffer = port->buffer ? port->buffer : graph->silence;
    else if (type == PORT_TYPE_MIDI)
        port->rt_midi_buf = port->midi_buf ? port->midi_buf : graph->midi_empty;
    else
        port->rt_control_buf =
            port->control_buf ? port->control_buf : graph->control_empty;
    node->ports[node->port_count++] = port;
    view_rebuild(graph);
    graph->generation++;
    return port;
}

void graph_port_remove(GRAPH *graph, GRAPH_PORT *port) {
    if (!graph || !port)
        return;
    port_detach(port);
    ports_remove(port->node->ports, &port->node->port_count, port);
    port_retire(graph, port);
    view_rebuild(graph);
    graph->generation++;
}

int graph_port_rename(GRAPH *graph, GRAPH_PORT *port, const char *name) {
    if (!graph || !port || !name)
        return -1;
    if (strcmp(port->name, name) == 0)
        return 0;
    const GRAPH_NODE *node = port->node;
    char *old_ident = port_ident(node->owner_tag, node->owner_uid, port->name);
    char *new_ident = port_ident(node->owner_tag, node->owner_uid, name);
    char *name_copy = strdup(name);
    int result = -1;
    if (!old_ident || !new_ident || !name_copy)
        goto done;
    if (ident_present(graph, new_ident))
        goto done;
    // skipped when the new name was interned before - it keeps its own key
    intern_rename(&graph->idents, old_ident, new_ident);
    uint64_t key = intern_add(&graph->idents, new_ident);
    if (!key)
        goto done;
    if (key != port->key) {
        size_t slot = intern_slot(&graph->idents, port->key);
        intern_set_slot(&graph->idents, port->key, INTERN_SLOT_NONE);
        intern_set_slot(&graph->idents, key, slot);
        port->key = key;
    }
    free(port->name);
    port->name = name_copy;
    name_copy = NULL;
    graph->generation++;
    result = 0;
done:
    free(old_ident);
    free(new_ident);
    free(name_copy);
    return result;
}

size_t graph_port_count(const GRAPH *graph, GraphPortList list) {
    if (!graph || list >= GRAPH_PORT_LIST_COUNT)
        return 0;
    return graph->list_count[list];
}

bool graph_port_at(const GRAPH *graph, GraphPortList list, size_t idx,
                   GraphPortInfo *out) {
    if (!graph || !out || list >= GRAPH_PORT_LIST_COUNT)
        return false;
    if (idx >= graph->list_count[list])
        return false;
    port_info_fill(graph->view[graph->list_first[list] + idx], out);
    return true;
}

bool graph_port_by_key(const GRAPH *graph, uint64_t key, GraphPortInfo *out) {
    if (!graph || !out)
        return false;
    GRAPH_PORT *port = port_by_key(graph, key);
    if (!port)
        return false;
    port_info_fill(port, out);
    return true;
}

uint64_t graph_port_find(const GRAPH *graph, uint64_t owner_tag,
                         uint64_t owner_uid, const char *name) {
    if (!graph || !name)
        return 0;
    // a scan, not an ident lookup: nothing to allocate, so 0 only for none
    for (size_t n = 0; n < graph->node_count; n++) {
        const GRAPH_NODE *node = graph->nodes[n];
        if (node->owner_tag != owner_tag || node->owner_uid != owner_uid)
            continue;
        for (size_t p = 0; p < node->port_count; p++)
            if (strcmp(node->ports[p]->name, name) == 0)
                return node->ports[p]->key;
    }
    return 0;
}

size_t graph_port_connection_count(const GRAPH *graph, uint64_t key) {
    if (!graph)
        return 0;
    GRAPH_PORT *port = port_by_key(graph, key);
    return port ? port->peer_count : 0;
}

bool graph_port_connection_at(const GRAPH *graph, uint64_t key, size_t idx,
                              GraphPortInfo *out) {
    if (!graph || !out)
        return false;
    GRAPH_PORT *port = port_by_key(graph, key);
    if (!port || idx >= port->peer_count)
        return false;
    port_info_fill(port->peers[idx], out);
    return true;
}

static bool ports_linked(const GRAPH_PORT *a, const GRAPH_PORT *b) {
    for (size_t i = 0; i < a->peer_count; i++) {
        if (a->peers[i] == b)
            return true;
    }
    return false;
}

bool graph_port_keys_connected(const GRAPH *graph, uint64_t key_a,
                               uint64_t key_b) {
    if (!graph)
        return false;
    GRAPH_PORT *a = port_by_key(graph, key_a);
    GRAPH_PORT *b = port_by_key(graph, key_b);
    return a && b && ports_linked(a, b);
}

// the keys as an output and an input of the same type, false otherwise
static bool ports_pair(const GRAPH *graph, uint64_t key_a, uint64_t key_b,
                       GRAPH_PORT **out, GRAPH_PORT **in) {
    GRAPH_PORT *a = port_by_key(graph, key_a);
    GRAPH_PORT *b = port_by_key(graph, key_b);
    if (!a || !b || a->flow == b->flow || a->type != b->type)
        return false;
    *out = a->flow == PORT_FLOW_OUTPUT ? a : b;
    *in = a->flow == PORT_FLOW_OUTPUT ? b : a;
    return true;
}

// marks from and the nodes reached from it over the edges of its ports of
// `flow` (OUTPUT: downstream, INPUT: upstream), until stop (may be NULL) is
// marked. Returns the marked nodes for nodes_unmark, NULL on allocation failure
static GRAPH_NODE **nodes_mark(const GRAPH *graph, GRAPH_NODE *from,
                               unsigned int flow, const GRAPH_NODE *stop,
                               size_t *count) {
    // breadth first, the queue doubles as the list of nodes to unmark
    GRAPH_NODE **queue = malloc(sizeof(GRAPH_NODE *) * graph->node_count);
    if (!queue)
        return NULL;
    size_t n = 0;
    from->visited = true;
    queue[n++] = from;
    for (size_t q = 0; q < n && !(stop && stop->visited); q++) {
        GRAPH_NODE *node = queue[q];
        for (size_t p = 0; p < node->port_count; p++) {
            GRAPH_PORT *port = node->ports[p];
            if (port->flow != flow)
                continue;
            for (size_t e = 0; e < port->peer_count; e++) {
                GRAPH_NODE *next = port->peers[e]->node;
                if (next->visited)
                    continue;
                next->visited = true;
                queue[n++] = next;
            }
        }
    }
    *count = n;
    return queue;
}

static void nodes_unmark(GRAPH_NODE **marked, size_t count) {
    for (size_t i = 0; i < count; i++)
        marked[i]->visited = false;
    free(marked);
}

// whether to is reachable from from along edges, from itself included. true
// on allocation failure, so a caller refuses what it can not check
static bool node_reaches(const GRAPH *graph, GRAPH_NODE *from,
                         const GRAPH_NODE *to) {
    if (from == to)
        return true;
    size_t count;
    GRAPH_NODE **marked = nodes_mark(graph, from, PORT_FLOW_OUTPUT, to, &count);
    if (!marked)
        return true;
    bool found = to->visited;
    nodes_unmark(marked, count);
    return found;
}

// whether an input takes one more source
static bool input_has_room(const GRAPH_PORT *in) {
    switch (in->type) {
    case PORT_TYPE_MIDI:
        return in->peer_count < MIDI_BUF_MERGE_MAX;
    case PORT_TYPE_CONTROL:
        return in->peer_count < CONTROL_BUF_MERGE_MAX;
    default:
        return true;
    }
}

// a new edge out -> in: no loop, room for one more source
static bool edge_allowed(const GRAPH *graph, GRAPH_PORT *out,
                         const GRAPH_PORT *in) {
    return input_has_room(in) && !node_reaches(graph, in->node, out->node);
}

bool graph_port_keys_connectable(const GRAPH *graph, uint64_t key_a,
                                 uint64_t key_b) {
    GRAPH_PORT *out, *in;
    if (!graph || !ports_pair(graph, key_a, key_b, &out, &in))
        return false;
    return ports_linked(out, in) || edge_allowed(graph, out, in);
}

int graph_connect_keys(GRAPH *graph, uint64_t key_a, uint64_t key_b) {
    GRAPH_PORT *out, *in;
    if (!graph || !ports_pair(graph, key_a, key_b, &out, &in))
        return -1;
    if (ports_linked(out, in))
        return 0;
    if (!edge_allowed(graph, out, in))
        return -1;
    if (!ports_reserve(&out->peers, out->peer_count, &out->peer_max) ||
        !ports_reserve(&in->peers, in->peer_count, &in->peer_max))
        return -1;
    // a control edge's records are checked one by one on their way in
    if ((in->peer_count > 0 || in->type == PORT_TYPE_CONTROL) &&
        !port_buf_reserve(graph, in))
        return -1;
    out->peers[out->peer_count++] = in;
    in->peers[in->peer_count++] = out;
    graph->generation++;
    return 0;
}

int graph_disconnect_keys(GRAPH *graph, uint64_t key_a, uint64_t key_b) {
    if (!graph)
        return -1;
    GRAPH_PORT *a = port_by_key(graph, key_a);
    GRAPH_PORT *b = port_by_key(graph, key_b);
    if (!a || !b || !ports_linked(a, b))
        return -1;
    ports_remove(a->peers, &a->peer_count, b);
    ports_remove(b->peers, &b->peer_count, a);
    graph->generation++;
    return 0;
}

// what edge_allowed decides per pair, for every candidate of one source with
// one search: a new edge closes a loop through exactly the nodes upstream of
// an output's node / downstream of an input's (its own node included)
static bool peer_view_update(GRAPH *graph, uint64_t source_key) {
    if (source_key != 0 && source_key == graph->peer_view_source &&
        graph->peer_view_generation == graph->generation)
        return true;
    graph->peer_view_source = 0;
    graph->peer_view_count = 0;
    GRAPH_PORT *source = port_by_key(graph, source_key);
    if (!source)
        return false;
    unsigned int other = source->flow == PORT_FLOW_OUTPUT ? PORT_FLOW_INPUT
                                                          : PORT_FLOW_OUTPUT;
    GraphPortList list = port_list(source->type, other);
    size_t first = graph->list_first[list];
    size_t n = graph->list_count[list];
    if (n > graph->peer_view_max) {
        GRAPH_PORT **grown =
            realloc(graph->peer_view, sizeof(GRAPH_PORT *) * n);
        if (!grown)
            return false;
        graph->peer_view = grown;
        graph->peer_view_max = n;
    }
    size_t marked_count;
    GRAPH_NODE **marked =
        nodes_mark(graph, source->node, other, NULL, &marked_count);
    if (!marked)
        return false;
    for (size_t i = 0; i < n; i++) {
        GRAPH_PORT *peer = graph->view[first + i];
        const GRAPH_PORT *in = other == PORT_FLOW_INPUT ? peer : source;
        if (ports_linked(source, peer) ||
            (!peer->node->visited && input_has_room(in)))
            graph->peer_view[graph->peer_view_count++] = peer;
    }
    nodes_unmark(marked, marked_count);
    graph->peer_view_source = source_key;
    graph->peer_view_generation = graph->generation;
    return true;
}

size_t graph_peer_count(GRAPH *graph, uint64_t source_key) {
    if (!graph || !peer_view_update(graph, source_key))
        return 0;
    return graph->peer_view_count;
}

bool graph_peer_at(GRAPH *graph, uint64_t source_key, size_t idx,
                   GraphPortInfo *out) {
    if (!graph || !out || !peer_view_update(graph, source_key))
        return false;
    if (idx >= graph->peer_view_count)
        return false;
    port_info_fill(graph->peer_view[idx], out);
    return true;
}

static PLAN_PORT *plan_port_fill(PLAN_PORT *plan_port, GRAPH_PORT *port) {
    *plan_port = (PLAN_PORT){.port = port,
                             .type = port->type,
                             .buffer = port->buffer,
                             .midi_buf = port->midi_buf,
                             .control_buf = port->control_buf};
    return plan_port;
}

static uint32_t latency_add(uint32_t a, uint32_t b) {
    return a > UINT32_MAX - b ? UINT32_MAX : a + b;
}

void graph_latency_join(GraphLatencyPath *path, GraphLatencyRange range) {
    if (!path->reached) {
        path->range = range;
        path->reached = true;
        return;
    }
    if (range.min < path->range.min)
        path->range.min = range.min;
    if (range.max > path->range.max)
        path->range.max = range.max;
}

static GraphLatencyRange range_add(GraphLatencyRange range, uint32_t frames) {
    return (GraphLatencyRange){latency_add(range.min, frames),
                               latency_add(range.max, frames)};
}

// an input's per source delays, by its type
static uint32_t *plan_delays(const GRAPH_PLAN *plan, const PLAN_PORT *in) {
    return in->type == PORT_TYPE_AUDIO ? &plan->audio_delays[in->src_first]
                                       : &plan->event_delays[in->src_first];
}

// the delay plan gives the edge src -> in, found among in's sources. in's
// plan_index is its index in plan
static uint32_t edge_delay(const GRAPH_PLAN *plan, const GRAPH_PORT *src,
                           const GRAPH_PORT *in) {
    if (!plan)
        return 0;
    const PLAN_PORT *plan_in = &plan->ports[in->plan_index];
    for (size_t e = 0; e < plan_in->src_count; e++) {
        if (in->peers[e] == src)
            return plan_delays(plan, plan_in)[e];
    }
    return 0;
}

// which paths a latency walk counts: all, the ones from (to) its origin port,
// the ones that start (end) at no endpoint, or those and the endpoints' own
// from (to) their outside latency
typedef enum {
    WALK_ALL,
    WALK_ORIGIN,
    WALK_NO_ENDPOINT,
    WALK_OUTSIDE
} LatencyWalk;

// sets every port's walk: capture (order) the latency since its paths
// started, playback (reversed, flows swapped) until they end. A node's inputs
// join their sources' ranges + the edges' delays in plan (NULL: none), its
// outputs get the joined inputs + its latency. A node without connected
// inputs starts paths at 0, if `paths` counts them. The origin port starts its
// own at 0, WALK_OUTSIDE an endpoint's at its outside latency. A control edge
// sets its near port's range only: no signal goes through it, so its node is
// not connected by it
static void latency_walk(const GRAPH_PLAN *plan, GRAPH_NODE **order, size_t n,
                         bool playback, LatencyWalk paths,
                         const GRAPH_PORT *origin) {
    unsigned int near = playback ? PORT_FLOW_OUTPUT : PORT_FLOW_INPUT;
    GraphNodeKind endpoint =
        playback ? GRAPH_NODE_PLAYBACK : GRAPH_NODE_CAPTURE;
    for (size_t i = 0; i < n; i++) {
        GRAPH_NODE *node = order[playback ? n - 1 - i : i];
        GraphLatencyPath in = {.reached = false};
        bool connected = false;
        for (size_t p = 0; p < node->port_count; p++) {
            GRAPH_PORT *port = node->ports[p];
            if (port->flow != near)
                continue;
            port->walk.reached = false;
            bool signal = port->type != PORT_TYPE_CONTROL;
            connected |= signal && port->peer_count > 0;
            // the peers' nodes came earlier in the walk
            for (size_t e = 0; e < port->peer_count; e++) {
                const GRAPH_PORT *peer = port->peers[e];
                if (!peer->walk.reached)
                    continue;
                uint32_t delay = playback ? edge_delay(plan, port, peer)
                                          : edge_delay(plan, peer, port);
                graph_latency_join(&port->walk,
                                   range_add(peer->walk.range, delay));
            }
            if (signal && port->walk.reached)
                graph_latency_join(&in, port->walk.range);
        }
        if (!connected)
            in.reached =
                paths == WALK_ALL ||
                (paths != WALK_ORIGIN && node->kind != endpoint);
        GraphLatencyRange far = range_add(in.range, node->latency);
        for (size_t p = 0; p < node->port_count; p++) {
            GRAPH_PORT *port = node->ports[p];
            if (port->flow == near)
                continue;
            if (paths == WALK_OUTSIDE && node->kind == endpoint) {
                port->walk = port->outside;
                continue;
            }
            port->walk.reached = in.reached || port == origin;
            port->walk.range = port == origin ? (GraphLatencyRange){0, 0} : far;
        }
    }
}

// range 0 when not reached: latency_walk resets only reached, an unreached
// port keeps an earlier walk's range
static GraphLatencyPath latency_walked(const GRAPH_PORT *port) {
    GraphLatencyPath path = {.reached = port->walk.reached};
    if (port->walk.reached)
        path.range = port->walk.range;
    return path;
}

// the ports' latency and plan->ep_paths, walked in the plan's node order, its
// delays counted. ep_paths stay inside the graph
static void plan_latency_build(GRAPH_PLAN *plan, GRAPH_NODE **order, size_t n,
                               size_t port_total) {
    for (size_t i = 0; i < port_total; i++)
        plan->ports[i].port->plan_index = i;
    for (int playback = 0; playback <= 1; playback++) {
        unsigned int flow = playback ? PORT_FLOW_OUTPUT : PORT_FLOW_INPUT;
        latency_walk(plan, order, n, playback, WALK_OUTSIDE, NULL);
        for (size_t i = 0; i < port_total; i++) {
            PLAN_PORT *port = &plan->ports[i];
            if (port->port->flow == flow)
                port->latency = latency_walked(port->port).range;
        }
    }

    size_t cols = plan->ep_to_count + 1;
    for (size_t r = 0; r <= plan->ep_from_count; r++) {
        if (r < plan->ep_from_count)
            latency_walk(plan, order, n, false, WALK_ORIGIN, plan->ep_from[r]);
        else
            latency_walk(plan, order, n, false, WALK_NO_ENDPOINT, NULL);
        for (size_t c = 0; c < plan->ep_to_count; c++)
            plan->ep_paths[r * cols + c] = latency_walked(plan->ep_to[c]);
    }
    // the same paths from the other end give the same sums, only the ones
    // ending at no playback port are left
    latency_walk(plan, order, n, true, WALK_NO_ENDPOINT, NULL);
    for (size_t r = 0; r < plan->ep_from_count; r++)
        plan->ep_paths[r * cols + cols - 1] = latency_walked(plan->ep_from[r]);
    // from none to none: not asked for
    plan->ep_paths[plan->ep_from_count * cols + cols - 1] =
        (GraphLatencyPath){.reached = false};
}

// per audio edge T - arrival, T the latest arrival over the node's audio
// edges; a control edge and a MIDI edge into a playback node too (0 when it
// arrives later), the other MIDI edges none. An arrival is the capture walk's
// longest path: the latest over the node's connected inputs, MIDI too but not
// control, + its latency. Walked without the delays: solved here, they would
// leave it as it is. Each port gets its largest edge delay
static void plan_delays_build(GRAPH_PLAN *plan, GRAPH_NODE **order, size_t n) {
    latency_walk(NULL, order, n, false, WALK_ALL, NULL);
    for (size_t i = 0; i < plan->port_count; i++)
        plan->ports[i].port->plan_index = i;
    for (size_t i = 0; i < plan->node_count; i++) {
        const PLAN_NODE *node = &plan->nodes[i];
        PLAN_PORT *ins = &plan->ports[node->port_first];
        uint32_t t = 0;
        for (size_t p = 0; p < node->in_count; p++) {
            uint32_t arrival = latency_walked(ins[p].port).range.max;
            if (ins[p].type == PORT_TYPE_AUDIO && arrival > t)
                t = arrival;
        }
        for (size_t p = 0; p < node->in_count; p++) {
            PLAN_PORT *in = &ins[p];
            if (in->type == PORT_TYPE_MIDI &&
                in->port->node->kind != GRAPH_NODE_PLAYBACK)
                continue;
            for (size_t e = 0; e < in->src_count; e++) {
                GRAPH_PORT *src = in->port->peers[e];
                uint32_t arrival = latency_walked(src).range.max;
                uint32_t needed = t > arrival ? t - arrival : 0;
                uint32_t *delay = &plan_delays(plan, in)[e];
                *delay = needed;
                if (needed > COMP_MAX) {
                    *delay = COMP_MAX;
                    plan->clamps[plan->clamp_count++] =
                        (PLAN_CLAMP){src, in->port, needed};
                }
                PLAN_PORT *out = &plan->ports[src->plan_index];
                if (*delay > in->delay)
                    in->delay = *delay;
                if (*delay > out->delay)
                    out->delay = *delay;
            }
        }
    }
}

// in in the newest plan, NULL when it has not the port
static const PLAN_PORT *old_input(const GRAPH_PLAN *old, const GRAPH_PORT *in) {
    // the index is stale for a port the old plan does not have
    if (!old || in->plan_index >= old->port_count ||
        old->ports[in->plan_index].port != in)
        return NULL;
    return &old->ports[in->plan_index];
}

// the line the newest plan has for the edge src -> in, when its delay is the
// same and it has room for max_frames
static DELAY_LINE *line_kept(const GRAPH_PLAN *old, const GRAPH_PORT *in,
                             const GRAPH_PORT *src, uint32_t delay,
                             uint32_t max_frames) {
    const PLAN_PORT *old_in = old_input(old, in);
    for (size_t e = 0; old_in && e < old_in->src_count; e++) {
        DELAY_LINE *line = old->audio_lines[old_in->src_first + e];
        if (line && line->from == src && line->delay == delay &&
            line->len - delay >= max_frames)
            return line;
    }
    return NULL;
}

// the edge src -> old_in in old, its index into the event source arrays.
// SIZE_MAX when old has not the edge
static size_t old_event_edge(const GRAPH_PLAN *old, const PLAN_PORT *old_in,
                             const GRAPH_PORT *src) {
    for (size_t e = 0; old_in && e < old_in->src_count; e++) {
        if (old->event_held[old_in->src_first + e]->from == src)
            return old_in->src_first + e;
    }
    return SIZE_MAX;
}

static bool source_of(const PLAN_PORT *in, const GRAPH_PORT *src) {
    for (size_t e = 0; e < in->src_count; e++) {
        if (in->port->peers[e] == src)
            return true;
    }
    return false;
}

// a MIDI or control edge's table and line: kept from the newest plan while the
// edge lasts, so what the line holds still goes out, else new ones - a line
// only for a delay. Then what the input ends: the tables of the edges the
// newest plan had and this one drops, and those the newest plan had not ended
// yet. false on allocation failure
static bool plan_event_edges_build(GRAPH *graph, const GRAPH_PLAN *old,
                                   GRAPH_PLAN *plan, PLAN_PORT *in) {
    const PLAN_PORT *old_in = old_input(old, in->port);
    for (size_t e = 0; e < in->src_count; e++) {
        size_t s = in->src_first + e;
        const GRAPH_PORT *src = in->port->peers[e];
        size_t o = old_event_edge(old, old_in, src);
        EDGE_HELD *held = o != SIZE_MAX ? old->event_held[o] : held_new(src);
        if (!held)
            return false;
        held->plans++;
        plan->event_held[s] = held;
        EVENT_LINE *line = o != SIZE_MAX ? old->event_lines[o] : NULL;
        if (!line && plan->event_delays[s] == 0)
            continue;
        if (!line)
            line = event_line_new(src);
        if (!line)
            return false;
        line->plans++;
        plan->event_lines[s] = line;
    }
    in->end_first = plan->end_count;
    for (size_t e = 0; old_in && e < old_in->src_count; e++) {
        EDGE_HELD *held = old->event_held[old_in->src_first + e];
        if (source_of(in, held->from))
            continue;
        held->plans++;
        plan->ends[plan->end_count++] = held;
    }
    // one ending meanwhile is carried with nothing left
    for (size_t e = 0; old_in && e < old_in->end_count; e++) {
        EDGE_HELD *held = old->ends[old_in->end_first + e];
        if (atomic_load(&held->ended))
            continue;
        held->plans++;
        plan->ends[plan->end_count++] = held;
    }
    in->end_count = plan->end_count - in->end_first;
    if (in->end_count == 0)
        return true;
    // the old plans do not read a buffer they did not have
    if (!port_buf_reserve(graph, in->port))
        return false;
    in->midi_buf = in->port->midi_buf;
    return true;
}

// a line per delayed audio edge, kept from the newest plan or a silent new
// one. An input with one reads through its own buffer. The MIDI and control
// edges' tables, lines and ends. false on allocation failure
static bool plan_lines_build(GRAPH *graph, GRAPH_PLAN *plan) {
    const GRAPH_PLAN *old = atomic_load(&graph->plan);
    // a port removed since is freed only once this plan is acked
    for (size_t i = 0; old && i < old->port_count; i++)
        old->ports[i].port->plan_index = i;
    for (size_t i = 0; i < plan->port_count; i++) {
        PLAN_PORT *in = &plan->ports[i];
        if (in->type != PORT_TYPE_AUDIO) {
            if (!plan_event_edges_build(graph, old, plan, in))
                return false;
            continue;
        }
        for (size_t e = 0; e < in->src_count; e++) {
            size_t s = in->src_first + e;
            uint32_t delay = plan->audio_delays[s];
            if (delay == 0)
                continue;
            // the old plans do not read a buffer they did not have
            if (!port_buf_reserve(graph, in->port))
                return false;
            in->buffer = in->port->buffer;
            const GRAPH_PORT *src = in->port->peers[e];
            DELAY_LINE *line =
                line_kept(old, in->port, src, delay, plan->max_frames);
            if (!line) {
                uint32_t len = delay + plan->max_frames;
                line = calloc(1, sizeof(DELAY_LINE) + sizeof(SAMPLE_T) * len);
                if (!line)
                    return false;
                line->from = src;
                line->delay = delay;
                line->len = len;
            }
            line->plans++;
            plan->audio_lines[s] = line;
        }
    }
    return true;
}

// nodes in edge order (Kahn, ties in add order), per node its ports, per input
// its sources. NULL on allocation failure
static GRAPH_PLAN *plan_build(GRAPH *graph) {
    const GRAPH_PLAN *old = atomic_load(&graph->plan);
    // each of its edges dropped, each of its ends carried
    size_t end_max = old ? old->event_src_count + old->end_count : 0;
    size_t n = graph->node_count;
    size_t port_total = 0;
    size_t audio_total = 0;
    size_t event_total = 0;
    size_t from_total = 0;
    size_t to_total = 0;
    for (size_t i = 0; i < n; i++) {
        GRAPH_NODE *node = graph->nodes[i];
        node->pending = 0;
        port_total += node->port_count;
        // the endpoints' ports have one flow
        if (node->kind == GRAPH_NODE_CAPTURE)
            from_total += node->port_count;
        else if (node->kind == GRAPH_NODE_PLAYBACK)
            to_total += node->port_count;
        for (size_t p = 0; p < node->port_count; p++) {
            GRAPH_PORT *port = node->ports[p];
            if (port->flow != PORT_FLOW_INPUT)
                continue;
            if (port->type == PORT_TYPE_AUDIO)
                audio_total += port->peer_count;
            else
                event_total += port->peer_count;
            node->pending += port->peer_count;
        }
    }
    GRAPH_PLAN *plan = calloc(1, sizeof(GRAPH_PLAN));
    GRAPH_NODE **order = malloc(sizeof(GRAPH_NODE *) * (n ? n : 1));
    if (plan) {
        plan->nodes = malloc(sizeof(PLAN_NODE) * (n ? n : 1));
        plan->ports = malloc(sizeof(PLAN_PORT) * (port_total ? port_total : 1));
        plan->audio_srcs =
            malloc(sizeof(SAMPLE_T *) * (audio_total ? audio_total : 1));
        plan->audio_delays =
            calloc(audio_total ? audio_total : 1, sizeof(uint32_t));
        plan->audio_lines =
            calloc(audio_total ? audio_total : 1, sizeof(DELAY_LINE *));
        plan->audio_src_count = audio_total;
        size_t edge_total = audio_total + event_total;
        plan->clamps =
            malloc(sizeof(PLAN_CLAMP) * (edge_total ? edge_total : 1));
        plan->event_srcs =
            malloc(sizeof(EVENT_BUF) * (event_total ? event_total : 1));
        plan->event_delays =
            calloc(event_total ? event_total : 1, sizeof(uint32_t));
        plan->event_lines =
            calloc(event_total ? event_total : 1, sizeof(EVENT_LINE *));
        plan->event_held =
            calloc(event_total ? event_total : 1, sizeof(EDGE_HELD *));
        plan->ends = malloc(sizeof(EDGE_HELD *) * (end_max ? end_max : 1));
        plan->event_src_count = event_total;
        plan->ep_from =
            malloc(sizeof(GRAPH_PORT *) * (from_total ? from_total : 1));
        plan->ep_to = malloc(sizeof(GRAPH_PORT *) * (to_total ? to_total : 1));
        plan->ep_paths = malloc(sizeof(GraphLatencyPath) * (from_total + 1) *
                                (to_total + 1));
    }
    if (!plan || !order || !plan->nodes || !plan->ports || !plan->audio_srcs ||
        !plan->audio_delays || !plan->audio_lines || !plan->clamps ||
        !plan->event_srcs || !plan->event_delays || !plan->event_lines ||
        !plan->event_held || !plan->ends || !plan->ep_from || !plan->ep_to ||
        !plan->ep_paths)
        goto fail;

    // the queue doubles as the order
    size_t count = 0;
    for (size_t i = 0; i < n; i++) {
        if (graph->nodes[i]->pending == 0)
            order[count++] = graph->nodes[i];
    }
    for (size_t q = 0; q < count; q++) {
        GRAPH_NODE *node = order[q];
        for (size_t p = 0; p < node->port_count; p++) {
            GRAPH_PORT *port = node->ports[p];
            if (port->flow != PORT_FLOW_OUTPUT)
                continue;
            for (size_t e = 0; e < port->peer_count; e++) {
                GRAPH_NODE *next = port->peers[e]->node;
                if (--next->pending == 0)
                    order[count++] = next;
            }
        }
    }
    // a loop - connect refuses them
    if (count != n)
        goto fail;

    size_t port_i = 0;
    size_t audio_i = 0;
    size_t event_i = 0;
    for (size_t i = 0; i < n; i++) {
        GRAPH_NODE *node = order[i];
        PLAN_NODE *plan_node = &plan->nodes[i];
        plan_node->process = node->process;
        plan_node->user_data = node->user_data;
        plan_node->port_first = port_i;
        for (size_t p = 0; p < node->port_count; p++) {
            GRAPH_PORT *port = node->ports[p];
            if (port->flow != PORT_FLOW_INPUT)
                continue;
            PLAN_PORT *in = plan_port_fill(&plan->ports[port_i++], port);
            if (node->kind == GRAPH_NODE_PLAYBACK)
                plan->ep_to[plan->ep_to_count++] = port;
            bool audio = port->type == PORT_TYPE_AUDIO;
            in->src_first = audio ? audio_i : event_i;
            in->src_count = port->peer_count;
            for (size_t e = 0; e < port->peer_count; e++) {
                const GRAPH_PORT *src = port->peers[e];
                if (audio)
                    plan->audio_srcs[audio_i++] = src->buffer;
                else if (port->type == PORT_TYPE_MIDI)
                    plan->event_srcs[event_i++].midi = src->midi_buf;
                else
                    plan->event_srcs[event_i++].control = src->control_buf;
            }
        }
        plan_node->in_count = port_i - plan_node->port_first;
        for (size_t p = 0; p < node->port_count; p++) {
            GRAPH_PORT *port = node->ports[p];
            if (port->flow != PORT_FLOW_OUTPUT)
                continue;
            plan_port_fill(&plan->ports[port_i++], port);
            if (node->kind == GRAPH_NODE_CAPTURE)
                plan->ep_from[plan->ep_from_count++] = port;
        }
        plan_node->out_count =
            port_i - plan_node->port_first - plan_node->in_count;
    }
    plan->node_count = n;
    plan->port_count = port_total;
    plan->max_frames = graph->max_buffer_size;
    plan->silence = graph->silence;
    plan->midi_empty = graph->midi_empty;
    plan->control_empty = graph->control_empty;
    if (graph->compensate)
        plan_delays_build(plan, order, n);
    if (!plan_lines_build(graph, plan))
        goto fail;
    plan_latency_build(plan, order, n, port_total);
    free(order);
    return plan;
fail:
    free(order);
    plan_free(plan);
    return NULL;
}

int graph_plan_update(GRAPH *graph) {
    if (!graph)
        return -1;
    retired_reclaim(graph);
    if (graph->plan_built_from == graph->generation)
        return 0;
    GRAPH_PLAN *plan = plan_build(graph);
    if (!plan)
        return -1;
    plan->gen = graph->plan_gen + 1;
    GRAPH_PLAN *old = atomic_exchange(&graph->plan, plan);
    graph->plan_gen = plan->gen;
    graph->plan_built_from = graph->generation;
    if (old) {
        old->free_at = plan->gen;
        old->retired_next = graph->retired_plans;
        graph->retired_plans = old;
    }
    return 0;
}

// an endpoint port's row / column, the last one for NULL. false when it is none
static bool ep_index(GRAPH_PORT *const *ports, size_t count,
                     const GRAPH_PORT *port, size_t *out) {
    *out = count;
    if (!port)
        return true;
    for (size_t i = 0; i < count; i++) {
        if (ports[i] == port) {
            *out = i;
            return true;
        }
    }
    return false;
}

bool graph_latency_path(const GRAPH *graph, const GRAPH_PORT *from,
                        const GRAPH_PORT *to, GraphLatencyRange *out) {
    if (!graph || !out)
        return false;
    // [main-thread] publishes the plans, nothing frees the newest
    const GRAPH_PLAN *plan = atomic_load(&graph->plan);
    size_t r, c;
    if (!plan || !ep_index(plan->ep_from, plan->ep_from_count, from, &r) ||
        !ep_index(plan->ep_to, plan->ep_to_count, to, &c))
        return false;
    const GraphLatencyPath *path =
        &plan->ep_paths[r * (plan->ep_to_count + 1) + c];
    if (!path->reached)
        return false;
    *out = path->range;
    return true;
}

// dst = src, or dst += src
static void frames_put(SAMPLE_T *dst, const SAMPLE_T *src, NFRAMES_T nframes,
                       bool add) {
    if (!add) {
        memcpy(dst, src, sizeof(SAMPLE_T) * nframes);
        return;
    }
    for (NFRAMES_T f = 0; f < nframes; f++)
        dst[f] += src[f];
}

// [audio-thread] src goes in, the frames from delay ago come out into dst, or
// are added to it. Written first: a delay under nframes reads some of src
static void line_run_rt(DELAY_LINE *line, const SAMPLE_T *src, SAMPLE_T *dst,
                        NFRAMES_T nframes, bool add) {
    uint32_t len = line->len;
    uint32_t head = len - line->pos < nframes ? len - line->pos : nframes;
    memcpy(&line->buf[line->pos], src, sizeof(SAMPLE_T) * head);
    memcpy(line->buf, &src[head], sizeof(SAMPLE_T) * (nframes - head));
    uint32_t r = line->pos >= line->delay ? line->pos - line->delay
                                          : line->pos + len - line->delay;
    head = len - r < nframes ? len - r : nframes;
    frames_put(dst, &line->buf[r], head, add);
    frames_put(&dst[head], line->buf, nframes - head, add);
    line->pos += nframes;
    if (line->pos >= len)
        line->pos -= len;
}

static uint32_t line_rec_len(uint32_t size) {
    uint32_t len = (uint32_t)sizeof(LINE_REC) + size;
    return (len + LINE_REC_ALIGN - 1) & ~(uint32_t)(LINE_REC_ALIGN - 1);
}

// [audio-thread] a record at the tail, or at 0 after a skip record when the
// rest of the ring is too short. false when it does not leave keep bytes free.
// A record start leaves room for a skip record: LINE_REC fits LINE_REC_ALIGN
static bool line_put_rt(EVENT_LINE *line, uint32_t due, const void *data,
                        uint32_t size, uint32_t keep) {
    if (line->used == 0)
        line->head = line->tail = 0;
    uint32_t len = line_rec_len(size);
    uint32_t rest = LINE_BYTES - line->tail;
    if ((len > rest ? rest + len : len) + keep > LINE_BYTES - line->used)
        return false;
    if (len > rest) {
        LINE_REC skip = {0, LINE_REC_SKIP};
        memcpy(&line->ring[line->tail], &skip, sizeof(skip));
        line->used += rest;
        line->tail = 0;
    }
    LINE_REC rec = {due, size};
    memcpy(&line->ring[line->tail], &rec, sizeof(rec));
    memcpy(&line->ring[line->tail + sizeof(rec)], data, size);
    line->tail = (line->tail + len) % LINE_BYTES;
    line->used += len;
    return true;
}

// [audio-thread] the oldest record's bytes and its frame in the cycle, NULL
// when none is due
static const uint8_t *line_due_rt(EVENT_LINE *line, NFRAMES_T nframes,
                                  uint32_t *frame, uint32_t *size) {
    if (line->used == 0)
        return NULL;
    LINE_REC rec;
    memcpy(&rec, &line->ring[line->head], sizeof(rec));
    if (rec.size == LINE_REC_SKIP) {
        line->used -= LINE_BYTES - line->head;
        line->head = 0;
        memcpy(&rec, line->ring, sizeof(rec));
    }
    // late behind a later one or a full cycle: at the first frame, the buffer
    // moves it up behind the one before. A held due lies within COMP_MAX and a
    // few cycles of now, so the wrap compares
    *frame = (int32_t)(rec.due - line->now) < 0 ? 0 : rec.due - line->now;
    *size = rec.size;
    return *frame < nframes ? &line->ring[line->head + sizeof(rec)] : NULL;
}

// [audio-thread] the oldest record, of size bytes, is out
static void line_pop_rt(EVENT_LINE *line, uint32_t size) {
    uint32_t len = line_rec_len(size);
    line->head = (line->head + len) % LINE_BYTES;
    line->used -= len;
}

// [audio-thread] src's events go in delay frames later, the due ones come out
// into the line's buffer, returned - what it has no room for in the next
// cycle. The ring keeps the push order: after a delay change one due before
// the newest held waits for it, late, and goes out with it. A flush of the
// source drops what the line holds and sends src through undelayed
static MIDI_BUF *midi_line_run_rt(EVENT_LINE *line, const MIDI_BUF *src,
                                  uint32_t delay, NFRAMES_T nframes) {
    if (line->from->rt_flush) {
        line->used = 0;
        delay = 0;
    }
    MIDI_BUF_ITER it = midi_buf_iter(src);
    MIDI_EVENT ev;
    while (midi_buf_next(&it, &ev)) {
        if (!line_put_rt(line, line->now + ev.frame + delay, ev.data, ev.size,
                         0))
            atomic_fetch_add(&line->dropped, 1);
    }
    midi_buf_clear(line->midi_out, nframes);
    const uint8_t *data;
    uint32_t frame, size;
    while ((data = line_due_rt(line, nframes, &frame, &size)) &&
           midi_buf_fits(line->midi_out, size, 0)) {
        midi_buf_push(line->midi_out, frame, data, size);
        line_pop_rt(line, size);
    }
    line->now += nframes;
    return line->midi_out;
}

// [audio-thread] the same for a control edge, without a flush. The ring keeps
// room for a release of every pair
static CONTROL_BUF *control_line_run_rt(EVENT_LINE *line,
                                        const CONTROL_BUF *src, uint32_t delay,
                                        NFRAMES_T nframes) {
    CONTROL_BUF_ITER it = control_buf_iter(src);
    CONTROL_REC rec;
    while (control_buf_next(&it, &rec)) {
        uint32_t keep =
            rec.kind == CONTROL_RELEASE
                ? 0
                : GRAPH_CONTROL_PAIRS_MAX * line_rec_len(sizeof(rec));
        if (!line_put_rt(line, line->now + rec.frame + delay, &rec, sizeof(rec),
                         keep))
            atomic_fetch_add(&line->dropped, 1);
    }
    control_buf_clear(line->control_out, nframes);
    const uint8_t *data;
    uint32_t frame, size;
    while ((data = line_due_rt(line, nframes, &frame, &size)) &&
           control_buf_room(line->control_out) > 0) {
        memcpy(&rec, data, sizeof(rec));
        rec.frame = frame;
        control_buf_push(line->control_out, rec);
        line_pop_rt(line, size);
    }
    line->now += nframes;
    return line->control_out;
}

// [audio-thread] what arrives through the edge this cycle. A data byte's top
// bit is not checked by the buffers
static void held_note_rt(EDGE_HELD *held, const MIDI_BUF *buf) {
    MIDI_BUF_ITER it = midi_buf_iter(buf);
    MIDI_EVENT ev;
    while (midi_buf_next(&it, &ev)) {
        const uint8_t *d = ev.data;
        uint8_t type = midi_type(d);
        if (type == MIDI_NOTE_ON || type == MIDI_NOTE_OFF) {
            unsigned int bit = midi_channel(d) * 128U + (d[1] & 0x7FU);
            uint64_t mask = (uint64_t)1 << (bit % 64);
            if (midi_is_note_on(d))
                held->notes[bit / 64] |= mask;
            else
                held->notes[bit / 64] &= ~mask;
        } else {
            midi_ctl_held_msg(&held->ctls, d);
        }
    }
}

// [audio-thread] its controllers to rest, then note-offs, at the first frame
// while keep bytes stay free, each cleared as it goes out. The rest waits for
// the next cycle
static void held_end_rt(EDGE_HELD *held, MIDI_BUF *buf, uint32_t keep) {
    if (!midi_ctl_held_end(&held->ctls, buf, keep))
        return;
    for (unsigned int w = 0; w < HELD_WORDS; w++) {
        while (held->notes[w]) {
            unsigned int bit =
                w * 64 + (unsigned int)__builtin_ctzll(held->notes[w]);
            uint8_t msg[3] = {(uint8_t)(MIDI_NOTE_OFF | bit / 128),
                              (uint8_t)(bit % 128),
                              MIDI_RELEASE_VELOCITY_DEFAULT};
            if (!midi_buf_fits(buf, 3, keep) || !midi_buf_push(buf, 0, msg, 3))
                return;
            held->notes[w] &= held->notes[w] - 1;
        }
    }
    atomic_store(&held->ended, true);
}

// [audio-thread] rec's place among the pairs the edge plays, pair_count when it
// has none
static uint32_t control_pair_find(EDGE_HELD *held, const CONTROL_REC *rec) {
    // many params move in the same order step after step: from the last one on
    for (uint32_t n = 0; n < held->pair_count; n++) {
        uint32_t i = (held->pair_next + n) % held->pair_count;
        const CONTROL_PAIR *pair = &held->pairs[i];
        if (pair->param != rec->param || pair->source_uid != rec->source_uid ||
            pair->source_tag != rec->source_tag)
            continue;
        held->pair_next = i + 1;
        return i;
    }
    return held->pair_count;
}

// [audio-thread] a record the edge brings goes into the input's buffer: a value
// of a pair that has or gets a place, a release of one that plays. Only what
// went in counts as played, a release without room is owed
static void control_hear_rt(EDGE_HELD *held, CONTROL_BUF *buf,
                            const CONTROL_REC *rec) {
    uint32_t i = control_pair_find(held, rec);
    bool playing = i < held->pair_count;
    if (rec->kind == CONTROL_RELEASE) {
        if (!playing)
            return;
        if (control_buf_room(buf) == 0) {
            held->pairs[i].owed = true;
            return;
        }
        control_buf_push(buf, *rec);
        held->pairs[i] = held->pairs[--held->pair_count];
        return;
    }
    if (i == GRAPH_CONTROL_PAIRS_MAX) {
        unsigned int none = REFUSED_NONE;
        atomic_compare_exchange_strong(&held->refused, &none, REFUSED_SOME);
        return;
    }
    if (!control_buf_push(buf, *rec))
        return;
    held->pairs[i] = (CONTROL_PAIR){.param = rec->param,
                                    .source_tag = rec->source_tag,
                                    .source_uid = rec->source_uid};
    if (!playing)
        held->pair_count++;
}

// [audio-thread] releases every pair, or the owed ones only, at the first
// frame. false when some had no room
static bool control_release_rt(EDGE_HELD *held, CONTROL_BUF *buf, bool every) {
    // backwards: the last one takes a released one's place
    for (uint32_t i = held->pair_count; i > 0; i--) {
        CONTROL_PAIR *pair = &held->pairs[i - 1];
        if (!every && !pair->owed)
            continue;
        CONTROL_REC rec = {.param = pair->param,
                           .kind = CONTROL_RELEASE,
                           .source_tag = pair->source_tag,
                           .source_uid = pair->source_uid};
        // a cycle of no frames takes none
        if (control_buf_room(buf) == 0 || !control_buf_push(buf, rec))
            return false;
        *pair = held->pairs[--held->pair_count];
    }
    return true;
}

// a control input's rt slot: the releases first, then its sources' records
// merged, each through its line if it has one
static void plan_control_input_rt(const GRAPH_PLAN *plan, const PLAN_PORT *in,
                                  NFRAMES_T nframes) {
    CONTROL_BUF *buf = in->control_buf;
    in->port->rt_control_buf = buf ? buf : plan->control_empty;
    // had no source yet
    if (!buf)
        return;
    control_buf_clear(buf, nframes);
    for (size_t e = 0; e < in->end_count; e++) {
        EDGE_HELD *held = plan->ends[in->end_first + e];
        if (control_release_rt(held, buf, true))
            atomic_store(&held->ended, true);
    }
    EDGE_HELD *const *helds = &plan->event_held[in->src_first];
    const CONTROL_BUF *heard[CONTROL_BUF_MERGE_MAX];
    // connect takes no more sources
    uint32_t n = in->src_count < CONTROL_BUF_MERGE_MAX ? (uint32_t)in->src_count
                                                       : CONTROL_BUF_MERGE_MAX;
    for (uint32_t s = 0; s < n; s++) {
        size_t i = in->src_first + s;
        EVENT_LINE *line = plan->event_lines[i];
        heard[s] = plan->event_srcs[i].control;
        if (line)
            heard[s] = control_line_run_rt(line, heard[s],
                                           plan->event_delays[i], nframes);
        control_release_rt(helds[s], buf, false);
    }
    CONTROL_BUF_MERGE_ITER it = control_buf_merge_iter(heard, n);
    CONTROL_REC rec;
    uint32_t src;
    while (control_buf_merge_next(&it, &rec, &src))
        control_hear_rt(helds[src], buf, &rec);
}

// the input's rt slots: silence / empty, its one undelayed source, or the sum
// of its sources, each through its line if it has one. While it has a dropped
// edge to end, its own buffer: the ends first, in the room its sources leave
static void plan_input_rt(const GRAPH_PLAN *plan, const PLAN_PORT *in,
                          NFRAMES_T nframes) {
    in->port->rt_latency = in->latency;
    in->port->rt_delay = in->delay;
    if (in->type == PORT_TYPE_CONTROL) {
        plan_control_input_rt(plan, in, nframes);
        return;
    }
    if (in->type == PORT_TYPE_AUDIO) {
        SAMPLE_T *const *srcs = &plan->audio_srcs[in->src_first];
        DELAY_LINE *const *lines = &plan->audio_lines[in->src_first];
        SAMPLE_T *buf = plan->silence;
        if (in->src_count == 1 && !lines[0]) {
            buf = srcs[0];
        } else if (in->src_count > 0) {
            buf = in->buffer;
            for (size_t s = 0; s < in->src_count; s++) {
                if (lines[s])
                    line_run_rt(lines[s], srcs[s], buf, nframes, s > 0);
                else
                    frames_put(buf, srcs[s], nframes, s > 0);
            }
        }
        in->port->rt_buffer = buf;
        return;
    }
    // connect takes no more sources
    MIDI_BUF *heard[MIDI_BUF_MERGE_MAX];
    uint32_t n = in->src_count < MIDI_BUF_MERGE_MAX ? (uint32_t)in->src_count
                                                    : MIDI_BUF_MERGE_MAX;
    for (uint32_t s = 0; s < n; s++) {
        size_t i = in->src_first + s;
        EVENT_LINE *line = plan->event_lines[i];
        heard[s] = line ? midi_line_run_rt(line, plan->event_srcs[i].midi,
                                           plan->event_delays[i], nframes)
                        : plan->event_srcs[i].midi;
        held_note_rt(plan->event_held[i], heard[s]);
    }
    EDGE_HELD *const *ends = &plan->ends[in->end_first];
    bool ending = false;
    for (size_t e = 0; e < in->end_count && !ending; e++)
        ending = !atomic_load(&ends[e]->ended);
    MIDI_BUF *buf = plan->midi_empty;
    if (ending) {
        buf = in->midi_buf;
        midi_buf_clear(buf, nframes);
        uint32_t keep = 0;
        for (uint32_t s = 0; s < n; s++)
            keep += midi_buf_bytes(heard[s]);
        for (size_t e = 0; e < in->end_count; e++) {
            if (!atomic_load(&ends[e]->ended))
                held_end_rt(ends[e], buf, keep);
        }
        midi_buf_merge(buf, (const MIDI_BUF *const *)heard, n);
    } else if (n == 1) {
        buf = heard[0];
    } else if (n > 1) {
        buf = in->midi_buf;
        midi_buf_clear(buf, nframes);
        midi_buf_merge(buf, (const MIDI_BUF *const *)heard, n);
    }
    in->port->rt_midi_buf = buf;
}

void graph_process_rt(GRAPH *graph, NFRAMES_T nframes) {
    GRAPH_PLAN *plan = atomic_load(&graph->plan);
    if (!plan || nframes > plan->max_frames)
        return;
    // from here the older plans are free to go
    atomic_store(&graph->ack, plan->gen);
    for (size_t i = 0; i < plan->node_count; i++) {
        const PLAN_NODE *node = &plan->nodes[i];
        const PLAN_PORT *ins = &plan->ports[node->port_first];
        const PLAN_PORT *outs = ins + node->in_count;
        for (size_t p = 0; p < node->in_count; p++)
            plan_input_rt(plan, &ins[p], nframes);
        for (size_t p = 0; p < node->out_count; p++) {
            outs[p].port->rt_latency = outs[p].latency;
            outs[p].port->rt_delay = outs[p].delay;
            outs[p].port->rt_flush = false;
            if (outs[p].type == PORT_TYPE_AUDIO) {
                outs[p].port->rt_buffer = outs[p].buffer;
                continue;
            }
            // NULL for the other type
            midi_buf_clear(outs[p].midi_buf, nframes);
            control_buf_clear(outs[p].control_buf, nframes);
            outs[p].port->rt_midi_buf = outs[p].midi_buf;
            outs[p].port->rt_control_buf = outs[p].control_buf;
        }
        if (node->process && node->process(node->user_data, nframes))
            continue;
        // did not write them - downstream must not read the last cycle's
        for (size_t p = 0; p < node->out_count; p++) {
            if (outs[p].type == PORT_TYPE_AUDIO)
                memset(outs[p].buffer, 0, sizeof(SAMPLE_T) * nframes);
            midi_buf_clear(outs[p].midi_buf, nframes);
            control_buf_clear(outs[p].control_buf, nframes);
        }
    }
    atomic_store(&graph->ran, plan->gen);
    atomic_fetch_add(&graph->cycles, 1U);
}

bool graph_plan_ran(const GRAPH *graph) {
    if (!graph)
        return false;
    if (atomic_load(&graph->ran) != graph->plan_gen)
        return false;
    const GRAPH_PLAN *plan = atomic_load(&graph->plan);
    for (size_t i = 0; plan && i < plan->end_count; i++)
        if (!atomic_load(&plan->ends[i]->ended))
            return false;
    return true;
}

unsigned int graph_cycles(const GRAPH *graph) {
    return graph ? atomic_load(&graph->cycles) : 0;
}

static void drops_take(GRAPH *graph, unsigned int type, GRAPH_DROPS_FN fn,
                       void *arg) {
    if (!graph || !fn)
        return;
    for (size_t i = 0; i < graph->view_count; i++) {
        GRAPH_PORT *port = graph->view[i];
        // an output's own buffer, or an input's sum. NULL for the other types
        uint32_t dropped = type == PORT_TYPE_MIDI
                               ? midi_buf_dropped_take(port->midi_buf)
                               : control_buf_dropped_take(port->control_buf);
        if (dropped == 0)
            continue;
        GraphPortInfo info;
        port_info_fill(port, &info);
        fn(arg, &info, dropped);
    }
    // the lines', on their edge's input. A change since may have freed a
    // removed node its ports point to - their counts wait
    const GRAPH_PLAN *plan = atomic_load(&graph->plan);
    if (!plan || graph->plan_built_from != graph->generation)
        return;
    for (size_t i = 0; i < plan->port_count; i++) {
        const PLAN_PORT *in = &plan->ports[i];
        if (in->type != type)
            continue;
        uint32_t dropped = 0;
        for (size_t e = 0; e < in->src_count; e++) {
            EVENT_LINE *line = plan->event_lines[in->src_first + e];
            if (line)
                dropped += atomic_exchange(&line->dropped, 0U);
        }
        if (dropped == 0)
            continue;
        GraphPortInfo info;
        port_info_fill(in->port, &info);
        fn(arg, &info, dropped);
    }
}

void graph_midi_drops_take(GRAPH *graph, GRAPH_DROPS_FN fn, void *arg) {
    drops_take(graph, PORT_TYPE_MIDI, fn, arg);
}

void graph_control_drops_take(GRAPH *graph, GRAPH_DROPS_FN fn, void *arg) {
    drops_take(graph, PORT_TYPE_CONTROL, fn, arg);
}

void graph_control_refused_take(GRAPH *graph, GRAPH_REFUSED_FN fn, void *arg) {
    if (!graph || !fn)
        return;
    const GRAPH_PLAN *plan = atomic_load(&graph->plan);
    // as the lines' drops above
    if (!plan || graph->plan_built_from != graph->generation)
        return;
    for (size_t i = 0; i < plan->port_count; i++) {
        const PLAN_PORT *in = &plan->ports[i];
        if (in->type != PORT_TYPE_CONTROL)
            continue;
        for (size_t e = 0; e < in->src_count; e++) {
            EDGE_HELD *held = plan->event_held[in->src_first + e];
            if (atomic_load(&held->refused) != REFUSED_SOME)
                continue;
            atomic_store(&held->refused, REFUSED_TOLD);
            GraphPortInfo from, to;
            port_info_fill(in->port->peers[e], &from);
            port_info_fill(in->port, &to);
            fn(arg, &from, &to);
        }
    }
}

void graph_delay_clamps_take(GRAPH *graph, GRAPH_CLAMPS_FN fn, void *arg) {
    if (!graph || !fn)
        return;
    const GRAPH_PLAN *plan = atomic_load(&graph->plan);
    // a change since may have freed a removed node its ports point to - the
    // next plan reports
    if (!plan || plan->gen == graph->clamps_taken ||
        graph->plan_built_from != graph->generation)
        return;
    graph->clamps_taken = plan->gen;
    for (size_t i = 0; i < plan->clamp_count; i++) {
        GraphPortInfo from, to;
        port_info_fill(plan->clamps[i].from, &from);
        port_info_fill(plan->clamps[i].to, &to);
        fn(arg, &from, &to, plan->clamps[i].needed, COMP_MAX);
    }
}

SAMPLE_T *graph_port_audio_rt(const GRAPH_PORT *port) {
    return port ? port->rt_buffer : NULL;
}

MIDI_BUF *graph_port_midi_rt(const GRAPH_PORT *port) {
    return port ? port->rt_midi_buf : NULL;
}

CONTROL_BUF *graph_port_control_rt(const GRAPH_PORT *port) {
    return port ? port->rt_control_buf : NULL;
}

GraphLatencyRange graph_port_latency_rt(const GRAPH_PORT *port) {
    return port ? port->rt_latency : (GraphLatencyRange){0, 0};
}

uint32_t graph_port_delay_rt(const GRAPH_PORT *port) {
    return port ? port->rt_delay : 0;
}

void graph_port_midi_flush_rt(GRAPH_PORT *port) {
    // only a MIDI source's is read, by its edges' lines
    if (port)
        port->rt_flush = true;
}
