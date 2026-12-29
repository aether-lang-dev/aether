# own_toolchain DIR: a copy of the built toolchain in DIR, for a test that
# asserts what the build cache does.
#
# The cache key covers every archive under build/ and build/contrib/, and
# other tests of the sweep build archives there (the stunt bridge, `make
# install-contrib`). A build during which one appears is rightly not stored,
# so in the shared tree "the second build hits" can fail with nothing wrong.
# DIR gets what a source tree needs to build programs: ae, aetherc and
# libaether.a with the two files beside it, the headers, and std's modules.
#
# Sets AE and AETHERC to the copies and exports AETHER_HOME. Fails when the
# copy cannot be made. ROOT must be the repository's root.
own_toolchain() {
    . "$ROOT/tests/lib/portable.sh"
    mkdir -p "$1/build" || return 1
    for _ot_f in ae ae.exe aetherc aetherc.exe libaether.a libaether.crt aether_manifest.o; do
        # An MSYS shell finds ae.exe under the name ae as well, so ask for the
        # file by its listed name: one copy of each.
        case "$_ot_f" in
            ae|aetherc) [ -f "$ROOT/build/$_ot_f.exe" ] && continue ;;
        esac
        if [ -f "$ROOT/build/$_ot_f" ]; then
            cp "$ROOT/build/$_ot_f" "$1/build/$_ot_f" || return 1
        fi
    done
    (cd "$ROOT" && { find runtime include -name '*.h'
                     find std -name '*.h' -o -name '*.ae' ! -name 'test_*'; } 2>/dev/null |
        copy_listed "$1") || return 1
    AE="$1/build/ae"
    AETHERC="$1/build/aetherc"
    AETHER_HOME="$1"
    export AETHER_HOME
}
