/* A stand-in for libasound's sequencer, for a test to be the keyboard: name it
 * in AETHER_MIDI_LIB. Its two sources, both called "Keys", send whatever is
 * written to the fifo FAKE_MIDI: four bytes a message, the source (0 or 1),
 * then the three a keyboard sends. With ALSA's own headers there
 * (-DWITH_ALSA_HEADERS) it also holds the shape of an event to theirs. */
#include <fcntl.h>
#include <poll.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

typedef struct {
    unsigned char type, flags, tag, queue;
    unsigned int time[2];
    unsigned char source_client, source_port, dest_client, dest_port;
    union { struct { unsigned char channel, note, velocity, off; unsigned int duration; } note;
            struct { unsigned char channel, unused[3]; unsigned int param; int value; } control; } data;
} Event;

#ifdef WITH_ALSA_HEADERS
#include <alsa/asoundlib.h>
#include <stddef.h>
_Static_assert(sizeof(Event) == sizeof(snd_seq_event_t), "an event's size");
_Static_assert(offsetof(Event, source_client) == offsetof(snd_seq_event_t, source), "its source");
_Static_assert(offsetof(Event, data) == offsetof(snd_seq_event_t, data), "its data");
_Static_assert(offsetof(Event, data.control.value) == offsetof(snd_seq_event_t, data.control.value), "a controller's value");
_Static_assert(SND_SEQ_EVENT_NOTEON == 6 && SND_SEQ_EVENT_NOTEOFF == 7 && SND_SEQ_EVENT_KEYPRESS == 8, "notes");
_Static_assert(SND_SEQ_EVENT_CONTROLLER == 10 && SND_SEQ_EVENT_CHANPRESS == 12 && SND_SEQ_EVENT_PITCHBEND == 13, "controllers");
_Static_assert(SND_SEQ_OPEN_OUTPUT == 1 && SND_SEQ_OPEN_INPUT == 2 && SND_SEQ_NONBLOCK == 1, "opening");
_Static_assert(SND_SEQ_PORT_CAP_READ == 1 && SND_SEQ_PORT_CAP_WRITE == 2 && SND_SEQ_PORT_CAP_SUBS_READ == 32
            && SND_SEQ_PORT_CAP_SUBS_WRITE == 64 && SND_SEQ_PORT_CAP_NO_EXPORT == 128, "what a port can do");
_Static_assert(SND_SEQ_PORT_TYPE_MIDI_GENERIC == 2 && SND_SEQ_PORT_TYPE_APPLICATION == 1 << 20, "what a port is");
int main(void) { return 0; }
#else

static int g_fd = -1, g_open;
static int g_connected[2];

int snd_seq_open(void** h, const char* n, int s, int m) {
    (void)n; (void)s; (void)m;
    const char* path = getenv("FAKE_MIDI");
    if (!path) return -1;
    if (g_fd < 0) g_fd = open(path, O_RDWR | O_NONBLOCK);
    *h = (void*)(long)(++g_open);
    return g_fd < 0 ? -1 : 0;
}
int snd_seq_close(void* h) { (void)h; return 0; }
int snd_seq_set_client_name(void* h, const char* n) { (void)h; (void)n; return 0; }
int snd_seq_create_simple_port(void* h, const char* n, unsigned c, unsigned t) { (void)h; (void)n; (void)c; (void)t; return 0; }
int snd_seq_client_id(void* h) { return 127 + (int)(long)h; }
size_t snd_seq_client_info_sizeof(void) { return sizeof(int); }
void snd_seq_client_info_set_client(void* i, int c) { *(int*)i = c; }
int snd_seq_client_info_get_client(const void* i) { return *(const int*)i; }
const char* snd_seq_client_info_get_name(void* i) { return *(int*)i == 0 ? "System" : "Keys"; }
int snd_seq_query_next_client(void* h, void* i) {
    (void)h;
    int* c = i;
    *c = *c < 0 ? 0 : *c == 0 ? 20 : *c == 20 ? 21 : -1;
    return *c < 0 ? -1 : 0;
}
size_t snd_seq_port_info_sizeof(void) { return 2 * sizeof(int); }
void snd_seq_port_info_set_client(void* i, int c) { ((int*)i)[0] = c; }
void snd_seq_port_info_set_port(void* i, int p) { ((int*)i)[1] = p; }
int snd_seq_port_info_get_port(const void* i) { return ((const int*)i)[1]; }
const char* snd_seq_port_info_get_name(const void* i) { return ((const int*)i)[1] == 0 ? "Keys MIDI 1" : "Lights"; }
/* Its second port is one to be written to, and no source. */
unsigned snd_seq_port_info_get_capability(const void* i) { return ((const int*)i)[1] == 0 ? 33 : 66; }
unsigned snd_seq_port_info_get_type(const void* i) { (void)i; return 2; }
int snd_seq_query_next_port(void* h, void* i) { (void)h; int* p = (int*)i + 1; return ++*p > 1 ? -1 : 0; }
int snd_seq_connect_from(void* h, int me, int c, int p) { (void)h; (void)me; (void)p; g_connected[c - 20] = 1; return 0; }
int snd_seq_disconnect_from(void* h, int me, int c, int p) { (void)h; (void)me; (void)p; g_connected[c - 20] = 0; return 0; }
int snd_seq_poll_descriptors_count(void* h, short e) { (void)h; (void)e; return 1; }
int snd_seq_poll_descriptors(void* h, struct pollfd* f, unsigned n, short e) { (void)h; (void)n; f->fd = g_fd; f->events = e; return 1; }

int snd_seq_event_input(void* h, Event** out) {
    (void)h;
    static Event e;
    unsigned char m[4];
    for (;;) {
        if (read(g_fd, m, 4) != 4) return -11;
        if (!g_connected[m[0] & 1]) continue;       /* nobody asked to hear it */
        memset(&e, 0, sizeof e);
        e.source_client = 20 + (m[0] & 1);
        e.data.note.channel = m[1] & 15;
        int kind = m[1] & 0xf0;
        e.type = kind == 0x90 ? 6 : kind == 0x80 ? 7 : kind == 0xA0 ? 8 : kind == 0xB0 ? 10 : kind == 0xD0 ? 12 : 13;
        if (e.type <= 8) { e.data.note.note = m[2]; e.data.note.velocity = m[3]; }
        else {
            e.data.control.param = m[2];
            e.data.control.value = e.type == 10 ? m[3] : e.type == 12 ? m[2] : (m[2] | m[3] << 7) - 8192;
        }
        *out = &e;
        return 28;
    }
}
#endif
