/* contrib/vulkan: offscreen GPU rendering for Aether (#1495, phase 1).
 * See aether_vulkan.h for the API and the runtime-loading rationale.
 */

#include "aether_vulkan.h"

#include <math.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef _WIN32
#  include <windows.h>
#endif

#define VK_NO_PROTOTYPES
#include <vulkan/vulkan.h>

/* The window-system surface extensions (#1505). Each platform header is
 * included on its own rather than through VK_USE_PLATFORM_*, so a missing
 * window-system header costs that one kind of window and not the build:
 * Wayland's structs name only opaque pointers, so forward declarations do,
 * while Xlib's name X11 types and need the X11 headers present. */
#if defined(_WIN32)
#  include <vulkan/vulkan_win32.h>
#  define AEVK_HAVE_WIN32_SURFACE 1
#elif defined(__APPLE__)
#  include <vulkan/vulkan_metal.h>
#  define AEVK_HAVE_METAL_SURFACE 1
#elif defined(__ANDROID__)
/* An ANativeWindow* is all VK_KHR_android_surface takes: a SurfaceView's
 * Surface, which aether-ui's native_view hands out on Android. */
struct ANativeWindow;
#  include <vulkan/vulkan_android.h>
#  define AEVK_HAVE_ANDROID_SURFACE 1
#else
struct wl_display;
struct wl_surface;
#  include <vulkan/vulkan_wayland.h>
#  define AEVK_HAVE_WAYLAND_SURFACE 1
#  if defined(__has_include)
#    if __has_include(<X11/Xlib.h>)
#      include <X11/Xlib.h>
#      include <vulkan/vulkan_xlib.h>
#      define AEVK_HAVE_XLIB_SURFACE 1
#    endif
#  endif
#endif

/* VK_KHR_portability_enumeration landed in header 1.3.216, but Ubuntu 22.04
 * still ships 1.3.204 and the module must build there. Both values are fixed
 * by the specification, and the extension is only ever enabled after the
 * loader reports it at runtime, so defining them changes nothing on a newer
 * header that already has them. */
#ifndef VK_KHR_PORTABILITY_ENUMERATION_EXTENSION_NAME
#  define VK_KHR_PORTABILITY_ENUMERATION_EXTENSION_NAME "VK_KHR_portability_enumeration"
#endif
#ifndef VK_INSTANCE_CREATE_ENUMERATE_PORTABILITY_BIT_KHR
#  define VK_INSTANCE_CREATE_ENUMERATE_PORTABILITY_BIT_KHR 0x00000001
#endif

#ifdef _WIN32
#  define AEVK_DLOPEN(p)      ((void*)LoadLibraryA(p))
#  define AEVK_DLSYM(h, s)    ((void*)GetProcAddress((HMODULE)(h), (s)))
#  define AEVK_DLCLOSE(h)     FreeLibrary((HMODULE)(h))
#else
#  include <dlfcn.h>
#  define AEVK_DLOPEN(p)      dlopen((p), RTLD_NOW | RTLD_LOCAL)
#  define AEVK_DLSYM(h, s)    dlsym((h), (s))
#  define AEVK_DLCLOSE(h)     dlclose(h)
#endif

/* A mutex, spelled locally for the same reason the dlopen shim above is:
 * this module builds against the Vulkan headers and nothing else, so it can be
 * copied out of the tree. Reaching into runtime/utils/aether_thread.h would
 * make that false for one lock.
 *
 * Vulkan requires the CALLER to synchronise a VkQueue and a VkCommandPool.
 * Aether is an actor language, so two actors sharing one device is the
 * expected shape rather than an exotic one, and "undefined behaviour if you
 * do the natural thing" is not a contract worth shipping (#1510). One lock
 * per device covers both objects; every public entry point that touches
 * either takes it, and the internal helpers never do, so the paths that
 * compose (texture upload runs a command buffer) cannot deadlock. */
#ifdef _WIN32
   typedef SRWLOCK AevkMutex;
#  define AEVK_MUTEX_INIT(m)    InitializeSRWLock(m)
#  define AEVK_MUTEX_LOCK(m)    AcquireSRWLockExclusive(m)
#  define AEVK_MUTEX_UNLOCK(m)  ReleaseSRWLockExclusive(m)
#  define AEVK_MUTEX_DESTROY(m) ((void)(m))
#  define AEVK_MUTEX_STATIC      SRWLOCK_INIT
#else
#  include <pthread.h>
   typedef pthread_mutex_t AevkMutex;
#  define AEVK_MUTEX_INIT(m)    pthread_mutex_init((m), NULL)
#  define AEVK_MUTEX_LOCK(m)    pthread_mutex_lock(m)
#  define AEVK_MUTEX_UNLOCK(m)  pthread_mutex_unlock(m)
#  define AEVK_MUTEX_DESTROY(m) pthread_mutex_destroy(m)
#  define AEVK_MUTEX_STATIC      PTHREAD_MUTEX_INITIALIZER
#endif

#if defined(_MSC_VER)
#  define AEVK_THREAD_LOCAL __declspec(thread)
#elif defined(__GNUC__) || defined(__clang__)
#  define AEVK_THREAD_LOCAL __thread
#else
#  define AEVK_THREAD_LOCAL
#endif

/* ------------------------------------------------------------------------ */
/* Error reporting                                                           */
/* ------------------------------------------------------------------------ */

static AEVK_THREAD_LOCAL char g_err[512];

static int aevk_fail(int code, const char* fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(g_err, sizeof(g_err), fmt, ap);
    va_end(ap);
    return code;
}

const char* aevk_last_error(void) { return g_err; }

static void aevk_clear_error(void) { g_err[0] = '\0'; }

/* ------------------------------------------------------------------------ */
/* Runtime loader                                                            */
/* ------------------------------------------------------------------------ */

/* Names are tried in order. The bare SONAMEs come first so a properly
 * installed loader wins; the absolute paths cover package managers whose
 * prefix is not on the default search path (Homebrew on arm64 macOS is not). */
static const char* const k_loader_names[] = {
#if defined(_WIN32)
    "vulkan-1.dll",
#elif defined(__APPLE__)
    "libvulkan.1.dylib",
    "libvulkan.dylib",
    "/opt/homebrew/lib/libvulkan.1.dylib",
    "/usr/local/lib/libvulkan.1.dylib",
    "libMoltenVK.dylib",
#else
    "libvulkan.so.1",
    "libvulkan.so",
#endif
    NULL
};

/* The entry points this file loads, as X-macro lists generated from the
 * Vulkan registry by tools/vkgen.ae (#1506): one list per feature or
 * extension and loading level, from tools/dispatch_commands.txt. GLOBAL and
 * INSTANCE ones come from vkGetInstanceProcAddr; DEVICE ones from
 * vkGetDeviceProcAddr, which returns the driver's own function and skips the
 * loader's dispatch trampoline. The window-system lists (#1505) are loaded
 * only when the loader and device advertise those extensions, and are NULL
 * otherwise, so a driver without a window system still renders offscreen. */
#include "aether_vulkan_dispatch.h"

#define AEVK_DECL(name) PFN_##name name;

typedef struct {
    AEVK_GLOBAL_FNS(AEVK_DECL)
    AEVK_INSTANCE_FNS(AEVK_DECL)
    AEVK_KHR_SURFACE_FNS(AEVK_DECL)
#if defined(AEVK_HAVE_WIN32_SURFACE)
    AEVK_KHR_WIN32_SURFACE_FNS(AEVK_DECL)
#endif
#if defined(AEVK_HAVE_METAL_SURFACE)
    AEVK_EXT_METAL_SURFACE_FNS(AEVK_DECL)
#endif
#if defined(AEVK_HAVE_WAYLAND_SURFACE)
    AEVK_KHR_WAYLAND_SURFACE_FNS(AEVK_DECL)
#endif
#if defined(AEVK_HAVE_XLIB_SURFACE)
    AEVK_KHR_XLIB_SURFACE_FNS(AEVK_DECL)
#endif
#if defined(AEVK_HAVE_ANDROID_SURFACE)
    AEVK_KHR_ANDROID_SURFACE_FNS(AEVK_DECL)
#endif
} AevkInstanceApi;

typedef struct {
    AEVK_DEVICE_FNS(AEVK_DECL)
    AEVK_KHR_SWAPCHAIN_FNS(AEVK_DECL)
} AevkDeviceApi;

#undef AEVK_DECL

/* Written only by aevk_available()'s probe, which settles to a fixed answer;
 * a second thread racing it repeats the same work and stores the same values,
 * the pattern aether_locale_num.c uses for its cached locale handle.
 * aevk_device_create keeps its own copy of the name rather than adding a
 * second writer here. */
static void*                     g_lib;
static PFN_vkGetInstanceProcAddr g_gipa;
/* 0 unprobed, 1 usable, -1 not. Read and written only through the atomics
 * in aevk_available(): published once, after the probe has finished and
 * g_dev_name is written, so a reader that sees a settled answer sees the name
 * too (#2287). */
static int                       g_probe;
static char                      g_dev_name[256];

/* Under a lock, every time: callers on several threads (two actors, or the
 * first calls of contrib.vulkan.vk's commands) must neither open the loader
 * twice nor see g_lib set while g_gipa is not yet. It runs when a device is
 * made and when a command is first resolved, never per frame. */
static int aevk_load_library(void) {
    static AevkMutex load_lock = AEVK_MUTEX_STATIC;
    AEVK_MUTEX_LOCK(&load_lock);
    int rc = AEVK_OK;
    /* AETHER_VULKAN_LOADER names the loader to open, for a machine with more
     * than one: on Windows the DLL search takes System32 before PATH, so a
     * loader installed beside a driver (MSYS2's, the Vulkan SDK's) loses to
     * whatever System32 holds. An explicit choice that fails is an error,
     * not a reason to fall back to another loader. */
    const char* chosen = getenv("AETHER_VULKAN_LOADER");
    if (!g_lib && chosen && chosen[0]) {
        rc = AEVK_ERR_NO_LOADER;
        void* h = AEVK_DLOPEN(chosen);
        PFN_vkGetInstanceProcAddr gipa =
            h ? (PFN_vkGetInstanceProcAddr)AEVK_DLSYM(h, "vkGetInstanceProcAddr") : NULL;
        if (gipa) {
            g_gipa = gipa;
            g_lib = h;
            rc = AEVK_OK;
        } else {
            if (h) AEVK_DLCLOSE(h);
            aevk_fail(AEVK_ERR_NO_LOADER, "AETHER_VULKAN_LOADER=%s is not a Vulkan loader that opens", chosen);
        }
    } else if (!g_lib) {
        rc = AEVK_ERR_NO_LOADER;
        for (int i = 0; k_loader_names[i]; i++) {
            void* h = AEVK_DLOPEN(k_loader_names[i]);
            if (!h) continue;
            PFN_vkGetInstanceProcAddr gipa =
                (PFN_vkGetInstanceProcAddr)AEVK_DLSYM(h, "vkGetInstanceProcAddr");
            if (!gipa) { AEVK_DLCLOSE(h); continue; }
            g_gipa = gipa;
            g_lib = h;
            rc = AEVK_OK;
            break;
        }
        if (rc != AEVK_OK) {
            aevk_fail(AEVK_ERR_NO_LOADER, "no Vulkan loader found (tried %s and friends)",
                      k_loader_names[0]);
        }
    }
    AEVK_MUTEX_UNLOCK(&load_lock);
    return rc;
}

/* ------------------------------------------------------------------------ */
/* Objects                                                                   */
/* ------------------------------------------------------------------------ */

struct AevkDevice {
    /* Held across queue submission and any command-pool access. See the
     * AevkMutex note above for why this exists and what it covers. */
    AevkMutex        lock;
    AevkInstanceApi  ia;
    AevkDeviceApi    da;
    VkInstance       instance;
    VkPhysicalDevice phys;
    VkDevice         device;
    VkQueue          queue;
    uint32_t         queue_family;
    VkCommandPool    pool;
    VkPhysicalDeviceMemoryProperties mem_props;
    int              software;     /* a CPU implementation, as lavapipe */
    uint32_t         max_dim;
    uint32_t         max_dim_3d;   /* a 3D texture's largest side (#2198) */
    uint32_t         max_dim_cube; /* a cube face's largest side (#2387) */
    uint32_t         max_layers;   /* the most layers an array can have */
    /* The most anisotropy a sampler can have, 1 where the device has no
     * anisotropic filtering, and whether it samples BC formats (#2397). */
    float            max_aniso;
    int              bc;
    /* The ETC2 and ASTC 4x4 block formats (#2402): Apple and mobile GPUs and
     * lavapipe have them, desktop ones mostly not. */
    int              etc2;
    int              astc;
    /* Indirect draws (#2198): whether one call takes several commands, and
     * whether a command's first instance is honoured. Both are optional
     * features, enabled when the device has them. */
    int              multi_draw_indirect;
    int              indirect_first_instance;
    /* GPU timestamps (#2198): nanoseconds a tick, and how many low bits of a
     * timestamp the queue writes. 0 bits is a queue with no timestamps. */
    float            timestamp_period;
    uint32_t         timestamp_bits;
    /* Dynamic uniform offsets (#2198): the alignment every offset needs, and
     * the largest window a uniform binding can read. */
    uint32_t         uniform_align;
    uint32_t         max_uniform_range;
    /* Bumped whenever what a draw samples changes shape: a material binding a
     * target or rebinding one away from it, or a target rebuilding its images.
     * A recorded frame names the sampled images in its barriers, so a frame
     * recorded under an older epoch re-records (#2198). */
    unsigned         bind_epoch;
    /* The last serial handed to a pipeline or a material. A recorded frame
     * names what it was recorded with by serial, not by address: a pipeline
     * destroyed and another made can share an address, and a frame cached
     * against the old one would submit commands that name destroyed objects
     * (#2385). Taken under the device lock. */
    unsigned long long serial;
    /* The largest dispatch the device takes, per dimension (#1515). */
    uint32_t         max_groups[3];
    /* Which sample counts the device can actually use for framebuffer colour
     * and depth. Asking for 4x on hardware that offers 2x is a caller error
     * worth naming, not something to silently round down. */
    VkSampleCountFlags sample_counts;
    /* Which window kinds this instance can make a surface for (a bit per
     * AEVK_WINDOW_* value), and whether the device can present at all. Both
     * are what the loader and driver advertised, not what the platform could
     * do in principle. */
    unsigned         surface_kinds;
    int              can_present;
    char             name[256];
};

/* How long a wait gives the device before it calls it hung, unless a program
 * sets its own: a software one has only the CPU time left to it (#4253). */
static uint64_t aevk_default_timeout_ns(const AevkDevice* d) {
    return d->software ? 60000000000ull : 5000000000ull;
}

/* Caller-described vertex input. Fixed capacity rather than a growable
 * array: a pipeline with more than this many streams or attributes is past
 * the point where a description struct is the right interface. */
#define AEVK_MAX_BINDINGS 8
/* The bytes of one indirect draw command, indexed and not: VkDrawIndexed-
 * IndirectCommand and VkDrawIndirectCommand, which Direct3D 12 and Metal lay
 * out the same way. */
#define AEVK_INDIRECT_INDEXED_BYTES 20
#define AEVK_INDIRECT_BYTES         16
#define AEVK_MAX_ATTRS    16
#define AEVK_MAX_DESC     8
#define AEVK_MAX_PUSH     128   /* the guaranteed minimum every device offers */
#define AEVK_MAX_FRAMES   8     /* frames in flight a target can have */
#define AEVK_MAX_COLOR    4     /* colour attachments a target can have (#2386) */
/* Compare ops for sampling a depth (#2373): 1 LESS, 2 LESS_EQUAL, 3 GREATER,
 * 4 GREATER_EQUAL, the shared shape's numbering; slot 0 is unused. */
#define AEVK_COMPARE_OPS  9   /* COMPARE_LESS 1 .. COMPARE_NEVER 8 (#2399) */
/* Pipeline state (#2385), the shared shape's numbering. */
#define AEVK_BLEND_NONE          0
#define AEVK_BLEND_ALPHA         1
#define AEVK_BLEND_PREMULTIPLIED 2
#define AEVK_BLEND_ADDITIVE      3
#define AEVK_CULL_NONE           0
#define AEVK_CULL_BACK           1
#define AEVK_CULL_FRONT          2
/* Primitive topology (#2398), the shared shape's numbering. */
#define AEVK_TOPOLOGY_TRIANGLES      0
#define AEVK_TOPOLOGY_TRIANGLE_STRIP 1
#define AEVK_TOPOLOGY_LINES          2
#define AEVK_TOPOLOGY_LINE_STRIP     3
#define AEVK_TOPOLOGY_POINTS         4

/* One draw inside a frame. `first`/`count` address indices when the target
 * has an index buffer and vertices otherwise, so a batch slices whatever
 * geometry is already uploaded rather than needing its own copy.
 *
 * `instances` 0 draws the target's instance count from instance 0; above 0
 * it draws that many from `first_instance` (#2198). An indirect draw reads
 * `indirect_draws` commands from `indirect` at `indirect_offset` instead of
 * first/count/instances. `offsets` is each dynamic uniform binding's offset
 * into its buffer, by binding number. */
typedef struct {
    AevkMaterial* mat;
    int           first;
    int           count;
    int           first_instance;
    int           instances;
    AevkBuffer*   indirect;
    VkDeviceSize  indirect_offset;
    int           indirect_draws;
    uint32_t      offsets[AEVK_MAX_DESC];
    /* A scissor and a viewport of the draw's own (#2398), in pixels from
     * the target's top left; unset, the whole target. */
    int           scissor_set;
    int           sx, sy, sw, sh;
    int           viewport_set;
    float         vx, vy, vw, vh, vmin, vmax;
    /* The stencil reference the draw tests and writes with (#2399); unset,
     * the pipeline state's. */
    int           stencil_ref_set;
    uint32_t      stencil_ref;
    /* A pipeline of the draw's own (#2411), made for the same target; NULL
     * draws with the frame's. Its material, if any, is one of its own. */
    AevkPipeline* pipe;
} AevkDrawItem;

typedef struct {
    VkCommandBuffer cmd;
    VkFence         fence;
    VkBuffer        readback;
    VkDeviceMemory  readback_mem;
    void*           readback_ptr;   /* mapped for the slot's lifetime */
    /* The same for colour attachments 1.. of a target with several (#2386). */
    VkBuffer        xreadback[AEVK_MAX_COLOR - 1];
    VkDeviceMemory  xreadback_mem[AEVK_MAX_COLOR - 1];
    void*           xreadback_ptr[AEVK_MAX_COLOR - 1];
    int             submitted;      /* work handed to the queue, not yet waited on */

    /* What this slot's command buffer currently holds, so a repeat draw skips
     * re-recording. Per slot, not per target: with several in flight they hold
     * different frames. Anything the recording baked in has to take part in
     * the reuse test, or a changed transform silently redraws the old frame,
     * so push bytes are compared by value rather than by size alone. */
    int             recorded;
    unsigned long long rec_pipe;   /* the serial of the pipeline recorded with, 0 for none */
    unsigned long long rec_mat;    /* and of the material */
    int             rec_vertices;
    int             rec_indices;
    float           rec_clear[4];
    uint32_t        rec_push_size;
    unsigned char   rec_push[AEVK_MAX_PUSH];
    /* The batch is compared by version rather than by value: every mutation
     * bumps it, so a slot holding an older list re-records. Material CONTENTS
     * are deliberately not part of this; a descriptor set and a mapped uniform
     * buffer are read when the GPU executes, not when the command is
     * recorded. */
    unsigned        rec_batch_version;
    int             rec_batch_count;
    /* The batch's own pipelines' serials, folded together (#2411): a draw's
     * pipeline destroyed and remade where it was re-records the frame, as
     * the frame's own pipeline does. */
    unsigned long long rec_item_pipes;
    unsigned        rec_bind_epoch;   /* the device's bind_epoch when recorded */
    /* Whether the recorded commands write the slot's two timestamps, so the
     * wait that retires it reads them, and which submission of the target
     * the slot holds (#2198). */
    int             timed;
    unsigned long long seq;
} AevkFrame;

struct AevkTarget {
    AevkDevice*    dev;
    int            width, height;
    /* The colour format rendered, read back and presented (#1514), and its
     * size in bytes a pixel, which the readback buffers are sized by. */
    VkFormat       color_format;
    int            bytes_per_pixel;
    /* 0 until a frame has been submitted, so the colour image has contents
     * and sits in TRANSFER_SRC_OPTIMAL: presenting reads it from there. */
    int            rendered;
    /* Whether each frame is copied into the readback buffer. On by default;
     * a target that is only presented turns it off and stops paying a
     * width*height*4 copy per frame (target_set_readback). */
    int            readback_on;
    VkImage        image;
    VkDeviceMemory image_mem;
    VkImageView    view;
    VkRenderPass   pass;
    VkFramebuffer  fb;

    /* Colour attachments past the first (#2386): a target made by
     * target_create_mrt writes `extra` more, fragment output 1 to attachment
     * 1 and so on. Each has its own format, image (and multisampled image),
     * sampler and per-frame readback buffer; attachment 0 is the fields
     * above, which present, readback and sampling the colour all use. */
    int            extra;
    VkFormat       xformat[AEVK_MAX_COLOR - 1];
    int            xbpp[AEVK_MAX_COLOR - 1];
    int            xsampleable[AEVK_MAX_COLOR - 1];
    VkSampler      xsampler[AEVK_MAX_COLOR - 1];
    VkImage        ximage[AEVK_MAX_COLOR - 1];
    VkDeviceMemory xmem[AEVK_MAX_COLOR - 1];
    VkImageView    xview[AEVK_MAX_COLOR - 1];
    VkImage        xmsaa_image[AEVK_MAX_COLOR - 1];
    VkDeviceMemory xmsaa_mem[AEVK_MAX_COLOR - 1];
    VkImageView    xmsaa_view[AEVK_MAX_COLOR - 1];

    VkDeviceSize   readback_size;

    /* Multisampling and depth, both optional (#1512). With samples > 1 the
     * colour attachment is multisampled and resolves into `image`, which stays
     * single-sample so readback is unchanged. */
    int            samples;
    VkImage        msaa_image;
    VkDeviceMemory msaa_mem;
    VkImageView    msaa_view;

    int            has_depth;
    /* A stencil with the depth (#2399): the depth format then has both, and
     * the attachment's view both aspects. Sampling reads the depth through
     * `depth_read_view`, its depth aspect alone. */
    int            has_stencil;
    VkImageView    depth_read_view;
    VkFormat       depth_format;
    uint32_t       clear_count;        /* attachments, so record() sizes pClearValues */
    uint32_t       depth_clear_index;  /* where the depth clear goes in that array */
    VkImage        depth_image;
    VkDeviceMemory depth_mem;
    VkImageView    depth_view;

    /* Sampling the target in a later pass (#2198). `sampleable` is whether the
     * device can sample the colour format at all; `sampler` filters it
     * linearly where the format allows and by nearest texel otherwise, and
     * `depth_sampler` reads depth by nearest texel. `depth_sampled` is set the
     * first time a material binds the depth: from then on the depth image is
     * stored at the end of the pass and made sampleable instead of transient.
     * `image_gen` counts image rebuilds, so a material's descriptor that names
     * an older image is rewritten before it is next drawn. */
    int            sampleable;
    VkSampler      sampler;
    VkSampler      depth_sampler;
    int            depth_sampled;
    unsigned       image_gen;
    /* Comparison sampling of the depth (#2373): a sampler per compare op,
     * made the first time a material asks for it, filtering linearly when
     * the depth format can be (`depth_linear`), which makes a shadow edge a
     * fraction rather than a step. */
    VkSampler      compare_sampler[AEVK_COMPARE_OPS];
    int            depth_linear;

    /* A layered target (#2399): `layers` layers of colour (a cube's six
     * faces with `cube`), and of depth when it has depth, each with its own
     * view and framebuffer. Draws render into `layer`, which `fb` is the
     * framebuffer of; `view` is all the layers as a 2D array and `cube_view`
     * the six as a cube, for sampling. `layers_fresh` until every layer has
     * been cleared and laid out the way a rendered one rests. */
    int            layered;
    int            layers;
    int            cube;
    int            layer;
    int            layers_fresh;
    VkImageView*   layer_views;
    VkImageView*   depth_layer_views;
    VkFramebuffer* fbs;
    VkImageView    cube_view;
    /* A layered target's depth read as a texture (#2412): all its layers as a
     * 2D array, and a cube's six as a cube, the depth aspect alone. */
    VkImageView    depth_array_view;
    VkImageView    depth_cube_view;

    VkBuffer       vbuf;
    VkDeviceMemory vbuf_mem;
    void*          vbuf_ptr;
    int            vbuf_capacity;   /* vertices the allocation can hold */
    int            vertex_count;
    int            vertex_floats;   /* floats per vertex, 5 for the built-in layout */

    VkBuffer       ibuf;
    VkDeviceMemory ibuf_mem;
    void*          ibuf_ptr;
    int            ibuf_capacity;   /* indices the allocation can hold */
    int            index_count;     /* 0 draws non-indexed */
    int            index_bits;      /* 16 or 32 */

    AevkDrawItem*  batch;
    int            batch_count;
    int            batch_cap;
    unsigned       batch_version;

    /* Vertex streams past binding 0, which the target's own vertices fill:
     * a caller's buffer per binding (vertex_stream), and the instances each
     * draw makes, 1 unless set (#2198). */
    AevkBuffer*    streams[AEVK_MAX_BINDINGS];
    int            instance_count;

    /* GPU timestamps (#2198): two queries a frame slot, its start and its
     * end, read back when the slot is waited on. `gpu_ms` is the newest
     * waited frame's time, -1 before there is one, and `gpu_seq` the
     * submission it came from, so waiting on the slots out of order never
     * reports an older frame. */
    VkQueryPool    timer_pool;
    int            timing_on;
    double         gpu_ms;
    unsigned long long submitted_seq;
    unsigned long long gpu_seq;

    unsigned char  push_data[AEVK_MAX_PUSH];
    uint32_t       push_size;

    /* Frames in flight (#1513). One slot is the synchronous shape phase 1
     * shipped and stays the default; more than one lets the CPU record and
     * submit while the GPU is still working on an earlier frame.
     *
     * Each slot owns its command buffer, its fence and its OWN readback
     * buffer: sharing one readback across frames in flight would have frame
     * N+1 overwrite pixels frame N had not been read yet. */
    AevkFrame*      frames;
    int             frame_count;
    int             next_frame;     /* round-robin cursor */
    int             last_done;      /* most recent slot waited on */
    int             last_submitted; /* newest frame, which is what readers want */
    uint64_t        timeout_ns;
};

struct AevkLayout {
    VkVertexInputBindingDescription   binds[AEVK_MAX_BINDINGS];
    VkVertexInputAttributeDescription attrs[AEVK_MAX_ATTRS];
    uint32_t bind_count;
    uint32_t attr_count;
};

/* A pipeline's fixed-function state (#2385): how it blends, what it culls,
 * and its depth test. Zeroed is the state every pipeline had before: no
 * blending, no culling, and with depth a LESS test that writes. */
struct AevkState {
    int blend;          /* AEVK_BLEND_* */
    int cull;           /* AEVK_CULL_* */
    int depth_set;      /* state_depth was called */
    int depth_op;       /* compare op 1..4 */
    int depth_write;
    int topology;       /* AEVK_TOPOLOGY_*, triangles unless set (#2398) */
    /* The stencil test (#2399): compare op 1..8, reference, the three ops
     * (STENCIL_*, Vulkan's VkStencilOp numbering) and the two masks, the
     * same for front and back faces. */
    int stencil_set;
    int stencil_op;
    int stencil_ref;
    int stencil_pass, stencil_fail, stencil_depth_fail;
    int stencil_read, stencil_write;
    /* The channels a draw writes (#2411): COLOR_* bits, VkColorComponent-
     * FlagBits' own; all four unless set. */
    int color_mask_set;
    int color_mask;
};

/* What a shader may read besides vertex attributes: uniform buffers and
 * sampled images, by binding number. */
struct AevkBindings {
    VkDescriptorSetLayoutBinding b[AEVK_MAX_DESC];
    uint32_t count;
    /* The window a dynamic uniform binding reads, by binding number (#2198). */
    uint32_t dyn_range[AEVK_MAX_DESC];
};

/* What a texture is (#2387, #2388): its image type and view type follow. */
#define AEVK_TEX_2D    0
#define AEVK_TEX_3D    1
#define AEVK_TEX_CUBE  2
#define AEVK_TEX_ARRAY 3

struct AevkTexture {
    AevkDevice*    dev;
    int            width, height;
    int            depth;      /* 1 for a 2D texture; slices for a 3D one (#2198) */
    int            layers;     /* 6 for a cube, the layers of an array, 1 otherwise (#2387) */
    int            kind;       /* AEVK_TEX_* */
    VkFormat       format;     /* RGBA8 unless a storage texture asked for another */
    int            bpp;        /* bytes a texel */
    /* A storage texture (#2388) is written by compute passes and sampled by
     * draws. It stays in GENERAL, the one layout both take, so the dispatch's
     * memory barriers are all the synchronisation it needs. */
    int            storage;
    /* A block-compressed format (#2397): `bpp` is then the bytes of a 4x4
     * block. `levels_mask` has a bit for each level with pixels, and the
     * texture can be bound once every level has them. `aniso` is the
     * anisotropy its sampler was granted. */
    int            block;
    uint32_t       levels_mask;
    float          aniso;
    uint32_t       mip_levels;
    VkImage        image;
    VkDeviceMemory mem;
    VkImageView    view;
    VkSampler      sampler;
    int            uploaded;   /* 0 until the first upload lays it out */
};

/* One descriptor set plus the uniform buffers written into it: a material.
 * Several can exist per pipeline, so one pipeline draws several objects with
 * different textures and constants in a frame instead of needing a pipeline
 * per material, which would duplicate the shader modules for nothing. */
/* A storage buffer (#1515): host-visible and mapped for its lifetime, so the
 * CPU fills it and reads results back with a memcpy. The same buffer serves
 * a compute pass and a graphics pipeline, as a storage or a uniform binding,
 * which is how compute output feeds a draw without a copy. */
struct AevkBuffer {
    AevkDevice*    dev;
    VkBuffer       buf;
    VkDeviceMemory mem;
    void*          ptr;
    VkDeviceSize   size;
};

struct AevkMaterial {
    AevkPipeline*   pipe;
    unsigned long long serial;   /* unique on its device: what a recorded frame names */
    VkDescriptorSet set;
    /* Descriptors actually written into `set`. A set straight out of the pool
     * holds nothing, and binding one is what crashed lavapipe 22.3 from inside
     * the driver: a software rasteriser walks the set as it is bound, so the
     * unwritten image/buffer descriptors are dereferenced there and then.
     * Nothing is bound until it has contents. */
    int             writes;
    struct {
        VkBuffer       buf;
        VkDeviceMemory mem;
        void*          ptr;
        VkDeviceSize   size;
    } ub[AEVK_MAX_DESC];
    /* A caller's buffer bound in place of the material's own uniform (or at
     * a storage binding), so a uniform written later knows to re-point the
     * descriptor at the material's buffer. */
    AevkBuffer*     ext[AEVK_MAX_DESC];
    /* A target sampled at a texture binding (#2198): its colour, or its depth
     * when tgt_depth is set, as of tgt_gen, the target's image generation
     * when the descriptor was written. */
    AevkTarget*     tgt[AEVK_MAX_DESC];
    int             tgt_depth[AEVK_MAX_DESC];
    unsigned        tgt_gen[AEVK_MAX_DESC];
    /* The compare op a depth binding is read with, 0 for its raw value
     * (#2373). */
    int             tgt_cmp[AEVK_MAX_DESC];
    /* Which colour attachment a colour binding reads, 0.. (#2386). */
    int             tgt_att[AEVK_MAX_DESC];
    /* A layered target's binding (#2399): 1 reads its layers as an array,
     * 2 its faces as a cube; 0 for any other target. */
    int             tgt_view[AEVK_MAX_DESC];
};

#define AEVK_SETS_PER_POOL 16
#define AEVK_MAX_POOLS     64

struct AevkPipeline {
    AevkDevice*      dev;
    unsigned long long serial;   /* unique on its device: what a recorded frame names */
    VkShaderModule   vert, frag;
    VkPipelineLayout layout;
    VkPipeline       pipeline;
    uint32_t         push_bytes;
    /* 0 for a pipeline made with an empty layout, whose vertex shader pulls
     * its data itself: no vertex buffer is bound for it. */
    int              vertex_input;

    /* Descriptor pools, grown a block at a time: a fixed maxSets would put a
     * ceiling on how many materials a scene can have, and sizing one pool for
     * the worst case would waste memory for the common one. */
    VkDescriptorSetLayout set_layout;
    VkDescriptorPool      pools[AEVK_MAX_POOLS];
    int                   pool_count;
    int                   sets_in_pool;   /* used in the newest pool */
    VkDescriptorPoolSize  pool_sizes[4];
    uint32_t              pool_size_count;
    /* What each binding was declared as, so a write of the wrong kind is
     * refused with its binding named rather than left to the driver. */
    int                   declared[AEVK_MAX_DESC];
    VkDescriptorType      desc_type[AEVK_MAX_DESC];
    /* Dynamic uniform bindings (#2198): each one's window, and how many there
     * are, which every bind of the set passes that many offsets for. */
    uint32_t              dyn_range[AEVK_MAX_DESC];
    uint32_t              dyn_count;

    /* Vertex streams the layout declares, past binding 0 (#2198): their
     * strides and rates, so a draw checks the buffer bound to each holds
     * what it will read. */
    int                   stream_declared[AEVK_MAX_BINDINGS];
    uint32_t              stream_stride[AEVK_MAX_BINDINGS];
    int                   stream_instanced[AEVK_MAX_BINDINGS];

    /* The set pipeline_set_uniform / pipeline_set_texture write to, so code
     * that never asks for a material keeps working unchanged. */
    AevkMaterial*    def;
    /* The state's stencil reference, which each draw sets dynamically
     * unless it has one of its own (#2399). */
    uint32_t         stencil_ref;
    /* The target the pipeline was made for: a batch entry's own pipeline
     * must be one made for the target it draws into (#2411). */
    AevkTarget*      target;
};

/* ------------------------------------------------------------------------ */
/* Helpers                                                                   */
/* ------------------------------------------------------------------------ */

static int aevk_find_memory(const AevkDevice* d, uint32_t type_bits,
                            VkMemoryPropertyFlags want, uint32_t* out) {
    for (uint32_t i = 0; i < d->mem_props.memoryTypeCount; i++) {
        if (!(type_bits & (1u << i))) continue;
        if ((d->mem_props.memoryTypes[i].propertyFlags & want) == want) {
            *out = i;
            return AEVK_OK;
        }
    }
    return AEVK_ERR_UNSUPPORTED;
}

static int aevk_has_ext(const VkExtensionProperties* list, uint32_t n,
                        const char* name) {
    for (uint32_t i = 0; i < n; i++) {
        if (strcmp(list[i].extensionName, name) == 0) return 1;
    }
    return 0;
}

/* ------------------------------------------------------------------------ */
/* Instance + device                                                         */
/* ------------------------------------------------------------------------ */

static int aevk_load_instance_api(AevkInstanceApi* ia, VkInstance inst) {
    /* The global commands are asked for with a NULL instance, as the spec
     * says: asked for with an instance, the desktop loaders answer anyway,
     * but Android's loader answers NULL, and nothing started there. */
#define AEVK_LOAD_GLOBAL(name)                                              \
    ia->name = (PFN_##name)g_gipa(VK_NULL_HANDLE, #name);                   \
    if (!ia->name) return aevk_fail(AEVK_ERR_NO_LOADER,                     \
                                    "loader has no %s", #name);
#define AEVK_LOAD(name)                                                     \
    ia->name = (PFN_##name)g_gipa(inst, #name);                             \
    if (!ia->name) return aevk_fail(AEVK_ERR_NO_LOADER,                     \
                                    "loader has no %s", #name);
    AEVK_GLOBAL_FNS(AEVK_LOAD_GLOBAL)
    AEVK_INSTANCE_FNS(AEVK_LOAD)
#undef AEVK_LOAD
#undef AEVK_LOAD_GLOBAL
    return AEVK_OK;
}

static int aevk_load_device_api(AevkDeviceApi* da, PFN_vkGetDeviceProcAddr gdpa,
                                VkDevice dev) {
#define AEVK_LOAD(name)                                                     \
    da->name = (PFN_##name)gdpa(dev, #name);                                \
    if (!da->name) return aevk_fail(AEVK_ERR_UNSUPPORTED,                   \
                                    "driver has no %s", #name);
    AEVK_DEVICE_FNS(AEVK_LOAD)
#undef AEVK_LOAD
    return AEVK_OK;
}

/* The surface functions, when VK_KHR_surface was enabled, and each
 * platform's create function whose extension was. A NULL entry is an
 * extension the loader did not offer, which the swapchain code reports by
 * name rather than calling through. */
static void aevk_load_surface_api(AevkInstanceApi* ia, VkInstance inst, int have_surface) {
#define AEVK_LOAD_OPT(name) ia->name = have_surface ? (PFN_##name)g_gipa(inst, #name) : NULL;
    AEVK_KHR_SURFACE_FNS(AEVK_LOAD_OPT)
#if defined(AEVK_HAVE_WIN32_SURFACE)
    AEVK_KHR_WIN32_SURFACE_FNS(AEVK_LOAD_OPT)
#endif
#if defined(AEVK_HAVE_METAL_SURFACE)
    AEVK_EXT_METAL_SURFACE_FNS(AEVK_LOAD_OPT)
#endif
#if defined(AEVK_HAVE_WAYLAND_SURFACE)
    AEVK_KHR_WAYLAND_SURFACE_FNS(AEVK_LOAD_OPT)
#endif
#if defined(AEVK_HAVE_XLIB_SURFACE)
    AEVK_KHR_XLIB_SURFACE_FNS(AEVK_LOAD_OPT)
#endif
#if defined(AEVK_HAVE_ANDROID_SURFACE)
    AEVK_KHR_ANDROID_SURFACE_FNS(AEVK_LOAD_OPT)
#endif
#undef AEVK_LOAD_OPT
}

/* Creates an instance, enabling the portability enumeration extension when the
 * loader advertises it. Without it MoltenVK's device is invisible, because a
 * non-conformant implementation is hidden from a 1.0 application by default.
 *
 * Also enables VK_KHR_surface and every window-system surface extension this
 * build knows and the loader offers (#1505), and reports which window kinds
 * that makes presentable through `out_kinds` (a bit per AEVK_WINDOW_* value).
 * Enabling them costs nothing for a program that never presents, and doing
 * it here means a device is ready for a swapchain without being recreated. */
static int aevk_create_instance(AevkInstanceApi* ia, VkInstance* out, unsigned* out_kinds) {
    PFN_vkCreateInstance create =
        (PFN_vkCreateInstance)g_gipa(NULL, "vkCreateInstance");
    PFN_vkEnumerateInstanceExtensionProperties enum_ext =
        (PFN_vkEnumerateInstanceExtensionProperties)
            g_gipa(NULL, "vkEnumerateInstanceExtensionProperties");
    if (!create || !enum_ext) {
        return aevk_fail(AEVK_ERR_NO_LOADER, "loader exports no vkCreateInstance");
    }

    const char* exts[4];
    uint32_t ext_count = 0;
    VkInstanceCreateFlags flags = 0;
    unsigned kinds = 0;
    int have_surface = 0;

    uint32_t n = 0;
    if (enum_ext(NULL, &n, NULL) == VK_SUCCESS && n) {
        VkExtensionProperties* props =
            (VkExtensionProperties*)calloc(n, sizeof(*props));
        if (!props) return aevk_fail(AEVK_ERR_OOM, "out of memory");
        if (enum_ext(NULL, &n, props) == VK_SUCCESS) {
            if (aevk_has_ext(props, n, VK_KHR_PORTABILITY_ENUMERATION_EXTENSION_NAME)) {
                exts[ext_count++] = VK_KHR_PORTABILITY_ENUMERATION_EXTENSION_NAME;
                flags |= VK_INSTANCE_CREATE_ENUMERATE_PORTABILITY_BIT_KHR;
            }
            if (aevk_has_ext(props, n, VK_KHR_SURFACE_EXTENSION_NAME)) {
                have_surface = 1;
                exts[ext_count++] = VK_KHR_SURFACE_EXTENSION_NAME;
#if defined(AEVK_HAVE_WIN32_SURFACE)
                if (aevk_has_ext(props, n, VK_KHR_WIN32_SURFACE_EXTENSION_NAME)) {
                    exts[ext_count++] = VK_KHR_WIN32_SURFACE_EXTENSION_NAME;
                    kinds |= 1u << AEVK_WINDOW_WIN32;
                }
#elif defined(AEVK_HAVE_METAL_SURFACE)
                /* Both Apple kinds present through a CAMetalLayer: an NSView
                 * is given one, a layer is used as it is. */
                if (aevk_has_ext(props, n, VK_EXT_METAL_SURFACE_EXTENSION_NAME)) {
                    exts[ext_count++] = VK_EXT_METAL_SURFACE_EXTENSION_NAME;
                    kinds |= (1u << AEVK_WINDOW_NSVIEW) | (1u << AEVK_WINDOW_METAL_LAYER);
                }
#elif defined(AEVK_HAVE_ANDROID_SURFACE)
                if (aevk_has_ext(props, n, VK_KHR_ANDROID_SURFACE_EXTENSION_NAME)) {
                    exts[ext_count++] = VK_KHR_ANDROID_SURFACE_EXTENSION_NAME;
                    kinds |= 1u << AEVK_WINDOW_ANDROID;
                }
#else
                if (aevk_has_ext(props, n, VK_KHR_WAYLAND_SURFACE_EXTENSION_NAME)) {
                    exts[ext_count++] = VK_KHR_WAYLAND_SURFACE_EXTENSION_NAME;
                    kinds |= 1u << AEVK_WINDOW_WAYLAND;
                }
#  if defined(AEVK_HAVE_XLIB_SURFACE)
                if (aevk_has_ext(props, n, VK_KHR_XLIB_SURFACE_EXTENSION_NAME)) {
                    exts[ext_count++] = VK_KHR_XLIB_SURFACE_EXTENSION_NAME;
                    kinds |= 1u << AEVK_WINDOW_X11;
                }
#  endif
#endif
            }
        }
        free(props);
    }

    VkApplicationInfo app = {0};
    app.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO;
    app.pApplicationName = "aether";
    app.applicationVersion = 1;
    app.pEngineName = "aether-contrib-vulkan";
    app.engineVersion = 1;
    app.apiVersion = VK_API_VERSION_1_0;

    VkInstanceCreateInfo ci = {0};
    ci.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO;
    ci.flags = flags;
    ci.pApplicationInfo = &app;
    ci.enabledExtensionCount = ext_count;
    ci.ppEnabledExtensionNames = ext_count ? exts : NULL;

    VkResult r = create(&ci, NULL, out);
    if (r != VK_SUCCESS) {
        return aevk_fail(r == VK_ERROR_OUT_OF_HOST_MEMORY ? AEVK_ERR_OOM
                                                          : AEVK_ERR_NO_DEVICE,
                         "vkCreateInstance failed (VkResult %d)", (int)r);
    }
    int rc = aevk_load_instance_api(ia, *out);
    if (rc != AEVK_OK) return rc;
    aevk_load_surface_api(ia, *out, have_surface);
    if (!have_surface || !ia->vkGetPhysicalDeviceSurfaceSupportKHR) kinds = 0;
    if (out_kinds) *out_kinds = kinds;
    return AEVK_OK;
}

/* Discrete GPU, then integrated, then anything with a graphics queue. */
static int aevk_pick_physical(AevkInstanceApi* ia, VkInstance inst,
                              VkPhysicalDevice* out_phys, uint32_t* out_family,
                              char* out_name, size_t name_len) {
    uint32_t n = 0;
    VkResult r = ia->vkEnumeratePhysicalDevices(inst, &n, NULL);
    if (r != VK_SUCCESS || n == 0) {
        return aevk_fail(AEVK_ERR_NO_DEVICE, "no Vulkan physical device present");
    }
    VkPhysicalDevice* devs = (VkPhysicalDevice*)calloc(n, sizeof(*devs));
    if (!devs) return aevk_fail(AEVK_ERR_OOM, "out of memory");
    r = ia->vkEnumeratePhysicalDevices(inst, &n, devs);
    if (r != VK_SUCCESS) {
        free(devs);
        return aevk_fail(AEVK_ERR_NO_DEVICE, "vkEnumeratePhysicalDevices failed (%d)", (int)r);
    }

    int best_rank = -1;
    VkPhysicalDevice best = VK_NULL_HANDLE;
    uint32_t best_family = 0;
    char best_name[256] = {0};

    for (uint32_t i = 0; i < n; i++) {
        uint32_t qn = 0;
        ia->vkGetPhysicalDeviceQueueFamilyProperties(devs[i], &qn, NULL);
        if (!qn) continue;
        VkQueueFamilyProperties* qs =
            (VkQueueFamilyProperties*)calloc(qn, sizeof(*qs));
        if (!qs) { free(devs); return aevk_fail(AEVK_ERR_OOM, "out of memory"); }
        ia->vkGetPhysicalDeviceQueueFamilyProperties(devs[i], &qn, qs);

        int family = -1;
        for (uint32_t q = 0; q < qn; q++) {
            if (qs[q].queueFlags & VK_QUEUE_GRAPHICS_BIT) { family = (int)q; break; }
        }
        free(qs);
        if (family < 0) continue;

        VkPhysicalDeviceProperties p;
        ia->vkGetPhysicalDeviceProperties(devs[i], &p);

        int rank;
        switch (p.deviceType) {
            case VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU:   rank = 4; break;
            case VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU: rank = 3; break;
            case VK_PHYSICAL_DEVICE_TYPE_VIRTUAL_GPU:    rank = 2; break;
            case VK_PHYSICAL_DEVICE_TYPE_CPU:            rank = 1; break;
            default:                                     rank = 0; break;
        }
        if (rank > best_rank) {
            best_rank = rank;
            best = devs[i];
            best_family = (uint32_t)family;
            snprintf(best_name, sizeof(best_name), "%s", p.deviceName);
        }
    }
    free(devs);

    if (best_rank < 0) {
        return aevk_fail(AEVK_ERR_NO_DEVICE, "no device exposes a graphics queue");
    }
    *out_phys = best;
    *out_family = best_family;
    snprintf(out_name, name_len, "%s", best_name);
    return AEVK_OK;
}

int aevk_available(void) {
    /* Acquire pairs with the release below: a settled answer comes with the
     * g_dev_name the probe wrote before publishing it. */
    int settled = __atomic_load_n(&g_probe, __ATOMIC_ACQUIRE);
    if (settled) return settled > 0;

    /* Serialised, and re-checked inside. Repeating the probe would be
     * harmless in itself, but it writes g_dev_name, a 256-byte buffer another
     * thread may be reading through device_name(), and that read could see it
     * torn. Statically initialised so there is no race to set the lock up.
     * Taken once per process in practice: the check above returns first
     * afterwards. */
    static AevkMutex probe_lock = AEVK_MUTEX_STATIC;
    AEVK_MUTEX_LOCK(&probe_lock);

    int result = 0;
    settled = __atomic_load_n(&g_probe, __ATOMIC_RELAXED);   /* under the lock */
    if (settled) {
        result = settled > 0;
    } else {
        /* Probe by actually creating an instance and enumerating: a loader
         * with no ICD behind it exports every symbol and still cannot
         * render. The answer is published only once it is final: storing a
         * provisional -1 first (as this did) told any thread reaching the
         * fast path during a slow probe (MoltenVK creates an instance in
         * milliseconds) that there was no Vulkan at all (#2287). */
        if (aevk_load_library() == AEVK_OK) {
            AevkInstanceApi ia;
            VkInstance inst = VK_NULL_HANDLE;
            if (aevk_create_instance(&ia, &inst, NULL) == AEVK_OK) {
                VkPhysicalDevice phys;
                uint32_t family;
                result = aevk_pick_physical(&ia, inst, &phys, &family,
                                            g_dev_name, sizeof(g_dev_name)) == AEVK_OK;
                ia.vkDestroyInstance(inst, NULL);
                if (result) aevk_clear_error();
            }
        }
        __atomic_store_n(&g_probe, result ? 1 : -1, __ATOMIC_RELEASE);
    }

    AEVK_MUTEX_UNLOCK(&probe_lock);
    return result;
}

const char* aevk_device_name(void) {
    if (!aevk_available()) return "";
    return g_dev_name;
}

AevkDevice* aevk_device_create(void) {
    aevk_clear_error();
    if (aevk_load_library() != AEVK_OK) return NULL;

    AevkDevice* d = (AevkDevice*)calloc(1, sizeof(*d));
    if (!d) { aevk_fail(AEVK_ERR_OOM, "out of memory"); return NULL; }
    AEVK_MUTEX_INIT(&d->lock);

    if (aevk_create_instance(&d->ia, &d->instance, &d->surface_kinds) != AEVK_OK) goto fail;
    if (aevk_pick_physical(&d->ia, d->instance, &d->phys, &d->queue_family,
                           d->name, sizeof(d->name)) != AEVK_OK) goto fail;

    VkPhysicalDeviceProperties props;
    d->ia.vkGetPhysicalDeviceProperties(d->phys, &props);
    d->software = props.deviceType == VK_PHYSICAL_DEVICE_TYPE_CPU;
    d->max_dim = props.limits.maxImageDimension2D;
    d->max_dim_3d = props.limits.maxImageDimension3D;
    d->max_dim_cube = props.limits.maxImageDimensionCube;
    d->max_layers = props.limits.maxImageArrayLayers;
    d->max_groups[0] = props.limits.maxComputeWorkGroupCount[0];
    d->max_groups[1] = props.limits.maxComputeWorkGroupCount[1];
    d->max_groups[2] = props.limits.maxComputeWorkGroupCount[2];
    d->sample_counts = props.limits.framebufferColorSampleCounts &
                       props.limits.framebufferDepthSampleCounts;
    d->uniform_align = (uint32_t)props.limits.minUniformBufferOffsetAlignment;
    if (d->uniform_align == 0) d->uniform_align = 1;
    d->max_uniform_range = props.limits.maxUniformBufferRange;
    d->timestamp_period = props.limits.timestampPeriod;
    d->ia.vkGetPhysicalDeviceMemoryProperties(d->phys, &d->mem_props);

    /* Timestamps are written by the queue, so it is the queue family that
     * says how many bits are valid; 0 means it writes none (#2198). */
    uint32_t qfn = 0;
    d->ia.vkGetPhysicalDeviceQueueFamilyProperties(d->phys, &qfn, NULL);
    if (d->queue_family < qfn) {
        VkQueueFamilyProperties* qf = (VkQueueFamilyProperties*)calloc(qfn, sizeof(*qf));
        if (!qf) { aevk_fail(AEVK_ERR_OOM, "out of memory"); goto fail; }
        d->ia.vkGetPhysicalDeviceQueueFamilyProperties(d->phys, &qfn, qf);
        d->timestamp_bits = qf[d->queue_family].timestampValidBits;
        free(qf);
    }

    /* Optional features the shared shape uses where the device has them:
     * several indirect commands in one call, and a first instance read from
     * the command. Nothing else is enabled, so a device without them is
     * still a device (#2198). */
    VkPhysicalDeviceFeatures have, want;
    memset(&have, 0, sizeof(have));
    memset(&want, 0, sizeof(want));
    d->ia.vkGetPhysicalDeviceFeatures(d->phys, &have);
    want.multiDrawIndirect = have.multiDrawIndirect;
    want.drawIndirectFirstInstance = have.drawIndirectFirstInstance;
    /* Anisotropic filtering and the BC block formats (#2397). */
    want.samplerAnisotropy = have.samplerAnisotropy;
    want.textureCompressionBC = have.textureCompressionBC;
    want.textureCompressionETC2 = have.textureCompressionETC2;
    want.textureCompressionASTC_LDR = have.textureCompressionASTC_LDR;
    d->max_aniso = have.samplerAnisotropy == VK_TRUE ? props.limits.maxSamplerAnisotropy : 1.0f;
    if (d->max_aniso < 1.0f) d->max_aniso = 1.0f;
    d->bc = have.textureCompressionBC == VK_TRUE;
    d->etc2 = have.textureCompressionETC2 == VK_TRUE;
    d->astc = have.textureCompressionASTC_LDR == VK_TRUE;
    d->multi_draw_indirect = have.multiDrawIndirect == VK_TRUE;
    d->indirect_first_instance = have.drawIndirectFirstInstance == VK_TRUE;

    /* VK_KHR_portability_subset must be enabled when the device advertises it,
     * or vkCreateDevice is required to fail. This is the MoltenVK path.
     * VK_KHR_swapchain is enabled whenever the instance can make a surface
     * and the device offers it, so the same device renders offscreen and
     * presents (#1505). */
    const char* dev_exts[2];
    uint32_t dev_ext_count = 0;
    int want_swapchain = 0;
    uint32_t en = 0;
    if (d->ia.vkEnumerateDeviceExtensionProperties(d->phys, NULL, &en, NULL) == VK_SUCCESS && en) {
        VkExtensionProperties* eps = (VkExtensionProperties*)calloc(en, sizeof(*eps));
        if (!eps) { aevk_fail(AEVK_ERR_OOM, "out of memory"); goto fail; }
        if (d->ia.vkEnumerateDeviceExtensionProperties(d->phys, NULL, &en, eps) == VK_SUCCESS) {
            if (aevk_has_ext(eps, en, "VK_KHR_portability_subset")) {
                dev_exts[dev_ext_count++] = "VK_KHR_portability_subset";
            }
            if (d->surface_kinds && aevk_has_ext(eps, en, VK_KHR_SWAPCHAIN_EXTENSION_NAME)) {
                dev_exts[dev_ext_count++] = VK_KHR_SWAPCHAIN_EXTENSION_NAME;
                want_swapchain = 1;
            }
        }
        free(eps);
    }

    float prio = 1.0f;
    VkDeviceQueueCreateInfo qci = {0};
    qci.sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO;
    qci.queueFamilyIndex = d->queue_family;
    qci.queueCount = 1;
    qci.pQueuePriorities = &prio;

    VkDeviceCreateInfo dci = {0};
    dci.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO;
    dci.queueCreateInfoCount = 1;
    dci.pQueueCreateInfos = &qci;
    dci.enabledExtensionCount = dev_ext_count;
    dci.ppEnabledExtensionNames = dev_ext_count ? dev_exts : NULL;
    dci.pEnabledFeatures = &want;

    VkResult r = d->ia.vkCreateDevice(d->phys, &dci, NULL, &d->device);
    if (r != VK_SUCCESS) {
        aevk_fail(r == VK_ERROR_OUT_OF_HOST_MEMORY ? AEVK_ERR_OOM : AEVK_ERR_NO_DEVICE,
                  "vkCreateDevice failed (VkResult %d)", (int)r);
        goto fail;
    }
    if (aevk_load_device_api(&d->da, d->ia.vkGetDeviceProcAddr, d->device) != AEVK_OK) {
        goto fail;
    }
    if (want_swapchain) {
#define AEVK_LOAD_SC(name) d->da.name = (PFN_##name)d->ia.vkGetDeviceProcAddr(d->device, #name);
        AEVK_KHR_SWAPCHAIN_FNS(AEVK_LOAD_SC)
#undef AEVK_LOAD_SC
        d->can_present = d->da.vkCreateSwapchainKHR && d->da.vkDestroySwapchainKHR &&
                         d->da.vkGetSwapchainImagesKHR && d->da.vkAcquireNextImageKHR &&
                         d->da.vkQueuePresentKHR;
    }
    d->da.vkGetDeviceQueue(d->device, d->queue_family, 0, &d->queue);

    VkCommandPoolCreateInfo pci = {0};
    pci.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO;
    pci.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
    pci.queueFamilyIndex = d->queue_family;
    r = d->da.vkCreateCommandPool(d->device, &pci, NULL, &d->pool);
    if (r != VK_SUCCESS) {
        aevk_fail(AEVK_ERR_OOM, "vkCreateCommandPool failed (VkResult %d)", (int)r);
        goto fail;
    }
    return d;

fail:
    aevk_device_destroy(d);
    return NULL;
}

void aevk_device_destroy(AevkDevice* d) {
    if (!d) return;
    if (d->device) {
        if (d->da.vkDeviceWaitIdle) d->da.vkDeviceWaitIdle(d->device);
        if (d->pool && d->da.vkDestroyCommandPool) {
            d->da.vkDestroyCommandPool(d->device, d->pool, NULL);
        }
        if (d->da.vkDestroyDevice) d->da.vkDestroyDevice(d->device, NULL);
    }
    if (d->instance && d->ia.vkDestroyInstance) {
        d->ia.vkDestroyInstance(d->instance, NULL);
    }
    /* Destroying a device concurrently with anything using it is the caller's
     * error, not something a lock can rescue: the lock is inside the object
     * being freed. The contract is in the README. */
    AEVK_MUTEX_DESTROY(&d->lock);
    free(d);
}

/* ------------------------------------------------------------------------ */
/* Target                                                                    */
/* ------------------------------------------------------------------------ */

static int aevk_make_buffer(AevkDevice* d, VkDeviceSize size,
                            VkBufferUsageFlags usage,
                            VkMemoryPropertyFlags want,
                            VkBuffer* out_buf, VkDeviceMemory* out_mem) {
    VkBufferCreateInfo bi = {0};
    bi.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
    bi.size = size;
    bi.usage = usage;
    bi.sharingMode = VK_SHARING_MODE_EXCLUSIVE;

    VkResult r = d->da.vkCreateBuffer(d->device, &bi, NULL, out_buf);
    if (r != VK_SUCCESS) return aevk_fail(AEVK_ERR_OOM, "vkCreateBuffer failed (%d)", (int)r);

    VkMemoryRequirements req;
    d->da.vkGetBufferMemoryRequirements(d->device, *out_buf, &req);

    uint32_t type = 0;
    if (aevk_find_memory(d, req.memoryTypeBits, want, &type) != AEVK_OK) {
        d->da.vkDestroyBuffer(d->device, *out_buf, NULL);
        *out_buf = VK_NULL_HANDLE;
        return aevk_fail(AEVK_ERR_UNSUPPORTED, "no memory type with the required properties");
    }

    VkMemoryAllocateInfo mi = {0};
    mi.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
    mi.allocationSize = req.size;
    mi.memoryTypeIndex = type;
    r = d->da.vkAllocateMemory(d->device, &mi, NULL, out_mem);
    if (r != VK_SUCCESS) {
        d->da.vkDestroyBuffer(d->device, *out_buf, NULL);
        *out_buf = VK_NULL_HANDLE;
        return aevk_fail(AEVK_ERR_OOM, "vkAllocateMemory failed (%d)", (int)r);
    }
    r = d->da.vkBindBufferMemory(d->device, *out_buf, *out_mem, 0);
    if (r != VK_SUCCESS) {
        d->da.vkFreeMemory(d->device, *out_mem, NULL);
        d->da.vkDestroyBuffer(d->device, *out_buf, NULL);
        *out_mem = VK_NULL_HANDLE;
        *out_buf = VK_NULL_HANDLE;
        return aevk_fail(AEVK_ERR_OOM, "vkBindBufferMemory failed (%d)", (int)r);
    }
    return AEVK_OK;
}

/* A depth format the device supports for optimal-tiling depth attachments,
 * preferring plain depth over combined depth+stencil: a caller who asked only
 * for depth should not pay for a stencil it never reads. VK_FORMAT_UNDEFINED
 * when the device offers none, which is possible in principle and worth
 * reporting rather than assuming. */
static VkFormat aevk_pick_depth_format(AevkDevice* d, int stencil) {
    static const VkFormat candidates[] = {
        VK_FORMAT_D32_SFLOAT,
        VK_FORMAT_D32_SFLOAT_S8_UINT,
        VK_FORMAT_D24_UNORM_S8_UINT,
        VK_FORMAT_D16_UNORM,
    };
    /* With a stencil (#2399), the two formats that have one; every device
     * has at least one. D24S8 first: four bytes a pixel where D32S8 is
     * eight, and lavapipe (Mesa 26.1) crashes in its rasteriser drawing into
     * a D32S8 attachment (#2410). AMD and Apple GPUs have only D32S8. */
    static const VkFormat with_stencil[] = {
        VK_FORMAT_D24_UNORM_S8_UINT,
        VK_FORMAT_D32_SFLOAT_S8_UINT,
    };
    if (stencil) {
        for (size_t i = 0; i < sizeof(with_stencil) / sizeof(with_stencil[0]); i++) {
            VkFormatProperties fp;
            d->ia.vkGetPhysicalDeviceFormatProperties(d->phys, with_stencil[i], &fp);
            if (fp.optimalTilingFeatures & VK_FORMAT_FEATURE_DEPTH_STENCIL_ATTACHMENT_BIT) {
                return with_stencil[i];
            }
        }
        return VK_FORMAT_UNDEFINED;
    }
    for (size_t i = 0; i < sizeof(candidates) / sizeof(candidates[0]); i++) {
        VkFormatProperties fp;
        d->ia.vkGetPhysicalDeviceFormatProperties(d->phys, candidates[i], &fp);
        if (fp.optimalTilingFeatures & VK_FORMAT_FEATURE_DEPTH_STENCIL_ATTACHMENT_BIT) {
            return candidates[i];
        }
    }
    return VK_FORMAT_UNDEFINED;
}

static VkSampleCountFlagBits aevk_sample_bit(int samples) {
    switch (samples) {
        case 1:  return VK_SAMPLE_COUNT_1_BIT;
        case 2:  return VK_SAMPLE_COUNT_2_BIT;
        case 4:  return VK_SAMPLE_COUNT_4_BIT;
        case 8:  return VK_SAMPLE_COUNT_8_BIT;
        case 16: return VK_SAMPLE_COUNT_16_BIT;
        default: return (VkSampleCountFlagBits)0;
    }
}

/* vkCreateImage, serialized on Apple (#2287). MoltenVK on Apple's
 * paravirtualized GPU (the macOS CI runners are VMs) faults inside
 * MVKImagePlane::initSubresources -> NSData getBytes when two threads create
 * images at once: two actors each making their render target, which
 * example_parallel_render does by design. Vulkan does not require external
 * synchronization for vkCreateImage on a shared device, so this is a driver
 * bug, worked around where it lives. Image creation is not per-frame, and
 * recording and submitting stay parallel. Elsewhere it is a plain call. */
#if defined(__APPLE__)
static AevkMutex g_image_create_lock = AEVK_MUTEX_STATIC;
#endif
static VkResult aevk_create_image(AevkDevice* d, const VkImageCreateInfo* ici,
                                  VkImage* out) {
#if defined(__APPLE__)
    AEVK_MUTEX_LOCK(&g_image_create_lock);
    VkResult r = d->da.vkCreateImage(d->device, ici, NULL, out);
    AEVK_MUTEX_UNLOCK(&g_image_create_lock);
    return r;
#else
    return d->da.vkCreateImage(d->device, ici, NULL, out);
#endif
}

static int aevk_make_image_memory(AevkDevice* d, const VkImageCreateInfo* ici, VkImage* out_img,
                                  VkDeviceMemory* out_mem);
static int aevk_make_view(AevkDevice* d, VkImage img, VkFormat format, VkImageViewType type,
                          VkImageAspectFlags aspect, uint32_t base, uint32_t count, VkImageView* out);

/* Creates an image plus its memory and view in one step: the colour, resolve
 * and depth attachments differ only in format, usage and aspect. */
static int aevk_make_attachment(AevkDevice* d, int width, int height,
                                VkFormat format, VkSampleCountFlagBits samples,
                                VkImageUsageFlags usage, VkImageAspectFlags aspect,
                                VkImage* out_img, VkDeviceMemory* out_mem,
                                VkImageView* out_view) {
    VkImageCreateInfo ici = {0};
    ici.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
    ici.imageType = VK_IMAGE_TYPE_2D;
    ici.format = format;
    ici.extent.width = (uint32_t)width;
    ici.extent.height = (uint32_t)height;
    ici.extent.depth = 1;
    ici.mipLevels = 1;
    ici.arrayLayers = 1;
    ici.samples = samples;
    ici.tiling = VK_IMAGE_TILING_OPTIMAL;
    ici.usage = usage;
    ici.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    ici.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;

    int rc = aevk_make_image_memory(d, &ici, out_img, out_mem);
    if (rc != AEVK_OK) return rc;
    return aevk_make_view(d, *out_img, format, VK_IMAGE_VIEW_TYPE_2D, aspect, 0, 1, out_view);
}

/* An image as `ici` describes it, bound to device-local memory where there
 * is any. */
static int aevk_make_image_memory(AevkDevice* d, const VkImageCreateInfo* ici, VkImage* out_img,
                                  VkDeviceMemory* out_mem) {
    VkResult r = aevk_create_image(d, ici, out_img);
    if (r != VK_SUCCESS) return aevk_fail(AEVK_ERR_OOM, "vkCreateImage failed (%d)", (int)r);

    VkMemoryRequirements req;
    d->da.vkGetImageMemoryRequirements(d->device, *out_img, &req);
    uint32_t type = 0;
    if (aevk_find_memory(d, req.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT,
                         &type) != AEVK_OK &&
        aevk_find_memory(d, req.memoryTypeBits, 0, &type) != AEVK_OK) {
        return aevk_fail(AEVK_ERR_UNSUPPORTED, "no memory type for an attachment");
    }
    VkMemoryAllocateInfo mi = {0};
    mi.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
    mi.allocationSize = req.size;
    mi.memoryTypeIndex = type;
    r = d->da.vkAllocateMemory(d->device, &mi, NULL, out_mem);
    if (r != VK_SUCCESS) return aevk_fail(AEVK_ERR_OOM, "vkAllocateMemory failed (%d)", (int)r);
    r = d->da.vkBindImageMemory(d->device, *out_img, *out_mem, 0);
    if (r != VK_SUCCESS) return aevk_fail(AEVK_ERR_OOM, "vkBindImageMemory failed (%d)", (int)r);
    return AEVK_OK;
}

/* A view of `count` layers of an image from `base`, as `type`. */
static int aevk_make_view(AevkDevice* d, VkImage img, VkFormat format, VkImageViewType type,
                          VkImageAspectFlags aspect, uint32_t base, uint32_t count, VkImageView* out) {
    VkImageViewCreateInfo vci = {0};
    vci.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
    vci.image = img;
    vci.viewType = type;
    vci.format = format;
    vci.subresourceRange.aspectMask = aspect;
    vci.subresourceRange.levelCount = 1;
    vci.subresourceRange.baseArrayLayer = base;
    vci.subresourceRange.layerCount = count;
    VkResult r = d->da.vkCreateImageView(d->device, &vci, NULL, out);
    if (r != VK_SUCCESS) return aevk_fail(AEVK_ERR_OOM, "vkCreateImageView failed (%d)", (int)r);
    return AEVK_OK;
}

/* The aspects a depth attachment's view has: both when the format has a
 * stencil, as an attachment's view must. */
static VkImageAspectFlags aevk_depth_aspects(const AevkTarget* t) {
    return VK_IMAGE_ASPECT_DEPTH_BIT | (t->has_stencil ? VK_IMAGE_ASPECT_STENCIL_BIT : 0);
}

/* Frees every per-frame slot. THE DEVICE LOCK MUST BE HELD, and the device
 * must already be idle: the caller either just waited or is tearing the target
 * down. */
static void aevk_frames_free(AevkTarget* t) {
    if (!t || !t->frames) return;
    AevkDevice* d = t->dev;
    for (int i = 0; i < t->frame_count; i++) {
        AevkFrame* f = &t->frames[i];
        if (f->fence)        d->da.vkDestroyFence(d->device, f->fence, NULL);
        if (f->cmd)          d->da.vkFreeCommandBuffers(d->device, d->pool, 1, &f->cmd);
        if (f->readback_ptr) d->da.vkUnmapMemory(d->device, f->readback_mem);
        if (f->readback)     d->da.vkDestroyBuffer(d->device, f->readback, NULL);
        if (f->readback_mem) d->da.vkFreeMemory(d->device, f->readback_mem, NULL);
        for (int x = 0; x < AEVK_MAX_COLOR - 1; x++) {
            if (f->xreadback_ptr[x]) d->da.vkUnmapMemory(d->device, f->xreadback_mem[x]);
            if (f->xreadback[x])     d->da.vkDestroyBuffer(d->device, f->xreadback[x], NULL);
            if (f->xreadback_mem[x]) d->da.vkFreeMemory(d->device, f->xreadback_mem[x], NULL);
        }
    }
    free(t->frames);
    t->frames = NULL;
    t->frame_count = 0;
    t->next_frame = 0;
    t->last_done = 0;
    t->last_submitted = -1;
}

/* Allocates `count` slots, each with its own command buffer, fence and
 * readback buffer. One slot is the synchronous shape and the default; the
 * extra ones cost a readback buffer each, which is why they are opt-in.
 *
 * THE DEVICE LOCK MUST BE HELD. It touches the command pool, and taking the
 * lock here instead would self-deadlock set_frames, which holds it across the
 * free-and-reallocate so no other thread can submit into a half-built set.
 * Same rule as every other helper in this file: the public entry point locks,
 * the helpers do not. */
static int aevk_frames_alloc(AevkTarget* t, int count) {
    AevkDevice* d = t->dev;
    AevkFrame* frames = (AevkFrame*)calloc((size_t)count, sizeof(AevkFrame));
    if (!frames) return aevk_fail(AEVK_ERR_OOM, "out of memory");

    for (int i = 0; i < count; i++) {
        AevkFrame* f = &frames[i];
        VkResult r;
        /* A target whose readback is off never copies a frame out, so its
         * slots carry no readback buffer at all. */
        if (t->readback_on) {
            if (aevk_make_buffer(d, t->readback_size, VK_BUFFER_USAGE_TRANSFER_DST_BIT,
                                 VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT |
                                 VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
                                 &f->readback, &f->readback_mem) != AEVK_OK) {
                goto fail;
            }
            /* Mapped once and left mapped: a per-frame map/unmap pair is a
             * driver round trip that buys nothing for a buffer that lives this
             * long. */
            r = d->da.vkMapMemory(d->device, f->readback_mem, 0,
                                  t->readback_size, 0, &f->readback_ptr);
            if (r != VK_SUCCESS) { aevk_fail(AEVK_ERR_OOM, "vkMapMemory failed (%d)", (int)r); goto fail; }
            for (int x = 0; x < t->extra; x++) {
                VkDeviceSize xb = (VkDeviceSize)t->width * (VkDeviceSize)t->height * (VkDeviceSize)t->xbpp[x];
                if (aevk_make_buffer(d, xb, VK_BUFFER_USAGE_TRANSFER_DST_BIT,
                                     VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT |
                                     VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
                                     &f->xreadback[x], &f->xreadback_mem[x]) != AEVK_OK) {
                    goto fail;
                }
                r = d->da.vkMapMemory(d->device, f->xreadback_mem[x], 0, xb, 0, &f->xreadback_ptr[x]);
                if (r != VK_SUCCESS) { aevk_fail(AEVK_ERR_OOM, "vkMapMemory failed (%d)", (int)r); goto fail; }
            }
        }

        VkCommandBufferAllocateInfo cai = {0};
        cai.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
        cai.commandPool = d->pool;
        cai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
        cai.commandBufferCount = 1;
        r = d->da.vkAllocateCommandBuffers(d->device, &cai, &f->cmd);
        if (r != VK_SUCCESS) {
            aevk_fail(AEVK_ERR_OOM, "vkAllocateCommandBuffers failed (%d)", (int)r);
            goto fail;
        }

        VkFenceCreateInfo fnci = {0};
        fnci.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO;
        r = d->da.vkCreateFence(d->device, &fnci, NULL, &f->fence);
        if (r != VK_SUCCESS) { aevk_fail(AEVK_ERR_OOM, "vkCreateFence failed (%d)", (int)r); goto fail; }
    }

    t->frames = frames;
    t->frame_count = count;
    t->next_frame = 0;
    t->last_done = 0;
    t->last_submitted = -1;
    return AEVK_OK;

fail:
    /* Hand the partial array to the normal teardown by installing it first:
     * a hand-rolled unwind here would be a second thing to keep correct. */
    t->frames = frames;
    t->frame_count = count;
    aevk_frames_free(t);
    return AEVK_ERR_OOM;
}

/* The colour image the target renders into and reads back from, the
 * multisampled and depth attachments when the target has them, and the
 * framebuffer over them: everything that depends on the SIZE. target_resize
 * rebuilds exactly this and keeps the render pass, which depends only on the
 * formats and the sample count, and with it every pipeline made for the
 * target. The caller guarantees nothing is using the old images. */
/* A layered target's images (#2399): colour, and depth when it has depth,
 * with `layers` layers each; a view and a framebuffer per layer; and the
 * array and cube views sampling reads. */
static int aevk_target_make_layered(AevkTarget* t) {
    AevkDevice* d = t->dev;
    uint32_t n = (uint32_t)t->layers;
    t->layer_views = (VkImageView*)calloc(n, sizeof(VkImageView));
    t->fbs = (VkFramebuffer*)calloc(n, sizeof(VkFramebuffer));
    if (t->has_depth) t->depth_layer_views = (VkImageView*)calloc(n, sizeof(VkImageView));
    if (!t->layer_views || !t->fbs || (t->has_depth && !t->depth_layer_views)) {
        return aevk_fail(AEVK_ERR_OOM, "out of memory");
    }
    VkImageCreateInfo ici = {0};
    ici.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
    ici.flags = t->cube ? VK_IMAGE_CREATE_CUBE_COMPATIBLE_BIT : 0;
    ici.imageType = VK_IMAGE_TYPE_2D;
    ici.format = t->color_format;
    ici.extent.width = (uint32_t)t->width;
    ici.extent.height = (uint32_t)t->height;
    ici.extent.depth = 1;
    ici.mipLevels = 1;
    ici.arrayLayers = n;
    ici.samples = VK_SAMPLE_COUNT_1_BIT;
    ici.tiling = VK_IMAGE_TILING_OPTIMAL;
    /* TRANSFER_DST for the clear that gives every layer contents. */
    ici.usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT |
                VK_IMAGE_USAGE_TRANSFER_DST_BIT | (t->sampleable ? VK_IMAGE_USAGE_SAMPLED_BIT : 0);
    ici.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    ici.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    int rc = aevk_make_image_memory(d, &ici, &t->image, &t->image_mem);
    if (rc != AEVK_OK) return rc;
    rc = aevk_make_view(d, t->image, t->color_format, VK_IMAGE_VIEW_TYPE_2D_ARRAY, VK_IMAGE_ASPECT_COLOR_BIT,
                        0, n, &t->view);
    if (rc == AEVK_OK && t->cube) {
        rc = aevk_make_view(d, t->image, t->color_format, VK_IMAGE_VIEW_TYPE_CUBE, VK_IMAGE_ASPECT_COLOR_BIT,
                            0, 6, &t->cube_view);
    }
    for (uint32_t l = 0; rc == AEVK_OK && l < n; l++) {
        rc = aevk_make_view(d, t->image, t->color_format, VK_IMAGE_VIEW_TYPE_2D, VK_IMAGE_ASPECT_COLOR_BIT,
                            l, 1, &t->layer_views[l]);
    }
    if (rc != AEVK_OK) return rc;
    if (t->samples > 1) {
        /* Multisampled (#2412): one multisampled colour image, and depth,
         * which each frame renders into and resolves into its own layer. A
         * frame draws one layer, so one is all it needs. */
        rc = aevk_make_attachment(d, t->width, t->height, t->color_format, aevk_sample_bit(t->samples),
                                  VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSIENT_ATTACHMENT_BIT,
                                  VK_IMAGE_ASPECT_COLOR_BIT, &t->msaa_image, &t->msaa_mem, &t->msaa_view);
        if (rc == AEVK_OK && t->has_depth) {
            rc = aevk_make_attachment(d, t->width, t->height, t->depth_format, aevk_sample_bit(t->samples),
                                      VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT |
                                      VK_IMAGE_USAGE_TRANSIENT_ATTACHMENT_BIT,
                                      aevk_depth_aspects(t), &t->depth_image, &t->depth_mem, &t->depth_view);
        }
        if (rc != AEVK_OK) return rc;
    } else if (t->has_depth) {
        /* Layered like the colour, and cleared with it on first use; sampled
         * as an array or a cube once a material asks (#2412). */
        ici.flags = t->cube && t->depth_sampled ? VK_IMAGE_CREATE_CUBE_COMPATIBLE_BIT : 0;
        ici.format = t->depth_format;
        ici.usage = VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT |
                    (t->depth_sampled ? VK_IMAGE_USAGE_SAMPLED_BIT : 0);
        rc = aevk_make_image_memory(d, &ici, &t->depth_image, &t->depth_mem);
        for (uint32_t l = 0; rc == AEVK_OK && l < n; l++) {
            rc = aevk_make_view(d, t->depth_image, t->depth_format, VK_IMAGE_VIEW_TYPE_2D, aevk_depth_aspects(t),
                                l, 1, &t->depth_layer_views[l]);
        }
        if (rc == AEVK_OK && t->depth_sampled) {
            rc = aevk_make_view(d, t->depth_image, t->depth_format, VK_IMAGE_VIEW_TYPE_2D_ARRAY,
                                VK_IMAGE_ASPECT_DEPTH_BIT, 0, n, &t->depth_array_view);
            if (rc == AEVK_OK && t->cube) {
                rc = aevk_make_view(d, t->depth_image, t->depth_format, VK_IMAGE_VIEW_TYPE_CUBE,
                                    VK_IMAGE_ASPECT_DEPTH_BIT, 0, 6, &t->depth_cube_view);
            }
        }
        if (rc != AEVK_OK) return rc;
    }
    for (uint32_t l = 0; l < n; l++) {
        /* In the render pass's order: the colour written, its resolve when
         * multisampled, and depth. */
        VkImageView views[3];
        uint32_t nv = 0;
        if (t->samples > 1) {
            views[nv++] = t->msaa_view;
            views[nv++] = t->layer_views[l];
            if (t->has_depth) views[nv++] = t->depth_view;
        } else {
            views[nv++] = t->layer_views[l];
            if (t->has_depth) views[nv++] = t->depth_layer_views[l];
        }
        VkFramebufferCreateInfo fci = {0};
        fci.sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO;
        fci.renderPass = t->pass;
        fci.attachmentCount = nv;
        fci.pAttachments = views;
        fci.width = (uint32_t)t->width;
        fci.height = (uint32_t)t->height;
        fci.layers = 1;
        VkResult r = d->da.vkCreateFramebuffer(d->device, &fci, NULL, &t->fbs[l]);
        if (r != VK_SUCCESS) return aevk_fail(AEVK_ERR_OOM, "vkCreateFramebuffer failed (%d)", (int)r);
    }
    t->fb = t->fbs[t->layer];
    t->layers_fresh = 1;
    t->image_gen++;
    d->bind_epoch++;
    return AEVK_OK;
}

static int aevk_target_make_images(AevkTarget* t) {
    AevkDevice* d = t->dev;
    if (t->layered) return aevk_target_make_layered(t);
    /* SAMPLED as well, where the device can sample the format, so a later
     * pass reads the frame as a texture (#2198). */
    VkImageUsageFlags color_usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT |
                                    VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
    if (t->sampleable) color_usage |= VK_IMAGE_USAGE_SAMPLED_BIT;
    int rc = aevk_make_attachment(d, t->width, t->height, t->color_format,
                                  VK_SAMPLE_COUNT_1_BIT, color_usage,
                                  VK_IMAGE_ASPECT_COLOR_BIT,
                                  &t->image, &t->image_mem, &t->view);
    if (rc != AEVK_OK) return rc;

    /* The multisampled colour image is TRANSIENT: it exists only inside the
     * render pass, resolving into `image`, so a tiler never has to write it
     * to memory at all. */
    if (t->samples > 1) {
        rc = aevk_make_attachment(d, t->width, t->height, t->color_format,
                                  aevk_sample_bit(t->samples),
                                  VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT |
                                  VK_IMAGE_USAGE_TRANSIENT_ATTACHMENT_BIT,
                                  VK_IMAGE_ASPECT_COLOR_BIT,
                                  &t->msaa_image, &t->msaa_mem, &t->msaa_view);
        if (rc != AEVK_OK) return rc;
    }
    for (int x = 0; x < t->extra; x++) {
        VkImageUsageFlags xusage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
        if (t->xsampleable[x]) xusage |= VK_IMAGE_USAGE_SAMPLED_BIT;
        rc = aevk_make_attachment(d, t->width, t->height, t->xformat[x], VK_SAMPLE_COUNT_1_BIT, xusage,
                                  VK_IMAGE_ASPECT_COLOR_BIT, &t->ximage[x], &t->xmem[x], &t->xview[x]);
        if (rc != AEVK_OK) return rc;
        if (t->samples > 1) {
            rc = aevk_make_attachment(d, t->width, t->height, t->xformat[x], aevk_sample_bit(t->samples),
                                      VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT |
                                      VK_IMAGE_USAGE_TRANSIENT_ATTACHMENT_BIT,
                                      VK_IMAGE_ASPECT_COLOR_BIT,
                                      &t->xmsaa_image[x], &t->xmsaa_mem[x], &t->xmsaa_view[x]);
            if (rc != AEVK_OK) return rc;
        }
    }
    if (t->has_depth) {
        /* Transient unless a later pass samples it: a depth buffer nobody reads
         * never has to leave a tiler's on-chip memory. Sampled depth is stored
         * at the end of the pass instead (aevk_target_make_pass). */
        VkImageUsageFlags depth_usage = VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT |
            (t->depth_sampled ? VK_IMAGE_USAGE_SAMPLED_BIT
                              : VK_IMAGE_USAGE_TRANSIENT_ATTACHMENT_BIT);
        rc = aevk_make_attachment(d, t->width, t->height, t->depth_format,
                                  aevk_sample_bit(t->samples), depth_usage,
                                  aevk_depth_aspects(t),
                                  &t->depth_image, &t->depth_mem, &t->depth_view);
        if (rc != AEVK_OK) return rc;
        /* A sampled view has one aspect: the depth (#2399). */
        if (t->has_stencil && t->depth_sampled) {
            rc = aevk_make_view(d, t->depth_image, t->depth_format, VK_IMAGE_VIEW_TYPE_2D,
                                VK_IMAGE_ASPECT_DEPTH_BIT, 0, 1, &t->depth_read_view);
            if (rc != AEVK_OK) return rc;
        }
    }

    /* In attachment order, which the render pass fixed: each colour
     * attachment written, then its resolve (MSAA only), and depth last. */
    VkImageView views[2 * AEVK_MAX_COLOR + 1];
    uint32_t n_view = 0;
    views[n_view++] = (t->samples > 1) ? t->msaa_view : t->view;
    if (t->samples > 1) views[n_view++] = t->view;
    for (int x = 0; x < t->extra; x++) {
        views[n_view++] = (t->samples > 1) ? t->xmsaa_view[x] : t->xview[x];
        if (t->samples > 1) views[n_view++] = t->xview[x];
    }
    if (t->has_depth)   views[n_view++] = t->depth_view;

    VkFramebufferCreateInfo fci = {0};
    fci.sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO;
    fci.renderPass = t->pass;
    fci.attachmentCount = n_view;
    fci.pAttachments = views;
    fci.width = (uint32_t)t->width;
    fci.height = (uint32_t)t->height;
    fci.layers = 1;
    VkResult r = d->da.vkCreateFramebuffer(d->device, &fci, NULL, &t->fb);
    if (r != VK_SUCCESS) return aevk_fail(AEVK_ERR_OOM, "vkCreateFramebuffer failed (%d)", (int)r);
    /* New images: a material sampling this target rewrites its descriptor,
     * and a frame that names the old images in its barriers re-records. */
    t->image_gen++;
    d->bind_epoch++;
    return AEVK_OK;
}

/* Releases what aevk_target_make_images made, including a partial set left
 * by a failure part-way through it. */
static void aevk_target_free_images(AevkTarget* t) {
    AevkDevice* d = t->dev;
    if (t->fbs) {
        /* `fb` is one of these. */
        for (int l = 0; l < t->layers; l++) {
            if (t->fbs[l])        d->da.vkDestroyFramebuffer(d->device, t->fbs[l], NULL);
            if (t->layer_views && t->layer_views[l]) d->da.vkDestroyImageView(d->device, t->layer_views[l], NULL);
            if (t->depth_layer_views && t->depth_layer_views[l]) {
                d->da.vkDestroyImageView(d->device, t->depth_layer_views[l], NULL);
            }
        }
        t->fb = VK_NULL_HANDLE;
    }
    free(t->fbs);
    free(t->layer_views);
    free(t->depth_layer_views);
    t->fbs = NULL;
    t->layer_views = NULL;
    t->depth_layer_views = NULL;
    if (t->cube_view)       d->da.vkDestroyImageView(d->device, t->cube_view, NULL);
    if (t->depth_read_view) d->da.vkDestroyImageView(d->device, t->depth_read_view, NULL);
    if (t->depth_array_view) d->da.vkDestroyImageView(d->device, t->depth_array_view, NULL);
    if (t->depth_cube_view)  d->da.vkDestroyImageView(d->device, t->depth_cube_view, NULL);
    t->depth_array_view = VK_NULL_HANDLE;
    t->depth_cube_view = VK_NULL_HANDLE;
    t->cube_view = VK_NULL_HANDLE;
    t->depth_read_view = VK_NULL_HANDLE;
    if (t->fb)          d->da.vkDestroyFramebuffer(d->device, t->fb, NULL);
    if (t->view)        d->da.vkDestroyImageView(d->device, t->view, NULL);
    if (t->image)       d->da.vkDestroyImage(d->device, t->image, NULL);
    if (t->image_mem)   d->da.vkFreeMemory(d->device, t->image_mem, NULL);
    if (t->msaa_view)   d->da.vkDestroyImageView(d->device, t->msaa_view, NULL);
    if (t->msaa_image)  d->da.vkDestroyImage(d->device, t->msaa_image, NULL);
    if (t->msaa_mem)    d->da.vkFreeMemory(d->device, t->msaa_mem, NULL);
    if (t->depth_view)  d->da.vkDestroyImageView(d->device, t->depth_view, NULL);
    if (t->depth_image) d->da.vkDestroyImage(d->device, t->depth_image, NULL);
    if (t->depth_mem)   d->da.vkFreeMemory(d->device, t->depth_mem, NULL);
    for (int x = 0; x < AEVK_MAX_COLOR - 1; x++) {
        if (t->xview[x])       d->da.vkDestroyImageView(d->device, t->xview[x], NULL);
        if (t->ximage[x])      d->da.vkDestroyImage(d->device, t->ximage[x], NULL);
        if (t->xmem[x])        d->da.vkFreeMemory(d->device, t->xmem[x], NULL);
        if (t->xmsaa_view[x])  d->da.vkDestroyImageView(d->device, t->xmsaa_view[x], NULL);
        if (t->xmsaa_image[x]) d->da.vkDestroyImage(d->device, t->xmsaa_image[x], NULL);
        if (t->xmsaa_mem[x])   d->da.vkFreeMemory(d->device, t->xmsaa_mem[x], NULL);
        t->xview[x] = VK_NULL_HANDLE;
        t->ximage[x] = VK_NULL_HANDLE;
        t->xmem[x] = VK_NULL_HANDLE;
        t->xmsaa_view[x] = VK_NULL_HANDLE;
        t->xmsaa_image[x] = VK_NULL_HANDLE;
        t->xmsaa_mem[x] = VK_NULL_HANDLE;
    }
    t->fb = VK_NULL_HANDLE;
    t->view = VK_NULL_HANDLE;
    t->image = VK_NULL_HANDLE;
    t->image_mem = VK_NULL_HANDLE;
    t->msaa_view = VK_NULL_HANDLE;
    t->msaa_image = VK_NULL_HANDLE;
    t->msaa_mem = VK_NULL_HANDLE;
    t->depth_view = VK_NULL_HANDLE;
    t->depth_image = VK_NULL_HANDLE;
    t->depth_mem = VK_NULL_HANDLE;
    t->rendered = 0;
}

/* The render pass: attachment formats, sample count and layouts, nothing
 * that depends on the size. */
static int aevk_target_make_pass(AevkTarget* t) {
    AevkDevice* d = t->dev;

    /* Attachment 0 is always the one the draw writes: the multisampled image
     * when there is one, otherwise the single-sample image that gets copied
     * out. finalLayout TRANSFER_SRC_OPTIMAL on whichever ends up being copied,
     * so the copy after the render pass needs no barrier, and presenting
     * reads it from the same layout.
     *
     * Order: [0] colour written, [1] resolve (MSAA only), [last] depth. The
     * clear-value array is indexed by attachment, so record() has to build it
     * in this same order. */
    VkAttachmentDescription atts[2 * AEVK_MAX_COLOR + 1];
    memset(atts, 0, sizeof(atts));
    uint32_t n_att = 0;

    /* Each colour attachment, then its resolve when multisampled (#2386 adds
     * attachments 1..; the first is the one this always had). */
    VkAttachmentReference color_refs[AEVK_MAX_COLOR];
    VkAttachmentReference resolve_refs[AEVK_MAX_COLOR];
    memset(color_refs, 0, sizeof(color_refs));
    memset(resolve_refs, 0, sizeof(resolve_refs));
    int n_color = 1 + t->extra;
    for (int c = 0; c < n_color; c++) {
        VkFormat cf = c == 0 ? t->color_format : t->xformat[c - 1];
        color_refs[c].attachment = n_att;
        color_refs[c].layout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
        atts[n_att].format = cf;
        atts[n_att].samples = aevk_sample_bit(t->samples);
        atts[n_att].loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
        atts[n_att].storeOp = (t->samples > 1) ? VK_ATTACHMENT_STORE_OP_DONT_CARE
                                               : VK_ATTACHMENT_STORE_OP_STORE;
        atts[n_att].stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
        atts[n_att].stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
        atts[n_att].initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        atts[n_att].finalLayout = (t->samples > 1) ? VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL
                                                   : VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
        n_att++;
        if (t->samples > 1) {
            resolve_refs[c].attachment = n_att;
            resolve_refs[c].layout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
            atts[n_att].format = cf;
            atts[n_att].samples = VK_SAMPLE_COUNT_1_BIT;
            atts[n_att].loadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
            atts[n_att].storeOp = VK_ATTACHMENT_STORE_OP_STORE;
            atts[n_att].stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
            atts[n_att].stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
            atts[n_att].initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
            atts[n_att].finalLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
            n_att++;
        }
    }

    uint32_t depth_index = 0;
    if (t->has_depth) {
        depth_index = n_att;
        atts[n_att].format = t->depth_format;
        atts[n_att].samples = aevk_sample_bit(t->samples);
        atts[n_att].loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
        /* Kept only when a later pass samples it (#2198). Store ops are not
         * part of render pass compatibility, so switching costs no pipeline. */
        atts[n_att].storeOp = t->depth_sampled ? VK_ATTACHMENT_STORE_OP_STORE
                                               : VK_ATTACHMENT_STORE_OP_DONT_CARE;
        /* The stencil clears with the depth, to 0 (#2399). */
        atts[n_att].stencilLoadOp = t->has_stencil ? VK_ATTACHMENT_LOAD_OP_CLEAR
                                                   : VK_ATTACHMENT_LOAD_OP_DONT_CARE;
        atts[n_att].stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
        atts[n_att].initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        atts[n_att].finalLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
        n_att++;
    }
    t->clear_count = n_att;
    t->depth_clear_index = t->has_depth ? depth_index : 0;

    VkAttachmentReference depth_ref = {0};
    depth_ref.attachment = depth_index;
    depth_ref.layout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;

    VkSubpassDescription sub = {0};
    sub.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
    sub.colorAttachmentCount = (uint32_t)n_color;
    sub.pColorAttachments = color_refs;
    if (t->samples > 1)  sub.pResolveAttachments = resolve_refs;
    if (t->has_depth)    sub.pDepthStencilAttachment = &depth_ref;

    /* deps[0] orders this frame's attachment writes (and the layout
     * transition out of UNDEFINED) after everything earlier on the queue that
     * touched the same images: the previous frame's attachment writes, and
     * the transfer reads of its readback copy and of a present blit. With a
     * single frame in flight the fence wait already separates them; with
     * several, or with a swapchain reading the image, only this dependency
     * does. */
    VkSubpassDependency deps[2] = {{0}, {0}};
    deps[0].srcSubpass = VK_SUBPASS_EXTERNAL;
    deps[0].dstSubpass = 0;
    deps[0].srcStageMask = VK_PIPELINE_STAGE_TRANSFER_BIT |
                           VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT |
                           VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT;
    deps[0].dstStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT |
                           VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT;
    deps[0].srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT |
                            VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
    deps[0].dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT |
                            VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
    deps[1].srcSubpass = 0;
    deps[1].dstSubpass = VK_SUBPASS_EXTERNAL;
    deps[1].srcStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
    deps[1].dstStageMask = VK_PIPELINE_STAGE_TRANSFER_BIT;
    deps[1].srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
    deps[1].dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;

    VkRenderPassCreateInfo rpi = {0};
    rpi.sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO;
    rpi.attachmentCount = n_att;
    rpi.pAttachments = atts;
    rpi.subpassCount = 1;
    rpi.pSubpasses = &sub;
    rpi.dependencyCount = 2;
    rpi.pDependencies = deps;
    VkResult r = d->da.vkCreateRenderPass(d->device, &rpi, NULL, &t->pass);
    if (r != VK_SUCCESS) return aevk_fail(AEVK_ERR_OOM, "vkCreateRenderPass failed (%d)", (int)r);
    return AEVK_OK;
}

/* The colour formats a target can be created with (#1514): 8-bit UNORM,
 * which is what a display shows as written; 8-bit sRGB, whose stores encode
 * linear shader output for display; and half and single float, for HDR or
 * compute-style output that must not be clamped to 0..1. Bytes a pixel, or 0
 * for a format this module does not render to. */
static int aevk_format_bpp(VkFormat f) {
    switch (f) {
        case VK_FORMAT_R8G8B8A8_UNORM:
        case VK_FORMAT_R8G8B8A8_SRGB:        return 4;
        case VK_FORMAT_R16G16B16A16_SFLOAT:  return 8;
        case VK_FORMAT_R32G32B32A32_SFLOAT:  return 16;
        default:                             return 0;
    }
}

/* IEEE 754 half to float, subnormals, infinities and NaN included. */
static float aevk_half_to_float(uint16_t h) {
    uint32_t sign = (uint32_t)(h & 0x8000u) << 16;
    uint32_t exp = (h >> 10) & 0x1Fu;
    uint32_t mant = h & 0x3FFu;
    uint32_t bits;
    if (exp == 0) {
        if (mant == 0) {
            bits = sign;
        } else {
            /* Subnormal: shift the mantissa up until it is normalised. */
            exp = 127 - 15 + 1;
            while (!(mant & 0x400u)) { mant <<= 1; exp--; }
            mant &= 0x3FFu;
            bits = sign | (exp << 23) | (mant << 13);
        }
    } else if (exp == 0x1F) {
        bits = sign | 0x7F800000u | (mant << 13);
    } else {
        bits = sign | ((exp + 127 - 15) << 23) | (mant << 13);
    }
    float f;
    memcpy(&f, &bits, sizeof(f));
    return f;
}

/* Channel `c` (0 red .. 3 alpha) of the pixel at `px`, in the target's
 * format, as a float: the stored byte over 255 for the 8-bit formats (for
 * sRGB that is the ENCODED value, which is what is stored and displayed), the
 * value itself for the float ones. */
static float aevk_channel_value(const AevkTarget* t, const unsigned char* px, int c) {
    switch (t->color_format) {
        case VK_FORMAT_R16G16B16A16_SFLOAT: {
            uint16_t h;
            memcpy(&h, px + c * 2, sizeof(h));
            return aevk_half_to_float(h);
        }
        case VK_FORMAT_R32G32B32A32_SFLOAT: {
            float f;
            memcpy(&f, px + c * 4, sizeof(f));
            return f;
        }
        default:
            return (float)px[c] / 255.0f;
    }
}

/* Channel `c` of a pixel in format `f`, as aevk_channel_value reads a
 * target's own format (#2386). */
static float aevk_format_channel(VkFormat f, const unsigned char* px, int c) {
    switch (f) {
        case VK_FORMAT_R16G16B16A16_SFLOAT: {
            uint16_t h;
            memcpy(&h, px + c * 2, sizeof(h));
            return aevk_half_to_float(h);
        }
        case VK_FORMAT_R32G32B32A32_SFLOAT: {
            float v;
            memcpy(&v, px + c * 4, sizeof(v));
            return v;
        }
        default:
            return (float)px[c] / 255.0f;
    }
}

/* The 8-bit value of channel `c`: the stored byte for the 8-bit formats, the
 * float clamped to 0..1 and rounded for the others. NaN reads as 0. */
static unsigned char aevk_channel_u8(const AevkTarget* t, const unsigned char* px, int c) {
    if (t->bytes_per_pixel == 4) return px[c];
    float v = aevk_channel_value(t, px, c);
    if (!(v > 0.0f)) return 0;
    if (v >= 1.0f) return 255;
    return (unsigned char)(v * 255.0f + 0.5f);
}

/* Size checks shared by create and resize: positive, within the device's
 * image limit, and a readback that fits in host memory. The byte count is
 * computed in 64-bit so a large target reports UNSUPPORTED rather than
 * wrapping to a small buffer. */
static int aevk_target_check_size(AevkDevice* d, int width, int height, int bpp,
                                  uint64_t* out_bytes) {
    if (width <= 0 || height <= 0) {
        return aevk_fail(AEVK_ERR_ARG, "size must be positive, got %dx%d", width, height);
    }
    if ((uint32_t)width > d->max_dim || (uint32_t)height > d->max_dim) {
        return aevk_fail(AEVK_ERR_UNSUPPORTED, "%dx%d exceeds the device limit of %u",
                         width, height, d->max_dim);
    }
    uint64_t bytes = (uint64_t)width * (uint64_t)height * (uint64_t)bpp;
    if (bytes > (uint64_t)SIZE_MAX || bytes > (uint64_t)0x7fffffff) {
        return aevk_fail(AEVK_ERR_UNSUPPORTED, "%dx%d does not fit in host memory", width, height);
    }
    *out_bytes = bytes;
    return AEVK_OK;
}

/* The sampler a later pass reads a target through (#2198): clamped, since a
 * frame has no tiling, and linear where the format allows it. Depth reads
 * use nearest: a filtered depth is a value no surface was at. */
/* The VkCompareOp for the shared shape's compare op 1..4 (#2373). */
static VkCompareOp aevk_compare_op(int op) {
    switch (op) {
        case 1:  return VK_COMPARE_OP_LESS;
        case 2:  return VK_COMPARE_OP_LESS_OR_EQUAL;
        case 3:  return VK_COMPARE_OP_GREATER;
        case 4:  return VK_COMPARE_OP_GREATER_OR_EQUAL;
        case 5:  return VK_COMPARE_OP_EQUAL;
        case 6:  return VK_COMPARE_OP_NOT_EQUAL;
        case 7:  return VK_COMPARE_OP_ALWAYS;
        default: return VK_COMPARE_OP_NEVER;
    }
}

/* A clamped sampler, filtering linearly or by nearest texel; with `compare`
 * 1..4 a comparison sampler, which returns the fraction of the footprint
 * whose depth passes `reference op texel` (#2373). */
static int aevk_make_sampler_ex(AevkDevice* d, int linear, int compare, VkSampler* out);

static int aevk_make_target_sampler(AevkDevice* d, int linear, VkSampler* out) {
    return aevk_make_sampler_ex(d, linear, 0, out);
}

static int aevk_make_sampler_ex(AevkDevice* d, int linear, int compare, VkSampler* out) {
    VkSamplerCreateInfo si = {0};
    si.sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO;
    if (compare) {
        si.compareEnable = VK_TRUE;
        si.compareOp = aevk_compare_op(compare);
    }
    VkFilter filter = linear ? VK_FILTER_LINEAR : VK_FILTER_NEAREST;
    si.magFilter = filter;
    si.minFilter = filter;
    si.mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST;
    si.addressModeU = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    si.addressModeV = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    si.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    si.maxLod = 0.0f;
    si.borderColor = VK_BORDER_COLOR_FLOAT_OPAQUE_BLACK;
    VkResult r = d->da.vkCreateSampler(d->device, &si, NULL, out);
    if (r != VK_SUCCESS) return aevk_fail(AEVK_ERR_OOM, "vkCreateSampler failed (%d)", (int)r);
    return AEVK_OK;
}

AevkTarget* aevk_target_create(AevkDevice* d, int width, int height) {
    return aevk_target_create_format(d, width, height, VK_FORMAT_R8G8B8A8_UNORM, 0, 1);
}

AevkTarget* aevk_target_create_ex(AevkDevice* d, int width, int height,
                                  int want_depth, int samples) {
    return aevk_target_create_format(d, width, height, VK_FORMAT_R8G8B8A8_UNORM,
                                     want_depth, samples);
}

static AevkTarget* aevk_target_create_mrt_impl(AevkDevice* d, int width, int height, int count,
                                               const int* formats, int want_depth, int samples,
                                               int layers, int cube);

AevkTarget* aevk_target_create_format(AevkDevice* d, int width, int height, int format,
                                      int want_depth, int samples) {
    return aevk_target_create_mrt_impl(d, width, height, 1, &format, want_depth, samples, 0, 0);
}

/* A target of `layers` layers (#2399), each rendered on its own after
 * target_set_layer and sampled together as an array, or with `cube` six
 * square faces sampled as a cube. Depth, when asked for, is layered too. */
AevkTarget* aevk_target_create_layered(AevkDevice* d, int width, int height, int layers, int format,
                                       int want_depth, int cube) {
    return aevk_target_create_layered_ex(d, width, height, layers, format, want_depth, cube, 1);
}

/* A layered target multisampled `samples` times (#2412): each frame renders
 * into one multisampled image and resolves into the layer drawn. */
AevkTarget* aevk_target_create_layered_ex(AevkDevice* d, int width, int height, int layers, int format,
                                          int want_depth, int cube, int samples) {
    if (layers < 1) {
        aevk_clear_error();
        aevk_fail(AEVK_ERR_ARG, "a layered target has at least one layer, not %d", layers);
        return NULL;
    }
    return aevk_target_create_mrt_impl(d, width, height, 1, &format, want_depth, samples, layers, cube ? 1 : 0);
}

/* A target with `count` colour attachments, 1..4, each in its own format
 * (#2386): what a deferred renderer's G-buffer pass writes in one draw.
 * Fragment output N writes attachment N. */
AevkTarget* aevk_target_create_mrt(AevkDevice* d, int width, int height, int count, int f0, int f1,
                                   int f2, int f3, int want_depth, int samples) {
    int formats[AEVK_MAX_COLOR] = { f0, f1, f2, f3 };
    if (count < 1 || count > AEVK_MAX_COLOR) {
        aevk_clear_error();
        aevk_fail(AEVK_ERR_ARG, "a target has 1..%d colour attachments, not %d", AEVK_MAX_COLOR, count);
        return NULL;
    }
    return aevk_target_create_mrt_impl(d, width, height, count, formats, want_depth, samples, 0, 0);
}

static AevkTarget* aevk_target_create_mrt_impl(AevkDevice* d, int width, int height, int count,
                                               const int* formats, int want_depth, int samples,
                                               int layers, int cube) {
    int format = formats[0];
    aevk_clear_error();
    if (!d) { aevk_fail(AEVK_ERR_ARG, "device is null"); return NULL; }
    if (want_depth < 0 || want_depth > 2) {
        aevk_fail(AEVK_ERR_ARG, "depth is 0 (none), 1 (DEPTH) or 2 (DEPTH_STENCIL), not %d", want_depth);
        return NULL;
    }
    if (layers || cube) {
        if (cube && layers != 6) {
            aevk_fail(AEVK_ERR_ARG, "a cube target has 6 layers, not %d", layers);
            return NULL;
        }
        if (cube && width != height) {
            aevk_fail(AEVK_ERR_ARG, "a cube target's faces are square, not %dx%d", width, height);
            return NULL;
        }
        if (layers < 1 || (uint32_t)layers > d->max_layers) {
            aevk_fail(layers < 1 ? AEVK_ERR_ARG : AEVK_ERR_UNSUPPORTED,
                      "a layered target has 1..%u layers, not %d", d->max_layers, layers);
            return NULL;
        }
    }
    int bpp = aevk_format_bpp((VkFormat)format);
    if (!bpp) {
        aevk_fail(AEVK_ERR_ARG,
                  "format %d is not a target format (R8G8B8A8_UNORM 37, R8G8B8A8_SRGB 43, "
                  "R16G16B16A16_SFLOAT 97, R32G32B32A32_SFLOAT 109)", format);
        return NULL;
    }
    /* Asked of the device rather than assumed: rendering to it is the
     * attachment feature. The float formats' support is near universal on
     * desktop drivers and not guaranteed everywhere. */
    VkFormatProperties fp;
    d->ia.vkGetPhysicalDeviceFormatProperties(d->phys, (VkFormat)format, &fp);
    if (!(fp.optimalTilingFeatures & VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT)) {
        aevk_fail(AEVK_ERR_UNSUPPORTED, "the device cannot render to format %d", format);
        return NULL;
    }
    uint64_t bytes = 0;
    if (aevk_target_check_size(d, width, height, bpp, &bytes) != AEVK_OK) return NULL;

    VkSampleCountFlagBits sample_bit = aevk_sample_bit(samples);
    if (!sample_bit) {
        aevk_fail(AEVK_ERR_ARG, "sample count must be 1, 2, 4, 8 or 16 (got %d)", samples);
        return NULL;
    }
    if (samples > 1 && !(d->sample_counts & sample_bit)) {
        aevk_fail(AEVK_ERR_UNSUPPORTED,
                  "device does not support %dx multisampling for framebuffers", samples);
        return NULL;
    }

    /* Sampling the frame later (#2198) needs the format's SAMPLED_IMAGE
     * feature; every target format has it on every conformant device, but it
     * is asked rather than assumed, and a format without it is simply a target
     * that cannot be sampled. Linear filtering is optional for 32-bit floats. */
    int sampleable = (fp.optimalTilingFeatures & VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT) != 0;
    int linear_ok = (fp.optimalTilingFeatures & VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT) != 0;

    VkFormat depth_format = VK_FORMAT_UNDEFINED;
    int depth_linear = 0;
    if (want_depth) {
        depth_format = aevk_pick_depth_format(d, want_depth == 2);
        if (depth_format == VK_FORMAT_UNDEFINED) {
            aevk_fail(AEVK_ERR_UNSUPPORTED, "device offers no depth%s attachment format",
                      want_depth == 2 ? "-stencil" : "");
            return NULL;
        }
    }

    AevkTarget* t = (AevkTarget*)calloc(1, sizeof(*t));
    if (!t) { aevk_fail(AEVK_ERR_OOM, "out of memory"); return NULL; }
    t->dev = d;
    t->width = width;
    t->height = height;
    t->color_format = (VkFormat)format;
    t->bytes_per_pixel = bpp;
    t->readback_on = 1;
    t->readback_size = (VkDeviceSize)bytes;
    t->samples = samples;
    t->index_bits = 32;
    t->has_depth = want_depth ? 1 : 0;
    t->has_stencil = want_depth == 2;
    t->depth_format = depth_format;
    t->layered = layers ? 1 : 0;
    t->layers = layers ? layers : 1;
    t->cube = cube;
    t->timeout_ns = aevk_default_timeout_ns(d);
    t->instance_count = 1;
    t->gpu_ms = -1.0;
    t->sampleable = sampleable;

    /* Attachments 1.. (#2386): each asked of the device like the first. */
    t->extra = count - 1;
    for (int x = 0; x < t->extra; x++) {
        VkFormat xf = (VkFormat)formats[x + 1];
        int xbpp = aevk_format_bpp(xf);
        VkFormatProperties xfp;
        d->ia.vkGetPhysicalDeviceFormatProperties(d->phys, xf, &xfp);
        if (!xbpp) {
            aevk_fail(AEVK_ERR_ARG, "attachment %d's format %d is not a target format", x + 1, (int)xf);
            goto fail;
        }
        if (!(xfp.optimalTilingFeatures & VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT)) {
            aevk_fail(AEVK_ERR_UNSUPPORTED, "the device cannot render to attachment %d's format %d",
                      x + 1, (int)xf);
            goto fail;
        }
        t->xformat[x] = xf;
        t->xbpp[x] = xbpp;
        t->xsampleable[x] = (xfp.optimalTilingFeatures & VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT) != 0;
        int xlinear = (xfp.optimalTilingFeatures & VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT) != 0;
        if (t->xsampleable[x] && aevk_make_target_sampler(d, xlinear, &t->xsampler[x]) != AEVK_OK) goto fail;
    }

    if (sampleable && aevk_make_target_sampler(d, linear_ok, &t->sampler) != AEVK_OK) goto fail;
    if (want_depth && aevk_make_target_sampler(d, 0, &t->depth_sampler) != AEVK_OK) goto fail;
    if (want_depth) {
        VkFormatProperties dfp;
        d->ia.vkGetPhysicalDeviceFormatProperties(d->phys, depth_format, &dfp);
        depth_linear = (dfp.optimalTilingFeatures & VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT) != 0;
    }
    t->depth_linear = depth_linear;

    if (aevk_target_make_pass(t) != AEVK_OK) goto fail;
    if (aevk_target_make_images(t) != AEVK_OK) goto fail;

    AEVK_MUTEX_LOCK(&d->lock);
    int frames_rc = aevk_frames_alloc(t, 1);
    AEVK_MUTEX_UNLOCK(&d->lock);
    if (frames_rc != AEVK_OK) goto fail;

    return t;

fail:
    aevk_target_destroy(t);
    return NULL;
}

void aevk_target_destroy(AevkTarget* t) {
    if (!t) return;
    AevkDevice* d = t->dev;
    if (d && d->device) {
        AEVK_MUTEX_LOCK(&d->lock);
        d->da.vkDeviceWaitIdle(d->device);
        aevk_frames_free(t);
        if (t->vbuf_ptr)     d->da.vkUnmapMemory(d->device, t->vbuf_mem);
        if (t->vbuf)         d->da.vkDestroyBuffer(d->device, t->vbuf, NULL);
        if (t->vbuf_mem)     d->da.vkFreeMemory(d->device, t->vbuf_mem, NULL);
        if (t->ibuf_ptr)     d->da.vkUnmapMemory(d->device, t->ibuf_mem);
        if (t->ibuf)         d->da.vkDestroyBuffer(d->device, t->ibuf, NULL);
        if (t->ibuf_mem)     d->da.vkFreeMemory(d->device, t->ibuf_mem, NULL);
        aevk_target_free_images(t);
        if (t->pass)          d->da.vkDestroyRenderPass(d->device, t->pass, NULL);
        if (t->sampler)       d->da.vkDestroySampler(d->device, t->sampler, NULL);
        if (t->depth_sampler) d->da.vkDestroySampler(d->device, t->depth_sampler, NULL);
        for (int x = 0; x < AEVK_MAX_COLOR - 1; x++) {
            if (t->xsampler[x]) d->da.vkDestroySampler(d->device, t->xsampler[x], NULL);
        }
        for (int c = 0; c < AEVK_COMPARE_OPS; c++) {
            if (t->compare_sampler[c]) d->da.vkDestroySampler(d->device, t->compare_sampler[c], NULL);
        }
        if (t->timer_pool)    d->da.vkDestroyQueryPool(d->device, t->timer_pool, NULL);
        AEVK_MUTEX_UNLOCK(&d->lock);
    }
    free(t->batch);
    free(t);
}

/* A window changed size: new images and framebuffer at the new size, the
 * same render pass, so every pipeline made for the target stays valid.
 * Geometry, push constants, the batch and the frame count carry over; the
 * previous contents do not, and nothing can be presented until a frame has
 * been drawn at the new size. On failure the target has no images and every
 * draw is refused until a resize succeeds. */
int aevk_target_resize(AevkTarget* t, int width, int height) {
    aevk_clear_error();
    if (!t) return aevk_fail(AEVK_ERR_ARG, "target is null");
    AevkDevice* d = t->dev;
    uint64_t bytes = 0;
    int rc = aevk_target_check_size(d, width, height, t->bytes_per_pixel, &bytes);
    if (rc != AEVK_OK) return rc;
    if (width == t->width && height == t->height && t->fb) return AEVK_OK;
    if (t->cube && width != height) {
        return aevk_fail(AEVK_ERR_ARG, "a cube target's faces are square, not %dx%d", width, height);
    }

    AEVK_MUTEX_LOCK(&d->lock);
    d->da.vkDeviceWaitIdle(d->device);
    int frames = t->frame_count > 0 ? t->frame_count : 1;
    aevk_frames_free(t);
    aevk_target_free_images(t);
    t->width = width;
    t->height = height;
    t->readback_size = (VkDeviceSize)bytes;
    rc = aevk_target_make_images(t);
    if (rc == AEVK_OK) rc = aevk_frames_alloc(t, frames);
    if (rc != AEVK_OK) {
        /* Leave nothing half-built behind: a target without images is one
         * every draw refuses, which is what the comment above promises. */
        aevk_frames_free(t);
        aevk_target_free_images(t);
    }
    AEVK_MUTEX_UNLOCK(&d->lock);
    return rc;
}

/* Whether each frame is copied into host memory for pixel(), copy_rgba() and
 * save_ppm(). A target that is only ever presented turns it off: the copy is
 * width*height*4 bytes of transfer per frame and a readback buffer per frame
 * slot, all for pixels nobody reads. */
int aevk_target_set_readback(AevkTarget* t, int on) {
    aevk_clear_error();
    if (!t) return aevk_fail(AEVK_ERR_ARG, "target is null");
    on = on ? 1 : 0;
    if (on == t->readback_on) return AEVK_OK;
    AevkDevice* d = t->dev;
    AEVK_MUTEX_LOCK(&d->lock);
    d->da.vkDeviceWaitIdle(d->device);
    int frames = t->frame_count > 0 ? t->frame_count : 1;
    aevk_frames_free(t);
    t->readback_on = on;
    int rc = t->fb ? aevk_frames_alloc(t, frames) : AEVK_OK;
    AEVK_MUTEX_UNLOCK(&d->lock);
    return rc;
}

int aevk_target_readback(const AevkTarget* t) { return t ? t->readback_on : 0; }

static void aevk_invalidate_records(AevkTarget* t);
static int aevk_run_once(AevkDevice* d, VkCommandBuffer* out_cmd);
static int aevk_submit_once(AevkDevice* d, VkCommandBuffer cmd);
static void aevk_image_barrier_levels(AevkDevice* d, VkCommandBuffer cmd, VkImage img,
                                      uint32_t base_level, uint32_t level_count,
                                      VkImageLayout from, VkImageLayout to,
                                      VkAccessFlags src_access, VkAccessFlags dst_access,
                                      VkPipelineStageFlags src_stage,
                                      VkPipelineStageFlags dst_stage);

/* The layer of a layered target the next draws render into (#2399). Each
 * draw clears its own layer and leaves the others as they are. */
int aevk_target_set_layer(AevkTarget* t, int layer) {
    aevk_clear_error();
    if (!t) return aevk_fail(AEVK_ERR_ARG, "target is null");
    if (!t->layered) return aevk_fail(AEVK_ERR_ARG, "the target is not layered: make it with target_create_layered");
    if (layer < 0 || layer >= t->layers) {
        return aevk_fail(AEVK_ERR_ARG, "the target has layers 0..%d, not %d", t->layers - 1, layer);
    }
    AEVK_MUTEX_LOCK(&t->dev->lock);
    if (layer != t->layer) {
        t->layer = layer;
        if (t->fbs) t->fb = t->fbs[layer];
        aevk_invalidate_records(t);
    }
    AEVK_MUTEX_UNLOCK(&t->dev->lock);
    return AEVK_OK;
}

int aevk_target_layers(const AevkTarget* t) { return t ? t->layers : 0; }

/* Clears every layer of a new layered target and leaves it where a rendered
 * layer rests, TRANSFER_SRC_OPTIMAL, so the whole array can be sampled
 * before each layer has been drawn. The device lock is held. */
static int aevk_target_init_layers(AevkTarget* t) {
    AevkDevice* d = t->dev;
    VkCommandBuffer cmd = VK_NULL_HANDLE;
    int rc = aevk_run_once(d, &cmd);
    if (rc != AEVK_OK) return rc;
    aevk_image_barrier_levels(d, cmd, t->image, 0, 1, VK_IMAGE_LAYOUT_UNDEFINED,
                              VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 0, VK_ACCESS_TRANSFER_WRITE_BIT,
                              VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
    VkClearColorValue zero;
    memset(&zero, 0, sizeof(zero));
    VkImageSubresourceRange all = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, VK_REMAINING_ARRAY_LAYERS };
    d->da.vkCmdClearColorImage(cmd, t->image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &zero, 1, &all);
    aevk_image_barrier_levels(d, cmd, t->image, 0, 1, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                              VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_ACCESS_TRANSFER_WRITE_BIT,
                              VK_ACCESS_TRANSFER_READ_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                              VK_PIPELINE_STAGE_TRANSFER_BIT | VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT);
    if (t->has_depth && t->samples == 1) {
        /* Every depth layer at the far plane, resting where a drawn layer's
         * pass leaves it, so the whole array can be sampled (#2412). */
        VkImageMemoryBarrier db = {0};
        db.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
        db.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        db.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        db.image = t->depth_image;
        db.subresourceRange.aspectMask = aevk_depth_aspects(t);
        db.subresourceRange.levelCount = 1;
        db.subresourceRange.layerCount = VK_REMAINING_ARRAY_LAYERS;
        db.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        db.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
        db.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        d->da.vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                                   0, 0, NULL, 0, NULL, 1, &db);
        VkClearDepthStencilValue far_plane = { 1.0f, 0 };
        d->da.vkCmdClearDepthStencilImage(cmd, t->depth_image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &far_plane, 1,
                                          &db.subresourceRange);
        db.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
        db.newLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
        db.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        db.dstAccessMask = VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
        d->da.vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT,
                                   VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT,
                                   0, 0, NULL, 0, NULL, 1, &db);
    }
    rc = aevk_submit_once(d, cmd);
    if (rc == AEVK_OK) t->layers_fresh = 0;
    return rc;
}

int aevk_target_format(const AevkTarget* t) { return t ? (int)t->color_format : 0; }
int aevk_target_bytes_per_pixel(const AevkTarget* t) { return t ? t->bytes_per_pixel : 0; }

/* Draw batching (#1540). An empty batch is the default and draws all the
 * geometry once, which is every caller that never asks for one. */
int aevk_batch_reset(AevkTarget* t) {
    aevk_clear_error();
    if (!t) return aevk_fail(AEVK_ERR_ARG, "target is null");
    AEVK_MUTEX_LOCK(&t->dev->lock);
    t->batch_count = 0;
    t->batch_version++;
    AEVK_MUTEX_UNLOCK(&t->dev->lock);
    return AEVK_OK;
}

static void aevk_invalidate_records(AevkTarget* t);

/* Appends one draw. The device lock is held. */
static int aevk_batch_push(AevkTarget* t, const AevkDrawItem* item) {
    if (t->batch_count == t->batch_cap) {
        int cap = t->batch_cap ? t->batch_cap * 2 : 8;
        AevkDrawItem* grown = (AevkDrawItem*)realloc(t->batch, (size_t)cap * sizeof(*grown));
        if (!grown) return aevk_fail(AEVK_ERR_OOM, "out of memory");
        t->batch = grown;
        t->batch_cap = cap;
    }
    t->batch[t->batch_count++] = *item;
    t->batch_version++;
    return AEVK_OK;
}

/* A draw of `count` indices (or vertices) from `first`: `instances` of them
 * from `first_instance`, or with `instances` 0 the target's instance count
 * from instance 0. */
static int aevk_batch_add_range(AevkTarget* t, AevkMaterial* mat, int first, int count,
                                int first_instance, int instances) {
    aevk_clear_error();
    if (!t) return aevk_fail(AEVK_ERR_ARG, "target is null");
    if (first < 0) return aevk_fail(AEVK_ERR_ARG, "first must not be negative, got %d", first);
    if (count <= 0) return aevk_fail(AEVK_ERR_ARG, "draw count must be positive, got %d", count);

    AEVK_MUTEX_LOCK(&t->dev->lock);
    /* Checked here against the geometry uploaded so far, so a mistake is
     * reported where it was made. A batch built before any geometry is legal
     * and is caught at draw time instead. */
    int limit = t->index_count > 0 ? t->index_count : t->vertex_count;
    if (limit > 0 && (long long)first + (long long)count > (long long)limit) {
        AEVK_MUTEX_UNLOCK(&t->dev->lock);
        return aevk_fail(AEVK_ERR_ARG, "draw covers %d..%lld but only %d are uploaded",
                         first, (long long)first + count - 1, limit);
    }
    AevkDrawItem it;
    memset(&it, 0, sizeof(it));
    it.mat = mat;
    it.first = first;
    it.count = count;
    it.first_instance = first_instance;
    it.instances = instances;
    int rc = aevk_batch_push(t, &it);
    AEVK_MUTEX_UNLOCK(&t->dev->lock);
    return rc;
}

int aevk_batch_add(AevkTarget* t, AevkMaterial* mat, int first, int count) {
    return aevk_batch_add_range(t, mat, first, count, 0, 0);
}

/* Instancing (#2198): `instances` copies of the range, the first of them
 * instance `first_instance`, which is where a per-instance stream starts
 * reading. */
int aevk_batch_add_instanced(AevkTarget* t, AevkMaterial* mat, int first, int count,
                             int first_instance, int instances) {
    if (first_instance < 0) {
        return aevk_fail(AEVK_ERR_ARG, "first instance must not be negative, got %d", first_instance);
    }
    if (instances <= 0) return aevk_fail(AEVK_ERR_ARG, "instances must be positive, got %d", instances);
    return aevk_batch_add_range(t, mat, first, count, first_instance, instances);
}

/* An indirect draw (#2198): `draws` commands read from `buf` at `offset`
 * when the frame runs, so a compute pass can write them. A command is five
 * 32-bit words when the target has indices (index count, instance count,
 * first index, vertex offset, first instance) and four otherwise (vertex
 * count, instance count, first vertex, first instance). The words are the
 * GPU's to supply: they are not checked against the geometry. */
int aevk_batch_add_indirect(AevkTarget* t, AevkMaterial* mat, AevkBuffer* buf, int offset, int draws) {
    aevk_clear_error();
    if (!t || !buf) return aevk_fail(AEVK_ERR_ARG, "target or buffer is null");
    if (buf->dev != t->dev) return aevk_fail(AEVK_ERR_ARG, "the buffer belongs to another device");
    if (offset < 0 || (offset % 4)) {
        return aevk_fail(AEVK_ERR_ARG, "an indirect offset must be a non-negative multiple of 4, got %d",
                         offset);
    }
    if (draws <= 0) return aevk_fail(AEVK_ERR_ARG, "draws must be positive, got %d", draws);
    AEVK_MUTEX_LOCK(&t->dev->lock);
    AevkDrawItem it;
    memset(&it, 0, sizeof(it));
    it.mat = mat;
    it.indirect = buf;
    it.indirect_offset = (VkDeviceSize)offset;
    it.indirect_draws = draws;
    int rc = aevk_batch_push(t, &it);
    AEVK_MUTEX_UNLOCK(&t->dev->lock);
    return rc;
}

/* The offset draw `item` reads dynamic uniform `binding` at (#2198). Whether
 * the binding is dynamic is the pipeline's to say, so that is checked when
 * the frame is drawn; the alignment is the device's, checked here. */
int aevk_batch_set_offset(AevkTarget* t, int item, int binding, int offset) {
    aevk_clear_error();
    if (!t) return aevk_fail(AEVK_ERR_ARG, "target is null");
    if (binding < 0 || binding >= AEVK_MAX_DESC) {
        return aevk_fail(AEVK_ERR_ARG, "binding must be 0..%d", AEVK_MAX_DESC - 1);
    }
    if (offset < 0 || ((uint32_t)offset % t->dev->uniform_align)) {
        return aevk_fail(AEVK_ERR_ARG,
                         "a uniform offset must be a non-negative multiple of %u on this device, got %d",
                         t->dev->uniform_align, offset);
    }
    AEVK_MUTEX_LOCK(&t->dev->lock);
    int rc = AEVK_OK;
    if (item < 0 || item >= t->batch_count) {
        rc = aevk_fail(AEVK_ERR_ARG, "draw %d is outside the batch of %d", item, t->batch_count);
    } else if (t->batch[item].offsets[binding] != (uint32_t)offset) {
        t->batch[item].offsets[binding] = (uint32_t)offset;
        t->batch_version++;
    }
    AEVK_MUTEX_UNLOCK(&t->dev->lock);
    return rc;
}

int aevk_uniform_offset_alignment(const AevkDevice* d) { return d ? (int)d->uniform_align : 0; }

/* Draw `item`'s scissor (#2398): only pixels in x..x+w-1, y..y+h-1 from the
 * target's top left are drawn. It must lie inside the target, which is
 * checked when the frame is drawn, since the target can be resized between.
 * A width of 0 clears it back to the whole target. */
int aevk_batch_set_scissor(AevkTarget* t, int item, int x, int y, int w, int h) {
    aevk_clear_error();
    if (!t) return aevk_fail(AEVK_ERR_ARG, "target is null");
    if (x < 0 || y < 0 || w < 0 || h < 0) {
        return aevk_fail(AEVK_ERR_ARG, "a scissor %d,%d %dx%d is not inside a target", x, y, w, h);
    }
    AEVK_MUTEX_LOCK(&t->dev->lock);
    int rc = AEVK_OK;
    if (item < 0 || item >= t->batch_count) {
        rc = aevk_fail(AEVK_ERR_ARG, "draw %d is outside the batch of %d", item, t->batch_count);
    } else {
        AevkDrawItem* it = &t->batch[item];
        it->scissor_set = w > 0 && h > 0;
        it->sx = x; it->sy = y; it->sw = w; it->sh = h;
        t->batch_version++;
    }
    AEVK_MUTEX_UNLOCK(&t->dev->lock);
    return rc;
}

/* Draw `item`'s own pipeline (#2411): one made for this target, with its
 * own shaders and state, so one frame can mark a stencil with one pipeline
 * and test it with another. NULL goes back to the frame's. The pipeline must
 * outlive the batch entry. */
int aevk_batch_set_pipeline(AevkTarget* t, int item, AevkPipeline* p) {
    aevk_clear_error();
    if (!t) return aevk_fail(AEVK_ERR_ARG, "target is null");
    if (p && p->target != t) {
        return aevk_fail(AEVK_ERR_ARG, "the pipeline was made for another target");
    }
    AEVK_MUTEX_LOCK(&t->dev->lock);
    int rc = AEVK_OK;
    if (item < 0 || item >= t->batch_count) {
        rc = aevk_fail(AEVK_ERR_ARG, "draw %d is outside the batch of %d", item, t->batch_count);
    } else {
        t->batch[item].pipe = p;
        t->batch_version++;
    }
    AEVK_MUTEX_UNLOCK(&t->dev->lock);
    return rc;
}

/* The batch's own pipelines' serials, folded into one value (#2411). */
static unsigned long long aevk_item_pipes(const AevkTarget* t) {
    unsigned long long h = 0;
    for (int i = 0; i < t->batch_count; i++) {
        const AevkPipeline* ip = t->batch[i].pipe;
        h = h * 1099511628211ull + (ip ? ip->serial : 0) + 1u;
    }
    return h;
}

/* Draw `item`'s stencil reference (#2399), 0..255, which its stencil test
 * compares with and REPLACE writes; -1 goes back to the pipeline state's. */
int aevk_batch_set_stencil_ref(AevkTarget* t, int item, int ref) {
    aevk_clear_error();
    if (!t) return aevk_fail(AEVK_ERR_ARG, "target is null");
    if (ref < -1 || ref > 255) return aevk_fail(AEVK_ERR_ARG, "a stencil reference is 0..255 (or -1), not %d", ref);
    AEVK_MUTEX_LOCK(&t->dev->lock);
    int rc = AEVK_OK;
    if (item < 0 || item >= t->batch_count) {
        rc = aevk_fail(AEVK_ERR_ARG, "draw %d is outside the batch of %d", item, t->batch_count);
    } else {
        AevkDrawItem* it = &t->batch[item];
        it->stencil_ref_set = ref >= 0;
        it->stencil_ref = ref >= 0 ? (uint32_t)ref : 0;
        t->batch_version++;
    }
    AEVK_MUTEX_UNLOCK(&t->dev->lock);
    return rc;
}

/* Draw `item`'s viewport (#2398): NDC maps onto the w x h pixels at x, y
 * from the target's top left, depth onto min_depth..max_depth. A width of 0
 * clears it back to the whole target. */
int aevk_batch_set_viewport(AevkTarget* t, int item, float x, float y, float w, float h,
                            float min_depth, float max_depth) {
    aevk_clear_error();
    if (!t) return aevk_fail(AEVK_ERR_ARG, "target is null");
    if (w < 0.0f || h < 0.0f || !(min_depth >= 0.0f && max_depth <= 1.0f && min_depth <= max_depth)) {
        return aevk_fail(AEVK_ERR_ARG, "a viewport needs a size of at least 0 and depths in 0 <= min <= max <= 1");
    }
    AEVK_MUTEX_LOCK(&t->dev->lock);
    int rc = AEVK_OK;
    if (item < 0 || item >= t->batch_count) {
        rc = aevk_fail(AEVK_ERR_ARG, "draw %d is outside the batch of %d", item, t->batch_count);
    } else {
        AevkDrawItem* it = &t->batch[item];
        it->viewport_set = w > 0.0f && h > 0.0f;
        it->vx = x; it->vy = y; it->vw = w; it->vh = h; it->vmin = min_depth; it->vmax = max_depth;
        t->batch_version++;
    }
    AEVK_MUTEX_UNLOCK(&t->dev->lock);
    return rc;
}

/* A caller's buffer as vertex stream `binding` (#2198), 1 and up: binding 0
 * is the target's own vertices. NULL unbinds it. The pipeline's layout says
 * the stride and whether it advances per vertex or per instance. The buffer
 * must outlive the draws that read it. */
int aevk_target_set_stream(AevkTarget* t, int binding, AevkBuffer* buf) {
    aevk_clear_error();
    if (!t) return aevk_fail(AEVK_ERR_ARG, "target is null");
    if (binding < 1 || binding >= AEVK_MAX_BINDINGS) {
        return aevk_fail(AEVK_ERR_ARG,
                         "a vertex stream binding is 1..%d; binding 0 is the target's own vertices",
                         AEVK_MAX_BINDINGS - 1);
    }
    if (buf && buf->dev != t->dev) return aevk_fail(AEVK_ERR_ARG, "the buffer belongs to another device");
    AEVK_MUTEX_LOCK(&t->dev->lock);
    if (t->streams[binding] != buf) {
        t->streams[binding] = buf;
        aevk_invalidate_records(t);
    }
    AEVK_MUTEX_UNLOCK(&t->dev->lock);
    return AEVK_OK;
}

/* How many instances each draw of the target makes, unless a batch entry
 * says otherwise (#2198). */
int aevk_target_set_instances(AevkTarget* t, int count) {
    aevk_clear_error();
    if (!t) return aevk_fail(AEVK_ERR_ARG, "target is null");
    if (count <= 0) return aevk_fail(AEVK_ERR_ARG, "instances must be positive, got %d", count);
    AEVK_MUTEX_LOCK(&t->dev->lock);
    if (t->instance_count != count) {
        t->instance_count = count;
        aevk_invalidate_records(t);
    }
    AEVK_MUTEX_UNLOCK(&t->dev->lock);
    return AEVK_OK;
}

int aevk_target_instances(const AevkTarget* t) { return t ? t->instance_count : 0; }

/* A query pool of `count` timestamps (#2198). The device lock is held. */
static int aevk_make_timer_pool(AevkDevice* d, uint32_t count, VkQueryPool* out) {
    if (d->timestamp_bits == 0) {
        return aevk_fail(AEVK_ERR_UNSUPPORTED, "the device's queue writes no timestamps");
    }
    VkQueryPoolCreateInfo qi = {0};
    qi.sType = VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO;
    qi.queryType = VK_QUERY_TYPE_TIMESTAMP;
    qi.queryCount = count;
    VkResult r = d->da.vkCreateQueryPool(d->device, &qi, NULL, out);
    if (r != VK_SUCCESS) return aevk_fail(AEVK_ERR_OOM, "vkCreateQueryPool failed (%d)", (int)r);
    return AEVK_OK;
}

/* Milliseconds between the two timestamps at `first` and `first + 1`, which
 * the work just waited for wrote; -1 if they cannot be read. Only the bits
 * the queue writes count, so a counter that wrapped still subtracts right. */
static double aevk_read_timer(AevkDevice* d, VkQueryPool pool, uint32_t first) {
    uint64_t ts[2] = {0, 0};
    VkResult r = d->da.vkGetQueryPoolResults(d->device, pool, first, 2, sizeof(ts), ts,
                                             sizeof(uint64_t), VK_QUERY_RESULT_64_BIT);
    if (r != VK_SUCCESS) return -1.0;
    uint64_t mask = d->timestamp_bits >= 64 ? ~0ull : ((1ull << d->timestamp_bits) - 1ull);
    uint64_t ticks = (ts[1] - ts[0]) & mask;
    return (double)ticks * (double)d->timestamp_period / 1.0e6;
}

/* GPU timing (#2198): each frame writes a timestamp as it starts and one as
 * it ends, its readback copy included, and target_gpu_ms reports the time
 * between them for the newest frame the host has waited for. */
int aevk_target_set_timing(AevkTarget* t, int on) {
    aevk_clear_error();
    if (!t) return aevk_fail(AEVK_ERR_ARG, "target is null");
    on = on ? 1 : 0;
    AevkDevice* d = t->dev;
    AEVK_MUTEX_LOCK(&d->lock);
    int rc = AEVK_OK;
    if (on && !t->timer_pool) rc = aevk_make_timer_pool(d, 2u * AEVK_MAX_FRAMES, &t->timer_pool);
    if (rc == AEVK_OK) {
        if (t->timing_on != on) {
            t->timing_on = on;
            aevk_invalidate_records(t);
        }
        t->gpu_ms = -1.0;
    }
    AEVK_MUTEX_UNLOCK(&d->lock);
    return rc;
}

double aevk_target_gpu_ms(const AevkTarget* t) {
    return (t && t->timing_on) ? t->gpu_ms : -1.0;
}

int aevk_batch_count(const AevkTarget* t) { return t ? t->batch_count : 0; }

/* Ranges are checked here rather than at add time: the geometry a batch
 * slices can be re-uploaded between adding and drawing, so the count that
 * matters is the one in effect for THIS frame. */
static int aevk_batch_check(AevkTarget* t, AevkPipeline* p) {
    int limit = t->index_count > 0 ? t->index_count : t->vertex_count;
    const char* what = t->index_count > 0 ? "indices" : "vertices";
    VkDeviceSize cmd_bytes = t->index_count > 0 ? AEVK_INDIRECT_INDEXED_BYTES : AEVK_INDIRECT_BYTES;
    for (int i = 0; i < t->batch_count; i++) {
        AevkDrawItem* it = &t->batch[i];
        if (it->indirect) {
            VkDeviceSize end = it->indirect_offset + (VkDeviceSize)it->indirect_draws * cmd_bytes;
            if (end > it->indirect->size) {
                return aevk_fail(AEVK_ERR_ARG,
                                 "draw %d reads %d commands of %u bytes at %llu, past the %llu-byte buffer",
                                 i, it->indirect_draws, (unsigned)cmd_bytes,
                                 (unsigned long long)it->indirect_offset,
                                 (unsigned long long)it->indirect->size);
            }
        } else if ((long long)it->first + (long long)it->count > (long long)limit) {
            return aevk_fail(AEVK_ERR_ARG,
                             "draw %d covers %s %d..%lld but only %d are uploaded",
                             i, what, it->first, (long long)it->first + it->count - 1, limit);
        }
        AevkPipeline* ip = it->pipe ? it->pipe : p;
        if (it->mat && ip && it->mat->pipe != ip) {
            return aevk_fail(AEVK_ERR_ARG, "draw %d uses a material of another pipeline", i);
        }
        if (it->scissor_set && ((long long)it->sx + it->sw > t->width || (long long)it->sy + it->sh > t->height)) {
            return aevk_fail(AEVK_ERR_ARG, "draw %d's scissor %d,%d %dx%d runs outside the %dx%d target",
                             i, it->sx, it->sy, it->sw, it->sh, t->width, t->height);
        }
    }
    return AEVK_OK;
}

/* The dynamic uniforms a draw with material `m` and `offsets` (NULL: all 0)
 * reads are bound and in range, and it sets no offset the pipeline has no
 * dynamic binding for (#2198). `item` names the draw in the error, -1 for
 * the unbatched one. */
static int aevk_offsets_check(AevkPipeline* p, AevkMaterial* m, const uint32_t* offsets, int item) {
    for (int b = 0; b < AEVK_MAX_DESC; b++) {
        uint32_t off = offsets ? offsets[b] : 0;
        int dynamic = p->declared[b] && p->desc_type[b] == VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC;
        if (!dynamic) {
            if (off != 0) {
                return aevk_fail(AEVK_ERR_ARG,
                                 "draw %d sets an offset for binding %d, which the pipeline does not "
                                 "declare as a dynamic uniform", item, b);
            }
            continue;
        }
        AevkBuffer* buf = m ? m->ext[b] : NULL;
        if (!buf) {
            return aevk_fail(AEVK_ERR_ARG,
                             "binding %d is a dynamic uniform with no buffer bound: set_buffer first", b);
        }
        if ((VkDeviceSize)off + p->dyn_range[b] > buf->size) {
            return aevk_fail(AEVK_ERR_ARG,
                             "draw %d reads binding %d's %u bytes at offset %u, past the %llu-byte buffer",
                             item, b, p->dyn_range[b], off, (unsigned long long)buf->size);
        }
    }
    return AEVK_OK;
}

/* Every vertex stream the pipeline declares past binding 0 has a buffer that
 * holds what the frame's draws read from it: the target's vertices for a
 * per-vertex stream, the highest instance drawn for a per-instance one.
 * Indirect draws name their instances on the GPU, so only their direct
 * siblings bound the per-instance check (#2198). */
static int aevk_streams_check(AevkTarget* t, AevkPipeline* p) {
    long long instances_end = 0;
    if (t->batch_count == 0) {
        instances_end = t->instance_count;
    }
    for (int i = 0; i < t->batch_count; i++) {
        AevkDrawItem* it = &t->batch[i];
        if (it->indirect) continue;
        long long end = it->instances > 0 ? (long long)it->first_instance + it->instances
                                          : (long long)t->instance_count;
        if (end > instances_end) instances_end = end;
    }
    for (int b = 1; b < AEVK_MAX_BINDINGS; b++) {
        if (!p->stream_declared[b]) continue;
        AevkBuffer* buf = t->streams[b];
        if (!buf) {
            return aevk_fail(AEVK_ERR_ARG,
                             "the pipeline reads vertex stream %d, but no buffer is bound to it "
                             "(vertex_stream)", b);
        }
        long long n = p->stream_instanced[b] ? instances_end : (long long)t->vertex_count;
        unsigned long long need = (unsigned long long)n * p->stream_stride[b];
        if (need > (unsigned long long)buf->size) {
            return aevk_fail(AEVK_ERR_ARG,
                             "vertex stream %d needs %llu bytes for %lld %s, but its buffer has %llu",
                             b, need, n, p->stream_instanced[b] ? "instances" : "vertices",
                             (unsigned long long)buf->size);
        }
    }
    return AEVK_OK;
}

/* Everything a frame of `t` drawn with `p` reads, checked before anything is
 * recorded. The device lock is held. */
static int aevk_draw_check(AevkTarget* t, AevkPipeline* p, AevkMaterial* mat) {
    int rc = t->batch_count > 0 ? aevk_batch_check(t, p) : AEVK_OK;
    if (rc != AEVK_OK || t->vertex_count == 0) return rc;
    rc = aevk_streams_check(t, p);
    if (rc != AEVK_OK) return rc;
    AevkMaterial* use = mat ? mat : p->def;
    if (t->batch_count == 0) return aevk_offsets_check(p, use, NULL, -1);
    for (int i = 0; i < t->batch_count && rc == AEVK_OK; i++) {
        AevkDrawItem* it = &t->batch[i];
        /* A draw with its own pipeline reads that pipeline's streams and
         * bindings, its default material where it names none (#2411). */
        if (it->pipe) {
            rc = aevk_streams_check(t, it->pipe);
            if (rc == AEVK_OK) rc = aevk_offsets_check(it->pipe, it->mat ? it->mat : it->pipe->def, it->offsets, i);
        } else {
            rc = aevk_offsets_check(p, it->mat ? it->mat : use, it->offsets, i);
        }
    }
    return rc;
}

int aevk_target_has_depth(const AevkTarget* t) { return t ? t->has_depth : 0; }
int aevk_target_samples(const AevkTarget* t)   { return t ? t->samples : 0; }

int aevk_target_width(const AevkTarget* t)  { return t ? t->width  : 0; }
int aevk_target_height(const AevkTarget* t) { return t ? t->height : 0; }
size_t aevk_rgba_size(const AevkTarget* t)  { return t ? (size_t)t->readback_size : 0; }

/* ------------------------------------------------------------------------ */
/* Pipeline                                                                  */
/* ------------------------------------------------------------------------ */

/* ------------------------------------------------------------------------ */
/* Vertex layouts and resource bindings                                      */
/* ------------------------------------------------------------------------ */

AevkLayout* aevk_layout_create(void) {
    aevk_clear_error();
    AevkLayout* l = (AevkLayout*)calloc(1, sizeof(*l));
    if (!l) { aevk_fail(AEVK_ERR_OOM, "out of memory"); return NULL; }
    return l;
}

void aevk_layout_destroy(AevkLayout* l) { free(l); }

int aevk_layout_binding(AevkLayout* l, int binding, int stride, int per_instance) {
    aevk_clear_error();
    if (!l) return aevk_fail(AEVK_ERR_ARG, "layout is null");
    if (binding < 0 || binding >= AEVK_MAX_BINDINGS || stride <= 0) {
        return aevk_fail(AEVK_ERR_ARG, "binding %d stride %d is not a stream (bindings 0..%d)",
                         binding, stride, AEVK_MAX_BINDINGS - 1);
    }
    for (uint32_t i = 0; i < l->bind_count; i++) {
        if (l->binds[i].binding == (uint32_t)binding) {
            return aevk_fail(AEVK_ERR_ARG, "binding %d is already declared", binding);
        }
    }
    VkVertexInputBindingDescription* b = &l->binds[l->bind_count++];
    b->binding = (uint32_t)binding;
    b->stride = (uint32_t)stride;
    b->inputRate = per_instance ? VK_VERTEX_INPUT_RATE_INSTANCE
                                : VK_VERTEX_INPUT_RATE_VERTEX;
    return AEVK_OK;
}

int aevk_layout_attr(AevkLayout* l, int location, int binding, int format, int offset) {
    aevk_clear_error();
    if (!l) return aevk_fail(AEVK_ERR_ARG, "layout is null");
    if (location < 0 || binding < 0 || offset < 0) {
        return aevk_fail(AEVK_ERR_ARG, "location, binding and offset must not be negative");
    }
    if (format <= 0) return aevk_fail(AEVK_ERR_ARG, "format %d is not a VkFormat", format);
    if (l->attr_count >= AEVK_MAX_ATTRS) {
        return aevk_fail(AEVK_ERR_ARG, "at most %d vertex attributes", AEVK_MAX_ATTRS);
    }
    VkVertexInputAttributeDescription* a = &l->attrs[l->attr_count++];
    a->location = (uint32_t)location;
    a->binding = (uint32_t)binding;
    a->format = (VkFormat)format;
    a->offset = (uint32_t)offset;
    return AEVK_OK;
}

AevkState* aevk_state_create(void) {
    aevk_clear_error();
    AevkState* s = (AevkState*)calloc(1, sizeof(*s));
    if (!s) aevk_fail(AEVK_ERR_OOM, "out of memory");
    return s;
}

void aevk_state_destroy(AevkState* s) { free(s); }

/* How the fragment's colour meets what the target holds: replaced (NONE),
 * blended by its alpha (ALPHA), blended with the colour already multiplied
 * by alpha (PREMULTIPLIED), or added (ADDITIVE). */
int aevk_state_blend(AevkState* s, int mode) {
    aevk_clear_error();
    if (!s) return aevk_fail(AEVK_ERR_ARG, "state is null");
    if (mode < AEVK_BLEND_NONE || mode > AEVK_BLEND_ADDITIVE) {
        return aevk_fail(AEVK_ERR_ARG, "blend mode %d is not BLEND_NONE..BLEND_ADDITIVE (0..3)", mode);
    }
    s->blend = mode;
    return AEVK_OK;
}

/* Which faces are dropped: none, the back ones or the front ones. A face is
 * front-facing when its corners run counter-clockwise on screen, in all
 * three modules. */
int aevk_state_cull(AevkState* s, int mode) {
    aevk_clear_error();
    if (!s) return aevk_fail(AEVK_ERR_ARG, "state is null");
    if (mode < AEVK_CULL_NONE || mode > AEVK_CULL_FRONT) {
        return aevk_fail(AEVK_ERR_ARG, "cull mode %d is not CULL_NONE..CULL_FRONT (0..2)", mode);
    }
    s->cull = mode;
    return AEVK_OK;
}

/* The depth test, `fragment op stored` with a COMPARE_* op, and whether a
 * fragment that passes writes its depth. Needs a target with depth. */
int aevk_state_depth(AevkState* s, int op, int write) {
    aevk_clear_error();
    if (!s) return aevk_fail(AEVK_ERR_ARG, "state is null");
    if (op < 1 || op >= AEVK_COMPARE_OPS) {
        return aevk_fail(AEVK_ERR_ARG, "compare op %d is not COMPARE_LESS..COMPARE_NEVER (1..8)", op);
    }
    s->depth_set = 1;
    s->depth_op = op;
    s->depth_write = write ? 1 : 0;
    return AEVK_OK;
}

/* The stencil test (#2399): `reference op stored`, with the stored value
 * and the reference both ANDed with `read_mask`, then `pass_op` where the
 * stencil and depth tests pass, `fail_op` where the stencil test fails and
 * `depth_fail_op` where only the depth test does, writing the bits in
 * `write_mask`. Needs a target made with DEPTH_STENCIL. */
int aevk_state_stencil(AevkState* s, int compare, int ref, int pass_op, int fail_op, int depth_fail_op,
                       int read_mask, int write_mask) {
    aevk_clear_error();
    if (!s) return aevk_fail(AEVK_ERR_ARG, "state is null");
    if (compare < 1 || compare >= AEVK_COMPARE_OPS) {
        return aevk_fail(AEVK_ERR_ARG, "compare op %d is not COMPARE_LESS..COMPARE_NEVER (1..8)", compare);
    }
    if (pass_op < 0 || pass_op > 7 || fail_op < 0 || fail_op > 7 || depth_fail_op < 0 || depth_fail_op > 7) {
        return aevk_fail(AEVK_ERR_ARG, "stencil ops are STENCIL_KEEP..STENCIL_DECREMENT_WRAP (0..7), not %d, %d, %d",
                         pass_op, fail_op, depth_fail_op);
    }
    if (ref < 0 || ref > 255 || read_mask < 0 || read_mask > 255 || write_mask < 0 || write_mask > 255) {
        return aevk_fail(AEVK_ERR_ARG, "the reference and masks are 0..255, not %d, %d, %d",
                         ref, read_mask, write_mask);
    }
    s->stencil_set = 1;
    s->stencil_op = compare;
    s->stencil_ref = ref;
    s->stencil_pass = pass_op;
    s->stencil_fail = fail_op;
    s->stencil_depth_fail = depth_fail_op;
    s->stencil_read = read_mask;
    s->stencil_write = write_mask;
    return AEVK_OK;
}

/* The channels a draw writes (#2411), COLOR_* bits; 0 writes none, which a
 * draw that only marks the stencil or the depth wants. */
int aevk_state_color_mask(AevkState* s, int mask) {
    aevk_clear_error();
    if (!s) return aevk_fail(AEVK_ERR_ARG, "state is null");
    if (mask < 0 || mask > 15) {
        return aevk_fail(AEVK_ERR_ARG, "a colour mask is COLOR_* bits, 0..15, not %d", mask);
    }
    s->color_mask_set = 1;
    s->color_mask = mask;
    return AEVK_OK;
}

/* What the vertices assemble into (#2398): triangle lists, a strip, line
 * lists, a line strip, or points. A point's size is the vertex shader's
 * gl_PointSize, which it must write. */
int aevk_state_topology(AevkState* s, int topology) {
    aevk_clear_error();
    if (!s) return aevk_fail(AEVK_ERR_ARG, "state is null");
    if (topology < AEVK_TOPOLOGY_TRIANGLES || topology > AEVK_TOPOLOGY_POINTS) {
        return aevk_fail(AEVK_ERR_ARG, "topology %d is not TOPOLOGY_TRIANGLES..TOPOLOGY_POINTS (0..4)", topology);
    }
    s->topology = topology;
    return AEVK_OK;
}

AevkBindings* aevk_bindings_create(void) {
    aevk_clear_error();
    AevkBindings* b = (AevkBindings*)calloc(1, sizeof(*b));
    if (!b) { aevk_fail(AEVK_ERR_OOM, "out of memory"); return NULL; }
    return b;
}

void aevk_bindings_destroy(AevkBindings* b) { free(b); }

static int aevk_bindings_add(AevkBindings* b, int binding, VkDescriptorType type) {
    if (!b) return aevk_fail(AEVK_ERR_ARG, "bindings is null");
    if (binding < 0 || binding >= AEVK_MAX_DESC) {
        return aevk_fail(AEVK_ERR_ARG, "binding must be 0..%d", AEVK_MAX_DESC - 1);
    }
    for (uint32_t i = 0; i < b->count; i++) {
        if (b->b[i].binding == (uint32_t)binding) {
            return aevk_fail(AEVK_ERR_ARG, "binding %d is already declared", binding);
        }
    }
    if (b->count >= AEVK_MAX_DESC) {
        return aevk_fail(AEVK_ERR_ARG, "at most %d bindings", AEVK_MAX_DESC);
    }
    VkDescriptorSetLayoutBinding* d = &b->b[b->count++];
    d->binding = (uint32_t)binding;
    d->descriptorType = type;
    d->descriptorCount = 1;
    /* Visible to both stages: which one reads it is the shader's business,
     * and a mismatch here is a validation error the caller cannot see. */
    d->stageFlags = VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT;
    return AEVK_OK;
}

int aevk_bindings_uniform(AevkBindings* b, int binding) {
    aevk_clear_error();
    return aevk_bindings_add(b, binding, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER);
}

int aevk_bindings_texture(AevkBindings* b, int binding) {
    aevk_clear_error();
    return aevk_bindings_add(b, binding, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER);
}

/* A uniform read as a `bytes` window of a caller's buffer, at an offset each
 * draw chooses (batch_set_offset): one buffer holds every draw's block, the
 * per-draw ring an engine fills once a frame (#2198). */
int aevk_bindings_uniform_dynamic(AevkBindings* b, int binding, int bytes) {
    aevk_clear_error();
    if (bytes <= 0) return aevk_fail(AEVK_ERR_ARG, "a dynamic uniform's window must be positive, got %d", bytes);
    int rc = aevk_bindings_add(b, binding, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC);
    if (rc == AEVK_OK) b->dyn_range[binding] = (uint32_t)bytes;
    return rc;
}

/* A texture a compute pass writes (#2388): `layout(binding = N, rgba8)
 * uniform image2D` (or image3D, with the texture's format). Compute passes
 * only. */
int aevk_bindings_storage_texture(AevkBindings* b, int binding) {
    aevk_clear_error();
    return aevk_bindings_add(b, binding, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE);
}

/* A storage buffer: `layout(std430, binding = N) buffer`. What a compute pass
 * reads and writes, and what a vertex shader pulls computed data from. */
int aevk_bindings_storage(AevkBindings* b, int binding) {
    aevk_clear_error();
    return aevk_bindings_add(b, binding, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER);
}

/* ------------------------------------------------------------------------ */
/* Textures                                                                  */
/* ------------------------------------------------------------------------ */

/* Runs one command buffer to completion on the device queue. Used by the
 * texture upload path, which has to transition layouts and copy before any
 * draw can sample the image. */
static int aevk_run_once(AevkDevice* d, VkCommandBuffer* out_cmd) {
    VkCommandBufferAllocateInfo ai = {0};
    ai.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
    ai.commandPool = d->pool;
    ai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    ai.commandBufferCount = 1;
    VkResult r = d->da.vkAllocateCommandBuffers(d->device, &ai, out_cmd);
    if (r != VK_SUCCESS) return aevk_fail(AEVK_ERR_OOM, "vkAllocateCommandBuffers failed (%d)", (int)r);

    VkCommandBufferBeginInfo bi = {0};
    bi.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
    bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    r = d->da.vkBeginCommandBuffer(*out_cmd, &bi);
    if (r != VK_SUCCESS) {
        d->da.vkFreeCommandBuffers(d->device, d->pool, 1, out_cmd);
        *out_cmd = VK_NULL_HANDLE;
        return aevk_fail(AEVK_ERR_OOM, "vkBeginCommandBuffer failed (%d)", (int)r);
    }
    return AEVK_OK;
}

static int aevk_submit_once(AevkDevice* d, VkCommandBuffer cmd) {
    VkResult r = d->da.vkEndCommandBuffer(cmd);
    if (r == VK_SUCCESS) {
        VkSubmitInfo si = {0};
        si.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
        si.commandBufferCount = 1;
        si.pCommandBuffers = &cmd;
        r = d->da.vkQueueSubmit(d->queue, 1, &si, VK_NULL_HANDLE);
        if (r == VK_SUCCESS) r = d->da.vkQueueWaitIdle(d->queue);
    }
    d->da.vkFreeCommandBuffers(d->device, d->pool, 1, &cmd);
    if (r != VK_SUCCESS) return aevk_fail(AEVK_ERR_OOM, "one-shot submit failed (%d)", (int)r);
    return AEVK_OK;
}

static void aevk_image_barrier_levels(AevkDevice* d, VkCommandBuffer cmd, VkImage img,
                                      uint32_t base_level, uint32_t level_count,
                                      VkImageLayout from, VkImageLayout to,
                                      VkAccessFlags src_access, VkAccessFlags dst_access,
                                      VkPipelineStageFlags src_stage,
                                      VkPipelineStageFlags dst_stage) {
    VkImageMemoryBarrier b = {0};
    b.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
    b.oldLayout = from;
    b.newLayout = to;
    b.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b.image = img;
    b.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    b.subresourceRange.baseMipLevel = base_level;
    b.subresourceRange.levelCount = level_count;
    /* Every layer: a cube's six faces and an array's layers move together. */
    b.subresourceRange.layerCount = VK_REMAINING_ARRAY_LAYERS;
    b.srcAccessMask = src_access;
    b.dstAccessMask = dst_access;
    d->da.vkCmdPipelineBarrier(cmd, src_stage, dst_stage, 0, 0, NULL, 0, NULL, 1, &b);
}

static void aevk_image_barrier(AevkDevice* d, VkCommandBuffer cmd, VkImage img,
                               VkImageLayout from, VkImageLayout to,
                               VkAccessFlags src_access, VkAccessFlags dst_access,
                               VkPipelineStageFlags src_stage,
                               VkPipelineStageFlags dst_stage) {
    VkImageMemoryBarrier b = {0};
    b.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
    b.oldLayout = from;
    b.newLayout = to;
    b.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b.image = img;
    b.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    b.subresourceRange.levelCount = 1;
    b.subresourceRange.layerCount = 1;
    b.srcAccessMask = src_access;
    b.dstAccessMask = dst_access;
    d->da.vkCmdPipelineBarrier(cmd, src_stage, dst_stage, 0, 0, NULL, 0, NULL, 1, &b);
}

/* How many mip levels a full chain needs: halving until 1x1. */
static uint32_t aevk_mip_levels_for(int width, int height) {
    uint32_t levels = 1;
    int w = width, h = height;
    while (w > 1 || h > 1) {
        w = (w > 1) ? w / 2 : 1;
        h = (h > 1) ? h / 2 : 1;
        levels++;
    }
    return levels;
}

AevkTexture* aevk_texture_create(AevkDevice* d, int width, int height) {
    return aevk_texture_create_ex(d, width, height, 0, 0, 0);
}

/* `mipmapped` builds a full mip chain, which needs the device to support
 * linear blitting of the format. `linear_filter` picks LINEAR over NEAREST for
 * magnification, minification and between mip levels. `repeat` picks REPEAT
 * over CLAMP_TO_EDGE for addressing. */
/* A 2D texture (`is_3d` 0, `depth` 1) or a 3D one of `depth` slices (#2198):
 * the clouds' tileable noise, a colour grading cube, a volume. */
static int aevk_format_bytes(VkFormat f) {
    switch (f) {
        case VK_FORMAT_R16G16B16A16_SFLOAT: return 8;
        case VK_FORMAT_R32G32B32A32_SFLOAT: return 16;
        default:                            return 4;
    }
}

/* Which family a block format is (#2402), each its own device feature. */
#define AEVK_BLOCK_BC   1
#define AEVK_BLOCK_ETC2 2
#define AEVK_BLOCK_ASTC 3

/* The formats a sampled texture can be in (#2397, #2402): bytes a texel, or
 * with *block set to its family, bytes a 4x4 block. 0 for any other
 * format. */
static int aevk_sampled_format(VkFormat f, int* block) {
    *block = 0;
    switch (f) {
        case VK_FORMAT_R8_UNORM:
        case VK_FORMAT_R8_SNORM:            return 1;
        case VK_FORMAT_R8G8_UNORM:
        case VK_FORMAT_R8G8_SNORM:          return 2;
        case VK_FORMAT_R8G8B8A8_UNORM:
        case VK_FORMAT_R8G8B8A8_SRGB:       return 4;
        case VK_FORMAT_R16G16B16A16_SFLOAT: return 8;
        case VK_FORMAT_R32G32B32A32_SFLOAT: return 16;
        case VK_FORMAT_BC1_RGBA_UNORM_BLOCK:
        case VK_FORMAT_BC1_RGBA_SRGB_BLOCK:
        case VK_FORMAT_BC4_UNORM_BLOCK:
        case VK_FORMAT_BC4_SNORM_BLOCK:     *block = AEVK_BLOCK_BC; return 8;
        case VK_FORMAT_BC3_UNORM_BLOCK:
        case VK_FORMAT_BC3_SRGB_BLOCK:
        case VK_FORMAT_BC5_UNORM_BLOCK:
        case VK_FORMAT_BC5_SNORM_BLOCK:
        case VK_FORMAT_BC6H_UFLOAT_BLOCK:
        case VK_FORMAT_BC6H_SFLOAT_BLOCK:
        case VK_FORMAT_BC7_UNORM_BLOCK:
        case VK_FORMAT_BC7_SRGB_BLOCK:      *block = AEVK_BLOCK_BC; return 16;
        case VK_FORMAT_ETC2_R8G8B8_UNORM_BLOCK:
        case VK_FORMAT_ETC2_R8G8B8_SRGB_BLOCK: *block = AEVK_BLOCK_ETC2; return 8;
        case VK_FORMAT_ETC2_R8G8B8A8_UNORM_BLOCK:
        case VK_FORMAT_ETC2_R8G8B8A8_SRGB_BLOCK: *block = AEVK_BLOCK_ETC2; return 16;
        case VK_FORMAT_ASTC_4x4_UNORM_BLOCK:
        case VK_FORMAT_ASTC_4x4_SRGB_BLOCK: *block = AEVK_BLOCK_ASTC; return 16;
        default:                            return 0;
    }
}

/* Bytes of one layer of `level` of a texture: texels, or 4x4 blocks
 * rounded up at the edges. */
static size_t aevk_level_bytes(const AevkTexture* tex, uint32_t level) {
    size_t w = (size_t)tex->width >> level, h = (size_t)tex->height >> level;
    if (w < 1) w = 1;
    if (h < 1) h = 1;
    if (tex->block) return ((w + 3) / 4) * ((h + 3) / 4) * (size_t)tex->bpp;
    return w * h * (size_t)tex->depth * (size_t)tex->bpp;
}

/* 1 when the device samples `format` (#2397), filtering it linearly too
 * when `linear`. */
static int aevk_format_samples(AevkDevice* d, VkFormat format, int linear) {
    int block = 0;
    if (!aevk_sampled_format(format, &block)) return 0;
    if ((block == AEVK_BLOCK_BC && !d->bc) || (block == AEVK_BLOCK_ETC2 && !d->etc2) ||
        (block == AEVK_BLOCK_ASTC && !d->astc)) {
        return 0;
    }
    VkFormatProperties fp;
    d->ia.vkGetPhysicalDeviceFormatProperties(d->phys, format, &fp);
    VkFormatFeatureFlags need = VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT |
                                (linear ? VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT : 0);
    return (fp.optimalTilingFeatures & need) == need;
}

int aevk_texture_format_supported(AevkDevice* d, int format) {
    return d ? aevk_format_samples(d, (VkFormat)format, 0) : 0;
}

/* A texture of `kind` (AEVK_TEX_*): `depth` slices for a 3D one, `layers`
 * for an array (6 for a cube), in `format`, sampled or, with `storage`, also
 * written by compute passes. */
static AevkTexture* aevk_texture_make_kind(AevkDevice* d, int width, int height, int depth, int layers,
                                           int kind, int mipmapped, int linear_filter, int repeat,
                                           VkFormat format, int storage, int aniso) {
    aevk_clear_error();
    if (!d) { aevk_fail(AEVK_ERR_ARG, "device is null"); return NULL; }
    int is_3d = kind == AEVK_TEX_3D;
    if (width <= 0 || height <= 0 || depth <= 0 || layers <= 0) {
        aevk_fail(AEVK_ERR_ARG, "texture size %dx%dx%d with %d layers is not positive",
                  width, height, depth, layers);
        return NULL;
    }
    uint32_t limit = is_3d ? d->max_dim_3d : kind == AEVK_TEX_CUBE ? d->max_dim_cube : d->max_dim;
    if ((uint32_t)width > limit || (uint32_t)height > limit || (uint32_t)depth > limit) {
        aevk_fail(AEVK_ERR_UNSUPPORTED, "texture %dx%dx%d exceeds the device limit of %u",
                  width, height, depth, limit);
        return NULL;
    }
    if ((uint32_t)layers > d->max_layers) {
        aevk_fail(AEVK_ERR_UNSUPPORTED, "%d layers exceeds the device limit of %u", layers, d->max_layers);
        return NULL;
    }
    if (storage) {
        VkFormatProperties sfp;
        d->ia.vkGetPhysicalDeviceFormatProperties(d->phys, format, &sfp);
        if (!(sfp.optimalTilingFeatures & VK_FORMAT_FEATURE_STORAGE_IMAGE_BIT)) {
            aevk_fail(AEVK_ERR_UNSUPPORTED, "the device cannot write format %d from a compute pass",
                      (int)format);
            return NULL;
        }
    }

    int block = 0;
    int texel_bytes = aevk_sampled_format(format, &block);
    if (!storage) {
        if (!texel_bytes) {
            aevk_fail(AEVK_ERR_ARG, "format %d is not a texture format", (int)format);
            return NULL;
        }
        if (block && (kind == AEVK_TEX_3D)) {
            aevk_fail(AEVK_ERR_UNSUPPORTED, "a 3D texture cannot be block compressed");
            return NULL;
        }
        /* Direct3D 12 requires it, so every module does. */
        if (block && (width % 4 != 0 || height % 4 != 0)) {
            aevk_fail(AEVK_ERR_ARG, "a block-compressed texture is whole 4x4 blocks, not %dx%d", width, height);
            return NULL;
        }
        if (!aevk_format_samples(d, format, linear_filter)) {
            aevk_fail(AEVK_ERR_UNSUPPORTED, "the device cannot sample format %d%s", (int)format,
                      linear_filter ? " with linear filtering" : "");
            return NULL;
        }
    }

    uint32_t levels = 1;
    if (mipmapped) {
        /* An uncompressed chain is generated on upload by a chain of blits,
         * and vkCmdBlitImage needs BLIT_SRC, BLIT_DST and, for VK_FILTER_LINEAR,
         * SAMPLED_IMAGE_FILTER_LINEAR on the format itself. A block format's
         * levels cannot be filtered on upload: the caller uploads each one
         * with texture_upload_level (#2397). */
        if (!block) {
            VkFormatProperties fp;
            d->ia.vkGetPhysicalDeviceFormatProperties(d->phys, format, &fp);
            const VkFormatFeatureFlags need = VK_FORMAT_FEATURE_BLIT_SRC_BIT |
                                              VK_FORMAT_FEATURE_BLIT_DST_BIT |
                                              VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT;
            if ((fp.optimalTilingFeatures & need) != need) {
                aevk_fail(AEVK_ERR_UNSUPPORTED,
                          "the device cannot linear-blit format %d, so it cannot build its mipmaps; "
                          "upload each level with texture_upload_level", (int)format);
                return NULL;
            }
        }
        levels = aevk_mip_levels_for(width, height);
    }

    AevkTexture* tex = (AevkTexture*)calloc(1, sizeof(*tex));
    if (!tex) { aevk_fail(AEVK_ERR_OOM, "out of memory"); return NULL; }
    tex->dev = d;
    tex->width = width;
    tex->height = height;
    tex->depth = depth;
    tex->layers = layers;
    tex->kind = kind;
    tex->format = format;
    tex->bpp = storage ? aevk_format_bytes(format) : texel_bytes;
    tex->block = block;
    tex->storage = storage;
    tex->mip_levels = levels;

    VkImageCreateInfo ii = {0};
    ii.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
    ii.flags = kind == AEVK_TEX_CUBE ? VK_IMAGE_CREATE_CUBE_COMPATIBLE_BIT : 0;
    ii.imageType = is_3d ? VK_IMAGE_TYPE_3D : VK_IMAGE_TYPE_2D;
    ii.format = format;
    ii.extent.width = (uint32_t)width;
    ii.extent.height = (uint32_t)height;
    ii.extent.depth = (uint32_t)depth;
    ii.mipLevels = levels;
    ii.arrayLayers = (uint32_t)layers;
    ii.samples = VK_SAMPLE_COUNT_1_BIT;
    ii.tiling = VK_IMAGE_TILING_OPTIMAL;
    /* TRANSFER_SRC as well as DST: building the chain blits level N-1 into
     * level N, so the image reads from itself. */
    ii.usage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT |
               VK_IMAGE_USAGE_SAMPLED_BIT | (storage ? VK_IMAGE_USAGE_STORAGE_BIT : 0);
    ii.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    ii.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    VkResult r = aevk_create_image(d, &ii, &tex->image);
    if (r != VK_SUCCESS) { aevk_fail(AEVK_ERR_OOM, "vkCreateImage failed (%d)", (int)r); goto fail; }

    VkMemoryRequirements req;
    d->da.vkGetImageMemoryRequirements(d->device, tex->image, &req);
    uint32_t type = 0;
    if (aevk_find_memory(d, req.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, &type) != AEVK_OK) {
        aevk_fail(AEVK_ERR_UNSUPPORTED, "no device-local memory for the texture");
        goto fail;
    }
    VkMemoryAllocateInfo mi = {0};
    mi.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
    mi.allocationSize = req.size;
    mi.memoryTypeIndex = type;
    r = d->da.vkAllocateMemory(d->device, &mi, NULL, &tex->mem);
    if (r != VK_SUCCESS) { aevk_fail(AEVK_ERR_OOM, "vkAllocateMemory failed (%d)", (int)r); goto fail; }
    r = d->da.vkBindImageMemory(d->device, tex->image, tex->mem, 0);
    if (r != VK_SUCCESS) { aevk_fail(AEVK_ERR_OOM, "vkBindImageMemory failed (%d)", (int)r); goto fail; }

    VkImageViewCreateInfo vi = {0};
    vi.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
    vi.image = tex->image;
    vi.viewType = is_3d ? VK_IMAGE_VIEW_TYPE_3D
                : kind == AEVK_TEX_CUBE ? VK_IMAGE_VIEW_TYPE_CUBE
                : kind == AEVK_TEX_ARRAY ? VK_IMAGE_VIEW_TYPE_2D_ARRAY : VK_IMAGE_VIEW_TYPE_2D;
    vi.format = format;
    vi.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    vi.subresourceRange.levelCount = levels;
    vi.subresourceRange.layerCount = (uint32_t)layers;
    r = d->da.vkCreateImageView(d->device, &vi, NULL, &tex->view);
    if (r != VK_SUCCESS) { aevk_fail(AEVK_ERR_OOM, "vkCreateImageView failed (%d)", (int)r); goto fail; }

    VkSamplerCreateInfo si = {0};
    si.sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO;
    VkFilter filter = linear_filter ? VK_FILTER_LINEAR : VK_FILTER_NEAREST;
    VkSamplerAddressMode mode = repeat ? VK_SAMPLER_ADDRESS_MODE_REPEAT
                                       : VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    si.magFilter = filter;
    si.minFilter = filter;
    si.mipmapMode = linear_filter ? VK_SAMPLER_MIPMAP_MODE_LINEAR
                                  : VK_SAMPLER_MIPMAP_MODE_NEAREST;
    si.addressModeU = mode;
    si.addressModeV = mode;
    si.addressModeW = mode;
    si.maxLod = (float)levels;
    si.borderColor = VK_BORDER_COLOR_FLOAT_OPAQUE_BLACK;
    /* Anisotropy as asked, up to the device's limit (#2397). */
    tex->aniso = 1.0f;
    if (aniso > 1 && d->max_aniso > 1.0f) {
        tex->aniso = (float)aniso < d->max_aniso ? (float)aniso : d->max_aniso;
        si.anisotropyEnable = VK_TRUE;
        si.maxAnisotropy = tex->aniso;
    }
    r = d->da.vkCreateSampler(d->device, &si, NULL, &tex->sampler);
    if (r != VK_SUCCESS) { aevk_fail(AEVK_ERR_OOM, "vkCreateSampler failed (%d)", (int)r); goto fail; }
    if (storage) {
        /* Zeroed and laid out once, so a draw that samples it before any
         * compute pass has written reads zeros rather than nothing defined. */
        AEVK_MUTEX_LOCK(&d->lock);
        VkCommandBuffer cmd = VK_NULL_HANDLE;
        int src = aevk_run_once(d, &cmd);
        if (src == AEVK_OK) {
            aevk_image_barrier_levels(d, cmd, tex->image, 0, levels, VK_IMAGE_LAYOUT_UNDEFINED,
                                      VK_IMAGE_LAYOUT_GENERAL, 0, VK_ACCESS_TRANSFER_WRITE_BIT,
                                      VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
            VkClearColorValue zero;
            memset(&zero, 0, sizeof(zero));
            VkImageSubresourceRange all = {0};
            all.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
            all.levelCount = levels;
            all.layerCount = (uint32_t)layers;
            d->da.vkCmdClearColorImage(cmd, tex->image, VK_IMAGE_LAYOUT_GENERAL, &zero, 1, &all);
            aevk_image_barrier_levels(d, cmd, tex->image, 0, levels, VK_IMAGE_LAYOUT_GENERAL,
                                      VK_IMAGE_LAYOUT_GENERAL, VK_ACCESS_TRANSFER_WRITE_BIT,
                                      VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT,
                                      VK_PIPELINE_STAGE_TRANSFER_BIT,
                                      VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT |
                                      VK_PIPELINE_STAGE_VERTEX_SHADER_BIT |
                                      VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT);
            src = aevk_submit_once(d, cmd);
        }
        AEVK_MUTEX_UNLOCK(&d->lock);
        if (src != AEVK_OK) goto fail;
        tex->uploaded = 1;
        tex->levels_mask = (levels >= 32) ? ~0u : ((1u << levels) - 1u);
    }

    return tex;
fail:
    aevk_texture_destroy(tex);
    return NULL;
}

static AevkTexture* aevk_texture_make(AevkDevice* d, int width, int height, int depth,
                                      int is_3d, int mipmapped, int linear_filter, int repeat) {
    return aevk_texture_make_kind(d, width, height, depth, 1, is_3d ? AEVK_TEX_3D : AEVK_TEX_2D,
                                  mipmapped, linear_filter, repeat, VK_FORMAT_R8G8B8A8_UNORM, 0, 1);
}

AevkTexture* aevk_texture_create_ex(AevkDevice* d, int width, int height,
                                    int mipmapped, int linear_filter, int repeat) {
    return aevk_texture_make(d, width, height, 1, 0, mipmapped, linear_filter, repeat);
}

/* A cube map (#2387): six square faces of RGBA, uploaded +X, -X, +Y, -Y,
 * +Z, -Z, read through a samplerCube, which picks the face and the texel
 * from a direction the same way in all three APIs. */
AevkTexture* aevk_texture_create_cube(AevkDevice* d, int size, int mipmapped, int linear_filter) {
    return aevk_texture_make_kind(d, size, size, 1, 6, AEVK_TEX_CUBE, mipmapped, linear_filter, 0,
                                  VK_FORMAT_R8G8B8A8_UNORM, 0, 1);
}

/* A cube map in any sampled format (#2402): a BC6H or RGBA16F sky, an sRGB
 * probe. Each face uploads as texture_upload_level lays layers out. */
AevkTexture* aevk_texture_create_cube_format(AevkDevice* d, int size, int format, int mipmapped,
                                             int linear_filter) {
    return aevk_texture_make_kind(d, size, size, 1, 6, AEVK_TEX_CUBE, mipmapped, linear_filter, 0,
                                  (VkFormat)format, 0, 1);
}

/* A 2D array (#2387): `layers` RGBA images of one size, uploaded one after
 * another and read through a sampler2DArray with the layer as the third
 * coordinate. */
AevkTexture* aevk_texture_create_array(AevkDevice* d, int width, int height, int layers,
                                       int mipmapped, int linear_filter, int repeat) {
    return aevk_texture_make_kind(d, width, height, 1, layers, AEVK_TEX_ARRAY, mipmapped, linear_filter,
                                  repeat, VK_FORMAT_R8G8B8A8_UNORM, 0, 1);
}

/* A 2D array in any sampled format (#2402): terrain layers in BC7, a
 * texture atlas in sRGB. */
AevkTexture* aevk_texture_create_array_format(AevkDevice* d, int width, int height, int layers, int format,
                                              int mipmapped, int linear_filter, int repeat) {
    return aevk_texture_make_kind(d, width, height, 1, layers, AEVK_TEX_ARRAY, mipmapped, linear_filter,
                                  repeat, (VkFormat)format, 0, 1);
}

/* A texture compute passes write (#2388): 2D, or 3D with `depth` above 1,
 * in RGBA8, RGBA16F or RGBA32F (a FORMAT_* value). Draws sample it by nearest
 * texel. It starts zeroed. */
AevkTexture* aevk_texture_create_storage(AevkDevice* d, int width, int height, int depth, int format) {
    if (format != VK_FORMAT_R8G8B8A8_UNORM && format != VK_FORMAT_R16G16B16A16_SFLOAT &&
        format != VK_FORMAT_R32G32B32A32_SFLOAT) {
        aevk_fail(AEVK_ERR_ARG, "a storage texture is FORMAT_R8G8B8A8_UNORM, FORMAT_R16G16B16A16_SFLOAT "
                  "or FORMAT_R32G32B32A32_SFLOAT, not %d", format);
        return NULL;
    }
    return aevk_texture_make_kind(d, width, height, depth, 1, depth > 1 ? AEVK_TEX_3D : AEVK_TEX_2D, 0, 0, 0,
                                  (VkFormat)format, 1, 1);
}

int aevk_texture_layers(const AevkTexture* tex) { return tex ? tex->layers : 0; }

/* A 2D texture in any sampled format (#2397), with anisotropic filtering of
 * up to `anisotropy` samples (1 for none). A block format's mip chain is the
 * caller's, level by level with texture_upload_level. */
AevkTexture* aevk_texture_create_format(AevkDevice* d, int width, int height, int format, int mipmapped,
                                        int linear_filter, int repeat, int anisotropy) {
    if (anisotropy < 1) {
        aevk_clear_error();
        aevk_fail(AEVK_ERR_ARG, "anisotropy is at least 1, not %d", anisotropy);
        return NULL;
    }
    return aevk_texture_make_kind(d, width, height, 1, 1, AEVK_TEX_2D, mipmapped, linear_filter, repeat,
                                  (VkFormat)format, 0, anisotropy);
}

int aevk_texture_anisotropy(const AevkTexture* tex) { return tex ? (int)tex->aniso : 0; }

/* A 3D texture: `depth` slices of width x height RGBA, sampled with a
 * sampler3D. No mip chain; upload is width*height*depth*4 bytes, slice by
 * slice. */
AevkTexture* aevk_texture_create_3d(AevkDevice* d, int width, int height, int depth,
                                    int linear_filter, int repeat) {
    return aevk_texture_make(d, width, height, depth, 1, 0, linear_filter, repeat);
}

int aevk_texture_depth(const AevkTexture* tex) { return tex ? tex->depth : 0; }

int aevk_texture_mip_levels(const AevkTexture* tex) {
    return tex ? (int)tex->mip_levels : 0;
}

void aevk_texture_destroy(AevkTexture* tex) {
    if (!tex) return;
    AevkDevice* d = tex->dev;
    if (d) {
        if (tex->sampler) d->da.vkDestroySampler(d->device, tex->sampler, NULL);
        if (tex->view)    d->da.vkDestroyImageView(d->device, tex->view, NULL);
        if (tex->image)   d->da.vkDestroyImage(d->device, tex->image, NULL);
        if (tex->mem)     d->da.vkFreeMemory(d->device, tex->mem, NULL);
    }
    free(tex);
}

int aevk_texture_upload_level(AevkTexture* tex, int level, const void* data, size_t len);

int aevk_texture_upload(AevkTexture* tex, const void* rgba, size_t len) {
    aevk_clear_error();
    if (!tex || !rgba) return aevk_fail(AEVK_ERR_ARG, "texture or pixel data is null");
    /* A block format's levels are each the caller's (#2397). */
    if (tex->block) return aevk_texture_upload_level(tex, 0, rgba, len);
    size_t need = aevk_level_bytes(tex, 0) * (size_t)tex->layers;
    if (len < need) {
        return aevk_fail(AEVK_ERR_ARG, "need %zu bytes for %dx%dx%d with %d layers, got %zu",
                         need, tex->width, tex->height, tex->depth, tex->layers, len);
    }
    VkImageLayout rest = tex->storage ? VK_IMAGE_LAYOUT_GENERAL : VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    AevkDevice* d = tex->dev;

    VkBuffer staging = VK_NULL_HANDLE;
    VkDeviceMemory staging_mem = VK_NULL_HANDLE;
    int rc = aevk_make_buffer(d, (VkDeviceSize)need, VK_BUFFER_USAGE_TRANSFER_SRC_BIT,
                              VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT |
                              VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
                              &staging, &staging_mem);
    if (rc != AEVK_OK) return rc;

    void* map = NULL;
    VkResult r = d->da.vkMapMemory(d->device, staging_mem, 0, (VkDeviceSize)need, 0, &map);
    if (r != VK_SUCCESS) {
        d->da.vkDestroyBuffer(d->device, staging, NULL);
        d->da.vkFreeMemory(d->device, staging_mem, NULL);
        return aevk_fail(AEVK_ERR_OOM, "vkMapMemory failed (%d)", (int)r);
    }
    memcpy(map, rgba, need);
    d->da.vkUnmapMemory(d->device, staging_mem);

    /* run_once allocates from the device pool and submit_once uses the
     * device queue, so both are inside the lock rather than taking it
     * themselves: texture_upload composes them and a self-taking helper
     * would deadlock. */
    AEVK_MUTEX_LOCK(&d->lock);
    VkCommandBuffer cmd = VK_NULL_HANDLE;
    rc = aevk_run_once(d, &cmd);
    if (rc == AEVK_OK) {
        /* A storage texture may be in use by an earlier dispatch or draw;
         * the barrier waits for those and keeps nothing it held. */
        aevk_image_barrier_levels(d, cmd, tex->image, 0, tex->mip_levels,
                                  VK_IMAGE_LAYOUT_UNDEFINED,
                                  VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                                  0, VK_ACCESS_TRANSFER_WRITE_BIT,
                                  tex->storage ? VK_PIPELINE_STAGE_ALL_COMMANDS_BIT
                                               : VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
                                  VK_PIPELINE_STAGE_TRANSFER_BIT);

        VkBufferImageCopy copy = {0};
        copy.imageSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
        copy.imageSubresource.layerCount = (uint32_t)tex->layers;
        copy.imageExtent.width = (uint32_t)tex->width;
        copy.imageExtent.height = (uint32_t)tex->height;
        copy.imageExtent.depth = (uint32_t)tex->depth;
        d->da.vkCmdCopyBufferToImage(cmd, staging, tex->image,
                                     VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &copy);

        if (tex->mip_levels > 1) {
            /* Each level is blitted from the one above, so level N-1 has to be
             * readable before level N is written. Walking the chain one level
             * at a time is what keeps that ordering explicit. */
            int mw = tex->width, mh = tex->height;
            for (uint32_t level = 1; level < tex->mip_levels; level++) {
                aevk_image_barrier_levels(d, cmd, tex->image, level - 1, 1,
                                          VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                                          VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                                          VK_ACCESS_TRANSFER_WRITE_BIT,
                                          VK_ACCESS_TRANSFER_READ_BIT,
                                          VK_PIPELINE_STAGE_TRANSFER_BIT,
                                          VK_PIPELINE_STAGE_TRANSFER_BIT);

                int nw = (mw > 1) ? mw / 2 : 1;
                int nh = (mh > 1) ? mh / 2 : 1;
                VkImageBlit blit = {0};
                blit.srcSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
                blit.srcSubresource.mipLevel = level - 1;
                blit.srcSubresource.layerCount = (uint32_t)tex->layers;
                blit.srcOffsets[1].x = mw;
                blit.srcOffsets[1].y = mh;
                blit.srcOffsets[1].z = 1;
                blit.dstSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
                blit.dstSubresource.mipLevel = level;
                blit.dstSubresource.layerCount = (uint32_t)tex->layers;
                blit.dstOffsets[1].x = nw;
                blit.dstOffsets[1].y = nh;
                blit.dstOffsets[1].z = 1;
                d->da.vkCmdBlitImage(cmd,
                                     tex->image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                                     tex->image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                                     1, &blit, VK_FILTER_LINEAR);

                aevk_image_barrier_levels(d, cmd, tex->image, level - 1, 1,
                                          VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                                          VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                                          VK_ACCESS_TRANSFER_READ_BIT,
                                          VK_ACCESS_SHADER_READ_BIT,
                                          VK_PIPELINE_STAGE_TRANSFER_BIT,
                                          VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT);
                mw = nw;
                mh = nh;
            }
            /* The last level was never blitted from, so it is still DST. */
            aevk_image_barrier_levels(d, cmd, tex->image, tex->mip_levels - 1, 1,
                                      VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                                      VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                                      VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT,
                                      VK_PIPELINE_STAGE_TRANSFER_BIT,
                                      VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT);
        } else {
            aevk_image_barrier_levels(d, cmd, tex->image, 0, 1,
                                      VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, rest,
                                      VK_ACCESS_TRANSFER_WRITE_BIT,
                                      VK_ACCESS_SHADER_READ_BIT |
                                      (tex->storage ? VK_ACCESS_SHADER_WRITE_BIT : 0),
                                      VK_PIPELINE_STAGE_TRANSFER_BIT,
                                      VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT |
                                      (tex->storage ? VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT : 0));
        }
        rc = aevk_submit_once(d, cmd);
    }
    AEVK_MUTEX_UNLOCK(&d->lock);

    d->da.vkDestroyBuffer(d->device, staging, NULL);
    d->da.vkFreeMemory(d->device, staging_mem, NULL);
    if (rc == AEVK_OK) {
        tex->uploaded = 1;
        tex->levels_mask = (tex->mip_levels >= 32) ? ~0u : ((1u << tex->mip_levels) - 1u);
    }
    return rc;
}

/* One level of every layer, as given: a block format's chain, or a chain
 * made off the GPU (#2397). Only that level's layout moves, so levels
 * already uploaded keep their pixels; the texture can be bound once every
 * level has some. */
int aevk_texture_upload_level(AevkTexture* tex, int level, const void* data, size_t len) {
    aevk_clear_error();
    if (!tex || !data) return aevk_fail(AEVK_ERR_ARG, "texture or pixel data is null");
    if (level < 0 || (uint32_t)level >= tex->mip_levels) {
        return aevk_fail(AEVK_ERR_ARG, "the texture has levels 0..%u, not %d", tex->mip_levels - 1, level);
    }
    if (tex->storage) return aevk_fail(AEVK_ERR_ARG, "a storage texture is uploaded whole");
    size_t layer = aevk_level_bytes(tex, (uint32_t)level);
    size_t need = layer * (size_t)tex->layers;
    if (len < need) {
        return aevk_fail(AEVK_ERR_ARG, "level %d needs %zu bytes, got %zu", level, need, len);
    }
    AevkDevice* d = tex->dev;
    VkBuffer staging = VK_NULL_HANDLE;
    VkDeviceMemory staging_mem = VK_NULL_HANDLE;
    int rc = aevk_make_buffer(d, (VkDeviceSize)need, VK_BUFFER_USAGE_TRANSFER_SRC_BIT,
                              VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
                              &staging, &staging_mem);
    if (rc != AEVK_OK) return rc;
    void* map = NULL;
    VkResult r = d->da.vkMapMemory(d->device, staging_mem, 0, (VkDeviceSize)need, 0, &map);
    if (r != VK_SUCCESS) {
        d->da.vkDestroyBuffer(d->device, staging, NULL);
        d->da.vkFreeMemory(d->device, staging_mem, NULL);
        return aevk_fail(AEVK_ERR_OOM, "vkMapMemory failed (%d)", (int)r);
    }
    memcpy(map, data, need);
    d->da.vkUnmapMemory(d->device, staging_mem);

    uint32_t bit = 1u << (uint32_t)level;
    VkImageLayout from = (tex->levels_mask & bit) ? VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL
                                                  : VK_IMAGE_LAYOUT_UNDEFINED;
    AEVK_MUTEX_LOCK(&d->lock);
    VkCommandBuffer cmd = VK_NULL_HANDLE;
    rc = aevk_run_once(d, &cmd);
    if (rc == AEVK_OK) {
        aevk_image_barrier_levels(d, cmd, tex->image, (uint32_t)level, 1, from,
                                  VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                                  (tex->levels_mask & bit) ? VK_ACCESS_SHADER_READ_BIT : 0,
                                  VK_ACCESS_TRANSFER_WRITE_BIT,
                                  (tex->levels_mask & bit) ? VK_PIPELINE_STAGE_ALL_COMMANDS_BIT
                                                           : VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
                                  VK_PIPELINE_STAGE_TRANSFER_BIT);
        VkBufferImageCopy copy = {0};
        copy.imageSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
        copy.imageSubresource.mipLevel = (uint32_t)level;
        copy.imageSubresource.layerCount = (uint32_t)tex->layers;
        uint32_t lw = (uint32_t)tex->width >> level, lh = (uint32_t)tex->height >> level;
        copy.imageExtent.width = lw ? lw : 1;
        copy.imageExtent.height = lh ? lh : 1;
        copy.imageExtent.depth = (uint32_t)tex->depth;
        d->da.vkCmdCopyBufferToImage(cmd, staging, tex->image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &copy);
        aevk_image_barrier_levels(d, cmd, tex->image, (uint32_t)level, 1,
                                  VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                                  VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                                  VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT,
                                  VK_PIPELINE_STAGE_TRANSFER_BIT,
                                  VK_PIPELINE_STAGE_VERTEX_SHADER_BIT | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT |
                                  VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT);
        rc = aevk_submit_once(d, cmd);
    }
    AEVK_MUTEX_UNLOCK(&d->lock);
    d->da.vkDestroyBuffer(d->device, staging, NULL);
    d->da.vkFreeMemory(d->device, staging_mem, NULL);
    if (rc == AEVK_OK) {
        tex->levels_mask |= bit;
        uint32_t all = (tex->mip_levels >= 32) ? ~0u : ((1u << tex->mip_levels) - 1u);
        tex->uploaded = tex->levels_mask == all;
    }
    return rc;
}

/* Adds a pool. Called when the newest one is full, or for the first set. */
static int aevk_pipeline_add_pool(AevkPipeline* p) {
    AevkDevice* d = p->dev;
    if (p->pool_count >= AEVK_MAX_POOLS) {
        return aevk_fail(AEVK_ERR_OOM, "at most %d descriptor pools per pipeline (%d materials)",
                         AEVK_MAX_POOLS, AEVK_MAX_POOLS * AEVK_SETS_PER_POOL);
    }
    VkDescriptorPoolCreateInfo dpi = {0};
    dpi.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO;
    dpi.maxSets = AEVK_SETS_PER_POOL;
    dpi.poolSizeCount = p->pool_size_count;
    dpi.pPoolSizes = p->pool_sizes;
    VkResult r = d->da.vkCreateDescriptorPool(d->device, &dpi, NULL, &p->pools[p->pool_count]);
    if (r != VK_SUCCESS) {
        return aevk_fail(AEVK_ERR_OOM, "vkCreateDescriptorPool failed (%d)", (int)r);
    }
    p->pool_count++;
    p->sets_in_pool = 0;
    return AEVK_OK;
}

AevkMaterial* aevk_material_create(AevkPipeline* p) {
    aevk_clear_error();
    if (!p) { aevk_fail(AEVK_ERR_ARG, "pipeline is null"); return NULL; }
    if (!p->set_layout) {
        aevk_fail(AEVK_ERR_ARG,
                  "pipeline was created without bindings, so it has no materials");
        return NULL;
    }
    AevkDevice* d = p->dev;

    if (p->pool_count == 0 || p->sets_in_pool >= AEVK_SETS_PER_POOL) {
        if (aevk_pipeline_add_pool(p) != AEVK_OK) return NULL;
    }

    AevkMaterial* m = (AevkMaterial*)calloc(1, sizeof(*m));
    if (!m) { aevk_fail(AEVK_ERR_OOM, "out of memory"); return NULL; }
    m->pipe = p;
    AEVK_MUTEX_LOCK(&d->lock);
    m->serial = ++d->serial;
    AEVK_MUTEX_UNLOCK(&d->lock);

    VkDescriptorSetAllocateInfo dsi = {0};
    dsi.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO;
    dsi.descriptorPool = p->pools[p->pool_count - 1];
    dsi.descriptorSetCount = 1;
    dsi.pSetLayouts = &p->set_layout;
    VkResult r = d->da.vkAllocateDescriptorSets(d->device, &dsi, &m->set);

    /* A driver may report the pool full before maxSets is reached, since
     * descriptor counts can run out first. Take that as "add a pool" rather
     * than as failure. */
    if (r == VK_ERROR_OUT_OF_POOL_MEMORY || r == VK_ERROR_FRAGMENTED_POOL) {
        if (aevk_pipeline_add_pool(p) != AEVK_OK) { free(m); return NULL; }
        dsi.descriptorPool = p->pools[p->pool_count - 1];
        r = d->da.vkAllocateDescriptorSets(d->device, &dsi, &m->set);
    }
    if (r != VK_SUCCESS) {
        aevk_fail(AEVK_ERR_OOM, "vkAllocateDescriptorSets failed (%d)", (int)r);
        free(m);
        return NULL;
    }
    p->sets_in_pool++;
    return m;
}

/* The set itself is owned by its pool and goes when the pipeline does; what
 * this reclaims is the uniform buffers written into it. Destroy materials
 * before the pipeline that made them. */
void aevk_material_destroy(AevkMaterial* m) {
    if (!m) return;
    AevkPipeline* p = m->pipe;
    if (p && p->dev && p->dev->device) {
        AevkDevice* d = p->dev;
        for (int i = 0; i < AEVK_MAX_DESC; i++) {
            if (m->ub[i].ptr) d->da.vkUnmapMemory(d->device, m->ub[i].mem);
            if (m->ub[i].buf) d->da.vkDestroyBuffer(d->device, m->ub[i].buf, NULL);
            if (m->ub[i].mem) d->da.vkFreeMemory(d->device, m->ub[i].mem, NULL);
        }
    }
    free(m);
}

AevkPipeline* aevk_pipeline_create(AevkDevice* d, AevkTarget* t,
                                   const void* vert_spv, size_t vert_len,
                                   const void* frag_spv, size_t frag_len) {
    return aevk_pipeline_create_ex(d, t, vert_spv, vert_len, frag_spv, frag_len,
                                   NULL, 0, NULL);
}

AevkPipeline* aevk_pipeline_create_ex(AevkDevice* d, AevkTarget* t,
                                      const void* vert_spv, size_t vert_len,
                                      const void* frag_spv, size_t frag_len,
                                      const AevkLayout* layout,
                                      int push_bytes,
                                      const AevkBindings* bindings) {
    return aevk_pipeline_create_state(d, t, vert_spv, vert_len, frag_spv, frag_len, layout,
                                      push_bytes, bindings, NULL);
}

AevkPipeline* aevk_pipeline_create_state(AevkDevice* d, AevkTarget* t,
                                         const void* vert_spv, size_t vert_len,
                                         const void* frag_spv, size_t frag_len,
                                         const AevkLayout* layout,
                                         int push_bytes,
                                         const AevkBindings* bindings,
                                         const AevkState* state) {
    aevk_clear_error();
    if (!d || !t) { aevk_fail(AEVK_ERR_ARG, "device or target is null"); return NULL; }
    AevkState none;
    memset(&none, 0, sizeof(none));
    const AevkState* st = state ? state : &none;
    if (st->depth_set && !t->has_depth) {
        aevk_fail(AEVK_ERR_ARG, "the state sets a depth test, but the target was created without depth");
        return NULL;
    }
    if (st->stencil_set && !t->has_stencil) {
        aevk_fail(AEVK_ERR_ARG, "the state sets a stencil test, but the target was created without a stencil "
                  "(DEPTH_STENCIL)");
        return NULL;
    }
    if (st->blend != AEVK_BLEND_NONE) {
        /* Blending a format is a feature the device reports per format;
         * a float target in particular may render without blending. Every
         * attachment blends, so every one is asked. */
        for (int c = 0; c <= t->extra; c++) {
            VkFormat cf = c == 0 ? t->color_format : t->xformat[c - 1];
            VkFormatProperties bfp;
            d->ia.vkGetPhysicalDeviceFormatProperties(d->phys, cf, &bfp);
            if (!(bfp.optimalTilingFeatures & VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BLEND_BIT)) {
                aevk_fail(AEVK_ERR_UNSUPPORTED, "the device cannot blend attachment %d's format %d",
                          c, (int)cf);
                return NULL;
            }
        }
    }
    if (!vert_spv || !frag_spv) { aevk_fail(AEVK_ERR_ARG, "shader bytes are null"); return NULL; }
    if (vert_len == 0 || frag_len == 0 || (vert_len % 4) || (frag_len % 4)) {
        aevk_fail(AEVK_ERR_SHADER,
                  "SPIR-V length must be a non-zero multiple of 4 (got %zu and %zu)",
                  vert_len, frag_len);
        return NULL;
    }

    if (push_bytes < 0 || push_bytes > AEVK_MAX_PUSH || (push_bytes % 4)) {
        aevk_fail(AEVK_ERR_ARG,
                  "push constant block must be 0..%d bytes and a multiple of 4 (got %d)",
                  AEVK_MAX_PUSH, push_bytes);
        return NULL;
    }
    for (uint32_t i = 0; bindings && i < bindings->count; i++) {
        uint32_t bn = bindings->b[i].binding;
        if (bindings->b[i].descriptorType == VK_DESCRIPTOR_TYPE_STORAGE_IMAGE) {
            aevk_fail(AEVK_ERR_ARG, "binding %u is a storage texture, which compute passes take and draws do not",
                      bn);
            return NULL;
        }
        if (bindings->b[i].descriptorType == VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC &&
            bindings->dyn_range[bn] > d->max_uniform_range) {
            aevk_fail(AEVK_ERR_UNSUPPORTED, "binding %u's %u-byte window is past the device's %u",
                      bn, bindings->dyn_range[bn], d->max_uniform_range);
            return NULL;
        }
    }

    AevkPipeline* p = (AevkPipeline*)calloc(1, sizeof(*p));
    if (!p) { aevk_fail(AEVK_ERR_OOM, "out of memory"); return NULL; }
    p->dev = d;
    p->target = t;
    AEVK_MUTEX_LOCK(&d->lock);
    p->serial = ++d->serial;
    AEVK_MUTEX_UNLOCK(&d->lock);
    /* Binding 0 is the target's own vertices (verts_reserve fills it); each
     * binding past it is a stream the target is given a buffer for
     * (vertex_stream), checked at draw time (#2198). layout_binding kept
     * every binding in 0..AEVK_MAX_BINDINGS-1 and declared once. */
    for (uint32_t i = 0; layout && i < layout->bind_count; i++) {
        uint32_t bn = layout->binds[i].binding;
        if (bn == 0) continue;
        p->stream_declared[bn] = 1;
        p->stream_stride[bn] = layout->binds[i].stride;
        p->stream_instanced[bn] = layout->binds[i].inputRate == VK_VERTEX_INPUT_RATE_INSTANCE;
    }

    VkShaderModuleCreateInfo smi = {0};
    smi.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO;
    smi.codeSize = vert_len;
    smi.pCode = (const uint32_t*)vert_spv;
    VkResult r = d->da.vkCreateShaderModule(d->device, &smi, NULL, &p->vert);
    if (r != VK_SUCCESS) { aevk_fail(AEVK_ERR_SHADER, "vertex SPIR-V rejected (%d)", (int)r); goto fail; }

    smi.codeSize = frag_len;
    smi.pCode = (const uint32_t*)frag_spv;
    r = d->da.vkCreateShaderModule(d->device, &smi, NULL, &p->frag);
    if (r != VK_SUCCESS) { aevk_fail(AEVK_ERR_SHADER, "fragment SPIR-V rejected (%d)", (int)r); goto fail; }

    /* Descriptor set layout, pool and set, when the caller declared any
     * shader resources. Pool sizes are counted per descriptor type so a
     * set with two uniforms and a texture allocates exactly that. */
    if (bindings && bindings->count > 0) {
        VkDescriptorSetLayoutCreateInfo dli = {0};
        dli.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO;
        dli.bindingCount = bindings->count;
        dli.pBindings = bindings->b;
        r = d->da.vkCreateDescriptorSetLayout(d->device, &dli, NULL, &p->set_layout);
        if (r != VK_SUCCESS) {
            aevk_fail(AEVK_ERR_OOM, "vkCreateDescriptorSetLayout failed (%d)", (int)r);
            goto fail;
        }

        VkDescriptorPoolSize sizes[4] = {{0}, {0}, {0}, {0}};
        uint32_t nsizes = 0, n_ub = 0, n_img = 0, n_sb = 0, n_dyn = 0;
        for (uint32_t i = 0; i < bindings->count; i++) {
            VkDescriptorType ty = bindings->b[i].descriptorType;
            uint32_t bn = bindings->b[i].binding;
            if (ty == VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER) n_ub++;
            else if (ty == VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC) {
                n_dyn++;
                p->dyn_range[bn] = bindings->dyn_range[bn];
            }
            else if (ty == VK_DESCRIPTOR_TYPE_STORAGE_BUFFER) n_sb++;
            else n_img++;
            p->declared[bn] = 1;
            p->desc_type[bn] = ty;
        }
        p->dyn_count = n_dyn;
        if (n_ub)  { sizes[nsizes].type = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
                     sizes[nsizes++].descriptorCount = n_ub; }
        if (n_dyn) { sizes[nsizes].type = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC;
                     sizes[nsizes++].descriptorCount = n_dyn; }
        if (n_img) { sizes[nsizes].type = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
                     sizes[nsizes++].descriptorCount = n_img; }
        if (n_sb)  { sizes[nsizes].type = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
                     sizes[nsizes++].descriptorCount = n_sb; }

        /* Counts are per set; a pool holds AEVK_SETS_PER_POOL of them. */
        for (uint32_t i = 0; i < nsizes; i++) {
            p->pool_sizes[i] = sizes[i];
            p->pool_sizes[i].descriptorCount = sizes[i].descriptorCount * AEVK_SETS_PER_POOL;
        }
        p->pool_size_count = nsizes;

        p->def = aevk_material_create(p);
        if (!p->def) goto fail;
    }

    VkPushConstantRange pcr = {0};
    pcr.stageFlags = VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT;
    pcr.offset = 0;
    pcr.size = (uint32_t)push_bytes;
    p->push_bytes = (uint32_t)push_bytes;

    VkPipelineLayoutCreateInfo pli = {0};
    pli.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO;
    if (p->set_layout) {
        pli.setLayoutCount = 1;
        pli.pSetLayouts = &p->set_layout;
    }
    if (push_bytes > 0) {
        pli.pushConstantRangeCount = 1;
        pli.pPushConstantRanges = &pcr;
    }
    r = d->da.vkCreatePipelineLayout(d->device, &pli, NULL, &p->layout);
    if (r != VK_SUCCESS) { aevk_fail(AEVK_ERR_OOM, "vkCreatePipelineLayout failed (%d)", (int)r); goto fail; }

    VkPipelineShaderStageCreateInfo stages[2] = {{0}, {0}};
    stages[0].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    stages[0].stage = VK_SHADER_STAGE_VERTEX_BIT;
    stages[0].module = p->vert;
    stages[0].pName = "main";
    stages[1].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    stages[1].stage = VK_SHADER_STAGE_FRAGMENT_BIT;
    stages[1].module = p->frag;
    stages[1].pName = "main";

    /* Built-in layout when the caller described none: one interleaved
     * stream of vec2 position and vec3 colour, which is what phase 1
     * shipped and what the existing shaders expect. */
    VkVertexInputBindingDescription bind = {0};
    bind.binding = 0;
    bind.stride = 5 * sizeof(float);
    bind.inputRate = VK_VERTEX_INPUT_RATE_VERTEX;

    VkVertexInputAttributeDescription attrs[2] = {{0}, {0}};
    attrs[0].location = 0;
    attrs[0].binding = 0;
    attrs[0].format = VK_FORMAT_R32G32_SFLOAT;
    attrs[0].offset = 0;
    attrs[1].location = 1;
    attrs[1].binding = 0;
    attrs[1].format = VK_FORMAT_R32G32B32_SFLOAT;
    attrs[1].offset = 2 * sizeof(float);

    /* A layout with nothing described in it is a pipeline with no vertex
     * input at all: the vertex shader pulls its data from a storage buffer
     * by gl_VertexIndex (#1515), and the draw still takes its count from the
     * target's reserved vertices. */
    VkPipelineVertexInputStateCreateInfo vin = {0};
    vin.sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO;
    p->vertex_input = !layout || layout->bind_count > 0;
    if (layout) {
        vin.vertexBindingDescriptionCount = layout->bind_count;
        vin.pVertexBindingDescriptions = layout->binds;
        vin.vertexAttributeDescriptionCount = layout->attr_count;
        vin.pVertexAttributeDescriptions = layout->attrs;
    } else {
        vin.vertexBindingDescriptionCount = 1;
        vin.pVertexBindingDescriptions = &bind;
        vin.vertexAttributeDescriptionCount = 2;
        vin.pVertexAttributeDescriptions = attrs;
    }

    VkPipelineInputAssemblyStateCreateInfo ia = {0};
    ia.sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO;
    ia.topology = st->topology == AEVK_TOPOLOGY_TRIANGLE_STRIP ? VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP
                : st->topology == AEVK_TOPOLOGY_LINES ? VK_PRIMITIVE_TOPOLOGY_LINE_LIST
                : st->topology == AEVK_TOPOLOGY_LINE_STRIP ? VK_PRIMITIVE_TOPOLOGY_LINE_STRIP
                : st->topology == AEVK_TOPOLOGY_POINTS ? VK_PRIMITIVE_TOPOLOGY_POINT_LIST
                : VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;

    /* Viewport and scissor are dynamic so one pipeline serves every target
     * size; a resize costs a re-record, not a pipeline rebuild. */
    VkViewport vp = {0};
    VkRect2D sc = {{0, 0}, {(uint32_t)t->width, (uint32_t)t->height}};
    VkPipelineViewportStateCreateInfo vps = {0};
    vps.sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO;
    vps.viewportCount = 1;
    vps.pViewports = &vp;
    vps.scissorCount = 1;
    vps.pScissors = &sc;

    /* The stencil reference is set per draw (#2399). */
    VkDynamicState dyn_states[3] = { VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR,
                                     VK_DYNAMIC_STATE_STENCIL_REFERENCE };
    VkPipelineDynamicStateCreateInfo dyn = {0};
    dyn.sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO;
    dyn.dynamicStateCount = 3;
    dyn.pDynamicStates = dyn_states;

    VkPipelineRasterizationStateCreateInfo rs = {0};
    rs.sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO;
    rs.polygonMode = VK_POLYGON_MODE_FILL;
    rs.cullMode = st->cull == AEVK_CULL_BACK ? VK_CULL_MODE_BACK_BIT
                : st->cull == AEVK_CULL_FRONT ? VK_CULL_MODE_FRONT_BIT : VK_CULL_MODE_NONE;
    /* Vulkan's framebuffer y points down like the screen's, so its
     * counter-clockwise is the screen's. */
    rs.frontFace = VK_FRONT_FACE_COUNTER_CLOCKWISE;
    rs.lineWidth = 1.0f;

    VkPipelineMultisampleStateCreateInfo ms = {0};
    ms.sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO;
    /* Must match the render pass's colour attachment, so it comes from the
     * target rather than being fixed at one sample. */
    ms.rasterizationSamples = aevk_sample_bit(t->samples ? t->samples : 1);

    VkPipelineDepthStencilStateCreateInfo ds = {0};
    ds.sType = VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO;
    ds.depthTestEnable = t->has_depth ? VK_TRUE : VK_FALSE;
    ds.depthWriteEnable = (t->has_depth && (!st->depth_set || st->depth_write)) ? VK_TRUE : VK_FALSE;
    ds.depthCompareOp = st->depth_set ? aevk_compare_op(st->depth_op) : VK_COMPARE_OP_LESS;
    ds.minDepthBounds = 0.0f;
    ds.maxDepthBounds = 1.0f;
    if (st->stencil_set) {
        /* STENCIL_* is VkStencilOp's numbering. */
        VkStencilOpState so = {0};
        so.failOp = (VkStencilOp)st->stencil_fail;
        so.passOp = (VkStencilOp)st->stencil_pass;
        so.depthFailOp = (VkStencilOp)st->stencil_depth_fail;
        so.compareOp = aevk_compare_op(st->stencil_op);
        so.compareMask = (uint32_t)st->stencil_read;
        so.writeMask = (uint32_t)st->stencil_write;
        so.reference = (uint32_t)st->stencil_ref;
        ds.stencilTestEnable = VK_TRUE;
        ds.front = so;
        ds.back = so;
        p->stencil_ref = (uint32_t)st->stencil_ref;
    }

    VkPipelineColorBlendAttachmentState cba = {0};
    /* COLOR_* is VkColorComponentFlagBits' numbering (#2411). */
    cba.colorWriteMask = st->color_mask_set ? (VkColorComponentFlags)st->color_mask
                                            : (VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT |
                                               VK_COLOR_COMPONENT_B_BIT | VK_COLOR_COMPONENT_A_BIT);
    if (st->blend != AEVK_BLEND_NONE) {
        cba.blendEnable = VK_TRUE;
        cba.colorBlendOp = VK_BLEND_OP_ADD;
        cba.alphaBlendOp = VK_BLEND_OP_ADD;
        if (st->blend == AEVK_BLEND_ADDITIVE) {
            cba.srcColorBlendFactor = VK_BLEND_FACTOR_ONE;
            cba.dstColorBlendFactor = VK_BLEND_FACTOR_ONE;
            cba.srcAlphaBlendFactor = VK_BLEND_FACTOR_ONE;
            cba.dstAlphaBlendFactor = VK_BLEND_FACTOR_ONE;
        } else {
            cba.srcColorBlendFactor = st->blend == AEVK_BLEND_ALPHA ? VK_BLEND_FACTOR_SRC_ALPHA
                                                                     : VK_BLEND_FACTOR_ONE;
            cba.dstColorBlendFactor = VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
            cba.srcAlphaBlendFactor = VK_BLEND_FACTOR_ONE;
            cba.dstAlphaBlendFactor = VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
        }
    }
    /* One blend state an attachment, the same for each (#2386). */
    VkPipelineColorBlendAttachmentState cbas[AEVK_MAX_COLOR];
    for (int c = 0; c < AEVK_MAX_COLOR; c++) cbas[c] = cba;
    VkPipelineColorBlendStateCreateInfo cb = {0};
    cb.sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO;
    cb.attachmentCount = (uint32_t)(1 + t->extra);
    cb.pAttachments = cbas;

    VkGraphicsPipelineCreateInfo gpi = {0};
    gpi.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO;
    gpi.stageCount = 2;
    gpi.pStages = stages;
    gpi.pVertexInputState = &vin;
    gpi.pInputAssemblyState = &ia;
    gpi.pViewportState = &vps;
    gpi.pRasterizationState = &rs;
    gpi.pMultisampleState = &ms;
    if (t->has_depth) gpi.pDepthStencilState = &ds;
    gpi.pColorBlendState = &cb;
    gpi.pDynamicState = &dyn;
    gpi.layout = p->layout;
    gpi.renderPass = t->pass;
    gpi.subpass = 0;

    r = d->da.vkCreateGraphicsPipelines(d->device, VK_NULL_HANDLE, 1, &gpi, NULL, &p->pipeline);
    if (r != VK_SUCCESS) {
        aevk_fail(r == VK_ERROR_OUT_OF_HOST_MEMORY ? AEVK_ERR_OOM : AEVK_ERR_SHADER,
                  "vkCreateGraphicsPipelines failed (%d)", (int)r);
        goto fail;
    }
    return p;

fail:
    aevk_pipeline_destroy(p);
    return NULL;
}

void aevk_pipeline_destroy(AevkPipeline* p) {
    if (!p) return;
    AevkDevice* d = p->dev;
    if (d && d->device) {
        AEVK_MUTEX_LOCK(&d->lock);
        d->da.vkDeviceWaitIdle(d->device);
        if (p->pipeline) d->da.vkDestroyPipeline(d->device, p->pipeline, NULL);
        if (p->layout)   d->da.vkDestroyPipelineLayout(d->device, p->layout, NULL);
        if (p->frag)     d->da.vkDestroyShaderModule(d->device, p->frag, NULL);
        if (p->vert)     d->da.vkDestroyShaderModule(d->device, p->vert, NULL);
        /* Sets are freed with their pool; the layout outlives neither. */
        aevk_material_destroy(p->def);
        p->def = NULL;
        for (int i = 0; i < p->pool_count; i++) {
            d->da.vkDestroyDescriptorPool(d->device, p->pools[i], NULL);
        }
        if (p->set_layout) d->da.vkDestroyDescriptorSetLayout(d->device, p->set_layout, NULL);
        AEVK_MUTEX_UNLOCK(&d->lock);
    }
    free(p);
}

/* ------------------------------------------------------------------------ */
/* Shader resources: uniform buffers, textures, push constants              */
/* ------------------------------------------------------------------------ */

/* The binding no longer samples a target: what was written over it replaced
 * the target's descriptor, so frames recorded with its barriers re-record. */
static void aevk_material_forget_target(AevkMaterial* m, int binding) {
    if (!m->tgt[binding]) return;
    m->tgt[binding] = NULL;
    m->tgt_depth[binding] = 0;
    m->tgt_cmp[binding] = 0;
    m->tgt_att[binding] = 0;
    m->tgt_view[binding] = 0;
    m->pipe->dev->bind_epoch++;
}

int aevk_material_set_uniform(AevkMaterial* m, int binding,
                              const void* data, size_t len) {
    aevk_clear_error();
    if (!m) return aevk_fail(AEVK_ERR_ARG, "material is null");
    AevkPipeline* p = m->pipe;
    if (!p || !data) return aevk_fail(AEVK_ERR_ARG, "pipeline or data is null");
    if (binding < 0 || binding >= AEVK_MAX_DESC) {
        return aevk_fail(AEVK_ERR_ARG, "binding must be 0..%d", AEVK_MAX_DESC - 1);
    }
    if (len == 0) return aevk_fail(AEVK_ERR_ARG, "uniform data is empty");
    if (!m->set) {
        return aevk_fail(AEVK_ERR_ARG,
                         "pipeline was created without bindings, so it has no descriptor set");
    }
    if (p->declared[binding] && p->desc_type[binding] == VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC) {
        return aevk_fail(AEVK_ERR_ARG,
                         "binding %d is a dynamic uniform: bind a buffer with set_buffer and choose "
                         "each draw's offset with batch_set_offset", binding);
    }
    if (!p->declared[binding] || p->desc_type[binding] != VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER) {
        return aevk_fail(AEVK_ERR_ARG, "binding %d is not declared as a uniform", binding);
    }
    AevkDevice* d = p->dev;

    /* Reuse the buffer while it is big enough; a uniform that changes every
     * frame must not allocate every frame. */
    if (m->ub[binding].buf && m->ub[binding].size < (VkDeviceSize)len) {
        if (m->ub[binding].ptr) d->da.vkUnmapMemory(d->device, m->ub[binding].mem);
        d->da.vkDestroyBuffer(d->device, m->ub[binding].buf, NULL);
        d->da.vkFreeMemory(d->device, m->ub[binding].mem, NULL);
        m->ub[binding].buf = VK_NULL_HANDLE;
        m->ub[binding].mem = VK_NULL_HANDLE;
        m->ub[binding].ptr = NULL;
        m->ub[binding].size = 0;
    }

    /* A caller's buffer was bound here: the uniform goes back to being the
     * material's own, so the descriptor is rewritten below. */
    int repoint = m->ext[binding] != NULL && m->ub[binding].buf != VK_NULL_HANDLE;
    m->ext[binding] = NULL;
    aevk_material_forget_target(m, binding);

    if (!m->ub[binding].buf) {
        int rc = aevk_make_buffer(d, (VkDeviceSize)len, VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT,
                                  VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT |
                                  VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
                                  &m->ub[binding].buf, &m->ub[binding].mem);
        if (rc != AEVK_OK) return rc;
        VkResult r = d->da.vkMapMemory(d->device, m->ub[binding].mem, 0,
                                       (VkDeviceSize)len, 0, &m->ub[binding].ptr);
        if (r != VK_SUCCESS) {
            d->da.vkDestroyBuffer(d->device, m->ub[binding].buf, NULL);
            d->da.vkFreeMemory(d->device, m->ub[binding].mem, NULL);
            m->ub[binding].buf = VK_NULL_HANDLE;
            m->ub[binding].mem = VK_NULL_HANDLE;
            return aevk_fail(AEVK_ERR_OOM, "vkMapMemory failed (%d)", (int)r);
        }
        m->ub[binding].size = (VkDeviceSize)len;

        VkDescriptorBufferInfo bi = {0};
        bi.buffer = m->ub[binding].buf;
        bi.range = (VkDeviceSize)len;
        VkWriteDescriptorSet w = {0};
        w.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
        w.dstSet = m->set;
        w.dstBinding = (uint32_t)binding;
        w.descriptorCount = 1;
        w.descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
        w.pBufferInfo = &bi;
        d->da.vkUpdateDescriptorSets(d->device, 1, &w, 0, NULL);
        m->writes++;
    } else if (repoint) {
        VkDescriptorBufferInfo bi = {0};
        bi.buffer = m->ub[binding].buf;
        bi.range = m->ub[binding].size;
        VkWriteDescriptorSet w = {0};
        w.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
        w.dstSet = m->set;
        w.dstBinding = (uint32_t)binding;
        w.descriptorCount = 1;
        w.descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
        w.pBufferInfo = &bi;
        d->da.vkUpdateDescriptorSets(d->device, 1, &w, 0, NULL);
    }

    /* Host-coherent, so the write is visible without a flush. The descriptor
     * already points at this buffer, so no set update is needed per frame. */
    memcpy(m->ub[binding].ptr, data, len);
    return AEVK_OK;
}

int aevk_material_set_texture(AevkMaterial* m, int binding, AevkTexture* tex) {
    aevk_clear_error();
    if (!m) return aevk_fail(AEVK_ERR_ARG, "material is null");
    AevkPipeline* p = m->pipe;
    if (!p || !tex) return aevk_fail(AEVK_ERR_ARG, "pipeline or texture is null");
    if (binding < 0 || binding >= AEVK_MAX_DESC) {
        return aevk_fail(AEVK_ERR_ARG, "binding must be 0..%d", AEVK_MAX_DESC - 1);
    }
    if (!m->set) {
        return aevk_fail(AEVK_ERR_ARG,
                         "pipeline was created without bindings, so it has no descriptor set");
    }
    if (!tex->uploaded) {
        /* Sampling an image still in UNDEFINED layout is undefined behaviour
         * and reads as garbage, so refuse rather than render nonsense. */
        return aevk_fail(AEVK_ERR_ARG, tex->levels_mask ? "texture has levels without pixels yet: upload each "
                                                          "level before binding"
                                                        : "texture has no pixels yet, upload before binding");
    }
    if (!p->declared[binding] ||
        p->desc_type[binding] != VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER) {
        return aevk_fail(AEVK_ERR_ARG, "binding %d is not declared as a texture", binding);
    }
    AevkDevice* d = p->dev;

    VkDescriptorImageInfo ii = {0};
    ii.sampler = tex->sampler;
    ii.imageView = tex->view;
    ii.imageLayout = tex->storage ? VK_IMAGE_LAYOUT_GENERAL : VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    VkWriteDescriptorSet w = {0};
    w.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
    w.dstSet = m->set;
    w.dstBinding = (uint32_t)binding;
    w.descriptorCount = 1;
    w.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
    w.pImageInfo = &ii;
    d->da.vkUpdateDescriptorSets(d->device, 1, &w, 0, NULL);
    m->writes++;
    aevk_material_forget_target(m, binding);
    return AEVK_OK;
}

/* Writes a material's descriptor for the target sampled at `binding`, as the
 * target's images are now. */
static void aevk_material_write_target(AevkMaterial* m, int binding) {
    AevkTarget* tg = m->tgt[binding];
    AevkDevice* d = m->pipe->dev;
    VkDescriptorImageInfo ii = {0};
    int att = m->tgt_att[binding];
    ii.sampler = m->tgt_cmp[binding] ? tg->compare_sampler[m->tgt_cmp[binding]]
               : m->tgt_depth[binding] ? tg->depth_sampler
               : att ? tg->xsampler[att - 1] : tg->sampler;
    /* A layered target's `view` is all its layers as an array (#2399). */
    int view = m->tgt_view[binding];
    if (m->tgt_depth[binding]) {
        ii.imageView = view == 2 ? tg->depth_cube_view : view == 1 ? tg->depth_array_view
                     : tg->depth_read_view ? tg->depth_read_view : tg->depth_view;
    } else {
        ii.imageView = view == 2 ? tg->cube_view : att ? tg->xview[att - 1] : tg->view;
    }
    ii.imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    VkWriteDescriptorSet w = {0};
    w.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
    w.dstSet = m->set;
    w.dstBinding = (uint32_t)binding;
    w.descriptorCount = 1;
    w.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
    w.pImageInfo = &ii;
    d->da.vkUpdateDescriptorSets(d->device, 1, &w, 0, NULL);
    m->tgt_gen[binding] = tg->image_gen;
}

static void aevk_invalidate_records(AevkTarget* t);

/* From now on the target's depth is stored at the end of its pass and can be
 * sampled: a new render pass (compatible with the old one, so its pipelines
 * stay valid) and new images. Done once, the first time a material binds the
 * depth, with the device idle since the images are replaced. */
static int aevk_target_enable_depth_sampling(AevkTarget* t) {
    if (t->depth_sampled) return AEVK_OK;
    AevkDevice* d = t->dev;
    AEVK_MUTEX_LOCK(&d->lock);
    d->da.vkDeviceWaitIdle(d->device);
    aevk_target_free_images(t);
    VkRenderPass old_pass = t->pass;
    t->pass = VK_NULL_HANDLE;
    t->depth_sampled = 1;
    int rc = aevk_target_make_pass(t);
    if (rc == AEVK_OK) {
        d->da.vkDestroyRenderPass(d->device, old_pass, NULL);
        rc = aevk_target_make_images(t);
    } else {
        t->pass = old_pass;
        t->depth_sampled = 0;
        int back = aevk_target_make_images(t);
        (void)back;
    }
    if (rc != AEVK_OK) aevk_target_free_images(t);
    aevk_invalidate_records(t);
    AEVK_MUTEX_UNLOCK(&d->lock);
    return rc;
}

/* Binds a target's newest frame, its colour or its depth, where a texture
 * goes (#2198): a post pass reading the frame, a shadow map, a depth
 * prepass. The frame is the one most recently submitted to the target when
 * this material's draw runs on the queue. The target must outlive every draw
 * that uses the material. */
static int aevk_material_set_target_view(AevkMaterial* m, int binding, AevkTarget* tg, int depth,
                                        int compare, int att, int view) {
    aevk_clear_error();
    if (!m) return aevk_fail(AEVK_ERR_ARG, "material is null");
    AevkPipeline* p = m->pipe;
    if (!p || !tg) return aevk_fail(AEVK_ERR_ARG, "pipeline or target is null");
    if (binding < 0 || binding >= AEVK_MAX_DESC) {
        return aevk_fail(AEVK_ERR_ARG, "binding must be 0..%d", AEVK_MAX_DESC - 1);
    }
    if (!m->set) {
        return aevk_fail(AEVK_ERR_ARG,
                         "pipeline was created without bindings, so it has no descriptor set");
    }
    if (tg->dev != p->dev) return aevk_fail(AEVK_ERR_ARG, "the target belongs to another device");
    if (!p->declared[binding] ||
        p->desc_type[binding] != VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER) {
        return aevk_fail(AEVK_ERR_ARG, "binding %d is not declared as a texture", binding);
    }
    /* A layered target is sampled whole, as an array or a cube (#2399). */
    if (tg->layered && !view) {
        return aevk_fail(AEVK_ERR_ARG, "a layered target is sampled with set_target_array or set_target_cube");
    }
    if (view && !tg->layered) {
        return aevk_fail(AEVK_ERR_ARG, "set_target_array and set_target_cube sample a target made by "
                         "target_create_layered");
    }
    if (view == 2 && !tg->cube) {
        return aevk_fail(AEVK_ERR_ARG, "the target is not a cube: sample it with set_target_array");
    }
    if (view && !depth && !tg->sampleable) {
        return aevk_fail(AEVK_ERR_UNSUPPORTED, "the device cannot sample the target's format %d",
                         (int)tg->color_format);
    }
    if (depth) {
        if (!tg->has_depth) {
            return aevk_fail(AEVK_ERR_ARG, "the target was created without depth");
        }
        if (tg->samples > 1) {
            return aevk_fail(AEVK_ERR_UNSUPPORTED,
                             "a multisampled target's depth cannot be sampled as a texture");
        }
        int rc = aevk_target_enable_depth_sampling(tg);
        if (rc != AEVK_OK) return rc;
        if (compare < 0 || compare >= AEVK_COMPARE_OPS) {
            return aevk_fail(AEVK_ERR_ARG, "compare op %d is not COMPARE_LESS..COMPARE_NEVER (1..8)",
                             compare);
        }
        if (compare && !tg->compare_sampler[compare]) {
            AevkDevice* d = tg->dev;
            AEVK_MUTEX_LOCK(&d->lock);
            rc = aevk_make_sampler_ex(d, tg->depth_linear, compare, &tg->compare_sampler[compare]);
            AEVK_MUTEX_UNLOCK(&d->lock);
            if (rc != AEVK_OK) return rc;
        }
    } else if (att < 0 || att > tg->extra) {
        return aevk_fail(AEVK_ERR_ARG, "the target has colour attachments 0..%d, not %d", tg->extra, att);
    } else if (!(att ? tg->xsampleable[att - 1] : tg->sampleable)) {
        return aevk_fail(AEVK_ERR_UNSUPPORTED, "the device cannot sample attachment %d's format %d", att,
                         (int)(att ? tg->xformat[att - 1] : tg->color_format));
    }
    if (!tg->fb) return aevk_fail(AEVK_ERR_ARG, "target has no images: its last resize failed");
    m->tgt[binding] = tg;
    m->tgt_depth[binding] = depth ? 1 : 0;
    m->tgt_cmp[binding] = depth ? compare : 0;
    m->tgt_att[binding] = depth ? 0 : att;
    m->tgt_view[binding] = view;
    aevk_material_write_target(m, binding);
    m->writes++;
    p->dev->bind_epoch++;
    return AEVK_OK;
}

static int aevk_material_set_target_att(AevkMaterial* m, int binding, AevkTarget* tg, int depth,
                                       int compare, int att) {
    return aevk_material_set_target_view(m, binding, tg, depth, compare, att, 0);
}

/* A layered target's depth, every layer as a 2D array or a cube target's
 * six faces as a cube (#2412): read raw with `op` 0, or through a
 * comparison sampler with a COMPARE_* op, which is what a cascade of shadow
 * maps or a point light's cube of them is. */
static int aevk_material_set_target_depth_view(AevkMaterial* m, int binding, AevkTarget* tg, int op, int view) {
    if (op < 0 || op >= AEVK_COMPARE_OPS) {
        aevk_clear_error();
        return aevk_fail(AEVK_ERR_ARG, "op %d is not 0 (raw) or COMPARE_LESS..COMPARE_NEVER (1..8)", op);
    }
    return aevk_material_set_target_view(m, binding, tg, 1, op, 0, view);
}

int aevk_material_set_target_depth_array(AevkMaterial* m, int binding, AevkTarget* tg, int op) {
    return aevk_material_set_target_depth_view(m, binding, tg, op, 1);
}

int aevk_material_set_target_depth_cube(AevkMaterial* m, int binding, AevkTarget* tg, int op) {
    return aevk_material_set_target_depth_view(m, binding, tg, op, 2);
}

int aevk_pipeline_set_target_depth_array(AevkPipeline* p, int binding, AevkTarget* tg, int op) {
    aevk_clear_error();
    if (!p) return aevk_fail(AEVK_ERR_ARG, "pipeline is null");
    if (!p->def) {
        return aevk_fail(AEVK_ERR_ARG,
                         "pipeline was created without bindings, so it has no descriptor set");
    }
    return aevk_material_set_target_depth_array(p->def, binding, tg, op);
}

int aevk_pipeline_set_target_depth_cube(AevkPipeline* p, int binding, AevkTarget* tg, int op) {
    aevk_clear_error();
    if (!p) return aevk_fail(AEVK_ERR_ARG, "pipeline is null");
    if (!p->def) {
        return aevk_fail(AEVK_ERR_ARG,
                         "pipeline was created without bindings, so it has no descriptor set");
    }
    return aevk_material_set_target_depth_cube(p->def, binding, tg, op);
}

static int aevk_material_set_target_cmp(AevkMaterial* m, int binding, AevkTarget* tg, int depth,
                                       int compare) {
    return aevk_material_set_target_att(m, binding, tg, depth, compare, 0);
}

/* Every layer of a layered target, as a sampler2DArray (#2399): a shadow
 * cascade's maps, or anything else drawn a layer at a time. */
int aevk_material_set_target_array(AevkMaterial* m, int binding, AevkTarget* tg) {
    return aevk_material_set_target_view(m, binding, tg, 0, 0, 0, 1);
}

/* A cube target's six faces, as a samplerCube (#2399): a reflection probe
 * or a point light's shadow. */
int aevk_material_set_target_cube(AevkMaterial* m, int binding, AevkTarget* tg) {
    return aevk_material_set_target_view(m, binding, tg, 0, 0, 0, 2);
}

int aevk_pipeline_set_target_array(AevkPipeline* p, int binding, AevkTarget* tg) {
    aevk_clear_error();
    if (!p) return aevk_fail(AEVK_ERR_ARG, "pipeline is null");
    if (!p->def) {
        return aevk_fail(AEVK_ERR_ARG,
                         "pipeline was created without bindings, so it has no descriptor set");
    }
    return aevk_material_set_target_array(p->def, binding, tg);
}

int aevk_pipeline_set_target_cube(AevkPipeline* p, int binding, AevkTarget* tg) {
    aevk_clear_error();
    if (!p) return aevk_fail(AEVK_ERR_ARG, "pipeline is null");
    if (!p->def) {
        return aevk_fail(AEVK_ERR_ARG,
                         "pipeline was created without bindings, so it has no descriptor set");
    }
    return aevk_material_set_target_cube(p->def, binding, tg);
}

static int aevk_material_set_target(AevkMaterial* m, int binding, AevkTarget* tg, int depth) {
    return aevk_material_set_target_cmp(m, binding, tg, depth, 0);
}

/* Colour attachment `n` of a target, its newest frame, where a texture goes
 * (#2386): a G-buffer's normals or material parameters for a lighting pass.
 * Attachment 0 is what set_target binds. */
int aevk_material_set_target_attachment(AevkMaterial* m, int binding, AevkTarget* tg, int n) {
    return aevk_material_set_target_att(m, binding, tg, 0, 0, n);
}

int aevk_pipeline_set_target_attachment(AevkPipeline* p, int binding, AevkTarget* tg, int n) {
    aevk_clear_error();
    if (!p) return aevk_fail(AEVK_ERR_ARG, "pipeline is null");
    if (!p->def) {
        return aevk_fail(AEVK_ERR_ARG,
                         "pipeline was created without bindings, so it has no descriptor set");
    }
    return aevk_material_set_target_attachment(p->def, binding, tg, n);
}

int aevk_target_attachments(const AevkTarget* t) { return t ? 1 + t->extra : 0; }

/* A target's depth read through a comparison sampler (#2373): what a shadow
 * map is. The shader gets the fraction of the footprint whose depth passes
 * `reference op texel`, filtered across texels where the depth format
 * filters linearly (target_depth_linear) and 0 or 1 otherwise. */
int aevk_material_set_target_depth_compare(AevkMaterial* m, int binding, AevkTarget* tg, int op) {
    if (op < 1 || op >= AEVK_COMPARE_OPS) {
        return aevk_fail(AEVK_ERR_ARG, "compare op %d is not COMPARE_LESS..COMPARE_NEVER (1..8)", op);
    }
    return aevk_material_set_target_cmp(m, binding, tg, 1, op);
}

int aevk_pipeline_set_target_depth_compare(AevkPipeline* p, int binding, AevkTarget* tg, int op) {
    aevk_clear_error();
    if (!p) return aevk_fail(AEVK_ERR_ARG, "pipeline is null");
    if (!p->def) {
        return aevk_fail(AEVK_ERR_ARG,
                         "pipeline was created without bindings, so it has no descriptor set");
    }
    return aevk_material_set_target_depth_compare(p->def, binding, tg, op);
}

int aevk_target_depth_linear(const AevkTarget* t) { return t ? t->depth_linear : 0; }

int aevk_material_set_target_color(AevkMaterial* m, int binding, AevkTarget* tg) {
    return aevk_material_set_target(m, binding, tg, 0);
}

int aevk_material_set_target_depth(AevkMaterial* m, int binding, AevkTarget* tg) {
    return aevk_material_set_target(m, binding, tg, 1);
}

int aevk_pipeline_set_target(AevkPipeline* p, int binding, AevkTarget* tg, int depth) {
    aevk_clear_error();
    if (!p) return aevk_fail(AEVK_ERR_ARG, "pipeline is null");
    if (!p->def) {
        return aevk_fail(AEVK_ERR_ARG,
                         "pipeline was created without bindings, so it has no descriptor set");
    }
    return aevk_material_set_target(p->def, binding, tg, depth);
}

/* The pipeline-level writers address its default material, so callers that
 * never ask for one see no change. */
int aevk_pipeline_set_uniform(AevkPipeline* p, int binding, const void* data, size_t len) {
    aevk_clear_error();
    if (!p) return aevk_fail(AEVK_ERR_ARG, "pipeline is null");
    if (!p->def) {
        return aevk_fail(AEVK_ERR_ARG,
                         "pipeline was created without bindings, so it has no descriptor set");
    }
    return aevk_material_set_uniform(p->def, binding, data, len);
}

int aevk_pipeline_set_texture(AevkPipeline* p, int binding, AevkTexture* tex) {
    aevk_clear_error();
    if (!p) return aevk_fail(AEVK_ERR_ARG, "pipeline is null");
    if (!p->def) {
        return aevk_fail(AEVK_ERR_ARG,
                         "pipeline was created without bindings, so it has no descriptor set");
    }
    return aevk_material_set_texture(p->def, binding, tex);
}

/* Points a storage or uniform binding at a caller's buffer (#1515): a vertex
 * or fragment shader reading what a compute pass wrote. The buffer must
 * outlive every draw that uses the material. */
int aevk_material_set_buffer(AevkMaterial* m, int binding, AevkBuffer* buf) {
    aevk_clear_error();
    if (!m || !buf) return aevk_fail(AEVK_ERR_ARG, "material or buffer is null");
    AevkPipeline* p = m->pipe;
    if (binding < 0 || binding >= AEVK_MAX_DESC) {
        return aevk_fail(AEVK_ERR_ARG, "binding must be 0..%d", AEVK_MAX_DESC - 1);
    }
    if (!m->set) {
        return aevk_fail(AEVK_ERR_ARG,
                         "pipeline was created without bindings, so it has no descriptor set");
    }
    if (buf->dev != p->dev) return aevk_fail(AEVK_ERR_ARG, "the buffer belongs to another device");
    VkDescriptorType ty = p->desc_type[binding];
    if (!p->declared[binding] ||
        (ty != VK_DESCRIPTOR_TYPE_STORAGE_BUFFER && ty != VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER &&
         ty != VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC)) {
        return aevk_fail(AEVK_ERR_ARG, "binding %d is not declared as a storage or uniform buffer",
                         binding);
    }
    VkDescriptorBufferInfo bi = {0};
    bi.buffer = buf->buf;
    bi.range = VK_WHOLE_SIZE;
    /* A dynamic uniform reads its declared window, wherever each draw puts
     * it (#2198). */
    if (ty == VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC) {
        if (buf->size < p->dyn_range[binding]) {
            return aevk_fail(AEVK_ERR_ARG, "a %llu-byte buffer is smaller than binding %d's %u-byte window",
                             (unsigned long long)buf->size, binding, p->dyn_range[binding]);
        }
        bi.range = p->dyn_range[binding];
    }
    VkWriteDescriptorSet w = {0};
    w.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
    w.dstSet = m->set;
    w.dstBinding = (uint32_t)binding;
    w.descriptorCount = 1;
    w.descriptorType = ty;
    w.pBufferInfo = &bi;
    p->dev->da.vkUpdateDescriptorSets(p->dev->device, 1, &w, 0, NULL);
    m->ext[binding] = buf;
    m->writes++;
    aevk_material_forget_target(m, binding);
    return AEVK_OK;
}

int aevk_pipeline_set_buffer(AevkPipeline* p, int binding, AevkBuffer* buf) {
    aevk_clear_error();
    if (!p) return aevk_fail(AEVK_ERR_ARG, "pipeline is null");
    if (!p->def) {
        return aevk_fail(AEVK_ERR_ARG,
                         "pipeline was created without bindings, so it has no descriptor set");
    }
    return aevk_material_set_buffer(p->def, binding, buf);
}


int aevk_target_set_push(AevkTarget* t, const void* data, size_t len) {
    aevk_clear_error();
    if (!t) return aevk_fail(AEVK_ERR_ARG, "target is null");
    if (len > AEVK_MAX_PUSH) {
        return aevk_fail(AEVK_ERR_ARG, "push constants are at most %d bytes, got %zu",
                         AEVK_MAX_PUSH, len);
    }
    if (len > 0 && !data) return aevk_fail(AEVK_ERR_ARG, "push data is null");
    if (len > 0) memcpy(t->push_data, data, len);
    t->push_size = (uint32_t)len;
    return AEVK_OK;
}

/* Defined with the other Aether-facing entry points below; the C API's
 * set_vertices is a thin wrapper over it so the grow-and-map path exists
 * once. */
int aevk_ae_verts_reserve(void* tp, int count);
int aevk_ae_indices_reserve_ex(void* tp, int count, int bits);

/* ------------------------------------------------------------------------ */
/* Geometry, draw, readback                                                  */
/* ------------------------------------------------------------------------ */

int aevk_target_set_vertices(AevkTarget* t, const float* data, int count) {
    if (!data) return aevk_fail(AEVK_ERR_ARG, "data is null");
    int rc = aevk_ae_verts_reserve((void*)t, count);
    if (rc != AEVK_OK) return rc;
    memcpy(t->vbuf_ptr, data, (size_t)count * 5u * sizeof(float));
    return AEVK_OK;
}

/* A target a frame samples, and which of its images (#2198). */
typedef struct {
    AevkTarget* tg;
    int         depth;
    int         att;     /* the colour attachment, when not depth (#2386) */
} AevkSampled;

#define AEVK_MAX_SAMPLED 32

/* Adds the targets one material samples to `out`, each image once, after
 * checking it can be read: not the target being drawn, and drawn at least
 * once. A descriptor written for images the target has since replaced (a
 * resize) is rewritten now; replacing them waited for the device to go idle,
 * so nothing in flight still reads it. */
static int aevk_collect_sampled(AevkTarget* t, AevkMaterial* m, AevkSampled* out, int* n) {
    if (!m) return AEVK_OK;
    for (int b = 0; b < AEVK_MAX_DESC; b++) {
        AevkTarget* tg = m->tgt[b];
        if (!tg) continue;
        if (tg == t) {
            return aevk_fail(AEVK_ERR_ARG,
                             "binding %d samples the target being drawn; draw into another target",
                             b);
        }
        if (!tg->fb || !tg->rendered) {
            return aevk_fail(AEVK_ERR_ARG,
                             "binding %d samples a target that has no frame yet: draw it first", b);
        }
        if (m->tgt_gen[b] != tg->image_gen) aevk_material_write_target(m, b);
        int seen = 0;
        for (int i = 0; i < *n; i++) {
            if (out[i].tg == tg && out[i].depth == m->tgt_depth[b] && out[i].att == m->tgt_att[b]) {
                seen = 1;
                break;
            }
        }
        if (seen) continue;
        if (*n >= AEVK_MAX_SAMPLED) {
            return aevk_fail(AEVK_ERR_ARG, "a frame samples more than %d target images",
                             AEVK_MAX_SAMPLED);
        }
        out[*n].tg = tg;
        out[*n].depth = m->tgt_depth[b];
        out[*n].att = m->tgt_att[b];
        (*n)++;
    }
    return AEVK_OK;
}

/* Moves each sampled image between the layout its own pass leaves it in and
 * the one a shader reads, before (`to_read`) or after this frame's pass.
 * Everything is on one queue, so the barrier also orders the producer's
 * writes, whatever frame they were submitted in, before this frame's reads,
 * and this frame's reads before the producer's next pass. */
static void aevk_sampled_barriers(AevkDevice* d, VkCommandBuffer cmd,
                                  const AevkSampled* list, int n, int to_read) {
    const VkPipelineStageFlags shader_stages = VK_PIPELINE_STAGE_VERTEX_SHADER_BIT |
                                               VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT;
    for (int i = 0; i < n; i++) {
        AevkTarget* tg = list[i].tg;
        VkImageMemoryBarrier ib = {0};
        ib.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
        ib.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        ib.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        ib.subresourceRange.levelCount = 1;
        ib.subresourceRange.layerCount = 1;
        VkPipelineStageFlags src, dst;
        if (list[i].depth) {
            ib.image = tg->depth_image;
            /* Both aspects move together where there is a stencil, and every
             * layer of a layered target (#2412). */
            ib.subresourceRange.aspectMask = aevk_depth_aspects(tg);
            if (tg->layered) ib.subresourceRange.layerCount = (uint32_t)tg->layers;
            VkImageLayout attach = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
            if (to_read) {
                ib.oldLayout = attach;
                ib.newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
                ib.srcAccessMask = VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
                ib.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
                src = VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT |
                      VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT;
                dst = shader_stages;
            } else {
                ib.oldLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
                ib.newLayout = attach;
                ib.srcAccessMask = 0;
                ib.dstAccessMask = VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT |
                                   VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
                src = shader_stages;
                dst = VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT |
                      VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT;
            }
        } else {
            /* The colour image rests in TRANSFER_SRC_OPTIMAL: its pass ends
             * there so readback and present copy from it without a barrier. */
            ib.image = list[i].att ? tg->ximage[list[i].att - 1] : tg->image;
            ib.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
            /* Every layer of a layered target is read (#2399). */
            if (tg->layered) ib.subresourceRange.layerCount = (uint32_t)tg->layers;
            if (to_read) {
                /* The pass's closing dependency already made its colour
                 * writes available to the transfer stage, which this barrier's
                 * source scope chains with; the access that goes with the
                 * resting layout is the transfer read. */
                ib.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
                ib.newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
                ib.srcAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
                ib.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
                src = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT |
                      VK_PIPELINE_STAGE_TRANSFER_BIT;
                dst = shader_stages;
            } else {
                ib.oldLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
                ib.newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
                ib.srcAccessMask = 0;
                ib.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
                src = shader_stages;
                dst = VK_PIPELINE_STAGE_TRANSFER_BIT |
                      VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
            }
        }
        d->da.vkCmdPipelineBarrier(cmd, src, dst, 0, 0, NULL, 0, NULL, 1, &ib);
    }
}

/* Binds a material's set, with the offsets its dynamic uniforms are read at
 * (NULL: all 0), in binding order as Vulkan takes them (#2198). A set with
 * nothing written into it is not bound: lavapipe walks a set as it is bound. */
static void aevk_bind_material(AevkDevice* d, VkCommandBuffer cmd, AevkPipeline* p,
                               AevkMaterial* m, const uint32_t* offsets) {
    if (!m || !m->set || m->writes <= 0) return;
    uint32_t dyn[AEVK_MAX_DESC];
    uint32_t n = 0;
    for (int b = 0; b < AEVK_MAX_DESC; b++) {
        if (p->declared[b] && p->desc_type[b] == VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC) {
            dyn[n++] = offsets ? offsets[b] : 0;
        }
    }
    d->da.vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, p->layout, 0, 1, &m->set,
                                  n, n ? dyn : NULL);
}

/* Records one draw: a range of the target's geometry, instanced, or the
 * commands an indirect draw reads (#2198). Several indirect commands go in
 * one call where the device takes that, and one call each otherwise. */
static void aevk_record_draw(AevkDevice* d, AevkTarget* t, VkCommandBuffer cmd, const AevkDrawItem* it) {
    int indexed = t->index_count > 0;
    if (it->indirect) {
        uint32_t stride = indexed ? AEVK_INDIRECT_INDEXED_BYTES : AEVK_INDIRECT_BYTES;
        uint32_t calls = d->multi_draw_indirect ? 1u : (uint32_t)it->indirect_draws;
        uint32_t per_call = d->multi_draw_indirect ? (uint32_t)it->indirect_draws : 1u;
        for (uint32_t c = 0; c < calls; c++) {
            VkDeviceSize off = it->indirect_offset + (VkDeviceSize)c * stride;
            if (indexed) {
                d->da.vkCmdDrawIndexedIndirect(cmd, it->indirect->buf, off, per_call, stride);
            } else {
                d->da.vkCmdDrawIndirect(cmd, it->indirect->buf, off, per_call, stride);
            }
        }
        return;
    }
    uint32_t instances = (uint32_t)(it->instances > 0 ? it->instances : t->instance_count);
    uint32_t first_instance = (uint32_t)(it->instances > 0 ? it->first_instance : 0);
    if (indexed) {
        d->da.vkCmdDrawIndexed(cmd, (uint32_t)it->count, instances, (uint32_t)it->first, 0, first_instance);
    } else {
        d->da.vkCmdDraw(cmd, (uint32_t)it->count, instances, (uint32_t)it->first, first_instance);
    }
}

/* Binds a pipeline inside the frame's pass with what it reads besides its
 * set: the push block, sized to the pipeline's range so a caller who set
 * fewer bytes still gets a defined block, and the vertex streams. */
static void aevk_record_pipeline(AevkDevice* d, AevkTarget* t, VkCommandBuffer cmd, AevkPipeline* p) {
    d->da.vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, p->pipeline);
    if (p->push_bytes > 0) {
        unsigned char block[AEVK_MAX_PUSH];
        memset(block, 0, sizeof(block));
        uint32_t n = t->push_size < p->push_bytes ? t->push_size : p->push_bytes;
        if (n) memcpy(block, t->push_data, n);
        d->da.vkCmdPushConstants(cmd, p->layout, VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT,
                                 0, p->push_bytes, block);
    }
    if (p->vertex_input) {
        VkDeviceSize off = 0;
        d->da.vkCmdBindVertexBuffers(cmd, 0, 1, &t->vbuf, &off);
    }
    /* The caller's streams past binding 0; the draw check made sure each one
     * the pipeline reads is bound (#2198). */
    for (uint32_t sb = 1; sb < AEVK_MAX_BINDINGS; sb++) {
        if (!p->stream_declared[sb]) continue;
        VkDeviceSize off = 0;
        d->da.vkCmdBindVertexBuffers(cmd, sb, 1, &t->streams[sb]->buf, &off);
    }
}

static int aevk_record(AevkTarget* t, AevkFrame* fr, AevkPipeline* p, AevkMaterial* mat,
                       float r, float g, float b, float a) {
    AevkDevice* d = t->dev;

    /* What this frame samples, checked before anything is recorded, so a
     * refusal leaves no half-recorded command buffer behind. */
    AevkSampled sampled[AEVK_MAX_SAMPLED];
    int n_sampled = 0;
    if (p && t->vertex_count > 0) {
        AevkMaterial* use = mat ? mat : p->def;
        int src = AEVK_OK;
        if (t->batch_count > 0) {
            for (int i = 0; i < t->batch_count && src == AEVK_OK; i++) {
                AevkDrawItem* it = &t->batch[i];
                AevkMaterial* im = it->mat ? it->mat : it->pipe ? it->pipe->def : use;
                src = aevk_collect_sampled(t, im, sampled, &n_sampled);
            }
        } else {
            src = aevk_collect_sampled(t, use, sampled, &n_sampled);
        }
        if (src != AEVK_OK) return src;
    }

    VkResult vr = d->da.vkResetCommandBuffer(fr->cmd, 0);
    if (vr != VK_SUCCESS) return aevk_fail(AEVK_ERR_OOM, "vkResetCommandBuffer failed (%d)", (int)vr);

    VkCommandBufferBeginInfo bi = {0};
    bi.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
    vr = d->da.vkBeginCommandBuffer(fr->cmd, &bi);
    if (vr != VK_SUCCESS) return aevk_fail(AEVK_ERR_OOM, "vkBeginCommandBuffer failed (%d)", (int)vr);

    /* The frame's first timestamp, before anything else it does; its pair
     * closes the command buffer (#2198). */
    uint32_t timer = (uint32_t)(fr - t->frames) * 2u;
    fr->timed = t->timing_on && t->timer_pool;
    if (fr->timed) {
        d->da.vkCmdResetQueryPool(fr->cmd, t->timer_pool, timer, 2);
        d->da.vkCmdWriteTimestamp(fr->cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, t->timer_pool, timer);
    }

    /* Indexed by attachment, so the resolve slot is present but unused and the
     * depth slot sits wherever the render pass put it. Cleared to the far
     * plane: with a LESS test, anything drawn is nearer than nothing. */
    VkClearValue clears[2 * AEVK_MAX_COLOR + 1];
    memset(clears, 0, sizeof(clears));
    /* Every colour attachment clears to the same colour; a resolve's value
     * is never read, and depth's is set below. */
    for (uint32_t ci = 0; ci < t->clear_count; ci++) {
        clears[ci].color.float32[0] = r;
        clears[ci].color.float32[1] = g;
        clears[ci].color.float32[2] = b;
        clears[ci].color.float32[3] = a;
    }
    if (t->has_depth) {
        clears[t->depth_clear_index].depthStencil.depth = 1.0f;
        clears[t->depth_clear_index].depthStencil.stencil = 0;
    }

    VkRenderPassBeginInfo rp = {0};
    rp.sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO;
    rp.renderPass = t->pass;
    rp.framebuffer = t->fb;
    rp.renderArea.extent.width = (uint32_t)t->width;
    rp.renderArea.extent.height = (uint32_t)t->height;
    rp.clearValueCount = t->clear_count ? t->clear_count : 1;
    rp.pClearValues = clears;

    aevk_sampled_barriers(d, fr->cmd, sampled, n_sampled, 1);
    d->da.vkCmdBeginRenderPass(fr->cmd, &rp, VK_SUBPASS_CONTENTS_INLINE);
    if (p && t->vertex_count > 0) {
        VkViewport vp = {0};
        vp.width = (float)t->width;
        vp.height = (float)t->height;
        vp.maxDepth = 1.0f;
        VkRect2D sc = {{0, 0}, {(uint32_t)t->width, (uint32_t)t->height}};
        d->da.vkCmdSetViewport(fr->cmd, 0, 1, &vp);
        d->da.vkCmdSetScissor(fr->cmd, 0, 1, &sc);
        aevk_record_pipeline(d, t, fr->cmd, p);
        /* The material decides which set is bound; without one the pipeline's
         * default is used, which is what a caller that never asked for
         * materials has. */
        AevkMaterial* bind_mat = mat ? mat : p->def;
        if (t->batch_count == 0) aevk_bind_material(d, fr->cmd, p, bind_mat, NULL);
        if (t->index_count > 0) {
            d->da.vkCmdBindIndexBuffer(fr->cmd, t->ibuf, 0,
                                       (t->index_bits == 16) ? VK_INDEX_TYPE_UINT16
                                                             : VK_INDEX_TYPE_UINT32);
        }
        if (t->batch_count > 0) {
            /* Several draws inside the one render pass, each free to bind its
             * own material. Rebinding the set between draws is the whole
             * reason per-draw sets exist: with one set per pipeline the second
             * draw would overwrite what the first is still going to read. */
            AevkPipeline* bound = p;
            for (int i = 0; i < t->batch_count; i++) {
                AevkDrawItem* it = &t->batch[i];
                /* A draw's own pipeline is bound for it, and the frame's
                 * again after it (#2411). */
                AevkPipeline* ip = it->pipe ? it->pipe : p;
                if (ip != bound) {
                    aevk_record_pipeline(d, t, fr->cmd, ip);
                    bound = ip;
                }
                aevk_bind_material(d, fr->cmd, ip, it->mat ? it->mat : it->pipe ? ip->def : bind_mat, it->offsets);
                /* Each draw's own scissor and viewport, or the whole target
                 * (#2398). */
                VkViewport ivp = vp;
                VkRect2D isc = sc;
                if (it->viewport_set) {
                    ivp.x = it->vx; ivp.y = it->vy; ivp.width = it->vw; ivp.height = it->vh;
                    ivp.minDepth = it->vmin; ivp.maxDepth = it->vmax;
                }
                if (it->scissor_set) {
                    isc.offset.x = it->sx; isc.offset.y = it->sy;
                    isc.extent.width = (uint32_t)it->sw; isc.extent.height = (uint32_t)it->sh;
                }
                d->da.vkCmdSetViewport(fr->cmd, 0, 1, &ivp);
                d->da.vkCmdSetScissor(fr->cmd, 0, 1, &isc);
                d->da.vkCmdSetStencilReference(fr->cmd, VK_STENCIL_FACE_FRONT_AND_BACK,
                                               it->stencil_ref_set ? it->stencil_ref : ip->stencil_ref);
                aevk_record_draw(d, t, fr->cmd, it);
            }
        } else {
            AevkDrawItem all;
            memset(&all, 0, sizeof(all));
            all.count = t->index_count > 0 ? t->index_count : t->vertex_count;
            d->da.vkCmdSetStencilReference(fr->cmd, VK_STENCIL_FACE_FRONT_AND_BACK, p->stencil_ref);
            aevk_record_draw(d, t, fr->cmd, &all);
        }
    }
    d->da.vkCmdEndRenderPass(fr->cmd);
    aevk_sampled_barriers(d, fr->cmd, sampled, n_sampled, 0);

    if (t->readback_on) {
        VkBufferImageCopy copy = {0};
        copy.imageSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
        copy.imageSubresource.baseArrayLayer = (uint32_t)t->layer;   /* the layer drawn (#2399) */
        copy.imageSubresource.layerCount = 1;
        copy.imageExtent.width = (uint32_t)t->width;
        copy.imageExtent.height = (uint32_t)t->height;
        copy.imageExtent.depth = 1;
        d->da.vkCmdCopyImageToBuffer(fr->cmd, t->image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                                     fr->readback, 1, &copy);
        for (int x = 0; x < t->extra; x++) {
            d->da.vkCmdCopyImageToBuffer(fr->cmd, t->ximage[x], VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                                         fr->xreadback[x], 1, &copy);
        }
    }
    if (fr->timed) {
        d->da.vkCmdWriteTimestamp(fr->cmd, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, t->timer_pool, timer + 1u);
    }

    vr = d->da.vkEndCommandBuffer(fr->cmd);
    if (vr != VK_SUCCESS) return aevk_fail(AEVK_ERR_OOM, "vkEndCommandBuffer failed (%d)", (int)vr);

    fr->recorded = 1;
    fr->rec_pipe = p ? p->serial : 0;
    fr->rec_mat = mat ? mat->serial : 0;
    fr->rec_vertices = t->vertex_count;
    fr->rec_clear[0] = r; fr->rec_clear[1] = g; fr->rec_clear[2] = b; fr->rec_clear[3] = a;
    fr->rec_indices = t->index_count;
    fr->rec_push_size = t->push_size;
    if (t->push_size) memcpy(fr->rec_push, t->push_data, t->push_size);
    fr->rec_batch_version = t->batch_version;
    fr->rec_batch_count = t->batch_count;
    fr->rec_item_pipes = aevk_item_pipes(t);
    fr->rec_bind_epoch = d->bind_epoch;
    return AEVK_OK;
}

static int aevk_draw_locked(AevkTarget* t, AevkPipeline* p, AevkMaterial* mat,
                            float r, float g, float b, float a);

int aevk_draw(AevkTarget* t, AevkPipeline* p, float r, float g, float b, float a) {
    aevk_clear_error();
    if (!t) return aevk_fail(AEVK_ERR_ARG, "target is null");
    if (p && p->dev != t->dev) return aevk_fail(AEVK_ERR_ARG, "pipeline belongs to another device");
    if (p && t->vertex_count > 0 && !t->vbuf) {
        return aevk_fail(AEVK_ERR_ARG, "vertices were never uploaded");
    }

    AevkDevice* d = t->dev;
    AEVK_MUTEX_LOCK(&d->lock);
    int rc = aevk_draw_locked(t, p, NULL, r, g, b, a);
    AEVK_MUTEX_UNLOCK(&d->lock);
    return rc;
}

/* The device lock is held. Records into the target's command buffer, which
 * came from the device's pool, then submits to the device's queue: both need
 * the caller to synchronise, which is what the lock in aevk_draw is for. */
static const unsigned char* aevk_readable_pixels(AevkTarget* t);

/* Geometry and push data are per TARGET, so a change invalidates the recorded
 * commands in every slot, not just the next one. Missing a slot would redraw
 * an old frame `frame_count` submissions later, which is exactly the kind of
 * bug that only shows up once someone turns pipelining on. */
static void aevk_invalidate_records(AevkTarget* t) {
    for (int i = 0; i < t->frame_count; i++) t->frames[i].recorded = 0;
}

/* Waits for one slot's work, if any is outstanding, and marks it readable.
 * The device lock is held. */
static int aevk_wait_frame_locked(AevkTarget* t, int slot) {
    AevkDevice* d = t->dev;
    AevkFrame* fr = &t->frames[slot];
    if (!fr->submitted) return AEVK_OK;

    VkResult vr = d->da.vkWaitForFences(d->device, 1, &fr->fence, VK_TRUE, t->timeout_ns);
    if (vr == VK_TIMEOUT) {
        return aevk_fail(AEVK_ERR_DEVICE_LOST, "GPU did not finish within %llu ms",
                         (unsigned long long)(t->timeout_ns / 1000000ull));
    }
    if (vr != VK_SUCCESS) {
        return aevk_fail(vr == VK_ERROR_DEVICE_LOST ? AEVK_ERR_DEVICE_LOST : AEVK_ERR_OOM,
                         "vkWaitForFences failed (%d)", (int)vr);
    }
    fr->submitted = 0;
    t->last_done = slot;
    if (fr->timed && t->timer_pool && fr->seq > t->gpu_seq) {
        t->gpu_ms = aevk_read_timer(d, t->timer_pool, (uint32_t)slot * 2u);
        t->gpu_seq = fr->seq;
    }
    return AEVK_OK;
}

/* Records into the next slot and hands it to the queue WITHOUT waiting. The
 * device lock is held. Returns the slot, or a negative status.
 *
 * The slot is reused round-robin, so the wait here is for the work this slot
 * held `frame_count` submissions ago, not for the one just queued: that is the
 * whole point, and it is also what bounds the queue depth. */
static int aevk_submit_locked(AevkTarget* t, AevkPipeline* p, AevkMaterial* mat,
                              float r, float g, float b, float a) {
    AevkDevice* d = t->dev;
    int slot = t->next_frame;

    if (!t->fb || !t->frames) {
        return aevk_fail(AEVK_ERR_ARG, "target has no images: its last resize failed");
    }
    if (p) {
        int brc = aevk_draw_check(t, p, mat);
        if (brc != AEVK_OK) return brc;
    }

    int rc = aevk_wait_frame_locked(t, slot);
    if (rc != AEVK_OK) return rc;
    if (t->layers_fresh) {
        rc = aevk_target_init_layers(t);
        if (rc != AEVK_OK) return rc;
    }

    AevkFrame* fr = &t->frames[slot];
    int stale = !fr->recorded || fr->rec_pipe != (p ? p->serial : 0) ||
                fr->rec_mat != (mat ? mat->serial : 0) ||
                fr->rec_vertices != t->vertex_count ||
                fr->rec_clear[0] != r || fr->rec_clear[1] != g ||
                fr->rec_clear[2] != b || fr->rec_clear[3] != a ||
                fr->rec_indices != t->index_count ||
                fr->rec_push_size != t->push_size ||
                fr->rec_batch_version != t->batch_version ||
                fr->rec_batch_count != t->batch_count ||
                fr->rec_item_pipes != aevk_item_pipes(t) ||
                fr->rec_bind_epoch != d->bind_epoch ||
                (t->push_size && memcmp(fr->rec_push, t->push_data, t->push_size) != 0);
    if (stale) {
        rc = aevk_record(t, fr, p, mat, r, g, b, a);
        if (rc != AEVK_OK) { fr->recorded = 0; return rc; }
    }

    VkResult vr = d->da.vkResetFences(d->device, 1, &fr->fence);
    if (vr != VK_SUCCESS) return aevk_fail(AEVK_ERR_OOM, "vkResetFences failed (%d)", (int)vr);

    VkSubmitInfo si = {0};
    si.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
    si.commandBufferCount = 1;
    si.pCommandBuffers = &fr->cmd;
    vr = d->da.vkQueueSubmit(d->queue, 1, &si, fr->fence);
    if (vr != VK_SUCCESS) {
        return aevk_fail(vr == VK_ERROR_DEVICE_LOST ? AEVK_ERR_DEVICE_LOST : AEVK_ERR_OOM,
                         "vkQueueSubmit failed (%d)", (int)vr);
    }
    fr->submitted = 1;
    fr->seq = ++t->submitted_seq;
    t->rendered = 1;
    t->last_submitted = slot;
    t->next_frame = (slot + 1) % t->frame_count;
    return slot;
}

static int aevk_draw_locked(AevkTarget* t, AevkPipeline* p, AevkMaterial* mat,
                            float r, float g, float b, float a) {
    int slot = aevk_submit_locked(t, p, mat, r, g, b, a);
    if (slot < 0) return slot;
    return aevk_wait_frame_locked(t, slot);
}

/* Frames in flight. 1 is the synchronous shape and the default: draw()
 * records, submits and waits, which is what makes the phase 1 test
 * deterministic. Above 1 the caller can submit() several frames before
 * waiting, and the CPU records frame N+1 while the GPU runs frame N.
 *
 * Each slot costs its own readback buffer, width*height*4, which is why this
 * is opt-in rather than a default of 2 or 3. */
int aevk_target_set_frames(AevkTarget* t, int count) {
    aevk_clear_error();
    if (!t) return aevk_fail(AEVK_ERR_ARG, "target is null");
    if (count < 1 || count > AEVK_MAX_FRAMES) {
        return aevk_fail(AEVK_ERR_ARG, "frames in flight must be 1..%d (got %d)", AEVK_MAX_FRAMES, count);
    }
    if (count == t->frame_count) return AEVK_OK;

    AevkDevice* d = t->dev;
    AEVK_MUTEX_LOCK(&d->lock);
    d->da.vkDeviceWaitIdle(d->device);
    aevk_frames_free(t);
    int rc = aevk_frames_alloc(t, count);
    AEVK_MUTEX_UNLOCK(&d->lock);
    return rc;
}

int aevk_target_frames(const AevkTarget* t) { return t ? t->frame_count : 0; }

/* The fence wait, in milliseconds. The default of five seconds is a hang
 * detector rather than a frame budget: a correct driver finishes offscreen
 * work in microseconds, so anything near it means the device is wedged.
 * A caller rendering something genuinely heavy can raise it, and one that
 * would rather fail fast can lower it. */
int aevk_target_set_timeout_ms(AevkTarget* t, int ms) {
    aevk_clear_error();
    if (!t) return aevk_fail(AEVK_ERR_ARG, "target is null");
    if (ms <= 0) return aevk_fail(AEVK_ERR_ARG, "timeout must be positive (got %d)", ms);
    t->timeout_ns = (uint64_t)ms * 1000000ull;
    return AEVK_OK;
}

/* Records and submits without waiting. Returns the slot it used, or a
 * negative status. Blocks only when every slot is still in flight, which is
 * what bounds the queue depth to frame_count. */
int aevk_submit(AevkTarget* t, AevkPipeline* p, float r, float g, float b, float a) {
    aevk_clear_error();
    if (!t) return aevk_fail(AEVK_ERR_ARG, "target is null");
    if (p && p->dev != t->dev) return aevk_fail(AEVK_ERR_ARG, "pipeline belongs to another device");
    if (p && t->vertex_count > 0 && !t->vbuf) {
        return aevk_fail(AEVK_ERR_ARG, "vertices were never uploaded");
    }
    AevkDevice* d = t->dev;
    AEVK_MUTEX_LOCK(&d->lock);
    int slot = aevk_submit_locked(t, p, NULL, r, g, b, a);
    AEVK_MUTEX_UNLOCK(&d->lock);
    return slot;
}

/* Draws with a specific material, so one pipeline serves several objects with
 * different textures and constants in a frame. Otherwise identical to draw. */
int aevk_draw_material(AevkTarget* t, AevkPipeline* p, AevkMaterial* mat,
                       float r, float g, float b, float a) {
    aevk_clear_error();
    if (!t) return aevk_fail(AEVK_ERR_ARG, "target is null");
    if (p && p->dev != t->dev) return aevk_fail(AEVK_ERR_ARG, "pipeline belongs to another device");
    if (mat && mat->pipe != p) return aevk_fail(AEVK_ERR_ARG, "material belongs to another pipeline");
    if (p && t->vertex_count > 0 && !t->vbuf) {
        return aevk_fail(AEVK_ERR_ARG, "vertices were never uploaded");
    }
    AevkDevice* d = t->dev;
    AEVK_MUTEX_LOCK(&d->lock);
    int rc = aevk_draw_locked(t, p, mat, r, g, b, a);
    AEVK_MUTEX_UNLOCK(&d->lock);
    return rc;
}

/* The non-blocking sibling of draw_material. */
int aevk_submit_material(AevkTarget* t, AevkPipeline* p, AevkMaterial* mat,
                         float r, float g, float b, float a) {
    aevk_clear_error();
    if (!t) return aevk_fail(AEVK_ERR_ARG, "target is null");
    if (p && p->dev != t->dev) return aevk_fail(AEVK_ERR_ARG, "pipeline belongs to another device");
    if (mat && mat->pipe != p) return aevk_fail(AEVK_ERR_ARG, "material belongs to another pipeline");
    AevkDevice* d = t->dev;
    AEVK_MUTEX_LOCK(&d->lock);
    int slot = aevk_submit_locked(t, p, mat, r, g, b, a);
    AEVK_MUTEX_UNLOCK(&d->lock);
    return slot;
}

/* Waits for everything outstanding. After this every submitted frame has
 * completed and the most recent one is what the readers see. */
int aevk_wait_all(AevkTarget* t) {
    aevk_clear_error();
    if (!t) return aevk_fail(AEVK_ERR_ARG, "target is null");
    AevkDevice* d = t->dev;
    AEVK_MUTEX_LOCK(&d->lock);
    int rc = AEVK_OK;
    /* Oldest first, so last_done ends on the most recently submitted slot
     * rather than on whichever happened to be waited on last. */
    for (int i = 0; i < t->frame_count; i++) {
        int slot = (t->next_frame + i) % t->frame_count;
        int one = aevk_wait_frame_locked(t, slot);
        if (one != AEVK_OK) rc = one;
    }
    AEVK_MUTEX_UNLOCK(&d->lock);
    return rc;
}

/* Every pixel as 8-bit RGBA, whatever the target's format: width*height*4
 * bytes, float channels clamped to 0..1. What the image writers use. */
int aevk_read_rgba8(AevkTarget* t, void* out, size_t out_len) {
    aevk_clear_error();
    if (!t || !out) return aevk_fail(AEVK_ERR_ARG, "target or destination is null");
    if (!t->readback_on) {
        return aevk_fail(AEVK_ERR_ARG, "readback is off for this target (target_set_readback)");
    }
    size_t pixels = (size_t)t->width * (size_t)t->height;
    if (out_len < pixels * 4u) {
        return aevk_fail(AEVK_ERR_ARG, "destination holds %zu bytes, the image needs %zu",
                         out_len, pixels * 4u);
    }
    const unsigned char* src = aevk_readable_pixels(t);
    if (!src) return aevk_fail(AEVK_ERR_ARG, "target has no readback mapping");
    unsigned char* dst = (unsigned char*)out;
    if (t->bytes_per_pixel == 4) {
        memcpy(dst, src, pixels * 4u);
        return AEVK_OK;
    }
    for (size_t i = 0; i < pixels; i++) {
        const unsigned char* px = src + i * (size_t)t->bytes_per_pixel;
        for (int c = 0; c < 4; c++) dst[i * 4u + (size_t)c] = aevk_channel_u8(t, px, c);
    }
    return AEVK_OK;
}

int aevk_read_rgba(AevkTarget* t, void* out, size_t out_len) {
    aevk_clear_error();
    if (!t || !out) return aevk_fail(AEVK_ERR_ARG, "target or destination is null");
    if (!t->readback_on) {
        return aevk_fail(AEVK_ERR_ARG, "readback is off for this target (target_set_readback)");
    }
    if (out_len < (size_t)t->readback_size) {
        return aevk_fail(AEVK_ERR_ARG, "destination holds %zu bytes, the image needs %zu",
                         out_len, (size_t)t->readback_size);
    }
    if (!t->frames) return aevk_fail(AEVK_ERR_ARG, "target has no readback mapping");

    /* Read the slot that finished most recently, waiting for it first: with
     * frames in flight the caller may not have waited, and reading a buffer
     * the GPU is still writing would hand back a torn frame. */
    const unsigned char* src = aevk_readable_pixels(t);
    if (!src) return aevk_fail(AEVK_ERR_ARG, "target has no readback mapping");
    memcpy(out, src, (size_t)t->readback_size);
    return AEVK_OK;
}

/* ------------------------------------------------------------------------ */
/* Buffers and compute (#1515)                                               */
/* ------------------------------------------------------------------------ */

AevkBuffer* aevk_buffer_create(AevkDevice* d, size_t bytes) {
    aevk_clear_error();
    if (!d) { aevk_fail(AEVK_ERR_ARG, "device is null"); return NULL; }
    if (bytes == 0) { aevk_fail(AEVK_ERR_ARG, "a buffer needs at least one byte"); return NULL; }
    AevkBuffer* b = (AevkBuffer*)calloc(1, sizeof(*b));
    if (!b) { aevk_fail(AEVK_ERR_OOM, "out of memory"); return NULL; }
    b->dev = d;
    b->size = (VkDeviceSize)bytes;
    /* Every use this module has for a buffer: read and written by a compute
     * pass, read as a uniform, pulled from by a vertex shader or fetched as a
     * vertex stream, read as indirect draw commands, and copied. */
    int rc = aevk_make_buffer(d, (VkDeviceSize)bytes,
                              VK_BUFFER_USAGE_STORAGE_BUFFER_BIT |
                              VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT |
                              VK_BUFFER_USAGE_VERTEX_BUFFER_BIT |
                              VK_BUFFER_USAGE_INDEX_BUFFER_BIT |
                              VK_BUFFER_USAGE_INDIRECT_BUFFER_BIT |
                              VK_BUFFER_USAGE_TRANSFER_SRC_BIT |
                              VK_BUFFER_USAGE_TRANSFER_DST_BIT,
                              VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT |
                              VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
                              &b->buf, &b->mem);
    if (rc != AEVK_OK) { free(b); return NULL; }
    VkResult r = d->da.vkMapMemory(d->device, b->mem, 0, b->size, 0, &b->ptr);
    if (r != VK_SUCCESS) {
        aevk_fail(AEVK_ERR_OOM, "vkMapMemory failed (%d)", (int)r);
        aevk_buffer_destroy(b);
        return NULL;
    }
    /* Zeroed, so a shader reading a buffer the program never filled reads
     * zeros rather than whatever the allocation last held. */
    memset(b->ptr, 0, bytes);
    return b;
}

void aevk_buffer_destroy(AevkBuffer* b) {
    if (!b) return;
    AevkDevice* d = b->dev;
    if (d && d->device) {
        /* The GPU may still be reading it from a submitted frame or dispatch. */
        AEVK_MUTEX_LOCK(&d->lock);
        d->da.vkDeviceWaitIdle(d->device);
        if (b->ptr) d->da.vkUnmapMemory(d->device, b->mem);
        if (b->buf) d->da.vkDestroyBuffer(d->device, b->buf, NULL);
        if (b->mem) d->da.vkFreeMemory(d->device, b->mem, NULL);
        AEVK_MUTEX_UNLOCK(&d->lock);
    }
    free(b);
}

size_t aevk_buffer_size(const AevkBuffer* b) { return b ? (size_t)b->size : 0; }

int aevk_buffer_write(AevkBuffer* b, size_t offset, const void* data, size_t len) {
    aevk_clear_error();
    if (!b || !data) return aevk_fail(AEVK_ERR_ARG, "buffer or data is null");
    if (offset > (size_t)b->size || len > (size_t)b->size - offset) {
        return aevk_fail(AEVK_ERR_ARG, "writing %zu bytes at %zu overruns a %zu-byte buffer",
                         len, offset, (size_t)b->size);
    }
    memcpy((char*)b->ptr + offset, data, len);
    return AEVK_OK;
}

int aevk_buffer_read(AevkBuffer* b, size_t offset, void* out, size_t len) {
    aevk_clear_error();
    if (!b || !out) return aevk_fail(AEVK_ERR_ARG, "buffer or destination is null");
    if (offset > (size_t)b->size || len > (size_t)b->size - offset) {
        return aevk_fail(AEVK_ERR_ARG, "reading %zu bytes at %zu overruns a %zu-byte buffer",
                         len, offset, (size_t)b->size);
    }
    memcpy(out, (const char*)b->ptr + offset, len);
    return AEVK_OK;
}

struct AevkCompute {
    AevkDevice*           dev;
    VkShaderModule        module;
    VkDescriptorSetLayout set_layout;
    VkDescriptorPool      pool;
    VkDescriptorSet       set;
    VkPipelineLayout      layout;
    VkPipeline            pipeline;
    uint32_t              push_bytes;
    unsigned char         push[AEVK_MAX_PUSH];
    int                   declared[AEVK_MAX_DESC];
    VkDescriptorType      desc_type[AEVK_MAX_DESC];
    int                   written[AEVK_MAX_DESC];
    VkCommandBuffer       cmd;
    VkFence               fence;
    int                   submitted;
    uint64_t              timeout_ns;
    /* GPU timing (#2198): the dispatch's start and end timestamps, whether
     * the one in flight writes them, and the newest waited one's time. */
    VkQueryPool           timer_pool;
    int                   timing_on;
    int                   timed;
    double                gpu_ms;
};

void aevk_compute_destroy(AevkCompute* c) {
    if (!c) return;
    AevkDevice* d = c->dev;
    if (d && d->device) {
        AEVK_MUTEX_LOCK(&d->lock);
        d->da.vkDeviceWaitIdle(d->device);
        if (c->fence)      d->da.vkDestroyFence(d->device, c->fence, NULL);
        if (c->timer_pool) d->da.vkDestroyQueryPool(d->device, c->timer_pool, NULL);
        if (c->cmd)        d->da.vkFreeCommandBuffers(d->device, d->pool, 1, &c->cmd);
        if (c->pipeline)   d->da.vkDestroyPipeline(d->device, c->pipeline, NULL);
        if (c->layout)     d->da.vkDestroyPipelineLayout(d->device, c->layout, NULL);
        if (c->pool)       d->da.vkDestroyDescriptorPool(d->device, c->pool, NULL);
        if (c->set_layout) d->da.vkDestroyDescriptorSetLayout(d->device, c->set_layout, NULL);
        if (c->module)     d->da.vkDestroyShaderModule(d->device, c->module, NULL);
        AEVK_MUTEX_UNLOCK(&d->lock);
    }
    free(c);
}

AevkCompute* aevk_compute_create(AevkDevice* d, const void* spv, size_t len,
                                 const AevkBindings* bindings, int push_bytes) {
    aevk_clear_error();
    if (!d) { aevk_fail(AEVK_ERR_ARG, "device is null"); return NULL; }
    if (!spv) { aevk_fail(AEVK_ERR_ARG, "shader bytes are null"); return NULL; }
    if (len == 0 || (len % 4)) {
        aevk_fail(AEVK_ERR_SHADER, "SPIR-V length must be a non-zero multiple of 4 (got %zu)", len);
        return NULL;
    }
    if (push_bytes < 0 || push_bytes > AEVK_MAX_PUSH || (push_bytes % 4)) {
        aevk_fail(AEVK_ERR_ARG,
                  "push constant block must be 0..%d bytes and a multiple of 4 (got %d)",
                  AEVK_MAX_PUSH, push_bytes);
        return NULL;
    }

    AevkCompute* c = (AevkCompute*)calloc(1, sizeof(*c));
    if (!c) { aevk_fail(AEVK_ERR_OOM, "out of memory"); return NULL; }
    c->dev = d;
    c->push_bytes = (uint32_t)push_bytes;
    c->timeout_ns = aevk_default_timeout_ns(d);
    c->gpu_ms = -1.0;

    VkShaderModuleCreateInfo smi = {0};
    smi.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO;
    smi.codeSize = len;
    smi.pCode = (const uint32_t*)spv;
    VkResult r = d->da.vkCreateShaderModule(d->device, &smi, NULL, &c->module);
    if (r != VK_SUCCESS) { aevk_fail(AEVK_ERR_SHADER, "compute SPIR-V rejected (%d)", (int)r); goto fail; }

    if (bindings && bindings->count > 0) {
        /* The same declarations a graphics pipeline takes, visible to the
         * compute stage instead. */
        VkDescriptorSetLayoutBinding b[AEVK_MAX_DESC];
        uint32_t n_ub = 0, n_sb = 0, n_img = 0, n_si = 0;
        for (uint32_t i = 0; i < bindings->count; i++) {
            if (bindings->b[i].descriptorType == VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC) {
                aevk_fail(AEVK_ERR_ARG,
                          "binding %u is a dynamic uniform, which draws take and compute passes do not",
                          bindings->b[i].binding);
                goto fail;
            }
            b[i] = bindings->b[i];
            b[i].stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
            c->declared[b[i].binding] = 1;
            c->desc_type[b[i].binding] = b[i].descriptorType;
            if (b[i].descriptorType == VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER) n_ub++;
            else if (b[i].descriptorType == VK_DESCRIPTOR_TYPE_STORAGE_BUFFER) n_sb++;
            else if (b[i].descriptorType == VK_DESCRIPTOR_TYPE_STORAGE_IMAGE) n_si++;
            else n_img++;
        }
        VkDescriptorSetLayoutCreateInfo dli = {0};
        dli.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO;
        dli.bindingCount = bindings->count;
        dli.pBindings = b;
        r = d->da.vkCreateDescriptorSetLayout(d->device, &dli, NULL, &c->set_layout);
        if (r != VK_SUCCESS) { aevk_fail(AEVK_ERR_OOM, "vkCreateDescriptorSetLayout failed (%d)", (int)r); goto fail; }

        VkDescriptorPoolSize sizes[4];
        uint32_t nsizes = 0;
        if (n_si)  { sizes[nsizes].type = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
                     sizes[nsizes++].descriptorCount = n_si; }
        if (n_ub)  { sizes[nsizes].type = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
                     sizes[nsizes++].descriptorCount = n_ub; }
        if (n_sb)  { sizes[nsizes].type = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
                     sizes[nsizes++].descriptorCount = n_sb; }
        if (n_img) { sizes[nsizes].type = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
                     sizes[nsizes++].descriptorCount = n_img; }
        VkDescriptorPoolCreateInfo dpi = {0};
        dpi.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO;
        dpi.maxSets = 1;
        dpi.poolSizeCount = nsizes;
        dpi.pPoolSizes = sizes;
        r = d->da.vkCreateDescriptorPool(d->device, &dpi, NULL, &c->pool);
        if (r != VK_SUCCESS) { aevk_fail(AEVK_ERR_OOM, "vkCreateDescriptorPool failed (%d)", (int)r); goto fail; }
        VkDescriptorSetAllocateInfo dsi = {0};
        dsi.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO;
        dsi.descriptorPool = c->pool;
        dsi.descriptorSetCount = 1;
        dsi.pSetLayouts = &c->set_layout;
        r = d->da.vkAllocateDescriptorSets(d->device, &dsi, &c->set);
        if (r != VK_SUCCESS) { aevk_fail(AEVK_ERR_OOM, "vkAllocateDescriptorSets failed (%d)", (int)r); goto fail; }
    }

    VkPushConstantRange pcr = {0};
    pcr.stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
    pcr.size = (uint32_t)push_bytes;
    VkPipelineLayoutCreateInfo pli = {0};
    pli.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO;
    if (c->set_layout) { pli.setLayoutCount = 1; pli.pSetLayouts = &c->set_layout; }
    if (push_bytes > 0) { pli.pushConstantRangeCount = 1; pli.pPushConstantRanges = &pcr; }
    r = d->da.vkCreatePipelineLayout(d->device, &pli, NULL, &c->layout);
    if (r != VK_SUCCESS) { aevk_fail(AEVK_ERR_OOM, "vkCreatePipelineLayout failed (%d)", (int)r); goto fail; }

    VkComputePipelineCreateInfo cpi = {0};
    cpi.sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO;
    cpi.stage.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    cpi.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
    cpi.stage.module = c->module;
    cpi.stage.pName = "main";
    cpi.layout = c->layout;
    r = d->da.vkCreateComputePipelines(d->device, VK_NULL_HANDLE, 1, &cpi, NULL, &c->pipeline);
    if (r != VK_SUCCESS) {
        aevk_fail(r == VK_ERROR_OUT_OF_HOST_MEMORY ? AEVK_ERR_OOM : AEVK_ERR_SHADER,
                  "vkCreateComputePipelines failed (%d)", (int)r);
        goto fail;
    }

    AEVK_MUTEX_LOCK(&d->lock);
    VkCommandBufferAllocateInfo cai = {0};
    cai.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
    cai.commandPool = d->pool;
    cai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    cai.commandBufferCount = 1;
    r = d->da.vkAllocateCommandBuffers(d->device, &cai, &c->cmd);
    AEVK_MUTEX_UNLOCK(&d->lock);
    if (r != VK_SUCCESS) { aevk_fail(AEVK_ERR_OOM, "vkAllocateCommandBuffers failed (%d)", (int)r); goto fail; }
    VkFenceCreateInfo fci = {0};
    fci.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO;
    r = d->da.vkCreateFence(d->device, &fci, NULL, &c->fence);
    if (r != VK_SUCCESS) { aevk_fail(AEVK_ERR_OOM, "vkCreateFence failed (%d)", (int)r); goto fail; }
    return c;

fail:
    aevk_compute_destroy(c);
    return NULL;
}

static int aevk_compute_check_binding(AevkCompute* c, int binding) {
    if (!c) return aevk_fail(AEVK_ERR_ARG, "compute is null");
    if (binding < 0 || binding >= AEVK_MAX_DESC) {
        return aevk_fail(AEVK_ERR_ARG, "binding must be 0..%d", AEVK_MAX_DESC - 1);
    }
    if (!c->declared[binding]) return aevk_fail(AEVK_ERR_ARG, "binding %d was not declared", binding);
    if (c->submitted) {
        return aevk_fail(AEVK_ERR_ARG, "a dispatch is in flight: compute_wait before rebinding");
    }
    return AEVK_OK;
}

int aevk_compute_set_buffer(AevkCompute* c, int binding, AevkBuffer* buf) {
    aevk_clear_error();
    int rc = aevk_compute_check_binding(c, binding);
    if (rc != AEVK_OK) return rc;
    if (!buf) return aevk_fail(AEVK_ERR_ARG, "buffer is null");
    if (buf->dev != c->dev) return aevk_fail(AEVK_ERR_ARG, "the buffer belongs to another device");
    VkDescriptorType ty = c->desc_type[binding];
    if (ty != VK_DESCRIPTOR_TYPE_STORAGE_BUFFER && ty != VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER) {
        return aevk_fail(AEVK_ERR_ARG, "binding %d is declared as a texture, not a buffer", binding);
    }
    VkDescriptorBufferInfo bi = {0};
    bi.buffer = buf->buf;
    bi.range = VK_WHOLE_SIZE;
    VkWriteDescriptorSet w = {0};
    w.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
    w.dstSet = c->set;
    w.dstBinding = (uint32_t)binding;
    w.descriptorCount = 1;
    w.descriptorType = ty;
    w.pBufferInfo = &bi;
    c->dev->da.vkUpdateDescriptorSets(c->dev->device, 1, &w, 0, NULL);
    c->written[binding] = 1;
    return AEVK_OK;
}

int aevk_compute_set_texture(AevkCompute* c, int binding, AevkTexture* tex) {
    aevk_clear_error();
    int rc = aevk_compute_check_binding(c, binding);
    if (rc != AEVK_OK) return rc;
    if (!tex) return aevk_fail(AEVK_ERR_ARG, "texture is null");
    if (tex->dev != c->dev) return aevk_fail(AEVK_ERR_ARG, "the texture belongs to another device");
    if (c->desc_type[binding] != VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER) {
        return aevk_fail(AEVK_ERR_ARG, "binding %d is not declared as a sampled texture", binding);
    }
    if (!tex->uploaded) {
        return aevk_fail(AEVK_ERR_ARG, "texture has no pixels yet, upload before binding");
    }
    VkDescriptorImageInfo ii = {0};
    ii.sampler = tex->sampler;
    ii.imageView = tex->view;
    ii.imageLayout = tex->storage ? VK_IMAGE_LAYOUT_GENERAL : VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    VkWriteDescriptorSet w = {0};
    w.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
    w.dstSet = c->set;
    w.dstBinding = (uint32_t)binding;
    w.descriptorCount = 1;
    w.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
    w.pImageInfo = &ii;
    c->dev->da.vkUpdateDescriptorSets(c->dev->device, 1, &w, 0, NULL);
    c->written[binding] = 1;
    return AEVK_OK;
}

/* Binds a storage texture for the pass to write (#2388). Draws that sample it
 * after the dispatch see what it wrote: the dispatch's closing barrier makes
 * its writes visible to every later shader read. */
int aevk_compute_set_storage_texture(AevkCompute* c, int binding, AevkTexture* tex) {
    aevk_clear_error();
    int rc = aevk_compute_check_binding(c, binding);
    if (rc != AEVK_OK) return rc;
    if (!tex) return aevk_fail(AEVK_ERR_ARG, "texture is null");
    if (tex->dev != c->dev) return aevk_fail(AEVK_ERR_ARG, "the texture belongs to another device");
    if (c->desc_type[binding] != VK_DESCRIPTOR_TYPE_STORAGE_IMAGE) {
        return aevk_fail(AEVK_ERR_ARG, "binding %d is not declared as a storage texture", binding);
    }
    if (!tex->storage) {
        return aevk_fail(AEVK_ERR_ARG, "the texture was not made with texture_create_storage");
    }
    VkDescriptorImageInfo ii = {0};
    ii.imageView = tex->view;
    ii.imageLayout = VK_IMAGE_LAYOUT_GENERAL;
    VkWriteDescriptorSet w = {0};
    w.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
    w.dstSet = c->set;
    w.dstBinding = (uint32_t)binding;
    w.descriptorCount = 1;
    w.descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
    w.pImageInfo = &ii;
    c->dev->da.vkUpdateDescriptorSets(c->dev->device, 1, &w, 0, NULL);
    c->written[binding] = 1;
    return AEVK_OK;
}

int aevk_compute_set_push(AevkCompute* c, const void* data, size_t len) {
    aevk_clear_error();
    if (!c) return aevk_fail(AEVK_ERR_ARG, "compute is null");
    if (len > c->push_bytes) {
        return aevk_fail(AEVK_ERR_ARG, "the pipeline declared %u push bytes, got %zu",
                         c->push_bytes, len);
    }
    if (len > 0 && !data) return aevk_fail(AEVK_ERR_ARG, "push data is null");
    if (len > 0) memcpy(c->push, data, len);
    return AEVK_OK;
}

int aevk_compute_set_timeout_ms(AevkCompute* c, int ms) {
    aevk_clear_error();
    if (!c) return aevk_fail(AEVK_ERR_ARG, "compute is null");
    if (ms <= 0) return aevk_fail(AEVK_ERR_ARG, "timeout must be positive (got %d)", ms);
    c->timeout_ns = (uint64_t)ms * 1000000ull;
    return AEVK_OK;
}

/* THE DEVICE LOCK IS HELD. */
static int aevk_compute_wait_locked(AevkCompute* c) {
    if (!c->submitted) return AEVK_OK;
    AevkDevice* d = c->dev;
    VkResult vr = d->da.vkWaitForFences(d->device, 1, &c->fence, VK_TRUE, c->timeout_ns);
    if (vr == VK_TIMEOUT) {
        return aevk_fail(AEVK_ERR_DEVICE_LOST, "the dispatch did not finish within %llu ms",
                         (unsigned long long)(c->timeout_ns / 1000000ull));
    }
    if (vr != VK_SUCCESS) {
        return aevk_fail(vr == VK_ERROR_DEVICE_LOST ? AEVK_ERR_DEVICE_LOST : AEVK_ERR_OOM,
                         "vkWaitForFences failed (%d)", (int)vr);
    }
    c->submitted = 0;
    if (c->timed && c->timer_pool) c->gpu_ms = aevk_read_timer(d, c->timer_pool, 0);
    return AEVK_OK;
}

/* GPU timing for a compute pass (#2198): each dispatch writes a timestamp as
 * it starts and one as it ends, and compute_gpu_ms reports the time between
 * them for the newest dispatch waited for. */
int aevk_compute_set_timing(AevkCompute* c, int on) {
    aevk_clear_error();
    if (!c) return aevk_fail(AEVK_ERR_ARG, "compute is null");
    on = on ? 1 : 0;
    AevkDevice* d = c->dev;
    AEVK_MUTEX_LOCK(&d->lock);
    int rc = AEVK_OK;
    if (on && !c->timer_pool) rc = aevk_make_timer_pool(d, 2, &c->timer_pool);
    if (rc == AEVK_OK) {
        c->timing_on = on;
        c->gpu_ms = -1.0;
    }
    AEVK_MUTEX_UNLOCK(&d->lock);
    return rc;
}

double aevk_compute_gpu_ms(const AevkCompute* c) {
    return (c && c->timing_on) ? c->gpu_ms : -1.0;
}

/* Records and submits one dispatch of gx * gy * gz work groups without
 * waiting. The buffers it writes are readable once compute_wait returns. */
int aevk_dispatch_async(AevkCompute* c, int gx, int gy, int gz) {
    aevk_clear_error();
    if (!c) return aevk_fail(AEVK_ERR_ARG, "compute is null");
    AevkDevice* d = c->dev;
    if (gx <= 0 || gy <= 0 || gz <= 0) {
        return aevk_fail(AEVK_ERR_ARG, "work group counts must be positive, got %d x %d x %d",
                         gx, gy, gz);
    }
    if ((uint32_t)gx > d->max_groups[0] || (uint32_t)gy > d->max_groups[1] ||
        (uint32_t)gz > d->max_groups[2]) {
        return aevk_fail(AEVK_ERR_UNSUPPORTED,
                         "%d x %d x %d work groups exceeds the device limit of %u x %u x %u",
                         gx, gy, gz, d->max_groups[0], d->max_groups[1], d->max_groups[2]);
    }
    /* A descriptor never written has no defined contents, and a software
     * rasteriser dereferences it as it is bound: refuse, and say which. */
    for (int i = 0; i < AEVK_MAX_DESC; i++) {
        if (c->declared[i] && !c->written[i]) {
            return aevk_fail(AEVK_ERR_ARG, "binding %d was declared but never set", i);
        }
    }

    AEVK_MUTEX_LOCK(&d->lock);
    int rc = aevk_compute_wait_locked(c);
    if (rc != AEVK_OK) { AEVK_MUTEX_UNLOCK(&d->lock); return rc; }

    VkCommandBuffer cmd = c->cmd;
    VkResult vr = d->da.vkResetCommandBuffer(cmd, 0);
    VkCommandBufferBeginInfo bi = {0};
    bi.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
    bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    if (vr == VK_SUCCESS) vr = d->da.vkBeginCommandBuffer(cmd, &bi);
    if (vr != VK_SUCCESS) {
        AEVK_MUTEX_UNLOCK(&d->lock);
        return aevk_fail(AEVK_ERR_OOM, "cannot begin the dispatch (%d)", (int)vr);
    }
    c->timed = c->timing_on && c->timer_pool;
    if (c->timed) {
        d->da.vkCmdResetQueryPool(cmd, c->timer_pool, 0, 2);
        d->da.vkCmdWriteTimestamp(cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, c->timer_pool, 0);
    }

    /* Earlier work on the queue that read or wrote these buffers (a draw
     * pulling vertices from one, the previous dispatch) finishes first. */
    VkMemoryBarrier before = {0};
    before.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER;
    before.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
    before.dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT;
    d->da.vkCmdPipelineBarrier(cmd,
                               VK_PIPELINE_STAGE_DRAW_INDIRECT_BIT |
                               VK_PIPELINE_STAGE_VERTEX_INPUT_BIT |
                               VK_PIPELINE_STAGE_VERTEX_SHADER_BIT |
                               VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT |
                               VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                               VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                               0, 1, &before, 0, NULL, 0, NULL);
    d->da.vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, c->pipeline);
    if (c->set) {
        d->da.vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, c->layout, 0, 1,
                                      &c->set, 0, NULL);
    }
    if (c->push_bytes > 0) {
        d->da.vkCmdPushConstants(cmd, c->layout, VK_SHADER_STAGE_COMPUTE_BIT, 0,
                                 c->push_bytes, c->push);
    }
    d->da.vkCmdDispatch(cmd, (uint32_t)gx, (uint32_t)gy, (uint32_t)gz);
    /* The results are for the host (read back after the fence) and for any
     * later draw that reads the buffers as indirect commands, vertices,
     * indices, uniforms or storage. */
    VkMemoryBarrier after = {0};
    after.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER;
    after.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
    after.dstAccessMask = VK_ACCESS_HOST_READ_BIT | VK_ACCESS_SHADER_READ_BIT |
                          VK_ACCESS_INDIRECT_COMMAND_READ_BIT |
                          VK_ACCESS_VERTEX_ATTRIBUTE_READ_BIT | VK_ACCESS_INDEX_READ_BIT |
                          VK_ACCESS_UNIFORM_READ_BIT;
    d->da.vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                               VK_PIPELINE_STAGE_HOST_BIT |
                               VK_PIPELINE_STAGE_DRAW_INDIRECT_BIT |
                               VK_PIPELINE_STAGE_VERTEX_INPUT_BIT |
                               VK_PIPELINE_STAGE_VERTEX_SHADER_BIT |
                               VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT |
                               VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                               0, 1, &after, 0, NULL, 0, NULL);
    if (c->timed) {
        d->da.vkCmdWriteTimestamp(cmd, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, c->timer_pool, 1);
    }
    vr = d->da.vkEndCommandBuffer(cmd);
    if (vr == VK_SUCCESS) vr = d->da.vkResetFences(d->device, 1, &c->fence);
    if (vr == VK_SUCCESS) {
        VkSubmitInfo si = {0};
        si.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
        si.commandBufferCount = 1;
        si.pCommandBuffers = &cmd;
        vr = d->da.vkQueueSubmit(d->queue, 1, &si, c->fence);
    }
    if (vr == VK_SUCCESS) c->submitted = 1;
    AEVK_MUTEX_UNLOCK(&d->lock);
    if (vr != VK_SUCCESS) {
        return aevk_fail(vr == VK_ERROR_DEVICE_LOST ? AEVK_ERR_DEVICE_LOST : AEVK_ERR_OOM,
                         "the dispatch could not be submitted (%d)", (int)vr);
    }
    return AEVK_OK;
}

int aevk_compute_wait(AevkCompute* c) {
    aevk_clear_error();
    if (!c) return aevk_fail(AEVK_ERR_ARG, "compute is null");
    AEVK_MUTEX_LOCK(&c->dev->lock);
    int rc = aevk_compute_wait_locked(c);
    AEVK_MUTEX_UNLOCK(&c->dev->lock);
    return rc;
}

int aevk_dispatch(AevkCompute* c, int gx, int gy, int gz) {
    int rc = aevk_dispatch_async(c, gx, gy, gz);
    if (rc != AEVK_OK) return rc;
    return aevk_compute_wait(c);
}

/* ------------------------------------------------------------------------ */
/* Presentation (#1505)                                                      */
/* ------------------------------------------------------------------------ */

/* Frames the presentation path keeps in flight: the CPU records and submits
 * frame N+1 while the GPU copies frame N into its swapchain image. */
#define AEVK_PRESENT_FRAMES 2

typedef struct {
    VkCommandBuffer cmd;
    VkFence         fence;
    VkSemaphore     acquired;   /* signalled when the image is ours to write */
    int             submitted;
} AevkPresentFrame;

struct AevkSwapchain {
    AevkDevice*      dev;
    int              kind;
    VkSurfaceKHR     surface;
    VkSwapchainKHR   swapchain;
    VkFormat         format;
    VkColorSpaceKHR  color_space;
    VkFormatFeatureFlags features;   /* optimal-tiling features of `format` */
    int              srgb;           /* the encoding `format` was chosen for */
    uint32_t         width, height;  /* 0 x 0 while the window has no area */
    uint32_t         want_w, want_h;
    int              vsync;
    int              stale;          /* rebuild before the next acquire */
    uint32_t         image_count;
    VkImage*         images;
    /* One per swapchain IMAGE, not per frame: the semaphore a present waits
     * on may only be reused once that image has been acquired again, which is
     * what indexing by image guarantees and indexing by frame does not. */
    VkSemaphore*     rendered;
    AevkPresentFrame frames[AEVK_PRESENT_FRAMES];
    int              frame;
    uint64_t         timeout_ns;
    long long        presented;
};

static int aevk_format_is_srgb(VkFormat f) {
    return f == VK_FORMAT_R8G8B8A8_SRGB || f == VK_FORMAT_B8G8R8A8_SRGB;
}

/* An sRGB target's bytes are already display-encoded; so are a UNORM
 * target's, by the convention that shaders writing to one write display
 * values. A float target holds linear light, which an sRGB swapchain encodes
 * on the way in; a UNORM one would show it too dark. So the swapchain's
 * encoding follows the target's: sRGB for sRGB and float, UNORM for UNORM. */
static int aevk_target_wants_srgb_display(VkFormat f) {
    return aevk_format_is_srgb(f) ||
           f == VK_FORMAT_R16G16B16A16_SFLOAT || f == VK_FORMAT_R32G32B32A32_SFLOAT;
}

#if defined(AEVK_HAVE_METAL_SURFACE)
#include <pthread.h>
#include <objc/runtime.h>

/* An NSView presents through a CAMetalLayer, and AppKit gives a view one only
 * when asked. Done through the Objective-C runtime so this file stays C and
 * needs no framework on the link line: libobjc and QuartzCore are opened the
 * way the loader is. Returns the view's layer (made and attached when it had
 * none) or NULL with the reason set. */
static void* aevk_metal_layer_for_view(void* view) {
    static void* objc;
    static void* quartz;
    if (!objc) objc = AEVK_DLOPEN("/usr/lib/libobjc.A.dylib");
    if (!quartz) quartz = AEVK_DLOPEN("/System/Library/Frameworks/QuartzCore.framework/QuartzCore");
    if (!objc || !quartz) {
        aevk_fail(AEVK_ERR_UNSUPPORTED, "cannot load libobjc or QuartzCore");
        return NULL;
    }
    Class (*get_class)(const char*) = (Class (*)(const char*))AEVK_DLSYM(objc, "objc_getClass");
    SEL (*sel)(const char*) = (SEL (*)(const char*))AEVK_DLSYM(objc, "sel_registerName");
    void* send = AEVK_DLSYM(objc, "objc_msgSend");
    void* (*pool_push)(void) = (void* (*)(void))AEVK_DLSYM(objc, "objc_autoreleasePoolPush");
    void (*pool_pop)(void*) = (void (*)(void*))AEVK_DLSYM(objc, "objc_autoreleasePoolPop");
    if (!get_class || !sel || !send || !pool_push || !pool_pop) {
        aevk_fail(AEVK_ERR_UNSUPPORTED, "the Objective-C runtime is missing an entry point");
        return NULL;
    }
    Class metal_layer = get_class("CAMetalLayer");
    if (!metal_layer) {
        aevk_fail(AEVK_ERR_UNSUPPORTED, "QuartzCore has no CAMetalLayer");
        return NULL;
    }

    void* pool = pool_push();
    id v = (id)view;
    id layer = ((id (*)(id, SEL))send)(v, sel("layer"));
    if (!layer || !((BOOL (*)(id, SEL, Class))send)(layer, sel("isKindOfClass:"), metal_layer)) {
        /* Layer-HOSTING, not layer-backed: set the layer before asking for
         * one, so AppKit uses ours and never draws into it. */
        layer = ((id (*)(id, SEL))send)((id)metal_layer, sel("layer"));
        ((void (*)(id, SEL, id))send)(v, sel("setLayer:"), layer);
        ((void (*)(id, SEL, BOOL))send)(v, sel("setWantsLayer:"), (BOOL)1);
    }
    /* Pixels, not points: without the backing scale a Retina window gets a
     * swapchain at half its resolution. */
    id win = ((id (*)(id, SEL))send)(v, sel("window"));
    if (win) {
        double scale = ((double (*)(id, SEL))send)(win, sel("backingScaleFactor"));
        if (scale > 0.0) ((void (*)(id, SEL, double))send)(layer, sel("setContentsScale:"), scale);
    }
    pool_pop(pool);   /* the view holds the layer now */
    return (void*)layer;
}
#endif

static const char* aevk_window_kind_name(int kind) {
    switch (kind) {
        case AEVK_WINDOW_WIN32:       return "a Win32 window (VK_KHR_win32_surface)";
        case AEVK_WINDOW_NSVIEW:      return "an NSView (VK_EXT_metal_surface)";
        case AEVK_WINDOW_X11:         return "an X11 window (VK_KHR_xlib_surface)";
        case AEVK_WINDOW_WAYLAND:     return "a Wayland surface (VK_KHR_wayland_surface)";
        case AEVK_WINDOW_METAL_LAYER: return "a CAMetalLayer (VK_EXT_metal_surface)";
        case AEVK_WINDOW_ANDROID:     return "an Android ANativeWindow (VK_KHR_android_surface)";
        default:                      return "an unknown kind of window";
    }
}

/* The instance extension a window kind's surface needs, "" for a kind that
 * is none of 1..6. What a program driving contrib.vulkan.vk enables on its
 * own instance before asking for a surface over that kind of window. */
static const char* aevk_surface_extension(int kind) {
    switch (kind) {
        case AEVK_WINDOW_WIN32:       return "VK_KHR_win32_surface";
        case AEVK_WINDOW_NSVIEW:
        case AEVK_WINDOW_METAL_LAYER: return "VK_EXT_metal_surface";
        case AEVK_WINDOW_X11:         return "VK_KHR_xlib_surface";
        case AEVK_WINDOW_WAYLAND:     return "VK_KHR_wayland_surface";
        case AEVK_WINDOW_ANDROID:     return "VK_KHR_android_surface";
        default:                      return "";
    }
}

/* The surface for one window on `inst`, by kind, through the platform create
 * function `gipa` resolves on that instance (#2199): NULL when this build has
 * no headers for the kind or the instance was created without its extension,
 * which the failure names. Shared by the module's own swapchain and by
 * contrib.vulkan.vk's surface_create, whose instance is the caller's. No
 * device lock is needed: a surface belongs to the instance and touches no
 * queue. */
static int aevk_surface_for_instance(VkInstance inst, PFN_vkGetInstanceProcAddr gipa,
                                     int kind, void* display, void* window,
                                     VkSurfaceKHR* out) {
    /* Only the X11 and Wayland kinds take a display connection. */
    (void)display;
    if (kind < AEVK_WINDOW_WIN32 || kind > AEVK_WINDOW_ANDROID) {
        return aevk_fail(AEVK_ERR_ARG, "window kind %d is not one of 1..6", kind);
    }
    if (!inst) return aevk_fail(AEVK_ERR_ARG, "instance is null");
    if (!window) return aevk_fail(AEVK_ERR_ARG, "window handle is null");
    /* Resolved per call rather than kept: the instance is the caller's and
     * a program may hold several. gipa(inst, name) is NULL both for an
     * extension this build never compiled in and for one the instance did
     * not enable, and the message covers both. */
    PFN_vkVoidFunction create = NULL;
    switch (kind) {
#if defined(AEVK_HAVE_WIN32_SURFACE)
        case AEVK_WINDOW_WIN32:       create = gipa(inst, "vkCreateWin32SurfaceKHR"); break;
#endif
#if defined(AEVK_HAVE_METAL_SURFACE)
        case AEVK_WINDOW_NSVIEW:
        case AEVK_WINDOW_METAL_LAYER: create = gipa(inst, "vkCreateMetalSurfaceEXT"); break;
#endif
#if defined(AEVK_HAVE_WAYLAND_SURFACE)
        case AEVK_WINDOW_WAYLAND:     create = gipa(inst, "vkCreateWaylandSurfaceKHR"); break;
#endif
#if defined(AEVK_HAVE_XLIB_SURFACE)
        case AEVK_WINDOW_X11:         create = gipa(inst, "vkCreateXlibSurfaceKHR"); break;
#endif
#if defined(AEVK_HAVE_ANDROID_SURFACE)
        case AEVK_WINDOW_ANDROID:     create = gipa(inst, "vkCreateAndroidSurfaceKHR"); break;
#endif
        default:                      break;
    }
    if (!create) {
        return aevk_fail(AEVK_ERR_UNSUPPORTED,
                         "cannot make a surface for %s: this build or instance has no %s",
                         aevk_window_kind_name(kind), aevk_surface_extension(kind));
    }
    VkResult r = VK_ERROR_EXTENSION_NOT_PRESENT;
    switch (kind) {
#if defined(AEVK_HAVE_WIN32_SURFACE)
        case AEVK_WINDOW_WIN32: {
            VkWin32SurfaceCreateInfoKHR ci = {0};
            ci.sType = VK_STRUCTURE_TYPE_WIN32_SURFACE_CREATE_INFO_KHR;
            ci.hinstance = (HINSTANCE)GetWindowLongPtrW((HWND)window, GWLP_HINSTANCE);
            ci.hwnd = (HWND)window;
            r = ((PFN_vkCreateWin32SurfaceKHR)create)(inst, &ci, NULL, out);
            break;
        }
#endif
#if defined(AEVK_HAVE_METAL_SURFACE)
        case AEVK_WINDOW_NSVIEW:
        case AEVK_WINDOW_METAL_LAYER: {
            void* layer = window;
            if (kind == AEVK_WINDOW_NSVIEW) {
                if (!pthread_main_np()) {
                    return aevk_fail(AEVK_ERR_ARG,
                                     "an NSView can only be given a Metal layer on the main thread");
                }
                layer = aevk_metal_layer_for_view(window);
                if (!layer) return AEVK_ERR_UNSUPPORTED;
            }
            VkMetalSurfaceCreateInfoEXT ci = {0};
            ci.sType = VK_STRUCTURE_TYPE_METAL_SURFACE_CREATE_INFO_EXT;
            ci.pLayer = (const CAMetalLayer*)layer;
            r = ((PFN_vkCreateMetalSurfaceEXT)create)(inst, &ci, NULL, out);
            break;
        }
#endif
#if defined(AEVK_HAVE_WAYLAND_SURFACE)
        case AEVK_WINDOW_WAYLAND: {
            if (!display) return aevk_fail(AEVK_ERR_ARG, "a Wayland surface needs its wl_display");
            VkWaylandSurfaceCreateInfoKHR ci = {0};
            ci.sType = VK_STRUCTURE_TYPE_WAYLAND_SURFACE_CREATE_INFO_KHR;
            ci.display = (struct wl_display*)display;
            ci.surface = (struct wl_surface*)window;
            r = ((PFN_vkCreateWaylandSurfaceKHR)create)(inst, &ci, NULL, out);
            break;
        }
#endif
#if defined(AEVK_HAVE_XLIB_SURFACE)
        case AEVK_WINDOW_X11: {
            if (!display) return aevk_fail(AEVK_ERR_ARG, "an X11 window needs its Display");
            VkXlibSurfaceCreateInfoKHR ci = {0};
            ci.sType = VK_STRUCTURE_TYPE_XLIB_SURFACE_CREATE_INFO_KHR;
            ci.dpy = (Display*)display;
            ci.window = (Window)(uintptr_t)window;
            r = ((PFN_vkCreateXlibSurfaceKHR)create)(inst, &ci, NULL, out);
            break;
        }
#endif
#if defined(AEVK_HAVE_ANDROID_SURFACE)
        case AEVK_WINDOW_ANDROID: {
            VkAndroidSurfaceCreateInfoKHR ci = {0};
            ci.sType = VK_STRUCTURE_TYPE_ANDROID_SURFACE_CREATE_INFO_KHR;
            ci.window = (struct ANativeWindow*)window;
            r = ((PFN_vkCreateAndroidSurfaceKHR)create)(inst, &ci, NULL, out);
            break;
        }
#endif
        default:
            break;
    }
    if (r != VK_SUCCESS) {
        return aevk_fail(AEVK_ERR_UNSUPPORTED, "cannot make a surface for %s (VkResult %d)",
                         aevk_window_kind_name(kind), (int)r);
    }
    return AEVK_OK;
}

/* The surface for one window on the module's own device: its instance
 * enabled every surface extension the loader offered, and `surface_kinds`
 * records which kinds that made presentable. */
static int aevk_make_surface(AevkDevice* d, int kind, void* display, void* window,
                             VkSurfaceKHR* out) {
    if (kind < AEVK_WINDOW_WIN32 || kind > AEVK_WINDOW_ANDROID) {
        return aevk_fail(AEVK_ERR_ARG, "window kind %d is not one of 1..6", kind);
    }
    if (!(d->surface_kinds & (1u << kind))) {
        return aevk_fail(AEVK_ERR_UNSUPPORTED, "this build and loader cannot present to %s",
                         aevk_window_kind_name(kind));
    }
    return aevk_surface_for_instance(d->instance, g_gipa, kind, display, window, out);
}

/* The image format, from what the surface offers: 8-bit BGRA or RGBA in the
 * encoding the presented target uses, preferring one the device can blit
 * into, since that is how a frame reaches it. A surface offering neither
 * (possible, if unusual) gets its first format and a blit that converts. */
static int aevk_sc_pick_format(AevkSwapchain* sc) {
    AevkDevice* d = sc->dev;
    uint32_t n = 0;
    VkResult r = d->ia.vkGetPhysicalDeviceSurfaceFormatsKHR(d->phys, sc->surface, &n, NULL);
    if (r != VK_SUCCESS || n == 0) {
        return aevk_fail(AEVK_ERR_UNSUPPORTED, "the surface offers no formats (%d)", (int)r);
    }
    VkSurfaceFormatKHR* fmts = (VkSurfaceFormatKHR*)calloc(n, sizeof(*fmts));
    if (!fmts) return aevk_fail(AEVK_ERR_OOM, "out of memory");
    r = d->ia.vkGetPhysicalDeviceSurfaceFormatsKHR(d->phys, sc->surface, &n, fmts);
    if (r != VK_SUCCESS || n == 0) {
        free(fmts);
        return aevk_fail(AEVK_ERR_UNSUPPORTED, "the surface offers no formats (%d)", (int)r);
    }

    const VkFormat wanted[2] = {
        sc->srgb ? VK_FORMAT_B8G8R8A8_SRGB : VK_FORMAT_B8G8R8A8_UNORM,
        sc->srgb ? VK_FORMAT_R8G8B8A8_SRGB : VK_FORMAT_R8G8B8A8_UNORM,
    };
    VkFormat pick = VK_FORMAT_UNDEFINED;
    VkColorSpaceKHR space = VK_COLOR_SPACE_SRGB_NONLINEAR_KHR;
    if (n == 1 && fmts[0].format == VK_FORMAT_UNDEFINED) {
        /* "Any format": the surface imposes none. */
        pick = wanted[0];
        space = fmts[0].colorSpace;
    }
    for (int pass = 0; pass < 2 && pick == VK_FORMAT_UNDEFINED; pass++) {
        for (int w = 0; w < 2 && pick == VK_FORMAT_UNDEFINED; w++) {
            for (uint32_t i = 0; i < n; i++) {
                if (fmts[i].format != wanted[w] ||
                    fmts[i].colorSpace != VK_COLOR_SPACE_SRGB_NONLINEAR_KHR) continue;
                VkFormatProperties fp;
                d->ia.vkGetPhysicalDeviceFormatProperties(d->phys, fmts[i].format, &fp);
                if (pass == 0 && !(fp.optimalTilingFeatures & VK_FORMAT_FEATURE_BLIT_DST_BIT)) continue;
                pick = fmts[i].format;
                space = fmts[i].colorSpace;
                break;
            }
        }
    }
    if (pick == VK_FORMAT_UNDEFINED) {
        pick = fmts[0].format;
        space = fmts[0].colorSpace;
    }
    free(fmts);

    VkFormatProperties fp;
    d->ia.vkGetPhysicalDeviceFormatProperties(d->phys, pick, &fp);
    sc->format = pick;
    sc->color_space = space;
    sc->features = fp.optimalTilingFeatures;
    return AEVK_OK;
}

static void aevk_sc_free_images(AevkSwapchain* sc) {
    AevkDevice* d = sc->dev;
    if (sc->rendered) {
        for (uint32_t i = 0; i < sc->image_count; i++) {
            if (sc->rendered[i]) d->da.vkDestroySemaphore(d->device, sc->rendered[i], NULL);
        }
    }
    free(sc->rendered);
    free(sc->images);
    sc->rendered = NULL;
    sc->images = NULL;
    sc->image_count = 0;
}

/* (Re)creates the swapchain at the surface's current size. THE DEVICE LOCK
 * MUST BE HELD and the device idle: the old images, and the semaphores the
 * presentation engine waits on, are released here.
 *
 * A window with no area (minimised) leaves the swapchain absent and the size
 * 0 x 0, which aevk_present treats as "nothing to show" rather than as an
 * error. */
static int aevk_sc_build(AevkSwapchain* sc) {
    AevkDevice* d = sc->dev;
    int rc = aevk_sc_pick_format(sc);
    if (rc != AEVK_OK) return rc;

    VkSurfaceCapabilitiesKHR caps;
    VkResult r = d->ia.vkGetPhysicalDeviceSurfaceCapabilitiesKHR(d->phys, sc->surface, &caps);
    if (r != VK_SUCCESS) {
        return aevk_fail(r == VK_ERROR_SURFACE_LOST_KHR ? AEVK_ERR_DEVICE_LOST : AEVK_ERR_UNSUPPORTED,
                         "cannot read the surface's capabilities (%d)", (int)r);
    }

    VkExtent2D extent = caps.currentExtent;
    if (extent.width == 0xFFFFFFFFu) {
        /* The window system leaves the size to us (Wayland). */
        extent.width = sc->want_w;
        extent.height = sc->want_h;
        if (extent.width < caps.minImageExtent.width) extent.width = caps.minImageExtent.width;
        if (extent.height < caps.minImageExtent.height) extent.height = caps.minImageExtent.height;
        if (extent.width > caps.maxImageExtent.width) extent.width = caps.maxImageExtent.width;
        if (extent.height > caps.maxImageExtent.height) extent.height = caps.maxImageExtent.height;
    }

    VkSwapchainKHR old = sc->swapchain;
    if (extent.width == 0 || extent.height == 0) {
        if (old) d->da.vkDestroySwapchainKHR(d->device, old, NULL);
        aevk_sc_free_images(sc);
        sc->swapchain = VK_NULL_HANDLE;
        sc->width = 0;
        sc->height = 0;
        sc->stale = 0;
        return AEVK_OK;
    }

    if (!(caps.supportedUsageFlags & VK_IMAGE_USAGE_TRANSFER_DST_BIT)) {
        return aevk_fail(AEVK_ERR_UNSUPPORTED,
                         "the surface's images cannot be written by a transfer");
    }

    /* One more than the minimum, so acquiring never has to wait for the
     * presentation engine to release the image on screen. */
    uint32_t count = caps.minImageCount + 1;
    if (count < 2) count = 2;
    if (caps.maxImageCount > 0 && count > caps.maxImageCount) count = caps.maxImageCount;

    VkPresentModeKHR mode = VK_PRESENT_MODE_FIFO_KHR;   /* always offered */
    if (!sc->vsync) {
        uint32_t nm = 0;
        if (d->ia.vkGetPhysicalDeviceSurfacePresentModesKHR(d->phys, sc->surface, &nm, NULL) == VK_SUCCESS &&
            nm > 0) {
            VkPresentModeKHR* modes = (VkPresentModeKHR*)calloc(nm, sizeof(*modes));
            if (!modes) return aevk_fail(AEVK_ERR_OOM, "out of memory");
            if (d->ia.vkGetPhysicalDeviceSurfacePresentModesKHR(d->phys, sc->surface, &nm, modes) == VK_SUCCESS) {
                int mailbox = 0, immediate = 0;
                for (uint32_t i = 0; i < nm; i++) {
                    if (modes[i] == VK_PRESENT_MODE_MAILBOX_KHR) mailbox = 1;
                    if (modes[i] == VK_PRESENT_MODE_IMMEDIATE_KHR) immediate = 1;
                }
                if (mailbox) mode = VK_PRESENT_MODE_MAILBOX_KHR;
                else if (immediate) mode = VK_PRESENT_MODE_IMMEDIATE_KHR;
            }
            free(modes);
        }
    }

    VkCompositeAlphaFlagBitsKHR alpha = VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR;
    if (!(caps.supportedCompositeAlpha & alpha)) {
        const VkCompositeAlphaFlagBitsKHR order[3] = {
            VK_COMPOSITE_ALPHA_INHERIT_BIT_KHR,
            VK_COMPOSITE_ALPHA_PRE_MULTIPLIED_BIT_KHR,
            VK_COMPOSITE_ALPHA_POST_MULTIPLIED_BIT_KHR,
        };
        for (int i = 0; i < 3; i++) {
            if (caps.supportedCompositeAlpha & order[i]) { alpha = order[i]; break; }
        }
    }

    VkSwapchainCreateInfoKHR ci = {0};
    ci.sType = VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR;
    ci.surface = sc->surface;
    ci.minImageCount = count;
    ci.imageFormat = sc->format;
    ci.imageColorSpace = sc->color_space;
    ci.imageExtent = extent;
    ci.imageArrayLayers = 1;
    ci.imageUsage = VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    ci.imageSharingMode = VK_SHARING_MODE_EXCLUSIVE;
    ci.preTransform = caps.currentTransform;
    ci.compositeAlpha = alpha;
    ci.presentMode = mode;
    ci.clipped = VK_TRUE;
    ci.oldSwapchain = old;

    VkSwapchainKHR fresh = VK_NULL_HANDLE;
    r = d->da.vkCreateSwapchainKHR(d->device, &ci, NULL, &fresh);
    /* The old swapchain is retired either way: after a successful create it
     * is superseded, and after a failed one it was still passed as
     * oldSwapchain, which retires it too. */
    if (old) d->da.vkDestroySwapchainKHR(d->device, old, NULL);
    sc->swapchain = VK_NULL_HANDLE;
    aevk_sc_free_images(sc);
    if (r != VK_SUCCESS) {
        sc->width = 0;
        sc->height = 0;
        return aevk_fail(r == VK_ERROR_OUT_OF_HOST_MEMORY || r == VK_ERROR_OUT_OF_DEVICE_MEMORY
                             ? AEVK_ERR_OOM : AEVK_ERR_UNSUPPORTED,
                         "vkCreateSwapchainKHR failed (%d)", (int)r);
    }
    sc->swapchain = fresh;

    uint32_t n = 0;
    r = d->da.vkGetSwapchainImagesKHR(d->device, fresh, &n, NULL);
    if (r != VK_SUCCESS || n == 0) {
        return aevk_fail(AEVK_ERR_UNSUPPORTED, "vkGetSwapchainImagesKHR failed (%d)", (int)r);
    }
    sc->images = (VkImage*)calloc(n, sizeof(VkImage));
    sc->rendered = (VkSemaphore*)calloc(n, sizeof(VkSemaphore));
    if (!sc->images || !sc->rendered) {
        aevk_sc_free_images(sc);
        return aevk_fail(AEVK_ERR_OOM, "out of memory");
    }
    sc->image_count = n;
    r = d->da.vkGetSwapchainImagesKHR(d->device, fresh, &n, sc->images);
    if (r != VK_SUCCESS) {
        return aevk_fail(AEVK_ERR_UNSUPPORTED, "vkGetSwapchainImagesKHR failed (%d)", (int)r);
    }
    for (uint32_t i = 0; i < sc->image_count; i++) {
        VkSemaphoreCreateInfo si = {0};
        si.sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO;
        r = d->da.vkCreateSemaphore(d->device, &si, NULL, &sc->rendered[i]);
        if (r != VK_SUCCESS) return aevk_fail(AEVK_ERR_OOM, "vkCreateSemaphore failed (%d)", (int)r);
    }
    sc->width = extent.width;
    sc->height = extent.height;
    sc->stale = 0;
    return AEVK_OK;
}

/* Rebuild with the device idle, which is what makes releasing the old images
 * and their semaphores safe. THE DEVICE LOCK MUST BE HELD. */
static int aevk_sc_rebuild(AevkSwapchain* sc) {
    AevkDevice* d = sc->dev;
    d->da.vkDeviceWaitIdle(d->device);
    for (int i = 0; i < AEVK_PRESENT_FRAMES; i++) sc->frames[i].submitted = 0;
    return aevk_sc_build(sc);
}

void aevk_swapchain_destroy(AevkSwapchain* sc) {
    if (!sc) return;
    AevkDevice* d = sc->dev;
    if (d && d->device) {
        AEVK_MUTEX_LOCK(&d->lock);
        d->da.vkDeviceWaitIdle(d->device);
        for (int i = 0; i < AEVK_PRESENT_FRAMES; i++) {
            AevkPresentFrame* f = &sc->frames[i];
            if (f->acquired) d->da.vkDestroySemaphore(d->device, f->acquired, NULL);
            if (f->fence)    d->da.vkDestroyFence(d->device, f->fence, NULL);
            if (f->cmd)      d->da.vkFreeCommandBuffers(d->device, d->pool, 1, &f->cmd);
        }
        aevk_sc_free_images(sc);
        if (sc->swapchain) d->da.vkDestroySwapchainKHR(d->device, sc->swapchain, NULL);
        AEVK_MUTEX_UNLOCK(&d->lock);
        if (sc->surface) d->ia.vkDestroySurfaceKHR(d->instance, sc->surface, NULL);
    }
    free(sc);
}

AevkSwapchain* aevk_swapchain_create(AevkDevice* d, int kind, void* display,
                                     void* window, int width, int height) {
    aevk_clear_error();
    if (!d) { aevk_fail(AEVK_ERR_ARG, "device is null"); return NULL; }
    if (width < 0 || height < 0) {
        aevk_fail(AEVK_ERR_ARG, "size must not be negative, got %dx%d", width, height);
        return NULL;
    }
    if (!d->surface_kinds) {
        aevk_fail(AEVK_ERR_UNSUPPORTED, "the Vulkan loader offers no VK_KHR_surface");
        return NULL;
    }
    if (!d->can_present) {
        aevk_fail(AEVK_ERR_UNSUPPORTED, "the device offers no VK_KHR_swapchain");
        return NULL;
    }

    AevkSwapchain* sc = (AevkSwapchain*)calloc(1, sizeof(*sc));
    if (!sc) { aevk_fail(AEVK_ERR_OOM, "out of memory"); return NULL; }
    sc->dev = d;
    sc->kind = kind;
    sc->want_w = (uint32_t)width;
    sc->want_h = (uint32_t)height;
    sc->vsync = 1;
    sc->timeout_ns = aevk_default_timeout_ns(d);

    if (aevk_make_surface(d, kind, display, window, &sc->surface) != AEVK_OK) {
        free(sc);
        return NULL;
    }

    /* The device's graphics queue has to be able to present to THIS surface:
     * the queue is chosen before any window exists, so this is where it is
     * checked. Every desktop driver presents from its graphics queue. */
    VkBool32 ok = VK_FALSE;
    VkResult r = d->ia.vkGetPhysicalDeviceSurfaceSupportKHR(d->phys, d->queue_family,
                                                            sc->surface, &ok);
    if (r != VK_SUCCESS || !ok) {
        aevk_fail(AEVK_ERR_UNSUPPORTED,
                  "the device's graphics queue cannot present to this window (%d)", (int)r);
        aevk_swapchain_destroy(sc);
        return NULL;
    }

    AEVK_MUTEX_LOCK(&d->lock);
    int rc = AEVK_OK;
    for (int i = 0; i < AEVK_PRESENT_FRAMES && rc == AEVK_OK; i++) {
        AevkPresentFrame* f = &sc->frames[i];
        VkCommandBufferAllocateInfo cai = {0};
        cai.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
        cai.commandPool = d->pool;
        cai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
        cai.commandBufferCount = 1;
        r = d->da.vkAllocateCommandBuffers(d->device, &cai, &f->cmd);
        if (r != VK_SUCCESS) { rc = aevk_fail(AEVK_ERR_OOM, "vkAllocateCommandBuffers failed (%d)", (int)r); break; }
        VkFenceCreateInfo fci = {0};
        fci.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO;
        r = d->da.vkCreateFence(d->device, &fci, NULL, &f->fence);
        if (r != VK_SUCCESS) { rc = aevk_fail(AEVK_ERR_OOM, "vkCreateFence failed (%d)", (int)r); break; }
        VkSemaphoreCreateInfo si = {0};
        si.sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO;
        r = d->da.vkCreateSemaphore(d->device, &si, NULL, &f->acquired);
        if (r != VK_SUCCESS) { rc = aevk_fail(AEVK_ERR_OOM, "vkCreateSemaphore failed (%d)", (int)r); break; }
    }
    if (rc == AEVK_OK) rc = aevk_sc_build(sc);
    AEVK_MUTEX_UNLOCK(&d->lock);
    if (rc != AEVK_OK) {
        /* Keep the reason: destroying runs no failing call, but be explicit
         * that the message is the build's. */
        char reason[sizeof(g_err)];
        snprintf(reason, sizeof(reason), "%s", g_err);
        aevk_swapchain_destroy(sc);
        snprintf(g_err, sizeof(g_err), "%s", reason);
        return NULL;
    }
    return sc;
}

int aevk_swapchain_resize(AevkSwapchain* sc, int width, int height) {
    aevk_clear_error();
    if (!sc) return aevk_fail(AEVK_ERR_ARG, "swapchain is null");
    if (width < 0 || height < 0) {
        return aevk_fail(AEVK_ERR_ARG, "size must not be negative, got %dx%d", width, height);
    }
    AevkDevice* d = sc->dev;
    AEVK_MUTEX_LOCK(&d->lock);
    sc->want_w = (uint32_t)width;
    sc->want_h = (uint32_t)height;
    int rc = aevk_sc_rebuild(sc);
    AEVK_MUTEX_UNLOCK(&d->lock);
    return rc;
}

int aevk_swapchain_set_vsync(AevkSwapchain* sc, int on) {
    aevk_clear_error();
    if (!sc) return aevk_fail(AEVK_ERR_ARG, "swapchain is null");
    on = on ? 1 : 0;
    if (on == sc->vsync) return AEVK_OK;
    AevkDevice* d = sc->dev;
    AEVK_MUTEX_LOCK(&d->lock);
    sc->vsync = on;
    int rc = aevk_sc_rebuild(sc);
    AEVK_MUTEX_UNLOCK(&d->lock);
    return rc;
}

int aevk_swapchain_width(const AevkSwapchain* sc)  { return sc ? (int)sc->width : 0; }
int aevk_swapchain_height(const AevkSwapchain* sc) { return sc ? (int)sc->height : 0; }
int aevk_swapchain_format(const AevkSwapchain* sc) { return sc ? (int)sc->format : 0; }
long long aevk_swapchain_presented(const AevkSwapchain* sc) { return sc ? sc->presented : 0; }

/* How a frame gets from the target into a swapchain image: a blit when the
 * device can blit between the two formats (and filter, when the sizes
 * differ), a plain copy when the formats and sizes are identical, and
 * otherwise nothing, which is reported before an image is acquired so no
 * acquired image is ever left unpresented. 1 blit, 2 copy, 0 impossible. */
static int aevk_sc_transfer_kind(AevkSwapchain* sc, AevkTarget* t, int* linear) {
    AevkDevice* d = sc->dev;
    VkFormatProperties src;
    d->ia.vkGetPhysicalDeviceFormatProperties(d->phys, t->color_format, &src);
    int same_size = (uint32_t)t->width == sc->width && (uint32_t)t->height == sc->height;
    /* A scaled blit filters linearly where the source format allows it and
     * picks the nearest texel where it does not (some drivers cannot filter
     * 32-bit float): a blockier scale beats refusing to show the frame. */
    *linear = !same_size &&
              (src.optimalTilingFeatures & VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT);
    if ((src.optimalTilingFeatures & VK_FORMAT_FEATURE_BLIT_SRC_BIT) &&
        (sc->features & VK_FORMAT_FEATURE_BLIT_DST_BIT)) {
        return 1;
    }
    if (same_size && sc->format == t->color_format) return 2;
    return 0;
}

/* THE DEVICE LOCK IS HELD. */
static int aevk_present_locked(AevkSwapchain* sc, AevkTarget* t) {
    AevkDevice* d = sc->dev;

    int want_srgb = aevk_target_wants_srgb_display(t->color_format);
    if (want_srgb != sc->srgb) {
        sc->srgb = want_srgb;
        sc->stale = 1;
    }
    /* The window's size now, against the swapchain's. Drivers are not
     * required to report a swapchain out of date when its window resizes or
     * is minimised (NVIDIA's keeps acquiring and presenting into a minimised
     * Win32 window at the old size), so the surface is asked every frame
     * rather than trusting acquire and present to say so. Where the window
     * system leaves the size to the application (0xFFFFFFFF, Wayland) there is
     * nothing to compare, and swapchain_resize is how it changes. */
    VkSurfaceCapabilitiesKHR caps;
    VkResult cr = d->ia.vkGetPhysicalDeviceSurfaceCapabilitiesKHR(d->phys, sc->surface, &caps);
    if (cr == VK_ERROR_SURFACE_LOST_KHR) {
        return aevk_fail(AEVK_ERR_DEVICE_LOST, "the window's surface is gone");
    }
    if (cr == VK_SUCCESS && caps.currentExtent.width != 0xFFFFFFFFu &&
        (caps.currentExtent.width != sc->width || caps.currentExtent.height != sc->height)) {
        sc->stale = 1;
    }

    /* A swapchain that went stale is rebuilt, and so is an absent one: the
     * window had no area last time and may have one now. */
    if (sc->stale || !sc->swapchain) {
        int rc = aevk_sc_rebuild(sc);
        if (rc != AEVK_OK) return rc;
        if (!sc->swapchain) return AEVK_OK;   /* still no area: nothing to show */
    }

    int linear = 0;
    int how = aevk_sc_transfer_kind(sc, t, &linear);
    if (!how) {
        return aevk_fail(AEVK_ERR_UNSUPPORTED,
                         "the device can neither blit nor copy format %d into the swapchain's %d",
                         (int)t->color_format, (int)sc->format);
    }

    AevkPresentFrame* f = &sc->frames[sc->frame];
    if (f->submitted) {
        VkResult wr = d->da.vkWaitForFences(d->device, 1, &f->fence, VK_TRUE, sc->timeout_ns);
        if (wr == VK_TIMEOUT) {
            return aevk_fail(AEVK_ERR_DEVICE_LOST, "the GPU did not finish a present within %llu ms",
                             (unsigned long long)(sc->timeout_ns / 1000000ull));
        }
        if (wr != VK_SUCCESS) {
            return aevk_fail(wr == VK_ERROR_DEVICE_LOST ? AEVK_ERR_DEVICE_LOST : AEVK_ERR_OOM,
                             "vkWaitForFences failed (%d)", (int)wr);
        }
        f->submitted = 0;
    }

    uint32_t idx = 0;
    VkResult vr = d->da.vkAcquireNextImageKHR(d->device, sc->swapchain, sc->timeout_ns,
                                              f->acquired, VK_NULL_HANDLE, &idx);
    if (vr == VK_ERROR_OUT_OF_DATE_KHR) {
        int rc = aevk_sc_rebuild(sc);
        if (rc != AEVK_OK) return rc;
        if (!sc->swapchain) return AEVK_OK;
        how = aevk_sc_transfer_kind(sc, t, &linear);
        if (!how) {
            return aevk_fail(AEVK_ERR_UNSUPPORTED,
                             "the device can neither blit nor copy format %d into the swapchain's %d",
                             (int)t->color_format, (int)sc->format);
        }
        vr = d->da.vkAcquireNextImageKHR(d->device, sc->swapchain, sc->timeout_ns,
                                         f->acquired, VK_NULL_HANDLE, &idx);
    }
    if (vr == VK_SUBOPTIMAL_KHR) {
        /* Usable, but the window no longer matches it: this frame goes out,
         * the next one gets a rebuilt swapchain. */
        sc->stale = 1;
    } else if (vr != VK_SUCCESS) {
        if (vr == VK_TIMEOUT || vr == VK_NOT_READY) {
            return aevk_fail(AEVK_ERR_DEVICE_LOST, "no swapchain image became available within %llu ms",
                             (unsigned long long)(sc->timeout_ns / 1000000ull));
        }
        if (vr == VK_ERROR_SURFACE_LOST_KHR) {
            return aevk_fail(AEVK_ERR_DEVICE_LOST, "the window's surface is gone");
        }
        return aevk_fail(vr == VK_ERROR_DEVICE_LOST ? AEVK_ERR_DEVICE_LOST : AEVK_ERR_OOM,
                         "vkAcquireNextImageKHR failed (%d)", (int)vr);
    }

    /* From here the image is ours and has to be presented, so nothing below
     * returns early except on a device-level failure. */
    VkImage dst = sc->images[idx];
    VkCommandBuffer cmd = f->cmd;
    vr = d->da.vkResetCommandBuffer(cmd, 0);
    VkCommandBufferBeginInfo bi = {0};
    bi.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
    bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    if (vr == VK_SUCCESS) vr = d->da.vkBeginCommandBuffer(cmd, &bi);
    if (vr != VK_SUCCESS) return aevk_fail(AEVK_ERR_OOM, "cannot begin the present commands (%d)", (int)vr);

    /* The whole image is overwritten, so its old contents are discarded
     * (UNDEFINED). The source needs no barrier: the render pass left it in
     * TRANSFER_SRC_OPTIMAL, and its external dependency already orders the
     * colour writes before transfer reads later on the queue. */
    aevk_image_barrier(d, cmd, dst, VK_IMAGE_LAYOUT_UNDEFINED,
                       VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                       0, VK_ACCESS_TRANSFER_WRITE_BIT,
                       VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
    if (how == 1) {
        VkImageBlit blit = {0};
        blit.srcSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
        blit.srcSubresource.layerCount = 1;
        blit.srcOffsets[1].x = t->width;
        blit.srcOffsets[1].y = t->height;
        blit.srcOffsets[1].z = 1;
        blit.dstSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
        blit.dstSubresource.layerCount = 1;
        blit.dstOffsets[1].x = (int32_t)sc->width;
        blit.dstOffsets[1].y = (int32_t)sc->height;
        blit.dstOffsets[1].z = 1;
        d->da.vkCmdBlitImage(cmd, t->image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                             dst, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &blit,
                             linear ? VK_FILTER_LINEAR : VK_FILTER_NEAREST);
    } else {
        VkImageCopy copy = {0};
        copy.srcSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
        copy.srcSubresource.layerCount = 1;
        copy.dstSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
        copy.dstSubresource.layerCount = 1;
        copy.extent.width = sc->width;
        copy.extent.height = sc->height;
        copy.extent.depth = 1;
        d->da.vkCmdCopyImage(cmd, t->image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                             dst, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &copy);
    }
    aevk_image_barrier(d, cmd, dst, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                       VK_IMAGE_LAYOUT_PRESENT_SRC_KHR,
                       VK_ACCESS_TRANSFER_WRITE_BIT, 0,
                       VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT);
    vr = d->da.vkEndCommandBuffer(cmd);
    if (vr != VK_SUCCESS) return aevk_fail(AEVK_ERR_OOM, "cannot end the present commands (%d)", (int)vr);

    vr = d->da.vkResetFences(d->device, 1, &f->fence);
    if (vr != VK_SUCCESS) return aevk_fail(AEVK_ERR_OOM, "vkResetFences failed (%d)", (int)vr);

    /* The copy waits for the image at the transfer stage, the only stage
     * that touches it. */
    VkPipelineStageFlags wait_stage = VK_PIPELINE_STAGE_TRANSFER_BIT;
    VkSubmitInfo si = {0};
    si.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
    si.waitSemaphoreCount = 1;
    si.pWaitSemaphores = &f->acquired;
    si.pWaitDstStageMask = &wait_stage;
    si.commandBufferCount = 1;
    si.pCommandBuffers = &cmd;
    si.signalSemaphoreCount = 1;
    si.pSignalSemaphores = &sc->rendered[idx];
    vr = d->da.vkQueueSubmit(d->queue, 1, &si, f->fence);
    if (vr != VK_SUCCESS) {
        return aevk_fail(vr == VK_ERROR_DEVICE_LOST ? AEVK_ERR_DEVICE_LOST : AEVK_ERR_OOM,
                         "vkQueueSubmit failed (%d)", (int)vr);
    }
    f->submitted = 1;
    sc->frame = (sc->frame + 1) % AEVK_PRESENT_FRAMES;

    VkPresentInfoKHR pi = {0};
    pi.sType = VK_STRUCTURE_TYPE_PRESENT_INFO_KHR;
    pi.waitSemaphoreCount = 1;
    pi.pWaitSemaphores = &sc->rendered[idx];
    pi.swapchainCount = 1;
    pi.pSwapchains = &sc->swapchain;
    pi.pImageIndices = &idx;
    vr = d->da.vkQueuePresentKHR(d->queue, &pi);
    if (vr == VK_SUCCESS || vr == VK_SUBOPTIMAL_KHR) {
        sc->presented++;
        if (vr == VK_SUBOPTIMAL_KHR) sc->stale = 1;
        return AEVK_OK;
    }
    if (vr == VK_ERROR_OUT_OF_DATE_KHR) {
        /* The window changed between acquire and present; this frame is
         * dropped and the next one rebuilds. */
        sc->stale = 1;
        return AEVK_OK;
    }
    if (vr == VK_ERROR_SURFACE_LOST_KHR) {
        return aevk_fail(AEVK_ERR_DEVICE_LOST, "the window's surface is gone");
    }
    return aevk_fail(vr == VK_ERROR_DEVICE_LOST ? AEVK_ERR_DEVICE_LOST : AEVK_ERR_OOM,
                     "vkQueuePresentKHR failed (%d)", (int)vr);
}

int aevk_present(AevkSwapchain* sc, AevkTarget* t) {
    aevk_clear_error();
    if (!sc || !t) return aevk_fail(AEVK_ERR_ARG, "swapchain or target is null");
    if (sc->dev != t->dev) return aevk_fail(AEVK_ERR_ARG, "the target belongs to another device");
    if (t->layered) {
        return aevk_fail(AEVK_ERR_ARG, "a layered target is drawn and sampled, not presented (#2399)");
    }
    if (!t->rendered) {
        return aevk_fail(AEVK_ERR_ARG, "the target has no frame yet: draw or submit before presenting");
    }
    AevkDevice* d = sc->dev;
    AEVK_MUTEX_LOCK(&d->lock);
    int rc = aevk_present_locked(sc, t);
    AEVK_MUTEX_UNLOCK(&d->lock);
    return rc;
}

/* ------------------------------------------------------------------------ */
/* Aether-facing entry points                                                */
/* ------------------------------------------------------------------------ */
/* Signatures match exactly what aetherc emits for an `extern`: `ptr` is
 * void*, `string` is const char*, `int` is int and `float` is double. A
 * mismatch here is a conflicting-declaration error at build time, so these
 * cannot silently drift from module.ae. */

int   aevk_ae_available(void)            { return aevk_available(); }
const char* aevk_ae_last_error(void)     { return aevk_last_error(); }
const char* aevk_ae_device_name(void)    { return aevk_device_name(); }

void* aevk_ae_device_create(void)        { return (void*)aevk_device_create(); }
void  aevk_ae_device_destroy(void* d)    { aevk_device_destroy((AevkDevice*)d); }

void* aevk_ae_target_create(void* d, int w, int h) {
    return (void*)aevk_target_create((AevkDevice*)d, w, h);
}

int aevk_ae_target_set_frames(void* t, int count) {
    return aevk_target_set_frames((AevkTarget*)t, count);
}
int aevk_ae_target_frames(void* t) { return aevk_target_frames((AevkTarget*)t); }
int aevk_ae_target_set_timeout_ms(void* t, int ms) {
    return aevk_target_set_timeout_ms((AevkTarget*)t, ms);
}
int aevk_ae_submit(void* t, void* p, double r, double g, double b, double a) {
    return aevk_submit((AevkTarget*)t, (AevkPipeline*)p,
                       (float)r, (float)g, (float)b, (float)a);
}
int aevk_ae_wait_all(void* t) { return aevk_wait_all((AevkTarget*)t); }

void* aevk_ae_target_create_ex(void* d, int w, int h, int want_depth, int samples) {
    return (void*)aevk_target_create_ex((AevkDevice*)d, w, h, want_depth, samples);
}
int aevk_ae_target_has_depth(void* t) { return aevk_target_has_depth((AevkTarget*)t); }
int aevk_ae_target_samples(void* t)   { return aevk_target_samples((AevkTarget*)t); }
void  aevk_ae_target_destroy(void* t)    { aevk_target_destroy((AevkTarget*)t); }
int   aevk_ae_target_width(void* t)      { return aevk_target_width((AevkTarget*)t); }
int   aevk_ae_target_height(void* t)     { return aevk_target_height((AevkTarget*)t); }
int   aevk_ae_rgba_size(void* t)         { return (int)aevk_rgba_size((AevkTarget*)t); }

void* aevk_ae_pipeline_create(void* d, void* t,
                              const char* vspv, int vlen,
                              const char* fspv, int flen) {
    if (vlen < 0 || flen < 0) {
        aevk_fail(AEVK_ERR_SHADER, "negative SPIR-V length");
        return NULL;
    }
    return (void*)aevk_pipeline_create((AevkDevice*)d, (AevkTarget*)t,
                                       vspv, (size_t)vlen, fspv, (size_t)flen);
}
void  aevk_ae_pipeline_destroy(void* p)  { aevk_pipeline_destroy((AevkPipeline*)p); }

void* aevk_ae_pipeline_create_ex(void* d, void* t,
                                 const char* vspv, int vlen,
                                 const char* fspv, int flen,
                                 void* layout, int push_bytes, void* bindings) {
    if (vlen < 0 || flen < 0) {
        aevk_fail(AEVK_ERR_SHADER, "negative SPIR-V length");
        return NULL;
    }
    return (void*)aevk_pipeline_create_ex((AevkDevice*)d, (AevkTarget*)t,
                                          vspv, (size_t)vlen, fspv, (size_t)flen,
                                          (const AevkLayout*)layout, push_bytes,
                                          (const AevkBindings*)bindings);
}

void* aevk_ae_layout_create(void) { return (void*)aevk_layout_create(); }
void  aevk_ae_layout_destroy(void* l) { aevk_layout_destroy((AevkLayout*)l); }
int   aevk_ae_layout_binding(void* l, int binding, int stride, int per_instance) {
    return aevk_layout_binding((AevkLayout*)l, binding, stride, per_instance);
}
int   aevk_ae_layout_attr(void* l, int location, int binding, int format, int offset) {
    return aevk_layout_attr((AevkLayout*)l, location, binding, format, offset);
}

void* aevk_ae_bindings_create(void) { return (void*)aevk_bindings_create(); }
void  aevk_ae_bindings_destroy(void* b) { aevk_bindings_destroy((AevkBindings*)b); }
int   aevk_ae_bindings_uniform(void* b, int binding) {
    return aevk_bindings_uniform((AevkBindings*)b, binding);
}
int   aevk_ae_bindings_texture(void* b, int binding) {
    return aevk_bindings_texture((AevkBindings*)b, binding);
}

void* aevk_ae_texture_create(void* d, int w, int h) {
    return (void*)aevk_texture_create((AevkDevice*)d, w, h);
}
void  aevk_ae_texture_destroy(void* tex) { aevk_texture_destroy((AevkTexture*)tex); }
int   aevk_ae_texture_upload(void* tex, const void* rgba, int len) {
    if (len < 0) return aevk_fail(AEVK_ERR_ARG, "negative pixel length");
    return aevk_texture_upload((AevkTexture*)tex, rgba, (size_t)len);
}

int aevk_ae_set_texture(void* p, int binding, void* tex) {
    return aevk_pipeline_set_texture((AevkPipeline*)p, binding, (AevkTexture*)tex);
}

int aevk_ae_set_uniform(void* p, int binding, const void* data, int len) {
    if (len < 0) return aevk_fail(AEVK_ERR_ARG, "negative uniform length");
    return aevk_pipeline_set_uniform((AevkPipeline*)p, binding, data, (size_t)len);
}

/* Float staging for push constants and uniforms. Callers describe matrices
 * and vectors as floats; without these they would have to pack IEEE bytes by
 * hand on the Aether side to say "identity matrix". */
int aevk_ae_push_floats(void* tp, int count) {
    AevkTarget* t = (AevkTarget*)tp;
    aevk_clear_error();
    if (!t) return aevk_fail(AEVK_ERR_ARG, "target is null");
    if (count < 0 || (size_t)count * sizeof(float) > AEVK_MAX_PUSH) {
        return aevk_fail(AEVK_ERR_ARG, "push block of %d floats exceeds %d bytes",
                         count, AEVK_MAX_PUSH);
    }
    memset(t->push_data, 0, sizeof(t->push_data));
    t->push_size = (uint32_t)((size_t)count * sizeof(float));
    return AEVK_OK;
}

int aevk_ae_push_float(void* tp, int index, double value) {
    AevkTarget* t = (AevkTarget*)tp;
    aevk_clear_error();
    if (!t) return aevk_fail(AEVK_ERR_ARG, "target is null");
    int n = (int)(t->push_size / sizeof(float));
    if (index < 0 || index >= n) {
        return aevk_fail(AEVK_ERR_ARG, "push float %d is outside 0..%d", index, n - 1);
    }
    float f = (float)value;
    memcpy(t->push_data + (size_t)index * sizeof(float), &f, sizeof(f));
    return AEVK_OK;
}

int aevk_ae_uniform_floats(void* pp, int binding, int count) {
    AevkPipeline* p = (AevkPipeline*)pp;
    aevk_clear_error();
    if (!p) return aevk_fail(AEVK_ERR_ARG, "pipeline is null");
    if (count <= 0) return aevk_fail(AEVK_ERR_ARG, "uniform float count must be positive");
    size_t bytes = (size_t)count * sizeof(float);
    float stack[64];
    float* zero = stack;
    if (count > (int)(sizeof(stack) / sizeof(stack[0]))) {
        zero = (float*)calloc((size_t)count, sizeof(float));
        if (!zero) return aevk_fail(AEVK_ERR_OOM, "out of memory");
    } else {
        memset(stack, 0, bytes);
    }
    int rc = aevk_pipeline_set_uniform(p, binding, zero, bytes);
    if (zero != stack) free(zero);
    return rc;
}

int aevk_ae_uniform_float(void* pp, int binding, int index, double value) {
    AevkPipeline* p = (AevkPipeline*)pp;
    aevk_clear_error();
    if (!p) return aevk_fail(AEVK_ERR_ARG, "pipeline is null");
    if (binding < 0 || binding >= AEVK_MAX_DESC) {
        return aevk_fail(AEVK_ERR_ARG, "binding must be 0..%d", AEVK_MAX_DESC - 1);
    }
    AevkMaterial* m = p->def;
    if (!m || !m->ub[binding].ptr) {
        return aevk_fail(AEVK_ERR_ARG, "call uniform_floats for binding %d first", binding);
    }
    int n = (int)(m->ub[binding].size / sizeof(float));
    if (index < 0 || index >= n) {
        return aevk_fail(AEVK_ERR_ARG, "uniform float %d is outside 0..%d", index, n - 1);
    }
    float f = (float)value;
    memcpy((char*)m->ub[binding].ptr + (size_t)index * sizeof(float), &f, sizeof(f));
    return AEVK_OK;
}

int aevk_ae_batch_reset(void* t) { return aevk_batch_reset((AevkTarget*)t); }
int aevk_ae_batch_add(void* t, void* m, int first, int count) {
    return aevk_batch_add((AevkTarget*)t, (AevkMaterial*)m, first, count);
}
int aevk_ae_batch_count(void* t) { return aevk_batch_count((const AevkTarget*)t); }
int aevk_ae_batch_add_instanced(void* t, void* m, int first, int count, int first_instance, int instances) {
    return aevk_batch_add_instanced((AevkTarget*)t, (AevkMaterial*)m, first, count, first_instance, instances);
}
int aevk_ae_batch_add_indirect(void* t, void* m, void* buf, int offset, int draws) {
    return aevk_batch_add_indirect((AevkTarget*)t, (AevkMaterial*)m, (AevkBuffer*)buf, offset, draws);
}
int aevk_ae_batch_set_offset(void* t, int item, int binding, int offset) {
    return aevk_batch_set_offset((AevkTarget*)t, item, binding, offset);
}
int aevk_ae_uniform_offset_alignment(void* d) { return aevk_uniform_offset_alignment((const AevkDevice*)d); }
int aevk_ae_bindings_uniform_dynamic(void* b, int binding, int bytes) {
    return aevk_bindings_uniform_dynamic((AevkBindings*)b, binding, bytes);
}
int aevk_ae_vertex_stream(void* t, int binding, void* buf) {
    return aevk_target_set_stream((AevkTarget*)t, binding, (AevkBuffer*)buf);
}
int aevk_ae_target_set_instances(void* t, int count) {
    return aevk_target_set_instances((AevkTarget*)t, count);
}
int aevk_ae_target_instances(void* t) { return aevk_target_instances((const AevkTarget*)t); }
int aevk_ae_target_set_timing(void* t, int on) { return aevk_target_set_timing((AevkTarget*)t, on); }
double aevk_ae_target_gpu_ms(void* t) { return aevk_target_gpu_ms((const AevkTarget*)t); }

void* aevk_ae_material_create(void* pp) {
    return (void*)aevk_material_create((AevkPipeline*)pp);
}
void aevk_ae_material_destroy(void* mp) { aevk_material_destroy((AevkMaterial*)mp); }

int aevk_ae_material_set_texture(void* mp, int binding, void* tex) {
    return aevk_material_set_texture((AevkMaterial*)mp, binding, (AevkTexture*)tex);
}

int aevk_ae_material_set_target(void* mp, int binding, void* t, int depth) {
    return aevk_material_set_target((AevkMaterial*)mp, binding, (AevkTarget*)t, depth);
}

int aevk_ae_set_target(void* p, int binding, void* t, int depth) {
    return aevk_pipeline_set_target((AevkPipeline*)p, binding, (AevkTarget*)t, depth);
}

int aevk_ae_set_target_depth_compare(void* p, int binding, void* t, int op) {
    return aevk_pipeline_set_target_depth_compare((AevkPipeline*)p, binding, (AevkTarget*)t, op);
}

int aevk_ae_material_set_target_depth_compare(void* m, int binding, void* t, int op) {
    return aevk_material_set_target_depth_compare((AevkMaterial*)m, binding, (AevkTarget*)t, op);
}

int aevk_ae_target_depth_linear(void* t) { return aevk_target_depth_linear((const AevkTarget*)t); }

void* aevk_ae_target_create_mrt(void* d, int w, int h, int count, int f0, int f1, int f2, int f3,
                                int depth, int samples) {
    return (void*)aevk_target_create_mrt((AevkDevice*)d, w, h, count, f0, f1, f2, f3, depth, samples);
}
int aevk_ae_target_attachments(void* t) { return aevk_target_attachments((const AevkTarget*)t); }
int aevk_ae_set_target_attachment(void* p, int binding, void* t, int n) {
    return aevk_pipeline_set_target_attachment((AevkPipeline*)p, binding, (AevkTarget*)t, n);
}
int aevk_ae_material_set_target_attachment(void* m, int binding, void* t, int n) {
    return aevk_material_set_target_attachment((AevkMaterial*)m, binding, (AevkTarget*)t, n);
}

int   aevk_ae_state_topology(void* s, int topology) { return aevk_state_topology((AevkState*)s, topology); }
int   aevk_ae_batch_set_scissor(void* t, int item, int x, int y, int w, int h) {
    return aevk_batch_set_scissor((AevkTarget*)t, item, x, y, w, h);
}
int   aevk_ae_batch_set_viewport(void* t, int item, double x, double y, double w, double h,
                                 double min_depth, double max_depth) {
    return aevk_batch_set_viewport((AevkTarget*)t, item, (float)x, (float)y, (float)w, (float)h,
                                   (float)min_depth, (float)max_depth);
}
void* aevk_ae_state_create(void) { return (void*)aevk_state_create(); }
void  aevk_ae_state_destroy(void* s) { aevk_state_destroy((AevkState*)s); }
int   aevk_ae_state_blend(void* s, int mode) { return aevk_state_blend((AevkState*)s, mode); }
int   aevk_ae_state_cull(void* s, int mode) { return aevk_state_cull((AevkState*)s, mode); }
int   aevk_ae_state_depth(void* s, int op, int write) { return aevk_state_depth((AevkState*)s, op, write); }
void* aevk_ae_pipeline_create_state(void* d, void* t, const char* vs, int vlen, const char* fs, int flen,
                                    void* layout, int push_bytes, void* bindings, void* state) {
    if (vlen < 0 || flen < 0) { aevk_fail(AEVK_ERR_SHADER, "negative SPIR-V length"); return NULL; }
    return (void*)aevk_pipeline_create_state((AevkDevice*)d, (AevkTarget*)t, vs, (size_t)vlen, fs, (size_t)flen,
                                             (const AevkLayout*)layout, push_bytes,
                                             (const AevkBindings*)bindings, (const AevkState*)state);
}

void* aevk_ae_texture_create_3d(void* d, int w, int h, int depth, int linear, int repeat) {
    return (void*)aevk_texture_create_3d((AevkDevice*)d, w, h, depth, linear, repeat);
}

int aevk_ae_texture_depth(void* tex) { return aevk_texture_depth((const AevkTexture*)tex); }

void* aevk_ae_texture_create_cube(void* d, int size, int mipmapped, int linear) {
    return (void*)aevk_texture_create_cube((AevkDevice*)d, size, mipmapped, linear);
}
void* aevk_ae_texture_create_array(void* d, int w, int h, int layers, int mipmapped, int linear, int repeat) {
    return (void*)aevk_texture_create_array((AevkDevice*)d, w, h, layers, mipmapped, linear, repeat);
}
void* aevk_ae_texture_create_storage(void* d, int w, int h, int depth, int format) {
    return (void*)aevk_texture_create_storage((AevkDevice*)d, w, h, depth, format);
}
int aevk_ae_texture_layers(void* tex) { return aevk_texture_layers((const AevkTexture*)tex); }
void* aevk_ae_texture_create_cube_format(void* d, int size, int format, int mipmapped, int linear) {
    return (void*)aevk_texture_create_cube_format((AevkDevice*)d, size, format, mipmapped, linear);
}
void* aevk_ae_texture_create_array_format(void* d, int w, int h, int layers, int format, int mipmapped,
                                          int linear, int repeat) {
    return (void*)aevk_texture_create_array_format((AevkDevice*)d, w, h, layers, format, mipmapped, linear,
                                                   repeat);
}
int aevk_ae_state_stencil(void* st, int compare, int ref, int pass_op, int fail_op, int depth_fail_op,
                          int read_mask, int write_mask) {
    return aevk_state_stencil((AevkState*)st, compare, ref, pass_op, fail_op, depth_fail_op, read_mask,
                              write_mask);
}
int aevk_ae_state_color_mask(void* st, int mask) { return aevk_state_color_mask((AevkState*)st, mask); }
int aevk_ae_batch_set_pipeline(void* t, int item, void* p) {
    return aevk_batch_set_pipeline((AevkTarget*)t, item, (AevkPipeline*)p);
}
int aevk_ae_batch_set_stencil_ref(void* t, int item, int ref) {
    return aevk_batch_set_stencil_ref((AevkTarget*)t, item, ref);
}
void* aevk_ae_target_create_layered(void* d, int w, int h, int layers, int format, int depth, int cube) {
    return (void*)aevk_target_create_layered((AevkDevice*)d, w, h, layers, format, depth, cube);
}
int aevk_ae_target_set_layer(void* t, int layer) { return aevk_target_set_layer((AevkTarget*)t, layer); }
int aevk_ae_target_layers(void* t) { return aevk_target_layers((const AevkTarget*)t); }
void* aevk_ae_target_create_layered_ex(void* d, int w, int h, int layers, int format, int depth, int cube,
                                       int samples) {
    return (void*)aevk_target_create_layered_ex((AevkDevice*)d, w, h, layers, format, depth, cube, samples);
}
int aevk_ae_set_target_depth_array(void* p, int binding, void* t, int op) {
    return aevk_pipeline_set_target_depth_array((AevkPipeline*)p, binding, (AevkTarget*)t, op);
}
int aevk_ae_set_target_depth_cube(void* p, int binding, void* t, int op) {
    return aevk_pipeline_set_target_depth_cube((AevkPipeline*)p, binding, (AevkTarget*)t, op);
}
int aevk_ae_material_set_target_depth_array(void* m, int binding, void* t, int op) {
    return aevk_material_set_target_depth_array((AevkMaterial*)m, binding, (AevkTarget*)t, op);
}
int aevk_ae_material_set_target_depth_cube(void* m, int binding, void* t, int op) {
    return aevk_material_set_target_depth_cube((AevkMaterial*)m, binding, (AevkTarget*)t, op);
}
int aevk_ae_set_target_array(void* p, int binding, void* t) {
    return aevk_pipeline_set_target_array((AevkPipeline*)p, binding, (AevkTarget*)t);
}
int aevk_ae_set_target_cube(void* p, int binding, void* t) {
    return aevk_pipeline_set_target_cube((AevkPipeline*)p, binding, (AevkTarget*)t);
}
int aevk_ae_material_set_target_array(void* m, int binding, void* t) {
    return aevk_material_set_target_array((AevkMaterial*)m, binding, (AevkTarget*)t);
}
int aevk_ae_material_set_target_cube(void* m, int binding, void* t) {
    return aevk_material_set_target_cube((AevkMaterial*)m, binding, (AevkTarget*)t);
}
void* aevk_ae_texture_create_format(void* d, int w, int h, int format, int mipmapped, int linear, int repeat,
                                    int anisotropy) {
    return (void*)aevk_texture_create_format((AevkDevice*)d, w, h, format, mipmapped, linear, repeat, anisotropy);
}
int aevk_ae_texture_format_supported(void* d, int format) {
    return aevk_texture_format_supported((AevkDevice*)d, format);
}
int aevk_ae_texture_anisotropy(void* tex) { return aevk_texture_anisotropy((const AevkTexture*)tex); }
int aevk_ae_texture_upload_level(void* tex, int level, const void* data, int len) {
    if (len < 0) return aevk_fail(AEVK_ERR_ARG, "negative length");
    return aevk_texture_upload_level((AevkTexture*)tex, level, data, (size_t)len);
}
int aevk_ae_bindings_storage_texture(void* b, int binding) {
    return aevk_bindings_storage_texture((AevkBindings*)b, binding);
}
int aevk_ae_compute_set_storage_texture(void* c, int binding, void* tex) {
    return aevk_compute_set_storage_texture((AevkCompute*)c, binding, (AevkTexture*)tex);
}

int aevk_ae_material_set_uniform(void* mp, int binding, const void* data, int len) {
    if (len < 0) return aevk_fail(AEVK_ERR_ARG, "negative uniform length");
    return aevk_material_set_uniform((AevkMaterial*)mp, binding, data, (size_t)len);
}

int aevk_ae_material_floats(void* mp, int binding, int count) {
    AevkMaterial* m = (AevkMaterial*)mp;
    aevk_clear_error();
    if (!m) return aevk_fail(AEVK_ERR_ARG, "material is null");
    if (count <= 0) return aevk_fail(AEVK_ERR_ARG, "uniform float count must be positive");
    size_t bytes = (size_t)count * sizeof(float);
    float stack[64];
    float* zero = stack;
    if (count > (int)(sizeof(stack) / sizeof(stack[0]))) {
        zero = (float*)calloc((size_t)count, sizeof(float));
        if (!zero) return aevk_fail(AEVK_ERR_OOM, "out of memory");
    } else {
        memset(stack, 0, bytes);
    }
    int rc = aevk_material_set_uniform(m, binding, zero, bytes);
    if (zero != stack) free(zero);
    return rc;
}

int aevk_ae_material_float(void* mp, int binding, int index, double value) {
    AevkMaterial* m = (AevkMaterial*)mp;
    aevk_clear_error();
    if (!m) return aevk_fail(AEVK_ERR_ARG, "material is null");
    if (binding < 0 || binding >= AEVK_MAX_DESC) {
        return aevk_fail(AEVK_ERR_ARG, "binding must be 0..%d", AEVK_MAX_DESC - 1);
    }
    if (!m->ub[binding].ptr) {
        return aevk_fail(AEVK_ERR_ARG, "call material_floats for binding %d first", binding);
    }
    int n = (int)(m->ub[binding].size / sizeof(float));
    if (index < 0 || index >= n) {
        return aevk_fail(AEVK_ERR_ARG, "uniform float %d is outside 0..%d", index, n - 1);
    }
    float f = (float)value;
    memcpy((char*)m->ub[binding].ptr + (size_t)index * sizeof(float), &f, sizeof(f));
    return AEVK_OK;
}

int aevk_ae_draw_material(void* t, void* p, void* m,
                          double r, double g, double b, double a) {
    return aevk_draw_material((AevkTarget*)t, (AevkPipeline*)p, (AevkMaterial*)m,
                              (float)r, (float)g, (float)b, (float)a);
}

int aevk_ae_submit_material(void* t, void* p, void* m,
                            double r, double g, double b, double a) {
    return aevk_submit_material((AevkTarget*)t, (AevkPipeline*)p, (AevkMaterial*)m,
                                (float)r, (float)g, (float)b, (float)a);
}

void* aevk_ae_texture_create_ex(void* d, int w, int h,
                                int mipmapped, int linear_filter, int repeat) {
    return (void*)aevk_texture_create_ex((AevkDevice*)d, w, h,
                                         mipmapped, linear_filter, repeat);
}

int aevk_ae_texture_mip_levels(void* tex) {
    return aevk_texture_mip_levels((const AevkTexture*)tex);
}

int aevk_ae_set_push(void* t, const void* data, int len) {
    if (len < 0) return aevk_fail(AEVK_ERR_ARG, "negative push length");
    return aevk_target_set_push((AevkTarget*)t, data, (size_t)len);
}

/* Reserve then write: aevk_ae_verts_set stores straight into the mapped
 * vertex buffer, so geometry crosses from Aether to GPU memory without an
 * intermediate host array. */
/* `fpv` is floats per vertex: 5 for the built-in position+colour layout,
 * whatever the caller's own layout says otherwise. Capacity is tracked in
 * floats so switching layouts on one target cannot under-allocate. */
static int aevk_verts_reserve_impl(AevkTarget* t, int count, int fpv) {
    aevk_clear_error();
    if (!t) return aevk_fail(AEVK_ERR_ARG, "target is null");
    if (count <= 0) return aevk_fail(AEVK_ERR_ARG, "vertex count must be positive, got %d", count);
    if (fpv <= 0) return aevk_fail(AEVK_ERR_ARG, "floats per vertex must be positive, got %d", fpv);
    if ((size_t)count > (size_t)(SIZE_MAX / ((size_t)fpv * sizeof(float)))) {
        return aevk_fail(AEVK_ERR_ARG, "vertex count %d is too large", count);
    }

    AevkDevice* d = t->dev;
    int floats_now = count * fpv;
    int floats_cap = t->vbuf_capacity * (t->vertex_floats ? t->vertex_floats : 5);
    if (floats_now > floats_cap) {
        VkDeviceSize need = (VkDeviceSize)count * (VkDeviceSize)fpv * sizeof(float);
        d->da.vkDeviceWaitIdle(d->device);
        if (t->vbuf_ptr) { d->da.vkUnmapMemory(d->device, t->vbuf_mem); t->vbuf_ptr = NULL; }
        if (t->vbuf)     { d->da.vkDestroyBuffer(d->device, t->vbuf, NULL); t->vbuf = VK_NULL_HANDLE; }
        if (t->vbuf_mem) { d->da.vkFreeMemory(d->device, t->vbuf_mem, NULL); t->vbuf_mem = VK_NULL_HANDLE; }
        t->vbuf_capacity = 0;

        int rc = aevk_make_buffer(d, need, VK_BUFFER_USAGE_VERTEX_BUFFER_BIT,
                                  VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT |
                                  VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
                                  &t->vbuf, &t->vbuf_mem);
        if (rc != AEVK_OK) return rc;
        VkResult r = d->da.vkMapMemory(d->device, t->vbuf_mem, 0, need, 0, &t->vbuf_ptr);
        if (r != VK_SUCCESS) return aevk_fail(AEVK_ERR_OOM, "vkMapMemory failed (%d)", (int)r);
        t->vbuf_capacity = count;
    }
    if (t->vertex_count != count || t->vertex_floats != fpv) aevk_invalidate_records(t);
    t->vertex_count = count;
    t->vertex_floats = fpv;
    return AEVK_OK;
}

int aevk_ae_verts_reserve(void* tp, int count) {
    return aevk_verts_reserve_impl((AevkTarget*)tp, count, 5);
}

int aevk_ae_verts_reserve_n(void* tp, int count, int floats_per_vertex) {
    return aevk_verts_reserve_impl((AevkTarget*)tp, count, floats_per_vertex);
}

/* Writes one float at a flat index into the vertex block, so a caller with
 * its own layout does not need a per-shape setter. */
int aevk_ae_verts_set_float(void* tp, int float_index, double value) {
    AevkTarget* t = (AevkTarget*)tp;
    aevk_clear_error();
    if (!t || !t->vbuf_ptr) return aevk_fail(AEVK_ERR_ARG, "reserve vertices first");
    int total = t->vertex_count * t->vertex_floats;
    if (float_index < 0 || float_index >= total) {
        return aevk_fail(AEVK_ERR_ARG, "float index %d is outside 0..%d",
                         float_index, total - 1);
    }
    ((float*)t->vbuf_ptr)[float_index] = (float)value;
    aevk_invalidate_records(t);
    return AEVK_OK;
}

/* Index buffer. 32-bit indices only: the memory saved by 16-bit ones is not
 * worth a second code path at this size, and a caller who needs it can say
 * so when there is a reason. */
int aevk_ae_indices_reserve(void* tp, int count) {
    return aevk_ae_indices_reserve_ex(tp, count, 32);
}

/* `bits` is 16 or 32. Sixteen halves the index memory and the bandwidth to
 * read it, which is worth having for the meshes that fit: anything under
 * 65,536 vertices, i.e. most of them. */
int aevk_ae_indices_reserve_ex(void* tp, int count, int bits) {
    AevkTarget* t = (AevkTarget*)tp;
    aevk_clear_error();
    if (!t) return aevk_fail(AEVK_ERR_ARG, "target is null");
    if (count < 0) return aevk_fail(AEVK_ERR_ARG, "index count must not be negative");
    if (bits != 16 && bits != 32) {
        return aevk_fail(AEVK_ERR_ARG, "index width must be 16 or 32 bits (got %d)", bits);
    }
    size_t stride = (bits == 16) ? sizeof(uint16_t) : sizeof(uint32_t);
    if ((size_t)count > (size_t)(SIZE_MAX / stride)) {
        return aevk_fail(AEVK_ERR_ARG, "index count %d is too large", count);
    }

    AevkDevice* d = t->dev;
    int width_changed = (t->index_bits != bits);
    if (count > t->ibuf_capacity || width_changed) {
        VkDeviceSize need = (VkDeviceSize)count * (VkDeviceSize)stride;
        d->da.vkDeviceWaitIdle(d->device);
        if (t->ibuf_ptr) { d->da.vkUnmapMemory(d->device, t->ibuf_mem); t->ibuf_ptr = NULL; }
        if (t->ibuf)     { d->da.vkDestroyBuffer(d->device, t->ibuf, NULL); t->ibuf = VK_NULL_HANDLE; }
        if (t->ibuf_mem) { d->da.vkFreeMemory(d->device, t->ibuf_mem, NULL); t->ibuf_mem = VK_NULL_HANDLE; }
        t->ibuf_capacity = 0;

        int rc = aevk_make_buffer(d, need, VK_BUFFER_USAGE_INDEX_BUFFER_BIT,
                                  VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT |
                                  VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
                                  &t->ibuf, &t->ibuf_mem);
        if (rc != AEVK_OK) return rc;
        VkResult r = d->da.vkMapMemory(d->device, t->ibuf_mem, 0, need, 0, &t->ibuf_ptr);
        if (r != VK_SUCCESS) return aevk_fail(AEVK_ERR_OOM, "vkMapMemory failed (%d)", (int)r);
        t->ibuf_capacity = count;
    }
    if (t->index_count != count || width_changed) aevk_invalidate_records(t);
    t->index_count = count;
    t->index_bits = bits;
    return AEVK_OK;
}

int aevk_ae_indices_set(void* tp, int index, int value) {
    AevkTarget* t = (AevkTarget*)tp;
    aevk_clear_error();
    if (!t || !t->ibuf_ptr) return aevk_fail(AEVK_ERR_ARG, "reserve indices first");
    if (index < 0 || index >= t->index_count) {
        return aevk_fail(AEVK_ERR_ARG, "index %d is outside 0..%d", index, t->index_count - 1);
    }
    if (value < 0) return aevk_fail(AEVK_ERR_ARG, "vertex index must not be negative");
    if (value >= t->vertex_count) {
        return aevk_fail(AEVK_ERR_ARG, "index %d points past the %d uploaded vertices",
                         value, t->vertex_count);
    }
    if (t->index_bits == 16) {
        if (value > 65535) {
            return aevk_fail(AEVK_ERR_ARG,
                             "vertex index %d does not fit in a 16-bit index", value);
        }
        ((uint16_t*)t->ibuf_ptr)[index] = (uint16_t)value;
    } else {
        ((uint32_t*)t->ibuf_ptr)[index] = (uint32_t)value;
    }
    aevk_invalidate_records(t);
    return AEVK_OK;
}

int aevk_ae_verts_set(void* tp, int index,
                      double x, double y, double r, double g, double b) {
    AevkTarget* t = (AevkTarget*)tp;
    if (!t || !t->vbuf_ptr) return aevk_fail(AEVK_ERR_ARG, "reserve vertices first");
    if (index < 0 || index >= t->vertex_count) {
        return aevk_fail(AEVK_ERR_ARG, "vertex %d is outside 0..%d", index, t->vertex_count - 1);
    }
    float* v = (float*)t->vbuf_ptr + (size_t)index * 5u;
    v[0] = (float)x; v[1] = (float)y;
    v[2] = (float)r; v[3] = (float)g; v[4] = (float)b;
    return AEVK_OK;
}

int aevk_ae_draw(void* t, void* p, double r, double g, double b, double a) {
    return aevk_draw((AevkTarget*)t, (AevkPipeline*)p,
                     (float)r, (float)g, (float)b, (float)a);
}

int aevk_ae_copy_rgba(void* t, void* dest, int dest_len) {
    if (dest_len < 0) return aevk_fail(AEVK_ERR_ARG, "negative destination length");
    return aevk_read_rgba((AevkTarget*)t, dest, (size_t)dest_len);
}

/* The pixels of the frame that finished most recently, waiting for it first.
 * Every reader goes through this: with frames in flight the caller may not
 * have waited, and reading a buffer the GPU is still writing hands back a torn
 * frame. NULL when the target has no mapping or the wait failed. */
static const unsigned char* aevk_readable_attachment(AevkTarget* t, int att) {
    if (!t || !t->frames || !t->readback_on || att < 0 || att > t->extra) return NULL;
    AevkDevice* d = t->dev;
    AEVK_MUTEX_LOCK(&d->lock);
    /* The NEWEST frame, not the last one that happened to be waited on: a
     * caller reading after three submits means "show me what I just drew".
     * Earlier frames may still be in flight, and are waited on when their slot
     * comes round again or when the target is destroyed. */
    int slot = t->last_submitted >= 0 ? t->last_submitted : t->last_done;
    int rc = aevk_wait_frame_locked(t, slot);
    AEVK_MUTEX_UNLOCK(&d->lock);
    if (rc != AEVK_OK) return NULL;
    return (const unsigned char*)(att ? t->frames[slot].xreadback_ptr[att - 1] : t->frames[slot].readback_ptr);
}

static const unsigned char* aevk_readable_pixels(AevkTarget* t) { return aevk_readable_attachment(t, 0); }

/* Packed 0xRRGGBBAA for one pixel, as a non-negative 64-bit value, or -1 when
 * the coordinates are outside the image or there is no frame to read. 64 bits
 * so that every colour, opaque white (0xFFFFFFFF) included, is distinct from
 * the failure. Reads the mapped buffer directly, so a test can sample without
 * copying the whole frame. */
int64_t aevk_ae_pixel(void* tp, int x, int y) {
    AevkTarget* t = (AevkTarget*)tp;
    aevk_clear_error();
    if (!t) { aevk_fail(AEVK_ERR_ARG, "target has no readback"); return -1; }
    if (x < 0 || y < 0 || x >= t->width || y >= t->height) {
        aevk_fail(AEVK_ERR_ARG, "pixel %d,%d is outside %dx%d", x, y, t->width, t->height);
        return -1;
    }
    if (!t->readback_on) {
        aevk_fail(AEVK_ERR_ARG, "readback is off for this target (target_set_readback)");
        return -1;
    }
    const unsigned char* base = aevk_readable_pixels(t);
    if (!base) { aevk_fail(AEVK_ERR_ARG, "target has no readback"); return -1; }
    const unsigned char* px =
        base + ((size_t)y * (size_t)t->width + (size_t)x) * (size_t)t->bytes_per_pixel;
    return (int64_t)(((uint32_t)aevk_channel_u8(t, px, 0) << 24) |
                     ((uint32_t)aevk_channel_u8(t, px, 1) << 16) |
                     ((uint32_t)aevk_channel_u8(t, px, 2) << 8)  |
                      (uint32_t)aevk_channel_u8(t, px, 3));
}

/* One channel of one pixel at full precision: the float value for the float
 * formats, the stored byte over 255 for the 8-bit ones. A float target's
 * HDR values above 1 are only visible this way. NaN (with the reason set)
 * for a bad coordinate or channel. */
double aevk_ae_pixel_value(void* tp, int x, int y, int channel) {
    AevkTarget* t = (AevkTarget*)tp;
    aevk_clear_error();
    const double nan = (double)NAN;
    if (!t) { aevk_fail(AEVK_ERR_ARG, "target is null"); return nan; }
    if (x < 0 || y < 0 || x >= t->width || y >= t->height) {
        aevk_fail(AEVK_ERR_ARG, "pixel %d,%d is outside %dx%d", x, y, t->width, t->height);
        return nan;
    }
    if (channel < 0 || channel > 3) {
        aevk_fail(AEVK_ERR_ARG, "channel %d is not 0..3", channel);
        return nan;
    }
    if (!t->readback_on) {
        aevk_fail(AEVK_ERR_ARG, "readback is off for this target (target_set_readback)");
        return nan;
    }
    const unsigned char* base = aevk_readable_pixels(t);
    if (!base) { aevk_fail(AEVK_ERR_ARG, "target has no readback"); return nan; }
    const unsigned char* px =
        base + ((size_t)y * (size_t)t->width + (size_t)x) * (size_t)t->bytes_per_pixel;
    return (double)aevk_channel_value(t, px, channel);
}

/* One channel of one pixel of colour attachment `att` at full precision
 * (#2386); attachment 0 is what pixel_value reads. NaN, with the reason set,
 * for a bad attachment, coordinate or channel. */
double aevk_ae_pixel_value_at(void* tp, int att, int x, int y, int channel) {
    AevkTarget* t = (AevkTarget*)tp;
    aevk_clear_error();
    const double nan = (double)NAN;
    if (!t) { aevk_fail(AEVK_ERR_ARG, "target is null"); return nan; }
    if (att < 0 || att > t->extra) {
        aevk_fail(AEVK_ERR_ARG, "the target has colour attachments 0..%d, not %d", t->extra, att);
        return nan;
    }
    if (att == 0) return aevk_ae_pixel_value(tp, x, y, channel);
    if (x < 0 || y < 0 || x >= t->width || y >= t->height) {
        aevk_fail(AEVK_ERR_ARG, "pixel %d,%d is outside %dx%d", x, y, t->width, t->height);
        return nan;
    }
    if (channel < 0 || channel > 3) {
        aevk_fail(AEVK_ERR_ARG, "channel %d is not 0..3", channel);
        return nan;
    }
    if (!t->readback_on) {
        aevk_fail(AEVK_ERR_ARG, "readback is off for this target (target_set_readback)");
        return nan;
    }
    const unsigned char* base = aevk_readable_attachment(t, att);
    if (!base) { aevk_fail(AEVK_ERR_ARG, "target has no readback"); return nan; }
    const unsigned char* px =
        base + ((size_t)y * (size_t)t->width + (size_t)x) * (size_t)t->xbpp[att - 1];
    return (double)aevk_format_channel(t->xformat[att - 1], px, channel);
}

/* Binary PPM (P6). Chosen over PNG because it needs no compressor, so the
 * example and the CI leg carry no extra dependency and the bytes on disk are
 * trivially checkable. */
int aevk_ae_save_ppm(void* tp, const char* path) {
    AevkTarget* t = (AevkTarget*)tp;
    aevk_clear_error();
    if (!t || !path) return aevk_fail(AEVK_ERR_ARG, "target or path is null");
    if (!t->readback_on) {
        return aevk_fail(AEVK_ERR_ARG, "readback is off for this target (target_set_readback)");
    }
    const unsigned char* src = aevk_readable_pixels(t);
    if (!src) return aevk_fail(AEVK_ERR_ARG, "target has no readback");

    FILE* f = fopen(path, "wb");
    if (!f) return aevk_fail(AEVK_ERR_ARG, "cannot open %s for writing", path);
    if (fprintf(f, "P6\n%d %d\n255\n", t->width, t->height) < 0) {
        fclose(f);
        return aevk_fail(AEVK_ERR_ARG, "cannot write the PPM header to %s", path);
    }

    size_t pixels = (size_t)t->width * (size_t)t->height;
    for (size_t i = 0; i < pixels; i++) {
        const unsigned char* px = src + i * (size_t)t->bytes_per_pixel;
        unsigned char rgb[3] = { aevk_channel_u8(t, px, 0), aevk_channel_u8(t, px, 1),
                                 aevk_channel_u8(t, px, 2) };
        if (fwrite(rgb, 1, 3, f) != 3) {
            fclose(f);
            return aevk_fail(AEVK_ERR_ARG, "short write to %s", path);
        }
    }
    if (fclose(f) != 0) return aevk_fail(AEVK_ERR_ARG, "cannot flush %s", path);
    return AEVK_OK;
}

/* Presentation and resizing (#1505). `kind` is an AEVK_WINDOW_* value;
 * `display` and `window` are the handles a toolkit's native view hands out. */
int aevk_ae_target_resize(void* t, int w, int h) {
    return aevk_target_resize((AevkTarget*)t, w, h);
}
int aevk_ae_target_set_readback(void* t, int on) {
    return aevk_target_set_readback((AevkTarget*)t, on);
}
int aevk_ae_target_readback(void* t) { return aevk_target_readback((const AevkTarget*)t); }

/* Colour formats (#1514). */
void* aevk_ae_target_create_format(void* d, int w, int h, int format, int want_depth, int samples) {
    return (void*)aevk_target_create_format((AevkDevice*)d, w, h, format, want_depth, samples);
}
int aevk_ae_target_format(void* t) { return aevk_target_format((const AevkTarget*)t); }
int aevk_ae_target_bytes_per_pixel(void* t) {
    return aevk_target_bytes_per_pixel((const AevkTarget*)t);
}
int aevk_ae_copy_rgba8(void* t, void* dest, int dest_len) {
    if (dest_len < 0) return aevk_fail(AEVK_ERR_ARG, "negative destination length");
    return aevk_read_rgba8((AevkTarget*)t, dest, (size_t)dest_len);
}

void* aevk_ae_swapchain_create(void* d, int kind, void* display, void* window, int w, int h) {
    return (void*)aevk_swapchain_create((AevkDevice*)d, kind, display, window, w, h);
}
void aevk_ae_swapchain_destroy(void* sc) { aevk_swapchain_destroy((AevkSwapchain*)sc); }
int aevk_ae_swapchain_resize(void* sc, int w, int h) {
    return aevk_swapchain_resize((AevkSwapchain*)sc, w, h);
}
int aevk_ae_swapchain_set_vsync(void* sc, int on) {
    return aevk_swapchain_set_vsync((AevkSwapchain*)sc, on);
}
int aevk_ae_swapchain_width(void* sc)  { return aevk_swapchain_width((const AevkSwapchain*)sc); }
int aevk_ae_swapchain_height(void* sc) { return aevk_swapchain_height((const AevkSwapchain*)sc); }
int aevk_ae_swapchain_format(void* sc) { return aevk_swapchain_format((const AevkSwapchain*)sc); }
/* The count as an int: two billion presented frames is over a year at 60 Hz,
 * and an Aether int is what the rest of the surface speaks. */
int aevk_ae_swapchain_presented(void* sc) {
    long long n = aevk_swapchain_presented((const AevkSwapchain*)sc);
    return n > 0x7fffffffLL ? 0x7fffffff : (int)n;
}
int aevk_ae_present(void* sc, void* t) {
    return aevk_present((AevkSwapchain*)sc, (AevkTarget*)t);
}

/* Buffers and compute (#1515). */
void* aevk_ae_buffer_create(void* d, int bytes) {
    if (bytes < 0) { aevk_fail(AEVK_ERR_ARG, "negative buffer size"); return NULL; }
    return (void*)aevk_buffer_create((AevkDevice*)d, (size_t)bytes);
}
void aevk_ae_buffer_destroy(void* b) { aevk_buffer_destroy((AevkBuffer*)b); }
int aevk_ae_buffer_size(void* b) {
    size_t n = aevk_buffer_size((const AevkBuffer*)b);
    return n > 0x7fffffffu ? 0x7fffffff : (int)n;
}
int aevk_ae_buffer_write(void* b, int offset, const void* data, int len) {
    if (offset < 0 || len < 0) return aevk_fail(AEVK_ERR_ARG, "negative offset or length");
    return aevk_buffer_write((AevkBuffer*)b, (size_t)offset, data, (size_t)len);
}
int aevk_ae_buffer_read(void* b, int offset, void* dest, int len) {
    if (offset < 0 || len < 0) return aevk_fail(AEVK_ERR_ARG, "negative offset or length");
    return aevk_buffer_read((AevkBuffer*)b, (size_t)offset, dest, (size_t)len);
}
/* Element access by 4-byte index, so a caller fills a float[] or int[] the
 * shader declares without packing bytes. */
int aevk_ae_buffer_set_float(void* b, int index, double value) {
    float f = (float)value;
    if (index < 0) return aevk_fail(AEVK_ERR_ARG, "negative index");
    return aevk_buffer_write((AevkBuffer*)b, (size_t)index * 4u, &f, sizeof(f));
}
double aevk_ae_buffer_float(void* b, int index) {
    float f = 0.0f;
    if (index < 0) { aevk_fail(AEVK_ERR_ARG, "negative index"); return (double)NAN; }
    if (aevk_buffer_read((AevkBuffer*)b, (size_t)index * 4u, &f, sizeof(f)) != AEVK_OK) {
        return (double)NAN;
    }
    return (double)f;
}
int aevk_ae_buffer_set_int(void* b, int index, int value) {
    int32_t v = (int32_t)value;
    if (index < 0) return aevk_fail(AEVK_ERR_ARG, "negative index");
    return aevk_buffer_write((AevkBuffer*)b, (size_t)index * 4u, &v, sizeof(v));
}
/* 0 with the reason set when the index is outside the buffer; check
 * last_error() when 0 is a value the buffer could hold. */
int aevk_ae_buffer_int(void* b, int index) {
    int32_t v = 0;
    if (index < 0) { aevk_fail(AEVK_ERR_ARG, "negative index"); return 0; }
    if (aevk_buffer_read((AevkBuffer*)b, (size_t)index * 4u, &v, sizeof(v)) != AEVK_OK) return 0;
    return (int)v;
}

int aevk_ae_bindings_storage(void* b, int binding) {
    return aevk_bindings_storage((AevkBindings*)b, binding);
}
int aevk_ae_material_set_buffer(void* m, int binding, void* buf) {
    return aevk_material_set_buffer((AevkMaterial*)m, binding, (AevkBuffer*)buf);
}
int aevk_ae_set_buffer(void* p, int binding, void* buf) {
    return aevk_pipeline_set_buffer((AevkPipeline*)p, binding, (AevkBuffer*)buf);
}

void* aevk_ae_compute_create(void* d, const char* spv, int len, void* bindings, int push_bytes) {
    if (len < 0) { aevk_fail(AEVK_ERR_SHADER, "negative SPIR-V length"); return NULL; }
    return (void*)aevk_compute_create((AevkDevice*)d, spv, (size_t)len,
                                      (const AevkBindings*)bindings, push_bytes);
}
void aevk_ae_compute_destroy(void* c) { aevk_compute_destroy((AevkCompute*)c); }
int aevk_ae_compute_set_buffer(void* c, int binding, void* buf) {
    return aevk_compute_set_buffer((AevkCompute*)c, binding, (AevkBuffer*)buf);
}
int aevk_ae_compute_set_texture(void* c, int binding, void* tex) {
    return aevk_compute_set_texture((AevkCompute*)c, binding, (AevkTexture*)tex);
}
int aevk_ae_compute_set_push(void* c, const void* data, int len) {
    if (len < 0) return aevk_fail(AEVK_ERR_ARG, "negative push length");
    return aevk_compute_set_push((AevkCompute*)c, data, (size_t)len);
}
/* Push constants by 4-byte slot: a float, or a 32-bit int (an `int` or
 * `uint` member in the shader's block). */
static int aevk_compute_push_word(AevkCompute* c, int index, const void* word) {
    aevk_clear_error();
    if (!c) return aevk_fail(AEVK_ERR_ARG, "compute is null");
    int n = (int)(c->push_bytes / 4u);
    if (index < 0 || index >= n) {
        return aevk_fail(AEVK_ERR_ARG, "push slot %d is outside 0..%d", index, n - 1);
    }
    memcpy(c->push + (size_t)index * 4u, word, 4);
    return AEVK_OK;
}
int aevk_ae_compute_push_float(void* c, int index, double value) {
    float f = (float)value;
    return aevk_compute_push_word((AevkCompute*)c, index, &f);
}
int aevk_ae_compute_push_int(void* c, int index, int value) {
    int32_t v = (int32_t)value;
    return aevk_compute_push_word((AevkCompute*)c, index, &v);
}
int aevk_ae_compute_set_timeout_ms(void* c, int ms) {
    return aevk_compute_set_timeout_ms((AevkCompute*)c, ms);
}
int aevk_ae_dispatch(void* c, int gx, int gy, int gz) {
    return aevk_dispatch((AevkCompute*)c, gx, gy, gz);
}
int aevk_ae_dispatch_async(void* c, int gx, int gy, int gz) {
    return aevk_dispatch_async((AevkCompute*)c, gx, gy, gz);
}
int aevk_ae_compute_wait(void* c) { return aevk_compute_wait((AevkCompute*)c); }
int aevk_ae_compute_set_timing(void* c, int on) { return aevk_compute_set_timing((AevkCompute*)c, on); }
double aevk_ae_compute_gpu_ms(void* c) { return aevk_compute_gpu_ms((const AevkCompute*)c); }

/* The loader's entry points for contrib.vulkan.vk, the generated module that
 * drives the API directly (#1506). It goes through the loader this file
 * opens at runtime rather than linking one, so a program using it starts
 * where there is no Vulkan and learns so from the results, as one using the
 * rest of the module does. Each returns NULL where there is no loader or no
 * such entry point. */

/* An entry point the loader exports: every core command and the window-
 * system ones (surface, swapchain), each dispatching on its first handle. */
void* aevk_ae_loader_proc(const char* name) {
    if (!name || aevk_load_library() != AEVK_OK) return NULL;
    return (void*)AEVK_DLSYM(g_lib, name);
}

/* vkGetInstanceProcAddr: `instance` may be NULL for the global commands. */
void* aevk_ae_instance_proc(void* instance, const char* name) {
    if (!name || aevk_load_library() != AEVK_OK) return NULL;
    return (void*)g_gipa((VkInstance)instance, name);
}

/* vkGetDeviceProcAddr: the driver's own entry, skipping the loader's
 * dispatch, for a command whose first handle belongs to `device`. */
void* aevk_ae_device_proc(void* device, const char* name) {
    if (!name || !device || aevk_load_library() != AEVK_OK) return NULL;
    PFN_vkGetDeviceProcAddr gdpa =
        (PFN_vkGetDeviceProcAddr)AEVK_DLSYM(g_lib, "vkGetDeviceProcAddr");
    if (!gdpa) return NULL;
    return (void*)gdpa((VkDevice)device, name);
}

/* A VkSurfaceKHR for `window` on the caller's `instance` (#2199), through
 * `gipa` when the program adopted one (load_instance_with) and the loader's
 * own vkGetInstanceProcAddr otherwise. NULL with the reason in last_error();
 * a kind this build or the instance cannot serve names the missing
 * extension, which aevk_ae_surface_extension spells for enabling it. */
void* aevk_ae_surface_create(void* gipa, void* instance, int kind, void* display, void* window) {
    aevk_clear_error();
    PFN_vkGetInstanceProcAddr resolve = (PFN_vkGetInstanceProcAddr)gipa;
    if (!resolve) {
        if (aevk_load_library() != AEVK_OK) return NULL;
        resolve = g_gipa;
    }
    VkSurfaceKHR surface = VK_NULL_HANDLE;
    if (aevk_surface_for_instance((VkInstance)instance, resolve, kind, display, window,
                                  &surface) != AEVK_OK) {
        return NULL;
    }
    return (void*)surface;
}

const char* aevk_ae_surface_extension(int kind) { return aevk_surface_extension(kind); }

/* The arrays contrib.vulkan.vk's <command>_all helpers fill: zeroed, and
 * NULL when count * size overflows or memory runs out. */
void* aevk_ae_array_alloc(int count, int size) {
    if (count <= 0 || size <= 0 || (size_t)count > SIZE_MAX / (size_t)size) return NULL;
    return calloc((size_t)count, (size_t)size);
}

void aevk_ae_array_free(void* p) { free(p); }

/* A string argument for a command contrib.vulkan.vk calls through a function
 * pointer: the C characters of whatever Aether holds (a wrapped AetherString
 * included), with NULL kept NULL, since Vulkan tells a NULL layer name (the
 * loader's own extensions) from an empty one. Declared `@aether string` on
 * the Aether side, so it receives the value as Aether holds it. */
extern const char* aether_string_data(const void* s);
void* aevk_ae_cstr(const void* s) {
    return s ? (void*)aether_string_data(s) : NULL;
}

/* sizeof a handle, which Aether cannot spell: a dispatchable one is a
 * pointer, a non-dispatchable one a pointer on 64-bit targets and a
 * uint64_t on 32-bit ones. */
int aevk_ae_handle_size(int dispatchable) {
    return dispatchable ? (int)sizeof(VkInstance) : (int)sizeof(VkSemaphore);
}
