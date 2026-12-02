#!/usr/bin/env bash
# contrib_check.sh — build + RUN every contrib test_*.ae (not just type-check).
#
# The nightly used to only `ae check` (type-check) contrib modules — which is
# exactly what failed to catch the tinyweb WebSocket server rot (it compiled
# fine; it was runtime-broken). This runs the actual tests, so runtime and (with
# VALGRIND=1) leak regressions surface.
#
# Usage:
#   .github/scripts/contrib_check.sh            # build + run each test
#   VALGRIND=1 .github/scripts/contrib_check.sh # ... under valgrind (leak gate)
#   LSAN=1 .github/scripts/contrib_check.sh     # LeakSanitizer gate (vulkan)
#   ONLY="metal/ vulkan/" .github/scripts/contrib_check.sh
#                                               # only the entries whose label
#                                               # starts with one of these
#
# Assumes ./build/ae is already built (the Makefile target depends on it).
# Exits nonzero if any contrib test fails to build, fails at runtime, or (under
# valgrind) leaks. Each test binary is expected to self-terminate — the tinyweb
# server tests run an in-process client+server and exit(0)/exit(1) on their own.
set -u

AE="./build/ae"
EXE_EXT="${EXE_EXT:-}"
VALGRIND="${VALGRIND:-0}"
LSAN="${LSAN:-0}"
ONLY="${ONLY:-}"
VG="valgrind --leak-check=full --fair-sched=yes --error-exitcode=99 --errors-for-leak-kinds=definite"

# LeakSanitizer gate (leakgate = "lsan"). Standalone LSan, not ASan: ASan's
# memcpy interceptor walks its shadow map, and lavapipe's LLVM JIT maps code
# outside it, so an ASan build dies with SEGV inside RuntimeDyld before the
# first draw. LSan alone intercepts the allocators and checks at exit, which
# the JIT does not disturb.
LSAN_CFLAGS="-fsanitize=leak -fno-omit-frame-pointer -g"
LSAN_SUPP="$(pwd)/.github/scripts/lsan-contrib.supp"
LSAN_KEEP_SRC="$(pwd)/.github/scripts/lsan_keep_modules.c"
LSAN_KEEP_SO="$(pwd)/build/contrib-check/lsan_keep_modules.so"

# On macOS a test that dies from a signal leaves a crash report behind, and the
# exit code alone ("exit 139") does not say where it died. The helper prints
# the report's crashed thread into the log (#2287).
CRASH_REPORT=""
if [ "$(uname -s)" = "Darwin" ] && command -v python3 >/dev/null 2>&1; then
  CRASH_REPORT="python3 $(pwd)/.github/scripts/print_crash_report.py"
fi

# A hard timeout per test, so a hung server test can never wedge the run:
# GNU coreutils `timeout` on Linux and MSYS2, `gtimeout` on macOS (coreutils
# via brew), none on a macOS without coreutils, where tests run unbounded.
# A leak's second run, for its stacks, unwinds on every allocation: it gets
# longer.
if command -v timeout >/dev/null 2>&1; then
  TO="timeout 120"; TO_STACKS="timeout 600"
elif command -v gtimeout >/dev/null 2>&1; then
  TO="gtimeout 120"; TO_STACKS="gtimeout 600"
else
  TO=""; TO_STACKS=""
fi

rc=0
run_dir="build/contrib-check"
mkdir -p "$run_dir"

