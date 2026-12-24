/*
 * contrib.midi: MIDI keyboards, heard through the ALSA sequencer.
 *
 * The sequencer and not the raw devices: it lists every source the system
 * knows, hardware and software alike, it parses the byte stream, and several
 * programs can listen to one port at once, where a raw device belongs to
 * whoever opened it first (on a PipeWire desktop, not us).
 *
 * One client with one port of its own, that others are connected to. A thread
 * waits on it, stamps each message with the monotonic clock as it arrives and
 * puts it on a ring; the program takes them off when it likes and still knows
 * when they were played.
 *
 * libasound is loaded when it is first wanted and its functions declared here,
 * so a program neither links it nor needs its headers, and one on a machine
 * without it, or without a sequencer, has no ports. AETHER_MIDI_LIB names
 * another library with the same functions, for a test to be the keyboard.
 */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

int64_t os_now_monotonic_ns_raw(void);

#define MIDI_RING 1024      /* a power of two */
#define MIDI_PORTS 64
#define MIDI_NAME 160

typedef struct { int64_t ns; int32_t msg; int32_t port; } MidiEvent;
typedef struct {
    char id[MIDI_NAME];
    char name[MIDI_NAME];
    int client, port;
    int open;
} MidiPort;

static char g_midi_error[200] = "";
const char* ae_midi_error(void) { return g_midi_error; }

#if defined(__linux__)

#include <dlfcn.h>
#include <errno.h>
#include <poll.h>
#include <pthread.h>
#include <stdatomic.h>
#include <unistd.h>

/* What of <alsa/seq_event.h> and <alsa/seq.h> is used, as the ABI has it. */
typedef struct { unsigned char client, port; } SeqAddr;
typedef struct { unsigned char channel, note, velocity, off_velocity; unsigned int duration; } SeqNote;
typedef struct { unsigned char channel, unused[3]; unsigned int param; int value; } SeqCtrl;
typedef struct {
    unsigned char type, flags, tag, queue;
    union { unsigned int tick; struct { unsigned int sec, nsec; } time; } time;
    SeqAddr source, dest;
    union { SeqNote note; SeqCtrl control; unsigned char raw[12]; } data;
} SeqEvent;

enum {
    EV_NOTEON = 6, EV_NOTEOFF = 7, EV_KEYPRESS = 8, EV_CONTROLLER = 10, EV_CHANPRESS = 12, EV_PITCHBEND = 13,
    OPEN_OUTPUT = 1, OPEN_INPUT = 2, NONBLOCK = 1,
    CAP_READ = 1, CAP_WRITE = 2, CAP_SUBS_READ = 32, CAP_SUBS_WRITE = 64, CAP_NO_EXPORT = 128,
    TYPE_MIDI_GENERIC = 2, TYPE_APPLICATION = 1 << 20,
    CLIENT_SYSTEM = 0
};

static struct {
    int (*open)(void**, const char*, int, int);
    int (*close)(void*);
    int (*set_client_name)(void*, const char*);
    int (*create_simple_port)(void*, const char*, unsigned, unsigned);
    int (*client_id)(void*);
    size_t (*client_info_sizeof)(void);
    void (*client_info_set_client)(void*, int);
    int (*client_info_get_client)(const void*);
    const char* (*client_info_get_name)(void*);
    int (*query_next_client)(void*, void*);
    size_t (*port_info_sizeof)(void);
    void (*port_info_set_client)(void*, int);
    void (*port_info_set_port)(void*, int);
    int (*port_info_get_port)(const void*);
    const char* (*port_info_get_name)(const void*);
    unsigned (*port_info_get_capability)(const void*);
    unsigned (*port_info_get_type)(const void*);
    int (*query_next_port)(void*, void*);
    int (*connect_from)(void*, int, int, int);
    int (*disconnect_from)(void*, int, int, int);
    int (*event_input)(void*, SeqEvent**);
    int (*poll_descriptors_count)(void*, short);
    int (*poll_descriptors)(void*, struct pollfd*, unsigned, short);
} A;

