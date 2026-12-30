#include "test_harness.h"
#include "../../runtime/actors/aether_panic.h"
#include "../../std/string/aether_string.h"
#include "../../runtime/aether_process_mem.h"
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <stdint.h>
#include <pthread.h>

/* #2340: a heap-built panic message reaches the runtime as the AetherString*
 * codegen passes (so a catch can adopt it), typed const char*. Consumers that
 * want a C string -- the death hook here, the uncaught stderr print covered
 * by tests/integration/panic_uncaught_message -- must unwrap it; reading it as a
 * char* yields the header's magic bytes. */

static char g_hook_reason[128];
static int  g_hook_actor;

static void record_death(int actor_id, const char* reason) {
    g_hook_actor = actor_id;
    strncpy(g_hook_reason, reason, sizeof(g_hook_reason) - 1);
    g_hook_reason[sizeof(g_hook_reason) - 1] = '\0';
}

static void reset_hook(void) {
    g_hook_reason[0] = '\0';
    g_hook_actor = -1;
    aether_set_on_actor_death(record_death);
}

TEST_CATEGORY(death_hook_unwraps_heap_reason, TEST_CATEGORY_RUNTIME) {
    AetherString* msg = string_from_cstr("idx 5 is outside 4");
    ASSERT_NOT_NULL(msg);
    reset_hook();

    aether_fire_death_hook(7, (const char*)msg);
    aether_set_on_actor_death(NULL);
    string_release(msg);

    ASSERT_EQ(7, g_hook_actor);
    ASSERT_STREQ("idx 5 is outside 4", g_hook_reason);
}

TEST_CATEGORY(death_hook_passes_plain_reason_through, TEST_CATEGORY_RUNTIME) {
    reset_hook();

    aether_fire_death_hook(3, "literal reason");
    aether_set_on_actor_death(NULL);

    ASSERT_EQ(3, g_hook_actor);
    ASSERT_STREQ("literal reason", g_hook_reason);
}

TEST_CATEGORY(death_hook_null_reason_is_unknown, TEST_CATEGORY_RUNTIME) {
    reset_hook();

    aether_fire_death_hook(1, NULL);
    aether_set_on_actor_death(NULL);

    ASSERT_EQ(1, g_hook_actor);
    ASSERT_STREQ("unknown", g_hook_reason);
}

/* The caught path must keep handing the catcher the raw pointer it was
 * given: the catch lowering adopts it as the binding's heap string, which is
 * why only the no-frame fallback needed the unwrap. */
TEST_CATEGORY(caught_panic_keeps_raw_heap_reason, TEST_CATEGORY_RUNTIME) {
    AetherString* msg = string_from_cstr("caught heap message");
    ASSERT_NOT_NULL(msg);
    AetherJmpFrame* f = aether_try_push();
    if (AETHER_SIGSETJMP(f->buf, 1) == 0) {
        aether_panic_owned((const char*)msg, string_release);
    }
    bool same_reason = f->reason == (const char*)msg;
    bool same_release = f->reason_release == string_release;
    char text[128];
    snprintf(text, sizeof(text), "%s", f->reason ? aether_string_data(f->reason) : "");
    aether_try_pop();
    // Clean up before assertions: the harness longjmps on a failure.
    string_release(msg);

    ASSERT_TRUE(same_reason);
    ASSERT_TRUE(same_release);
    ASSERT_STREQ("caught heap message", text);
}

/* The unwind drain (#2956): it allocates nothing, since a panic may be the
 * interruption of a call whose allocation just failed; it releases the
 * frame's entries newest first, each taken out of the journal before its
 * release runs. */
static int g_rel_order[8];
static int g_rel_n;
static const void* g_forget_on_release;
static const void* g_track_on_release;
static void rel_note(int id) { if (g_rel_n < 8) g_rel_order[g_rel_n++] = id; }
static void rel_one(const void* p) { (void)p; rel_note(1); }
static void rel_two(const void* p) { (void)p; rel_note(2); }
static void rel_three(const void* p) { (void)p; rel_note(3); }
static void rel_forgets(const void* p) {
    (void)p;
    rel_note(9);
    aether_unwind_forget(g_forget_on_release);
}
static void rel_tracks(const void* p) {
    (void)p;
    rel_note(8);
    aether_unwind_track(g_track_on_release, rel_three);
}