# Each entry: "<label>|<test.ae>|<extra C files>|<leakgate>".
#   leakgate = "leak" : under VALGRIND=1 this test is also a LEAK gate.
#   leakgate = "lsan" : under LSAN=1 this test is built with LeakSanitizer and
#                       gated on it (see the vulkan block for why not valgrind).
#   leakgate = "run"  : run for correctness only; excluded from every leak gate.
# Extra C files are passed via --extra. Keep this table in sync as contrib
# modules gain tests.
#
# Why some tests are run-only under valgrind: the tinyweb tests were written to
# `exit()` on completion (and the server tests keep an actor blocked in an
# accept loop), so the process is torn down without running scope-end heap
# cleanup — valgrind reports the still-live buffers as "leaks" even though the
# code is correct. Those tests are gated for RUNTIME correctness (the thing that
# actually caught the WS rot); making them leak-clean is separate follow-up
# work. i18n/collate was written leak-clean by design, so it IS leak-gated.
AVC="contrib/avcodec"
TW="contrib/tinyweb"
I18N="contrib/i18n"
VK="contrib/vulkan"
DX="contrib/d3d12"
MT="contrib/metal"
SQL="contrib/sqlite"
NT="contrib/templating/native"
XE="contrib/parsers/xml_expat"
LQ="contrib/templating/liquid"
# <label>|<test .ae>|<extra C sources>|<leakgate>|<pkg-config link>|<pkg-config headers>
#
# Column 5 is optional and names the pkg-config modules the test needs to
# BUILD against, both --cflags and --libs. It exists because `ae build --extra
# foo.c` compiles the shim but has no way to pass -I or -l flags, so a module
# needing a system library compiles and then dies at link. When either column
# is set the runner stages an aether.toml workspace (the shape
# contrib/sqlite/test_sqlite.ae needs) so the flags reach gcc, and SKIPS
# the entry when pkg-config cannot find the modules: an absent system library
# is a provisioning gap, not a test failure.
TESTS=(
  # avcodec: needs FFmpeg's dev libraries to LINK and the ffmpeg BINARY to
  # generate its clip; the test itself SKIPs cleanly without the latter.
  "avcodec/decode|$AVC/test_avcodec.ae|$AVC/aether_avcodec.c|run|libavcodec libavformat libavutil libswscale libswresample"
  # sqlite: co-located spec (replaces tests/integration/sqlite_{roundtrip,
  # prepared}/). Built the way a user's program is: through the module's
  # @link and the archives `make contrib` builds -- the vendored amalgamation
  # when it can be fetched (#1372), the system sqlite3 otherwise. No
  # pkg-config column: neither path needs one, and the veneer step above
  # SKIPs the entry when neither is available.
  "sqlite/roundtrip|$SQL/test_sqlite.ae||run|"
  # xmp: the tracker-module player, built like sqlite: through the module's
  # @link and the archives `make contrib` builds -- libxmp from the pinned
  # source when it can be fetched, the system libxmp otherwise; the veneer
  # step above SKIPs the entry when neither is there. Its modules are written
  # by the test, and its std.audio half runs on the headless engine, so it
  # needs no sound card. Leak-clean.
  "xmp/player|contrib/xmp/test_xmp.ae||leak|"
  # templating/native: co-located spec (replaces the four
  # tests/integration/native_templating_* dirs). Pure Aether — no system
  # library, so no pkg-config column and nothing to skip on.
  "templating/native|$NT/test_native.ae||run|"
  # parsers/xml_expat: co-located spec (replaces
  # tests/integration/contrib_xml_expat/). Needs libexpat to link, so
  # column 5 stages the workspace and SKIPs when pkg-config cannot find it.
  "parsers/xml_expat|$XE/test_xml_expat.ae|$XE/aether_xml_expat.c|run|expat"
  # templating/liquid: five co-located specs grouped by feature, replacing
  # 22 tests/integration/liquid_*/ dirs. Pure Aether, no system library.
  # (liquid_sandbox_gate stays a .sh — it drives aetherc and asserts on
  # compiler diagnostics, which a spec cannot do.)
  "templating/liquid/syntax|$LQ/test_syntax.ae||run|"
  "templating/liquid/values|$LQ/test_values.ae||run|"
  "templating/liquid/tags|$LQ/test_tags.ae||run|"
  "templating/liquid/filters|$LQ/test_filters.ae||run|"
  "templating/liquid/inheritance|$LQ/test_inheritance.ae||run|"
  "tinyweb/spec|$TW/test_spec.ae||run|"
  "tinyweb/inventory|$TW/test_inventory.ae||run|"
  "tinyweb/integration|$TW/test_integration.ae||run|"
  "tinyweb/schema_api|$TW/test_schema_api.ae||run|"
  "tinyweb/streams|$TW/test_streams.ae||run|"
  "tinyweb/monitor|$TW/test_monitor.ae||run|"
  "i18n/collate|$I18N/collate/test_collate.ae|$I18N/aether_i18n.c std/unicode/utf8proc/utf8proc.c $I18N/ducet/ducet_data.c|leak|"
  # png: pure Aether over std.zlib; its test decodes what it encoded.
  "png/encode|contrib/png/test_png.ae||leak|"
  # jq: a port of gojq. Pure Aether over std.json and std.regex; its one C
  # file (aether_jq.c) is pulled in by value.ae's @source, so no --extra.
  # Unit specs (value, lexer, parser) through behaviour (eval, paths,
  # builtins) to the facade (jq); every one is written leak-clean.
  # quickjs: the QuickJS engine (quickjs-ng's amalgamation, pinned in
  # contrib/quickjs/amalgamation.lock and fetched below), compiled through
  # aether_quickjs.c's @source. Leak-clean: the test releases every handle
  # and checks the runtime holds none. SKIPs if the amalgamation could not
  # be fetched.
  "quickjs/engine|contrib/quickjs/test_quickjs.ae||leak|"
  # quickjs/raw: raw host functions and the engine readers (aether_quickjs.h),
  # through C raw functions (tests/support/quickjs_raw) that report what each
  # reader says about real values; no getter or trap may run.
  "quickjs/raw|contrib/quickjs/test_quickjs_raw.ae|tests/support/quickjs_raw/quickjs_raw.c|leak|"
  "jq/value|contrib/jq/test_value.ae||leak|"
  "jq/lexer|contrib/jq/test_lexer.ae||leak|"
  "jq/parser|contrib/jq/test_parser.ae||leak|"
  "jq/eval|contrib/jq/test_eval.ae||leak|"
  "jq/paths|contrib/jq/test_paths.ae||leak|"
  "jq/builtins|contrib/jq/test_builtins.ae||leak|"
  "jq/facade|contrib/jq/test_jq.ae||leak|"
  # jq beside std.jsonpath, in both import orders: each package imports its
  # own `parser`, and those must stay two modules (#2255).
  "jq/with-jsonpath|contrib/jq/test_with_jsonpath.ae||leak|"
  "jq/after-jsonpath|contrib/jq/test_after_jsonpath.ae||leak|"
  # Hostile-input specs: programs nested past the stack (nesting), values
  # nested past the depth cap and runaway recursion (depth), and numbers,
  # NUL, duplicate keys, regexes, unbounded work (hardening).
  #
  # nesting's chains are tens of thousands deep, to trip a STACK-size guard
  # on every runner, which makes it the slowest entry under valgrind: about
  # 58 s on the Linux runner, build included (depth: 49 s). It was run-only
  # until #2277: setpath built a 100000-deep value quadratically before
  # refusing it, 76 s natively on a stack big enough to hold the walk, and
  # far more under valgrind.
  "jq/nesting|contrib/jq/test_nesting.ae||leak|"
  "jq/depth|contrib/jq/test_depth.ae||leak|"
  "jq/hardening|contrib/jq/test_hardening.ae||leak|"
  # vulkan: needs only the HEADERS to build (the loader is opened at runtime),
  # and SKIPs itself at runtime when no driver is installed.
  #
  # Leak-gated under LSAN=1, not under valgrind. The CI driver is lavapipe,
  # whose LLVM JIT valgrind cannot follow: a single render reports ~13k errors
  # from ~1000 contexts, all inside libvulkan and the driver's own worker
  # threads, and the "definitely lost" total moves run to run. Gating on that
  # would measure Mesa. LSan suppresses by MODULE instead, so the driver's
  # allocations are excluded by object while every allocation this repo makes
  # is still gated: 464 bytes of driver noise, and a deliberate malloc in
  # aether_vulkan.c fails the leg with the function and line named.
  "vulkan/offscreen|$VK/test_vulkan.ae||lsan||vulkan"
  "vulkan/resources|$VK/test_vulkan_resources.ae||lsan||vulkan"
  "vulkan/actors|$VK/test_vulkan_actors.ae||lsan||vulkan"
  "vulkan/depth-msaa|$VK/test_vulkan_depth_msaa.ae||lsan||vulkan"
  "vulkan/frames|$VK/test_vulkan_frames.ae||lsan||vulkan"
  "vulkan/materials|$VK/test_vulkan_materials.ae||lsan||vulkan"
  "vulkan/sampling|$VK/test_vulkan_sampling.ae||lsan||vulkan"
  "vulkan/draws|$VK/test_vulkan_draws.ae||lsan||vulkan"
  "vulkan/textures|$VK/test_vulkan_textures.ae||lsan||vulkan"
  "vulkan/formats|$VK/test_vulkan_formats.ae||lsan||vulkan"
  "vulkan/compute|$VK/test_vulkan_compute.ae||lsan||vulkan"
  "vulkan/raw|$VK/test_vulkan_raw.ae||lsan||vulkan"
  # Ray queries through contrib.vulkan.vk (#2203): builds a BLAS and a TLAS
  # and traces through them. Skips where the device has no ray query
  # (lavapipe before Mesa 24.1, MoltenVK), so the Ubuntu 22.04 leg's skip
  # assertion leaves it out. It must pass on the Ubuntu 24.04 legs (x86_64
  # and arm64, ci-vulkan-lavapipe-2404) and on Windows' lavapipe.
  "vulkan/ray-query|$VK/test_vulkan_ray_query.ae||lsan||vulkan"
  # Mesh shaders through contrib.vulkan.vk (#2556): draws one meshlet
  # directly, indirectly and with an indirect count. Skips where the device
  # has no VK_EXT_mesh_shader; lavapipe has it from Mesa 23.2.
  "vulkan/mesh-shader|$VK/test_vulkan_mesh_shader.ae||lsan||vulkan"
  # Presents into a real window and reads the screen back. The window comes
  # from the test fixture (tests/support/native_window), which opens X11 at
  # runtime: the Linux leg runs it under Xvfb, and without a display it
  # SKIPs like a machine without a driver.
  "vulkan/present|$VK/test_vulkan_present.ae|tests/support/native_window/native_window.c|lsan||vulkan"
  # The examples are RUN, not just compiled. An example that only builds
  # rots into decoration: both of these render and write a PPM, so a
  # regression that leaves them producing nothing fails here.
  "vulkan/example-triangle|$VK/example_triangle.ae||lsan||vulkan"
  "vulkan/example-parallel|$VK/example_parallel_render.ae||lsan||vulkan"
  "vulkan/example-sprites|$VK/example_sprites.ae||lsan||vulkan"
  # d3d12: builds everywhere (the implementation is Windows-only and the
  # module compiles to stubs elsewhere, so these SKIP there). On the Windows
  # leg they render on WARP, the software rasteriser every Windows ships, so
  # a runner with no GPU still runs every case. Direct3D is outside valgrind's
  # reach, so these are gated for correctness only.
  "d3d12/core|$DX/test_d3d12.ae||run|"
  "d3d12/resources|$DX/test_d3d12_resources.ae||run|"
  "d3d12/sampling|$DX/test_d3d12_sampling.ae||run|"
  "d3d12/draws|$DX/test_d3d12_draws.ae||run|"
  "d3d12/textures|$DX/test_d3d12_textures.ae||run|"
  "d3d12/compute|$DX/test_d3d12_compute.ae||run|"
  "d3d12/actors|$DX/test_d3d12_actors.ae||run|"
  "d3d12/present|$DX/test_d3d12_present.ae|tests/support/native_window/native_window.c|run|"
  "d3d12/example-triangle|$DX/example_triangle.ae||run|"
  # metal: builds everywhere (the implementation is macOS-only and the module
  # compiles to stubs elsewhere, so these SKIP there). The macOS leg renders
  # on the runner's Metal device and asserts they ran. Run-only: the leak
  # gates here are valgrind and LSan on Linux, where Metal does not exist.
  "metal/core|$MT/test_metal.ae||run|"
  "metal/resources|$MT/test_metal_resources.ae||run|"
  "metal/sampling|$MT/test_metal_sampling.ae||run|"
  "metal/draws|$MT/test_metal_draws.ae||run|"
  "metal/textures|$MT/test_metal_textures.ae||run|"
  "metal/compute|$MT/test_metal_compute.ae||run|"
  "metal/actors|$MT/test_metal_actors.ae||run|"
  "metal/present|$MT/test_metal_present.ae|tests/support/native_window/native_window.c|run|"
  "metal/example-triangle|$MT/example_triangle.ae||run|"
)