static void* g_seq;         /* our port and its connections; the thread reads it */
static void* g_query;       /* for listing, so that a slow list never holds the thread up */
static int g_port = -1;
static int g_wake[2] = { -1, -1 };
static pthread_t g_thread;
static pthread_mutex_t g_seq_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_mutex_t g_ports_lock = PTHREAD_MUTEX_INITIALIZER;
static atomic_int g_stop;
static MidiPort g_ports[MIDI_PORTS];
static int g_port_count;
static MidiEvent g_ring[MIDI_RING];
static atomic_uint g_head, g_tail;      /* written by the thread, by the program */
static atomic_llong g_dropped;

static int load(void) {
    const char* named = getenv("AETHER_MIDI_LIB");
    void* lib = dlopen(named && named[0] ? named : "libasound.so.2", RTLD_NOW | RTLD_LOCAL);
    if (!lib) { snprintf(g_midi_error, sizeof g_midi_error, "no ALSA library"); return 0; }
#define FN(name) *(void**)(&A.name) = dlsym(lib, "snd_seq_" #name); if (!A.name) goto missing;
    FN(open) FN(close) FN(set_client_name) FN(create_simple_port) FN(client_id)
    FN(client_info_sizeof) FN(client_info_set_client) FN(client_info_get_client) FN(client_info_get_name)
    FN(query_next_client) FN(port_info_sizeof) FN(port_info_set_client) FN(port_info_set_port)
    FN(port_info_get_port) FN(port_info_get_name) FN(port_info_get_capability) FN(port_info_get_type)
    FN(query_next_port) FN(connect_from) FN(disconnect_from) FN(event_input)
    FN(poll_descriptors_count) FN(poll_descriptors)
#undef FN
    return 1;                            /* the library stays for the process */
missing:
    snprintf(g_midi_error, sizeof g_midi_error, "the ALSA library is not one this knows");
    dlclose(lib);
    return 0;
}

static void push(int msg, int port) {
    unsigned head = atomic_load_explicit(&g_head, memory_order_relaxed);
    if (head - atomic_load_explicit(&g_tail, memory_order_acquire) >= MIDI_RING) {
        atomic_fetch_add(&g_dropped, 1);
        return;
    }
    g_ring[head % MIDI_RING] = (MidiEvent){ os_now_monotonic_ns_raw(), msg, port };
    atomic_store_explicit(&g_head, head + 1, memory_order_release);
}

/* status | first << 8 | second << 16, as a keyboard would send it. */
static void deliver(const SeqEvent* e) {
    int s, a = 0, b = 0;
    switch (e->type) {
    case EV_NOTEON:     s = 0x90; a = e->data.note.note; b = e->data.note.velocity; break;
    case EV_NOTEOFF:    s = 0x80; a = e->data.note.note; b = e->data.note.velocity; break;
    case EV_KEYPRESS:   s = 0xA0; a = e->data.note.note; b = e->data.note.velocity; break;
    case EV_CONTROLLER: s = 0xB0; a = (int)e->data.control.param; b = e->data.control.value; break;
    case EV_CHANPRESS:  s = 0xD0; a = e->data.control.value; break;
    case EV_PITCHBEND:  s = 0xE0; a = (e->data.control.value + 8192) & 127; b = (e->data.control.value + 8192) >> 7; break;
    default: return;
    }
    /* A note and a controller both have their channel first. */
    s |= e->data.note.channel & 15;
    pthread_mutex_lock(&g_ports_lock);
    for (int i = 0; i < g_port_count; i++) {
        if (g_ports[i].open && g_ports[i].client == e->source.client && g_ports[i].port == e->source.port) {
            push(s | (a & 127) << 8 | (b & 127) << 16, i);
            break;
        }
    }
    pthread_mutex_unlock(&g_ports_lock);
}

