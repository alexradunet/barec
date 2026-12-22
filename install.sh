#!/bin/sh
# Build barec from source and install it. It needs a C compiler, make, the libcurl and readline headers, and bash,
# which runs the model's commands.
#
#   curl -LsSf https://raw.githubusercontent.com/alexradunet/barec/main/install.sh | sh
#   sh install.sh                      # from a checkout: builds that checkout
#
# PREFIX (default ~/.local) is where it goes: the binary is $PREFIX/bin/barec. BAREC_REPO and BAREC_REF pick
# the repository and the branch or tag to download when this is not run from a checkout. MAKE names GNU make
# (default: gmake on the BSDs, else make). Run it again to upgrade.
#
# Everything is in main, called on the last line, so a download cut short runs nothing.
set -eu

main() {

prefix="${PREFIX:-$HOME/.local}"
repo="${BAREC_REPO:-https://github.com/alexradunet/barec}"
ref="${BAREC_REF:-main}"
caller_path="$PATH"     # the PATH of the shell that ran this, which is where `barec` is typed next

fail() {
    echo "error: $1" >&2
    exit 1
}

# What to install for the missing piece, on the systems where we know the package names.
hint() {
    if [ "$(uname -s)" = Darwin ]; then
        echo "  xcode-select --install && brew install readline"
    elif command -v apt-get >/dev/null 2>&1; then
        echo "  sudo apt-get install build-essential libcurl4-openssl-dev libreadline-dev"
    elif command -v dnf >/dev/null 2>&1; then
        echo "  sudo dnf install gcc make libcurl-devel readline-devel"
    elif command -v zypper >/dev/null 2>&1; then
        echo "  sudo zypper install gcc make libcurl-devel readline-devel"
    elif command -v pacman >/dev/null 2>&1; then
        echo "  sudo pacman -S base-devel curl readline"
    elif command -v apk >/dev/null 2>&1; then
        echo "  apk add build-base curl-dev readline-dev bash git   # as root"
    elif command -v pkg >/dev/null 2>&1; then
        echo "  sudo pkg install curl readline gmake bash"
    fi
}

case "$(uname -s)" in
    *BSD|DragonFly) make_cmd="${MAKE:-gmake}" ;;      # the Makefile is GNU make's
    *) make_cmd="${MAKE:-make}" ;;
esac
command -v cc >/dev/null 2>&1 || { hint >&2; fail "no C compiler (cc) was found"; }
command -v "$make_cmd" >/dev/null 2>&1 || { hint >&2; fail "$make_cmd was not found"; }
command -v bash >/dev/null 2>&1 || { hint >&2; fail "bash was not found; barec runs the model's commands with it"; }

# The source: this checkout when the script is a file in one, otherwise a fresh download. Under `curl ... | sh`
# $0 is the shell, and the folder it is run in is not barec's source.
here=""
if [ -f "$0" ] && [ "$(basename "$0")" = install.sh ]; then
    here="$(cd "$(dirname "$0")" && pwd)"
fi
if [ -n "$here" ] && [ -f "$here/Makefile" ] && [ -f "$here/src/barec.h" ]; then
    src="$here"
else
    work="$(mktemp -d)"
    trap 'rm -rf "$work"' EXIT
    echo "Downloading barec ($repo, $ref)..."
    if command -v git >/dev/null 2>&1; then
        git clone --quiet --depth 1 --branch "$ref" "$repo" "$work/barec" || fail "could not download $repo"
    elif command -v curl >/dev/null 2>&1; then
        mkdir "$work/barec"
        # GitHub's archive of a branch or a tag
        curl -fLsS "$repo/archive/$ref.tar.gz" | tar -xz -C "$work/barec" --strip-components 1 \
            || fail "could not download $repo"
    else
        fail "neither git nor curl is available to download barec"
    fi
    src="$work/barec"
fi

# Check the headers first, so a missing one is named instead of showing up as a compiler error.
probe="$(mktemp -d)"
for header in curl/curl.h readline/readline.h; do
    printf '#include <stdio.h>\n#include <%s>\nint main(void) { return 0; }\n' "$header" > "$probe/t.c"
    extra=""
    case "$(uname -s)" in
        Darwin) command -v brew >/dev/null 2>&1 && extra="-I$(brew --prefix readline 2>/dev/null)/include" ;;
        *BSD|DragonFly) extra="-I/usr/local/include" ;;          # where pkg and ports put the headers
    esac
    # shellcheck disable=SC2086  # $extra is empty or one flag
    if ! cc $extra -c -o "$probe/t.o" "$probe/t.c" 2>/dev/null; then
        rm -rf "$probe"
        echo "The $header header is missing. Install it with:" >&2
        hint >&2
        fail "missing $header"
    fi
done
rm -rf "$probe"

echo "Building..."
"$make_cmd" -C "$src" -s
"$make_cmd" -C "$src" -s install PREFIX="$prefix"
bin_dir="$prefix/bin"

echo
echo "barec $("$bin_dir/barec" --version | sed 's/^barec //') is installed in $bin_dir. Next:"
case ":$caller_path:" in
    *":$bin_dir:"*) ;;
    *) echo "  export PATH=\"$bin_dir:\$PATH\"   # $bin_dir is not on PATH; add this to your shell's startup file" ;;
esac
echo "  cd your/project"
echo "  barec --api-base https://api.example.com/v1 --api-key-env EXAMPLE_API_KEY --model MODEL   # your server's own"
}

main "$@"
