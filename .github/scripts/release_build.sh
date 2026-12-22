#!/bin/sh
# Builds the static Linux binary of a release. Run as root in an Alpine container, from barec's source:
#
#   docker run --rm -v "$PWD":/src -w /src alpine:3.25 sh .github/scripts/release_build.sh
#
# Alpine because musl can be linked statically and Alpine has the libraries as archives. Writes to dist/:
#   barec-linux-ARCH.tar.gz           the binary, and the licenses of everything linked into it
#   barec-linux-ARCH-sources.tar.gz   the source of the GPL and LGPL libraries in it, as those licenses ask
set -eu

apk add --no-progress --quiet build-base bash git pkgconf abuild curl-dev readline-dev curl-static readline-static \
    ncurses-static openssl-libs-static zlib-static brotli-static zstd-static nghttp2-static libidn2-static \
    libunistring-static libpsl-static
export SHELL=/bin/bash LANG=C.UTF-8

name="barec-linux-$(uname -m)"
build=build/release
work="$(mktemp -d)"
out="$work/$name"
sources="$work/$name-sources"
mkdir -p dist "$out/licenses" "$sources"

# The tests run the static binary itself: the runner links the same objects and the same archives.
libs="$(pkg-config --static --libs libcurl) -lreadline -lncursesw -lm"
make -s -j"$(nproc)" BUILD="$build" LDFLAGS=-static LIBS="$libs" "$build/barec" "$build/run-tests"
BAREC_BIN="$build/barec" "$build/run-tests"      # not through make: a test runs make, which would inherit these flags

# Link once more to ask the linker which archives it used, and apk which source package each comes from. gcc's own
# runtime is left out: its license has an exception for the programs it is linked into.
rm "$build/barec"
make BUILD="$build" LDFLAGS="-static -Wl,--trace" LIBS="$libs" "$build/barec" > "$work/trace"
grep -o '^/usr/lib/.*\.[ao]$' "$work/trace" | sort -u | while read -r file; do
    apk info --quiet --who-owns "$(readlink -f "$file")"
done | sort -u > "$work/packages"
db=/lib/apk/db/installed
[ -f "$db" ] || db=/usr/lib/apk/db/installed
awk -F: 'NR == FNR { used[$0] = 1; next }
    /^P:/ { p = $2 } /^V:/ { v = $2 } /^L:/ { l = $2 } /^o:/ { o = $2 } /^c:/ { c = $2 }
    /^$/ { if (((p "-" v) in used || p in used) && o != "gcc") print o, c, v, l }' "$work/packages" "$db" \
    | sort -u > "$work/origins"
cat "$work/origins"
for need in readline ncurses curl openssl musl; do
    grep -q "^$need " "$work/origins" || { echo "error: $need is not among the linked packages" >&2; exit 1; }
done

# Alpine's recipe for each at the commit it was built from, and the source that recipe downloads and patches: from
# Alpine's own mirror first, all at once.
export SRCDEST="$work/distfiles" TAR_OPTIONS=--no-same-owner
DISTFILES_MIRROR="https://distfiles.alpinelinux.org/distfiles/v$(cut -d. -f1,2 /etc/alpine-release)"
export DISTFILES_MIRROR
mkdir -p "$SRCDEST"
aports="$work/aports"
git init -q "$aports"
git -C "$aports" remote add origin https://github.com/alpinelinux/aports
# shellcheck disable=SC2046  # one argument per commit
git -C "$aports" fetch -q --depth 1 --filter=blob:none origin $(cut -d' ' -f2 "$work/origins" | sort -u)
while read -r origin commit _; do
    git -C "$aports" checkout -q "$commit" -- "main/$origin"
done < "$work/origins"
while read -r origin _; do
    (cd "$aports/main/$origin" && abuild -F fetch verify unpack && touch "$work/$origin.done") \
        > "$work/$origin.log" 2>&1 &
done < "$work/origins"
wait
while read -r origin _ version license; do
    [ -f "$work/$origin.done" ] || { tail -20 "$work/$origin.log" >&2; exit 1; }
    mkdir "$out/licenses/$origin"
    echo "$origin $version, $license" > "$out/licenses/$origin/PACKAGE"
    (cd "$aports/main/$origin/src" && find . -maxdepth 2 -type f \
        \( -iname 'COPYING*' -o -iname 'LICEN[CS]E*' -o -iname 'COPYRIGHT*' -o -iname 'NOTICE*' \) ! -name '*.c') \
        | while read -r file; do cp "$aports/main/$origin/src/$file" "$out/licenses/$origin/"; done
    [ "$(ls "$out/licenses/$origin" | wc -l)" -gt 1 ] || { echo "error: no license found for $origin" >&2; exit 1; }
    case "$license" in *GPL*)
        rm -rf "$aports/main/$origin/src"
        mkdir "$sources/$origin"
        cp -L "$aports/main/$origin"/* "$sources/$origin/"
        (set +u; cd "$aports/main/$origin" && . ./APKBUILD && for s in $source; do
            case "$s" in *://*) s="${s%%::*}"; cp "$SRCDEST/${s##*/}" "$sources/$origin/" ;; esac
        done)
    esac
done < "$work/origins"

strip -o "$out/barec" "$build/barec"
cp LICENSE THIRD_PARTY_NOTICES.md "$out/"
cat > "$out/README" <<END
barec $("$out/barec" --version | sed 's/^barec //'), a static binary for Linux ($(uname -m)).
Copy barec to a folder on your PATH; it needs bash.

barec's own code is under the MIT license (LICENSE). This binary also contains the libraries in licenses/, among them
GNU readline, so the binary as a whole is distributed under the GNU General Public License, version 3
(licenses/readline/COPYING). The source: https://github.com/alexradunet/barec at the tag of this version, with the
script that built it, and $name-sources.tar.gz next to this download.
END
tar -czf "dist/$name.tar.gz" -C "$work" "$name"
tar -czf "dist/$name-sources.tar.gz" -C "$work" "$name-sources"
rm -rf "$work"
ls -l dist