static void* listen_(void* none) {
    (void)none;
    struct pollfd fds[17];
    int n = A.poll_descriptors_count(g_seq, POLLIN);
    if (n > 16) n = 16;
    A.poll_descriptors(g_seq, fds, (unsigned)n, POLLIN);
    fds[n] = (struct pollfd){ g_wake[0], POLLIN, 0 };
    while (!atomic_load(&g_stop)) {
        if (poll(fds, (nfds_t)n + 1, -1) < 0 && errno != EINTR) break;
        while (!atomic_load(&g_stop)) {
            SeqEvent ev, *p = NULL;
            pthread_mutex_lock(&g_seq_lock);        /* connecting uses it too */
            int rc = A.event_input(g_seq, &p);
            int got = rc >= 0 && p;
            if (got) ev = *p;
            pthread_mutex_unlock(&g_seq_lock);
            if (!got) break;
            deliver(&ev);
        }
    }
    return NULL;
}

int ae_midi_open(const char* client) {
    if (g_seq) return 1;
    if (!A.open && !load()) { memset(&A, 0, sizeof A); return 0; }
    if (A.open(&g_seq, "default", OPEN_INPUT, NONBLOCK) < 0) {
        g_seq = NULL;
        snprintf(g_midi_error, sizeof g_midi_error, "no ALSA sequencer");
        return 0;
    }
    if (A.open(&g_query, "default", OPEN_OUTPUT, 0) < 0) g_query = NULL;
    A.set_client_name(g_seq, client);
    g_port = A.create_simple_port(g_seq, "MIDI in", CAP_WRITE | CAP_SUBS_WRITE, TYPE_MIDI_GENERIC | TYPE_APPLICATION);
    atomic_store(&g_stop, 0);
    if (!g_query || g_port < 0 || pipe(g_wake) != 0) goto failed;
    if (pthread_create(&g_thread, NULL, listen_, NULL) != 0) {
        close(g_wake[0]);
        close(g_wake[1]);
        goto failed;
    }
    g_midi_error[0] = 0;
    return 1;
failed:
    if (g_query) A.close(g_query);
    A.close(g_seq);
    g_seq = g_query = NULL;
    snprintf(g_midi_error, sizeof g_midi_error, "the ALSA sequencer would not open");
    return 0;
}

void ae_midi_close(void) {
    if (!g_seq) return;
    atomic_store(&g_stop, 1);
    ssize_t w = write(g_wake[1], "x", 1);
    (void)w;
    pthread_join(g_thread, NULL);
    close(g_wake[0]);
    close(g_wake[1]);
    A.close(g_query);
    A.close(g_seq);
    g_seq = g_query = NULL;
    g_port_count = 0;
}

static void plain(char* s) { for (; *s; s++) if (*s == '\t' || *s == '\n') *s = ' '; }

/* List the sources there are now. One that was open and still is there stays
 * open; one that has gone is forgotten. Returns how many. */
int ae_midi_scan(void) {
    if (!g_seq) return 0;
    static MidiPort found[MIDI_PORTS];
    int n = 0;
    void* ci = calloc(1, A.client_info_sizeof());
    void* pi = calloc(1, A.port_info_sizeof());
    int self = A.client_id(g_seq), query = A.client_id(g_query);
    if (ci && pi) A.client_info_set_client(ci, -1);
    while (ci && pi && A.query_next_client(g_query, ci) >= 0) {
        int client = A.client_info_get_client(ci);
        if (client == self || client == query || client == CLIENT_SYSTEM) continue;
        const char* cname = A.client_info_get_name(ci);
        A.port_info_set_client(pi, client);
        A.port_info_set_port(pi, -1);
        while (A.query_next_port(g_query, pi) >= 0 && n < MIDI_PORTS) {
            unsigned caps = A.port_info_get_capability(pi);
            if ((caps & (CAP_READ | CAP_SUBS_READ)) != (CAP_READ | CAP_SUBS_READ) || (caps & CAP_NO_EXPORT)) continue;
            if (!(A.port_info_get_type(pi) & TYPE_MIDI_GENERIC)) continue;
            const char* pname = A.port_info_get_name(pi);
            MidiPort* p = &found[n];
            memset(p, 0, sizeof *p);
            p->client = client;
            p->port = A.port_info_get_port(pi);
            /* By name and not by number: the same when it is plugged in again. */
            snprintf(p->id, 140, "%s:%s", cname, pname);
            if (strncmp(pname, cname, strlen(cname)) == 0) snprintf(p->name, 140, "%s", pname);
            else snprintf(p->name, 140, "%s %s", cname, pname);
            int same = 1;
            for (int i = 0; i < n; i++) if (strncmp(found[i].id, p->id, strlen(p->id)) == 0 && (!found[i].id[strlen(p->id)] || found[i].id[strlen(p->id)] == '#')) same++;
            if (same > 1) {
                snprintf(p->id + strlen(p->id), 16, "#%d", same);
                snprintf(p->name + strlen(p->name), 16, " %d", same);
            }
            plain(p->id);
            plain(p->name);
            n++;
        }
    }
    free(ci);
    free(pi);
    pthread_mutex_lock(&g_ports_lock);
    for (int i = 0; i < n; i++)
        for (int k = 0; k < g_port_count; k++)
            if (strcmp(found[i].id, g_ports[k].id) == 0 && found[i].client == g_ports[k].client && found[i].port == g_ports[k].port) found[i].open = g_ports[k].open;
    memcpy(g_ports, found, sizeof(MidiPort) * (size_t)n);
    g_port_count = n;
    pthread_mutex_unlock(&g_ports_lock);
    return n;
}