TEST_CATEGORY(unwind_drain_releases_newest_first, TEST_CATEGORY_RUNTIME) {
    static int a, b, c;
    g_rel_n = 0;
    AetherJmpFrame* f = aether_try_push();
    if (AETHER_SIGSETJMP(f->buf, 1) == 0) {
        aether_unwind_track(&a, rel_one);
        aether_unwind_track(&b, rel_two);
        aether_unwind_track(&c, rel_three);
        aether_panic("drain");
    }
    int left = aether_unwind_journal_size();
    aether_try_pop();
    ASSERT_EQ(3, g_rel_n);
    ASSERT_EQ(3, g_rel_order[0]);
    ASSERT_EQ(2, g_rel_order[1]);
    ASSERT_EQ(1, g_rel_order[2]);
    ASSERT_EQ(0, left);
}

/* #3787 (runtime ABI revision 7): the track says whether it journaled, so
 * an exit told 0 skips the forget. Outside every frame nothing is written;
 * inside one the entry is written, and tracking it again updates it. */
TEST_CATEGORY(unwind_track_returns_whether_journaled, TEST_CATEGORY_RUNTIME) {
    static int a;
    int before = aether_unwind_journal_size();
    ASSERT_EQ(0, aether_unwind_track(&a, rel_one));
    ASSERT_EQ(0, aether_unwind_track(NULL, rel_one));
    ASSERT_EQ(before, aether_unwind_journal_size());
    AetherJmpFrame* f = aether_try_push();
    /* Set between the setjmp and the read after it: volatile, so a longjmp
     * back (none is expected) could not leave them clobbered (-Wclobbered). */
    volatile int first = 0, again = 0, empty = 0, size = 0;
    if (AETHER_SIGSETJMP(f->buf, 1) == 0) {
        first = aether_unwind_track(&a, rel_one);
        again = aether_unwind_track(&a, rel_one);
        empty = aether_unwind_track(&a, NULL);
        size = aether_unwind_journal_size();
        aether_unwind_forget(&a);
    }
    int left = aether_unwind_journal_size();
    aether_try_pop();
    ASSERT_EQ(1, first);
    ASSERT_EQ(1, again);
    ASSERT_EQ(0, empty);
    ASSERT_EQ(before + 1, size);
    ASSERT_EQ(before, left);
}

/* #3840 (runtime ABI revision 8): a place's track says so too, so the
 * forget after a call that held a string argument is skipped on 0. */
TEST_CATEGORY(unwind_track_place_returns_whether_journaled, TEST_CATEGORY_RUNTIME) {
    static int slot;
    int before = aether_unwind_journal_size();
    ASSERT_EQ(0, aether_unwind_track_place(&slot, NULL, rel_one));
    ASSERT_EQ(0, aether_unwind_track_place(NULL, NULL, rel_one));
    ASSERT_EQ(before, aether_unwind_journal_size());
    AetherJmpFrame* f = aether_try_push();
    volatile int first = 0, again = 0, empty = 0, size = 0;
    if (AETHER_SIGSETJMP(f->buf, 1) == 0) {
        first = aether_unwind_track_place(&slot, NULL, rel_one);
        again = aether_unwind_track_place(&slot, NULL, rel_one);
        empty = aether_unwind_track_place(&slot, NULL, NULL);
        size = aether_unwind_journal_size();
        aether_unwind_forget(&slot);
    }
    int left = aether_unwind_journal_size();
    aether_try_pop();
    ASSERT_EQ(1, first);
    ASSERT_EQ(1, again);
    ASSERT_EQ(0, empty);
    ASSERT_EQ(before + 1, size);
    ASSERT_EQ(before, left);
}

