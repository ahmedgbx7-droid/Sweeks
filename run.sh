#!/usr/bin/env sh
# Sweeks launcher. Run it and everything else is handled:
#   ./run.sh                 installs what is missing, builds when needed, starts Sweeks
#   ./run.sh --port 9000     any Sweeks option is passed straight through
#   ./run.sh --rebuild       force a rebuild first, then start
set -e

DIR=$(cd "$(dirname "$0")" && pwd)
BUILD="$DIR/build"
BIN="$BUILD/sweeks"

# Pull out --rebuild, keep every other argument exactly as given.
force=0
n=$#
while [ "$n" -gt 0 ]; do
    a=$1; shift; n=$((n - 1))
    if [ "$a" = "--rebuild" ]; then force=1; else set -- "$@" "$a"; fi
done

have() { command -v "$1" >/dev/null 2>&1; }
is_termux() { [ -n "$TERMUX_VERSION" ] || [ -d /data/data/com.termux ]; }

# Prints the tools that are still missing (empty when all is there).
missing_tools() {
    m=""
    have cmake || m="$m cmake"
    have git || m="$m git"
    have make || have ninja || m="$m make"
    have c++ || have g++ || have clang++ || m="$m compiler"
    echo "$m"
}

as_root() {
    if [ "$(id -u)" = "0" ]; then "$@"
    elif have sudo; then sudo "$@"
    else echo "[run.sh] Need root to install packages, but sudo is not available."; return 1
    fi
}

install_deps() {
    if is_termux; then
        echo "[run.sh] Installing packages with pkg..."
        pkg install -y cmake clang make git
    elif have apt-get; then
        echo "[run.sh] Installing packages with apt-get..."
        as_root apt-get update && as_root apt-get install -y build-essential cmake git ca-certificates
    elif have dnf; then
        echo "[run.sh] Installing packages with dnf..."
        as_root dnf install -y gcc-c++ make cmake git ca-certificates
    elif have pacman; then
        echo "[run.sh] Installing packages with pacman..."
        as_root pacman -S --needed --noconfirm base-devel cmake git
    elif have brew; then
        echo "[run.sh] Installing packages with brew..."
        brew install cmake git
    else
        return 1
    fi
}

# 1) Tools: install anything that is missing (only matters when a build is needed).
need_build=$force
[ -x "$BIN" ] || need_build=1
if [ "$need_build" = 0 ] && [ -n "$(find "$DIR/src" "$DIR/CMakeLists.txt" -newer "$BIN" 2>/dev/null | head -n 1)" ]; then
    need_build=1
fi

if [ "$need_build" = 1 ]; then
    missing=$(missing_tools)
    if [ -n "$missing" ]; then
        echo "[run.sh] Missing:$missing"
        install_deps || true
        missing=$(missing_tools)
        if [ -n "$missing" ]; then
            echo "[run.sh] Could not install:$missing"
            echo "[run.sh] Install a C++17 compiler, cmake, make and git yourself, then run ./run.sh again."
            echo "[run.sh] (macOS: xcode-select --install and brew install cmake git)"
            exit 1
        fi
    fi

    # 2) Build. The first configure downloads nlohmann/json and cpp-httplib from GitHub.
    echo "[run.sh] Building Sweeks (the first build takes a few minutes)..."
    mkdir -p "$BUILD"

    cmake_changed=""
    if [ -x "$BIN" ] && [ -n "$(find "$DIR/CMakeLists.txt" -newer "$BIN" -print 2>/dev/null)" ]; then
        cmake_changed=1
    fi

    configure() {
        # Dependencies already downloaded and CMakeLists unchanged: do not touch the network.
        if [ -d "$BUILD/_deps" ] && [ -z "$cmake_changed" ]; then
            cmake -S "$DIR" -B "$BUILD" -DCMAKE_BUILD_TYPE=Release -DFETCHCONTENT_UPDATES_DISCONNECTED=ON && return 0
        fi
        cmake -S "$DIR" -B "$BUILD" -DCMAKE_BUILD_TYPE=Release
    }

    if ! configure; then
        echo "[run.sh] Configure failed. The first build needs internet to download nlohmann/json and cpp-httplib."
        exit 1
    fi

    jobs=$(nproc 2>/dev/null || sysctl -n hw.ncpu 2>/dev/null || echo 1)
    [ "$jobs" -gt 4 ] && jobs=4
    if ! cmake --build "$BUILD" -j"$jobs"; then
        echo "[run.sh] Build failed."
        exit 1
    fi
fi

# 3) Run from where the user is, so relative paths in the control panel keep working.
exec "$BIN" "$@"