int ae_midi_listen(int i, int on) {
    if (!g_seq || i < 0 || i >= g_port_count) return 0;
    if (g_ports[i].open == on) return 1;
    /* Open before it is connected, so that its first message finds it so. */
    pthread_mutex_lock(&g_ports_lock);
    g_ports[i].open = on;
    pthread_mutex_unlock(&g_ports_lock);
    pthread_mutex_lock(&g_seq_lock);
    int rc = on ? A.connect_from(g_seq, g_port, g_ports[i].client, g_ports[i].port)
                : A.disconnect_from(g_seq, g_port, g_ports[i].client, g_ports[i].port);
    pthread_mutex_unlock(&g_seq_lock);
    if (on && rc < 0) {
        pthread_mutex_lock(&g_ports_lock);
        g_ports[i].open = 0;
        pthread_mutex_unlock(&g_ports_lock);
        snprintf(g_midi_error, sizeof g_midi_error, "%.150s would not open", g_ports[i].name);
        return 0;
    }
    return 1;
}

const char* ae_midi_port_id(int i) { return i >= 0 && i < g_port_count ? g_ports[i].id : ""; }
const char* ae_midi_port_name(int i) { return i >= 0 && i < g_port_count ? g_ports[i].name : ""; }
int ae_midi_port_open(int i) { return i >= 0 && i < g_port_count ? g_ports[i].open : 0; }

static MidiEvent g_taken;

int ae_midi_take(void) {
    unsigned tail = atomic_load_explicit(&g_tail, memory_order_relaxed);
    if (tail == atomic_load_explicit(&g_head, memory_order_acquire)) return 0;
    g_taken = g_ring[tail % MIDI_RING];
    atomic_store_explicit(&g_tail, tail + 1, memory_order_release);
    return 1;
}
int64_t ae_midi_dropped(void) { return atomic_load(&g_dropped); }

#else   /* No other system yet: there are no keyboards. */

static MidiEvent g_taken;
int ae_midi_open(const char* client) { (void)client; snprintf(g_midi_error, sizeof g_midi_error, "MIDI is only heard on Linux as yet"); return 0; }
void ae_midi_close(void) {}
int ae_midi_scan(void) { return 0; }
int ae_midi_listen(int i, int on) { (void)i; (void)on; return 0; }
const char* ae_midi_port_id(int i) { (void)i; return ""; }
const char* ae_midi_port_name(int i) { (void)i; return ""; }
int ae_midi_port_open(int i) { (void)i; return 0; }
int ae_midi_take(void) { return 0; }
int64_t ae_midi_dropped(void) { return 0; }

#endif

int ae_midi_taken_msg(void) { return g_taken.msg; }
int ae_midi_taken_port(void) { return g_taken.port; }
int64_t ae_midi_taken_ns(void) { return g_taken.ns; }