/* A release that forgets another entry of the frame (its free has run, or
 * its value moved): that entry is not released too. The drain used to
 * release every entry from a copy it took before the first release, so the
 * forgotten one was released a second time. */
TEST_CATEGORY(unwind_drain_skips_entry_a_release_forgets, TEST_CATEGORY_RUNTIME) {
    static int older, newer;
    g_rel_n = 0;
    g_forget_on_release = &older;
    AetherJmpFrame* f = aether_try_push();
    if (AETHER_SIGSETJMP(f->buf, 1) == 0) {
        aether_unwind_track(&older, rel_one);
        aether_unwind_track(&newer, rel_forgets);
        aether_panic("drain");
    }
    int left = aether_unwind_journal_size();
    aether_try_pop();
    ASSERT_EQ(1, g_rel_n);
    ASSERT_EQ(9, g_rel_order[0]);
    ASSERT_EQ(0, left);
}

/* An entry a release tracks is not the drain's: it stays in the journal
 * for the frame that receives the panic (here the outermost, which empties
 * the journal when it is popped). */
TEST_CATEGORY(unwind_drain_keeps_entry_a_release_tracks, TEST_CATEGORY_RUNTIME) {
    static int first, made;
    g_rel_n = 0;
    g_track_on_release = &made;
    AetherJmpFrame* f = aether_try_push();
    if (AETHER_SIGSETJMP(f->buf, 1) == 0) {
        aether_unwind_track(&first, rel_tracks);
        aether_panic("drain");
    }
    int left = aether_unwind_journal_size();
    aether_try_pop();
    ASSERT_EQ(1, g_rel_n);
    ASSERT_EQ(8, g_rel_order[0]);
    ASSERT_EQ(1, left);
    ASSERT_EQ(0, aether_unwind_journal_size());
}

/* A thread that journaled gives its journal back when it ends (#3539). Only
 * the scheduler's threads released theirs; any other thread that ran code
 * inside a frame (a host's thread calling an --emit=lib library, a worker)
 * left its journal behind, which LeakSanitizer found in
 * tests/integration/emit_lib_interrupt. Each thread here journals more than
 * the first allocation holds, so the journal is grown once too. Where the
 * heap count is exact, some round of threads leaves it as it found it. */
static int g_thread_cells[48];

static void cell_kept(const void* p) {
    (void)p;
}

static void* journal_then_end(void* arg) {
    (void)arg;
    (void)aether_try_push();
    for (int i = 0; i < 48; i++) aether_unwind_track(&g_thread_cells[i], cell_kept);
    for (int i = 0; i < 48; i++) aether_unwind_forget(&g_thread_cells[i]);
    aether_try_pop();
    return NULL;
}

static int threads_journal(int n) {
    int ran = 0;
    for (int i = 0; i < n; i++) {
        pthread_t t;
        if (pthread_create(&t, NULL, journal_then_end, NULL) != 0) continue;
        pthread_join(t, NULL);
        ran++;
    }
    return ran;
}

TEST_CATEGORY(unwind_journal_goes_back_with_its_thread, TEST_CATEGORY_RUNTIME) {
    ASSERT_EQ(4, threads_journal(4));
    if (!aether_heap_in_use_exact()) return;
    int64_t grown = -1;
    for (int round = 0; round < 5 && grown != 0; round++) {
        int64_t before = aether_heap_in_use();
        threads_journal(8);
        grown = aether_heap_in_use() - before;
    }
    ASSERT_EQ(0, grown);
}

/* The journal past the length it is scanned at: looked up through its index,
 * which has to agree with a plain list through tracks, forgets, re-tracks and
 * a drain. The model is that list. */
#define JOURNAL_CELLS 3000
static int g_cells[JOURNAL_CELLS];
static int g_cell_released[JOURNAL_CELLS];
static int g_release_order_ok;
static int g_last_released;

static void cell_released(const void* p) {
    int i = (int)((const int*)p - g_cells);
    g_cell_released[i]++;
    if (i > g_last_released) g_release_order_ok = 0;
    g_last_released = i;
}