# Kill any stray cache/test binaries squatting ports before we start (aborted
# server tests orphan busy-looping binaries — the hidden cause of bind flakes).
reap_orphans() {
  pkill -9 -f 'contrib-check/' 2>/dev/null || true
}
reap_orphans

# contrib.quickjs compiles the pinned QuickJS amalgamation, which is fetched,
# not committed (scripts/fetch-quickjs-amalgamation.sh; a no-op once
# fetched). Without it the quickjs/ entries SKIP rather than fail to build.
if ! sh scripts/fetch-quickjs-amalgamation.sh >/dev/null 2>&1; then
  echo "  note: the QuickJS amalgamation could not be fetched; quickjs/ entries will SKIP"
fi

# The LSan gate needs its dlclose shim (see lsan_keep_modules.c: without it the
# driver is unloaded before the leak check and its frames resolve to
# <unknown module>, which no module suppression can match).
if [ "$LSAN" = "1" ]; then
  if ! ${CC:-cc} -shared -fPIC -o "$LSAN_KEEP_SO" "$LSAN_KEEP_SRC" 2>/dev/null; then
    echo "  FAIL  lsan gate: cannot build $LSAN_KEEP_SRC"
    exit 1
  fi
fi

for entry in "${TESTS[@]}"; do
  IFS='|' read -r label src extras leakgate pcmods pchdrs <<< "$entry"

  if [ -n "$ONLY" ]; then
    wanted=0
    for prefix in $ONLY; do
      case "$label" in "$prefix"*) wanted=1 ;; esac
    done
    [ "$wanted" = "1" ] || continue
  fi

  if [ ! -f "$src" ]; then
    printf '  SKIP  %-22s (%s not found)\n' "$label" "$src"
    continue
  fi
  case "$label" in
    quickjs/*)
      if [ ! -f contrib/quickjs/amalgamation/quickjs-amalgam.c ]; then
        printf '  SKIP  %-22s (the QuickJS amalgamation is not fetched)\n' "$label"
        continue
      fi ;;
  esac

  # LSAN=1 is a focused leak leg: it builds the flagged entries with
  # LeakSanitizer and runs only those. Everything else is already covered by
  # the plain and valgrind legs, and rebuilding it here would only cost time.
  use_lsan=0
  if [ "$LSAN" = "1" ]; then
    if [ "$leakgate" != "lsan" ]; then
      continue
    fi
    use_lsan=1
  fi

  safe="$(echo "$label" | tr '/' '_')"
  # Absolute: the program runs from its own scratch directory, so a relative
  # path would resolve there instead of beside the other build output.
  out="$(pwd)/$run_dir/${safe}${EXE_EXT}"
  log="$(pwd)/$run_dir/${safe}.log"
  # assemble --extra flags
  extra_flags=""
  for c in $extras; do extra_flags="$extra_flags --extra $c"; done

  # A module whose module.ae carries `@link("-laether_<mod> ...")` needs
  # that veneer archive on the link line — `make contrib` normally builds
  # it, but this script may run without one (CI does). Build it on demand
  # so the entry does not depend on a leftover artifact. An archive that
  # still cannot be built is a provisioning gap (contrib.sqlite offline with
  # no system sqlite3, say), so the entry SKIPs rather than failing the link.
  veneer="$(sed -n 's/.*@link("-laether_\([a-z0-9_]*\).*/\1/p' \
            "$(dirname "$src")/module.ae" 2>/dev/null | head -1)"
  if [ -n "$veneer" ] && [ ! -f "build/contrib/libaether_$veneer.a" ]; then
    MODULES="$veneer" bash tests/scripts/contrib_build.sh >/dev/null 2>&1 || true
    if [ ! -f "build/contrib/libaether_$veneer.a" ]; then
      printf '  SKIP  %-22s (libaether_%s.a could not be built)\n' "$label" "$veneer"
      continue
    fi
  fi

  if [ -n "$pcmods" ] || [ -n "$pchdrs" ] || [ "$use_lsan" = "1" ]; then
    # Needs system libraries. Skip rather than fail when they are absent —
    # a missing FFmpeg is a provisioning gap on this box, not a code defect.
    if [ -n "$pcmods$pchdrs" ] && ! pkg-config --exists $pcmods $pchdrs 2>/dev/null; then
      printf '  SKIP  %-22s (pkg-config: %s not found)\n' "$label" "$pcmods $pchdrs"
      continue
    fi
    # pkg-config existing does NOT prove the headers are installed: split
    # packagings ship the .pc with the loader and the headers separately
    # (Arch: vulkan-icd-loader provides vulkan.pc, vulkan-headers the
    # includes — every vulkan test FAILed at build on such a box instead
    # of SKIPping). Prove an include of each module's headers actually
    # preprocesses before committing to a build.
    hdr_probe_ok=1
    for m in $pcmods $pchdrs; do
      case "$m" in
        vulkan)        probe_inc='#include <vulkan/vulkan.h>' ;;
        libavcodec)    probe_inc='#include <libavcodec/avcodec.h>' ;;
        libavformat)   probe_inc='#include <libavformat/avformat.h>' ;;
        libavutil)     probe_inc='#include <libavutil/avutil.h>' ;;
        libswscale)    probe_inc='#include <libswscale/swscale.h>' ;;
        libswresample) probe_inc='#include <libswresample/swresample.h>' ;;
        *)             probe_inc='' ;;
      esac
      [ -n "$probe_inc" ] || continue
      if ! printf '%s\n' "$probe_inc" |            ${CC:-cc} -E -x c - $(pkg-config --cflags "$m" 2>/dev/null) >/dev/null 2>&1; then
        printf '  SKIP  %-22s (%s: .pc present but headers missing)\n' "$label" "$m"
        hdr_probe_ok=0
        break
      fi
    done
    [ "$hdr_probe_ok" = "1" ] || continue
    # `ae build --extra` cannot pass -l flags, so stage a workspace whose
    # aether.toml carries them; ae threads link_flags into gcc via
    # get_link_flags(). The avcodec and expat entries rely on this.
    work="$run_dir/${safe}.work"
    rm -rf "$work"; mkdir -p "$work"
    ln -s "$(pwd)/contrib" "$work/contrib"
    cp "$src" "$work/probe.ae"
    # Absolute: the workspace mirrors only contrib/, and an extra source from
    # elsewhere in the tree (a test fixture under tests/support) must still
    # resolve from inside it.
    extra_toml=""
    for c in $extras; do
      case "$c" in /*) abs_c="$c" ;; *) abs_c="$(pwd)/$c" ;; esac
      # Under MSYS2 the shell's /d/... spelling means nothing to the native
      # ae and gcc that read aether.toml; hand them the Windows path.
      if command -v cygpath >/dev/null 2>&1; then abs_c="$(cygpath -m "$abs_c")"; fi
      extra_toml="$extra_toml\"$abs_c\", "
    done
    {
      printf '[project]\nname = "%s"\nversion = "0.0.0"\n\n' "$safe"
      printf '[[bin]]\nname = "probe"\npath = "probe.ae"\n'
      printf 'extra_sources = [%s]\n\n' "${extra_toml%, }"
      # The sanitizer flags go on both lines: LSan has to be linked in as well
      # as compiled with, or the interceptors are never installed.
      san_c=""; san_l=""
      if [ "$use_lsan" = "1" ]; then san_c=" $LSAN_CFLAGS"; san_l=" -fsanitize=leak"; fi
      printf '[build]\nlink_flags = "%s%s"\n' "${pcmods:+$(pkg-config --libs $pcmods)}" "$san_l"
      printf 'cflags = "%s%s"\n' "${pcmods:+$(pkg-config --cflags $pcmods)}${pchdrs:+ $(pkg-config --cflags $pchdrs)}" "$san_c"
    } > "$work/aether.toml"
    abs_out="$out"; abs_ae="$(pwd)/${AE#./}$EXE_EXT"
    if ! berr="$( cd "$work" && "$abs_ae" build probe.ae -o "$abs_out" 2>&1 )"; then
      printf '  FAIL  %-22s (build)\n' "$label"
      echo "$berr" | grep -iE "error" | head -5
      rc=1
      continue
    fi
  elif ! berr="$("$AE$EXE_EXT" build "$src" $extra_flags -o "$out" 2>&1)"; then
    printf '  FAIL  %-22s (build)\n' "$label"
    echo "$berr" | grep -iE "error" | head -5
    rc=1
    continue
  fi

  # Run (optionally under valgrind), detached from any tty, with a hard timeout
  # so a hung server test can never wedge the nightly. Valgrind applies only to
  # tests flagged as a leak gate (see the table's leakgate column).
  use_vg=0
  [ "$VALGRIND" = "1" ] && [ "$leakgate" = "leak" ] && use_vg=1
  if [ "$use_vg" = "1" ]; then
    runner="$VG $out"
  else
    runner="$out"
  fi
  # LSan is linked into the binary rather than wrapped around it, so the gate
  # is environment only: the suppression list, and the dlclose shim that keeps
  # the driver mapped long enough for those suppressions to match a module.
  # exitcode=23 distinguishes "leaked" from the program's own failure codes.
  lsan_opts="suppressions=$LSAN_SUPP:print_suppressions=1:exitcode=23"
  lsan_env=""
  if [ "$use_lsan" = "1" ]; then
    lsan_env="LD_PRELOAD=$LSAN_KEEP_SO LSAN_OPTIONS=$lsan_opts"
  fi
  # Run from a scratch directory that mirrors the repo through symlinks.
  # The programs resolve inputs by relative path (shaders, fixtures), so the
  # tree has to look the same; what must NOT be shared is the working
  # directory, or every example that writes an output file drops it in the
  # source tree. Rebuilt per entry so one test cannot see another's output.
  rundir="$run_dir/${safe}.rundir"
  rm -rf "$rundir"; mkdir -p "$rundir"
  for top in */; do
    top="${top%/}"
    [ "$top" = "build" ] && continue
    ln -s "$(pwd)/$top" "$rundir/$top" 2>/dev/null || true
  done
  started=$(date +%s)
  if ( cd "$rundir" && env $lsan_env $TO $runner > "$log" 2>&1 < /dev/null ); then
    if [ "$use_vg" = "1" ]; then
      printf '  PASS  %-22s (run + valgrind)\n' "$label"
    elif [ "$use_lsan" = "1" ]; then
      # Report what was suppressed, so the driver's share stays visible rather
      # than becoming an invisible allowance. Parsed from LSan's own
      # "Suppressions used" block, not from the log at large.
      supp="$(awk '/Suppressions used:/ {inblock=1; next}
                   inblock && /^-+$/ {inblock=0}
                   inblock && $1 ~ /^[0-9]+$/ && $2 ~ /^[0-9]+$/ {printf "%s %sB ", $3, $2}' "$log")"
      printf '  PASS  %-22s (run + lsan%s)\n' "$label" "${supp:+; suppressed: ${supp% }}"
    elif [ "$VALGRIND" = "1" ]; then
      printf '  PASS  %-22s (run; leak-gate n/a)\n' "$label"
    else
      printf '  PASS  %-22s (run)\n' "$label"
    fi
  else
    code=$?
    if [ "$code" = "99" ]; then
      printf '  FAIL  %-22s (valgrind: leak/error)\n' "$label"
      # The first loss record's frames name the allocation, then the totals.
      sed -n '/are definitely lost in loss record/,/^==[0-9]*== *$/p' "$log" | head -24
      grep -E "definitely lost:|ERROR SUMMARY" "$log" | tail -2
    elif [ "$code" = "23" ] && [ "$use_lsan" = "1" ]; then
      printf '  FAIL  %-22s (lsan: leak)\n' "$label"
      # The runtime and std archives are built without frame pointers, so
      # the fast unwinder stops at aether_caps_malloc and names no caller.
      # Run the leaking binary once more with the DWARF unwinder, which walks
      # through to the code that allocated. It costs an unwind on every
      # allocation, enough to time the lavapipe tests out, so only a leak
      # pays for it.
      ( cd "$rundir" && env LD_PRELOAD="$LSAN_KEEP_SO" \
          LSAN_OPTIONS="$lsan_opts:fast_unwind_on_malloc=0:malloc_context_size=30" \
          $TO_STACKS $runner > "$log.stacks" 2>&1 < /dev/null )
      if grep -q "LeakSanitizer: detected memory leaks" "$log.stacks"; then
        sed -n '/LeakSanitizer: detected memory leaks/,$p' "$log.stacks" | head -60
      else
        sed -n '/LeakSanitizer: detected memory leaks/,$p' "$log" | head -60
      fi
    elif [ "$code" = "124" ]; then
      printf '  FAIL  %-22s (timeout — did not terminate)\n' "$label"
      tail -40 "$log"
    else
      printf '  FAIL  %-22s (run, exit %s)\n' "$label" "$code"
      # Loader errors and crash diagnostics need not contain "fail".
      # Keep the last completed spec and the actual termination message.
      tail -40 "$log"
      # Killed by a signal (exit 128+N): print where, where the OS recorded it.
      if [ "$code" -gt 128 ] && [ -n "$CRASH_REPORT" ]; then
        $CRASH_REPORT "$(basename "$out")" "$started"
      fi
    fi
    rc=1
  fi
  reap_orphans
done

vg_note=""
[ "$VALGRIND" = "1" ] && vg_note=" (valgrind)"
if [ "$rc" = "0" ]; then
  echo "contrib-check: all contrib tests passed${vg_note}"
else
  echo "contrib-check: one or more contrib tests FAILED"
fi
exit $rc