TEST_CATEGORY(unwind_journal_index_agrees_with_a_list, TEST_CATEGORY_RUNTIME) {
    static unsigned char in[JOURNAL_CELLS];
    memset(in, 0, sizeof(in));
    memset(g_cell_released, 0, sizeof(g_cell_released));
    int live = 0;
    unsigned r = 12345;
    AetherJmpFrame* f = aether_try_push();
    if (AETHER_SIGSETJMP(f->buf, 1) == 0) {
        for (int step = 0; step < 60000; step++) {
            r = r * 1103515245u + 12345u;
            int i = (int)((r >> 8) % JOURNAL_CELLS);
            /* Mostly tracks, then mostly forgets, so it grows past the
             * scan's length and comes back under it more than once. */
            int track = ((r >> 24) & 7) < ((step / 10000) % 2 ? 1u : 6u);
            if (track) {
                ASSERT_EQ(1, aether_unwind_track(&g_cells[i], cell_kept));
                if (!in[i]) { in[i] = 1; live++; }
            } else {
                aether_unwind_forget(&g_cells[i]);
                if (in[i]) { in[i] = 0; live--; }
            }
            ASSERT_EQ(live, aether_unwind_journal_size());
        }
        for (int i = 0; i < JOURNAL_CELLS; i++) aether_unwind_forget(&g_cells[i]);
        ASSERT_EQ(0, aether_unwind_journal_size());

        /* A drain releases each once, newest first, and none forgotten. */
        for (int i = 0; i < JOURNAL_CELLS; i++) aether_unwind_track(&g_cells[i], cell_released);
        for (int i = JOURNAL_CELLS - 1; i >= JOURNAL_CELLS - 500; i--) aether_unwind_forget(&g_cells[i]);
        g_release_order_ok = 1;
        g_last_released = JOURNAL_CELLS;
        aether_panic("drain");
    }
    aether_try_pop();
    ASSERT_EQ(1, g_release_order_ok);
    for (int i = 0; i < JOURNAL_CELLS; i++) ASSERT_EQ(i < JOURNAL_CELLS - 500 ? 1 : 0, g_cell_released[i]);
}

/* 200000 live entries: a search that runs to the journal's end for each new
 * one takes 20 thousand million comparisons, some ten seconds. */
TEST_CATEGORY(unwind_journal_does_not_slow_with_its_length, TEST_CATEGORY_RUNTIME) {
    enum { N = 200000 };
    char* cells = malloc(N * 16);
    ASSERT_TRUE(cells != NULL);
    (void)aether_try_push();
    clock_t began = clock();
    for (int i = 0; i < N; i++) aether_unwind_track(cells + (size_t)i * 16, cell_kept);
    for (int i = 0; i < N; i++) aether_unwind_forget(cells + (size_t)i * 16);   /* oldest first */
    double took = (double)(clock() - began) / CLOCKS_PER_SEC;
    ASSERT_EQ(0, aether_unwind_journal_size());
    aether_try_pop();
    free(cells);
    ASSERT_TRUE(took < 4.0);
}

/* A `try` past the limit is a panic its innermost frame catches, and the
 * frames the runtime keeps back still work there. */
static void contained_body(void* arg) { *(int*)arg = 1; }

static int nest_until_panic(int n) {
    AetherJmpFrame* f = aether_try_push();
    if (AETHER_SIGSETJMP(f->buf, 1) == 0) {
        int ran = 0;
        const char* why = NULL;
        void (*release)(const void*) = NULL;
        if (aether_contain(contained_body, &ran, &why, &release) != 0 || !ran) return -1000;
        int caught = nest_until_panic(n + 1);
        aether_try_pop();
        return caught;
    }
    int at = strstr(f->reason, "nested deeper than 32") ? aether_try_depth() : -1;
    aether_try_pop();
    return at;
}

TEST_CATEGORY(try_past_the_limit_is_a_panic, TEST_CATEGORY_RUNTIME) {
    ASSERT_EQ(AETHER_PANIC_MAX_DEPTH, nest_until_panic(0));
    ASSERT_EQ(0, aether_try_depth());
}
