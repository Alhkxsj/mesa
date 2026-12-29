#!/usr/bin/env bash
# SPDX-License-Identifier: MIT
# Copyright © 2026 Alhkxsj
#
# PanVK kbase (Mali-G925 / CSF) one-click, extensible build, test & packaging script.
#
# Quick start:
#   ./build.sh                     # Build performance (-O3) Vulkan ICD (default)
#   ./build.sh --profile debug     # Build debug (-O0, assertions enabled) + tests
#   ./build.sh --profile both      # Build both release (-O3) and debug (-O0)
#   ./build.sh --test              # Build debug & run pan-kmod-host unit tests
#   ./build.sh --deb [out_dir]     # Build release & package Debian .deb
#   ./build.sh --help              # Show all extensible options
set -euo pipefail

SCRIPT_DIR="$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd -P)"
MESA_VERSION="$(tr -d '[:space:]' < "$SCRIPT_DIR/VERSION" 2>/dev/null || echo "26.2.0-devel")"

# Defaults (override via CLI flags or environment variables)
PROFILE="${PANVK_BUILD_PROFILE:-release}"
BUILD_DIR_OVERRIDE="${PANVK_BUILD_DIR:-}"
BUILD_ROOT="${PANVK_BUILD_ROOT:-}"
PREFIX="${PANVK_PREFIX:-/usr/local}"
PLATFORMS="${PANVK_PLATFORMS:-x11,wayland}"
PANFROST_KMDS="${PANVK_KMDS:-kbase,panthor}"
VULKAN_DRIVERS="${PANVK_VULKAN_DRIVERS:-panfrost}"
GALLIUM_DRIVERS=""
GALLIUM_EXPLICIT=0
PLATFORMS_EXPLICIT=0
KMDS_EXPLICIT=0
VULKAN_EXPLICIT=0
KRAID="${PANVK_KRAID:-auto}"
KRAID_EXPLICIT=0
JOBS="${PANVK_JOBS:-$(nproc 2>/dev/null || echo 4)}"
RECONFIGURE=0
CLEAN=0
RUN_TESTS=0
BUILD_ALL_TARGETS=0
BUILD_DEB=0
BUILD_DEB_FULL=0
DEB_ONLY=0
DEB_OUT_DIR=""
DEB_DATE="${PANVK_DEB_DATE:-}"
DEB_REVISION="${PANVK_DEB_REVISION:-1}"
CHECK_DEPS_ONLY=0
EXTRA_MESON_ARGS=()

# Detect multiarch libdir & Debian arch
detect_multiarch() {
    if command -v dpkg-architecture >/dev/null 2>&1; then
        dpkg-architecture -qDEB_HOST_MULTIARCH 2>/dev/null && return 0
    fi
    local m
    m="$(uname -m)"
    case "$m" in
        aarch64|arm64) echo "aarch64-linux-gnu" ;;
        x86_64)        echo "x86_64-linux-gnu" ;;
        *)             echo "${m}-linux-gnu" ;;
    esac
}

detect_deb_arch() {
    if command -v dpkg-architecture >/dev/null 2>&1; then
        dpkg-architecture -qDEB_HOST_ARCH 2>/dev/null && return 0
    fi
    local m
    m="$(uname -m)"
    case "$m" in
        aarch64) echo "arm64" ;;
        x86_64)  echo "amd64" ;;
        *)       echo "$m" ;;
    esac
}

MULTIARCH="$(detect_multiarch)"
DEB_ARCH="$(detect_deb_arch)"
LIBDIR="${PANVK_LIBDIR:-lib/${MULTIARCH}}"

usage() {
    cat <<'EOF'
Usage: ./build.sh [OPTIONS]

Profiles:
  --profile release     Performance (-O3, b_ndebug=true) PanVK kbase ICD [default]
  --profile debug       Debug (-O0, assertions + host unit tests)
  --profile both        Build both release (-O3) and debug (-O0)
  --profile full        Full stack (PanVK + Gallium Panfrost/Zink + EGL/GLX/GLES2/GLVND + KRAID)

Build & Output Options:
  --build-dir DIR       Override build directory (single profile)
  --build-root DIR      Base directory for profile subdirs (default: ../mesa-port-builds if present, else ./build)
  --prefix DIR          Meson install prefix (default: /usr/local)
  --jobs, -j N          Parallel Ninja jobs (default: nproc)
  --kraid               Enable Rust KRAID compiler (-Dpanfrost-rust=true)
  --no-kraid            Disable Rust KRAID compiler (-Dpanfrost-rust=false)
  --all-targets         Build all configured Mesa targets instead of only libvulkan_panfrost.so
  --reconfigure         Force meson setup --reconfigure on an existing build directory
  --clean               Remove the target build directory before configuring

Extensibility Options (for future targets/platforms/drivers):
  --platforms LIST      Comma-separated WSI platforms (default: x11,wayland)
  --kmds LIST           Comma-separated panfrost-kmds (default: kbase,panthor)
  --vulkan LIST         Comma-separated vulkan-drivers (default: panfrost)
  --gallium LIST        Comma-separated gallium-drivers (profile default: empty for release, panfrost for debug)
  --meson-arg ARG       Append an extra Meson option (repeatable, e.g. --meson-arg -Dvalgrind=disabled)

Verification & Packaging:
  --test                Build debug profile and run pan-kmod-host unit tests in a clean environment
  --deb [OUT_DIR]       Build release profile and create a local mesa-panvk-kbase Debian package
  --deb-only [OUT_DIR]  Package an existing --build-dir into mesa-panvk-kbase .deb without rebuilding
  --deb-full [OUT_DIR]  Build full profile and create both mesa-panvk-kbase and mesa-panfrost-gl-kbase .debs
  --deb-full-only [DIR] Package an existing full --build-dir into both .debs without rebuilding
  --check-deps          Verify build tools and libraries, then exit
  -h, --help            Show this help message
EOF
}

while [ "$#" -gt 0 ]; do
    case "$1" in
        --profile)
            PROFILE="${2:?--profile requires an argument}"; shift 2 ;;
        --profile=*)
            PROFILE="${1#*=}"; shift ;;
        --build-dir)
            BUILD_DIR_OVERRIDE="${2:?--build-dir requires an argument}"; shift 2 ;;
        --build-root)
            BUILD_ROOT="${2:?--build-root requires an argument}"; shift 2 ;;
        --prefix)
            PREFIX="${2:?--prefix requires an argument}"; shift 2 ;;
        --jobs|-j)
            JOBS="${2:?--jobs requires an argument}"; shift 2 ;;
        --platforms)
            PLATFORMS="${2:?--platforms requires an argument}"; PLATFORMS_EXPLICIT=1; shift 2 ;;
        --kmds)
            PANFROST_KMDS="${2:?--kmds requires an argument}"; KMDS_EXPLICIT=1; shift 2 ;;
        --vulkan)
            VULKAN_DRIVERS="${2:?--vulkan requires an argument}"; VULKAN_EXPLICIT=1; shift 2 ;;
        --gallium)
            GALLIUM_DRIVERS="${2:?--gallium requires an argument}"; GALLIUM_EXPLICIT=1; shift 2 ;;
        --meson-arg)
            EXTRA_MESON_ARGS+=("${2:?--meson-arg requires an argument}"); shift 2 ;;
        --kraid)
            KRAID=1; KRAID_EXPLICIT=1; shift ;;
        --no-kraid)
            KRAID=0; KRAID_EXPLICIT=1; shift ;;
        --reconfigure)
            RECONFIGURE=1; shift ;;
        --clean)
            CLEAN=1; shift ;;
        --all-targets)
            BUILD_ALL_TARGETS=1; shift ;;
        --test)
            RUN_TESTS=1; shift ;;
        --deb)
            BUILD_DEB=1
            if [ "$#" -ge 2 ] && [[ "${2:-}" != -* ]]; then
                DEB_OUT_DIR="$2"; shift 2
            else
                shift
            fi
            ;;
        --deb-only)
            BUILD_DEB=1
            DEB_ONLY=1
            if [ "$#" -ge 2 ] && [[ "${2:-}" != -* ]]; then
                DEB_OUT_DIR="$2"; shift 2
            else
                shift
            fi
            ;;
        --deb-full)
            BUILD_DEB=1
            BUILD_DEB_FULL=1
            PROFILE="full"
            if [ "$#" -ge 2 ] && [[ "${2:-}" != -* ]]; then
                DEB_OUT_DIR="$2"; shift 2
            else
                shift
            fi
            ;;
        --deb-full-only)
            BUILD_DEB=1
            BUILD_DEB_FULL=1
            DEB_ONLY=1
            PROFILE="full"
            if [ "$#" -ge 2 ] && [[ "${2:-}" != -* ]]; then
                DEB_OUT_DIR="$2"; shift 2
            else
                shift
            fi
            ;;
        --check-deps)
            CHECK_DEPS_ONLY=1; shift ;;
        -h|--help)
            usage; exit 0 ;;
        *)
            echo "Error: unknown option '$1'" >&2
            usage >&2
            exit 2 ;;
    esac
done

case "$PROFILE" in
    release|debug|both|full) ;;
    *)
        echo "Error: invalid profile '$PROFILE' (expected: release, debug, both, full)" >&2
        exit 2 ;;
esac

use_kraid_for_profile() {
    local prof="$1"
    case "$KRAID" in
        1|true|yes) return 0 ;;
        0|false|no) return 1 ;;
        auto)
            [ "$prof" = "full" ] && return 0
            return 1 ;;
        *)
            echo "Error: invalid PANVK_KRAID='$KRAID' (expected: auto, 0, 1)" >&2
            exit 2 ;;
    esac
}

prepare_kraid_env() {
    if [ -d "${HOME:-}/.cargo/bin" ] && [[ ":$PATH:" != *":${HOME}/.cargo/bin:"* ]]; then
        export PATH="${HOME}/.cargo/bin:$PATH"
    fi
    # bindgen 0.71 fails to parse Mesa NIR headers against libclang-22 on multi-LLVM hosts.
    if [ -z "${LIBCLANG_PATH:-}" ] && [ -d /usr/lib/llvm-19/lib ] && \
       compgen -G "/usr/lib/llvm-19/lib/libclang*.so*" >/dev/null 2>&1; then
        export LIBCLANG_PATH="/usr/lib/llvm-19/lib"
    fi
}

check_deps() {
    local missing=()
    local cmd
    local need_kraid=0
    if use_kraid_for_profile "$PROFILE"; then
        need_kraid=1
        prepare_kraid_env
    fi
    for cmd in meson ninja python3 pkg-config; do
        command -v "$cmd" >/dev/null 2>&1 || missing+=("$cmd")
    done
    if [ "$need_kraid" -eq 1 ]; then
        for cmd in rustc cargo bindgen; do
            command -v "$cmd" >/dev/null 2>&1 || missing+=("$cmd")
        done
    fi
    if [ "$BUILD_DEB" -eq 1 ]; then
        command -v dpkg-deb >/dev/null 2>&1 || missing+=("dpkg-deb")
    fi

    if [ "${#missing[@]}" -gt 0 ]; then
        echo "Error: missing required tool(s): ${missing[*]}" >&2
        echo "Hint (Debian/Ubuntu): sudo apt-get install meson ninja-build python3 python3-mako python3-yaml pkg-config dpkg-dev rustc cargo bindgen" >&2
        return 1
    fi

    if ! python3 -c "import mako, yaml" >/dev/null 2>&1; then
        echo "Error: Python modules 'mako' and/or 'yaml' are missing." >&2
        echo "Hint (Debian/Ubuntu): sudo apt-get install python3-mako python3-yaml" >&2
        return 1
    fi

    local pkg_missing=()
    local pkg
    for pkg in libdrm zlib; do
        pkg-config --exists "$pkg" 2>/dev/null || pkg_missing+=("$pkg")
    done
    if [[ ",$PLATFORMS," == *,x11,* ]]; then
        for pkg in x11-xcb xcb-dri3 xcb-present xcb-sync xshmfence xcb-randr xcb-xfixes; do
            pkg-config --exists "$pkg" 2>/dev/null || pkg_missing+=("$pkg")
        done
    fi
    if [[ ",$PLATFORMS," == *,wayland,* ]]; then
        for pkg in wayland-client wayland-protocols; do
            pkg-config --exists "$pkg" 2>/dev/null || pkg_missing+=("$pkg")
        done
    fi
    if [ "$PROFILE" = "full" ]; then
        pkg-config --exists libglvnd 2>/dev/null || pkg_missing+=("libglvnd")
        if [[ ",$PLATFORMS," == *,x11,* ]]; then
            for pkg in xext xdamage xxf86vm xcb-glx; do
                pkg-config --exists "$pkg" 2>/dev/null || pkg_missing+=("$pkg")
            done
        fi
    fi

    if [ "${#pkg_missing[@]}" -gt 0 ]; then
        echo "Error: missing pkg-config library(ies): ${pkg_missing[*]}" >&2
        echo "Hint (Debian/Ubuntu): sudo apt-get install libdrm-dev zlib1g-dev libx11-xcb-dev libxcb-dri3-dev libxcb-present-dev libxcb-sync-dev libxshmfence-dev libxcb-randr0-dev libxcb-xfixes0-dev libglvnd-dev libxext-dev libxdamage-dev libxxf86vm-dev libxcb-glx0-dev" >&2
        return 1
    fi

    echo "[deps] OK (meson $(meson --version), ninja $(ninja --version), arch=${MULTIARCH}, kraid=${need_kraid})"
}

resolve_build_dir() {
    local prof="$1"
    if [ -n "$BUILD_DIR_OVERRIDE" ] && [ "$PROFILE" != "both" ]; then
        echo "$BUILD_DIR_OVERRIDE"
        return 0
    fi
    if [ -n "$BUILD_ROOT" ]; then
        echo "${BUILD_ROOT}/${prof}"
        return 0
    fi
    # Reuse existing sibling workspace build dirs when present for full compatibility
    local sibling_builds
    sibling_builds="$(dirname -- "$SCRIPT_DIR")/mesa-port-builds"
    if [ -d "$sibling_builds" ]; then
        case "$prof" in
            release) echo "$sibling_builds/drivers-kbase-opt" ;;
            debug)   echo "$sibling_builds/drivers-kbase" ;;
            full)    echo "$sibling_builds/drivers-kbase-full" ;;
        esac
    else
        echo "$SCRIPT_DIR/build/${prof}"
    fi
}

build_profile() {
    local prof="$1"
    local bdir
    bdir="$(resolve_build_dir "$prof")"

    local gallium="$GALLIUM_DRIVERS"
    local meson_args=(
        "-Dprefix=${PREFIX}"
        "-Dlibdir=${LIBDIR}"
        "-Dplatforms=${PLATFORMS}"
        "-Dvulkan-drivers=${VULKAN_DRIVERS}"
        "-Dpanfrost-kmds=${PANFROST_KMDS}"
        "-Dllvm=enabled"
        "-Dpanfrost-disassemble=true"
    )

    case "$prof" in
        release)
            [ "$GALLIUM_EXPLICIT" -eq 0 ] && gallium=""
            meson_args+=(
                "-Dbuildtype=debugoptimized"
                "-Ddebug=false"
                "-Doptimization=3"
                "-Db_ndebug=true"
                "-Dgallium-drivers=${gallium}"
                "-Dopengl=false"
                "-Dgles1=disabled"
                "-Dgles2=disabled"
                "-Degl=disabled"
                "-Dglx=disabled"
                "-Dbuild-tests=true"
            )
            ;;
        debug)
            [ "$GALLIUM_EXPLICIT" -eq 0 ] && gallium="panfrost"
            meson_args+=(
                "-Dbuildtype=debug"
                "-Ddebug=true"
                "-Doptimization=0"
                "-Db_ndebug=if-release"
                "-Dgallium-drivers=${gallium}"
                "-Dopengl=true"
                "-Degl=disabled"
                "-Dglx=disabled"
                "-Dvalgrind=disabled"
                "-Dbuild-tests=true"
            )
            ;;
        full)
            [ "$GALLIUM_EXPLICIT" -eq 0 ] && gallium="panfrost,zink"
            local glx_opt="disabled"
            if [[ ",$PLATFORMS," == *,x11,* ]]; then
                glx_opt="dri"
            fi
            local tests_opt="false"
            [ "$RUN_TESTS" -eq 1 ] && tests_opt="true"
            meson_args+=(
                "-Dbuildtype=debugoptimized"
                "-Ddebug=false"
                "-Doptimization=3"
                "-Db_ndebug=true"
                "-Dgallium-drivers=${gallium}"
                "-Dopengl=true"
                "-Dgles1=disabled"
                "-Dgles2=enabled"
                "-Degl=enabled"
                "-Dglx=${glx_opt}"
                "-Dglvnd=enabled"
                "-Dvalgrind=disabled"
                "-Dbuild-tests=${tests_opt}"
            )
            ;;
    esac

    if use_kraid_for_profile "$prof"; then
        prepare_kraid_env
        meson_args+=("-Dpanfrost-rust=true")
    elif [ "$KRAID" = "0" ] || [ "$KRAID" = "false" ] || [ "$KRAID" = "no" ]; then
        meson_args+=("-Dpanfrost-rust=false")
    fi

    if [ "${#EXTRA_MESON_ARGS[@]}" -gt 0 ]; then
        meson_args+=("${EXTRA_MESON_ARGS[@]}")
    fi

    if [ "$CLEAN" -eq 1 ] && [ -d "$bdir" ]; then
        echo "[clean] Removing $bdir"
        rm -rf -- "$bdir"
    fi

    local need_reconf="$RECONFIGURE"
    if [ "$PLATFORMS_EXPLICIT" -eq 1 ] || [ "$KMDS_EXPLICIT" -eq 1 ] || \
       [ "$VULKAN_EXPLICIT" -eq 1 ] || [ "$GALLIUM_EXPLICIT" -eq 1 ] || \
       [ "$KRAID_EXPLICIT" -eq 1 ] || [ "${#EXTRA_MESON_ARGS[@]}" -gt 0 ]; then
        need_reconf=1
    fi

    if [ ! -f "$bdir/build.ninja" ]; then
        echo "[setup] Configuring profile=${prof} in ${bdir}"
        meson setup "$bdir" "$SCRIPT_DIR" "${meson_args[@]}"
    elif [ "$need_reconf" -eq 1 ]; then
        echo "[reconfigure] Updating profile=${prof} in ${bdir}"
        meson setup --reconfigure "$bdir" "$SCRIPT_DIR" "${meson_args[@]}"
    else
        echo "[build] Reusing existing Meson config in ${bdir}"
    fi

    if [ "$BUILD_ALL_TARGETS" -eq 1 ] || [ "$prof" = "full" ]; then
        echo "[ninja] Building all targets (jobs=${JOBS}) in ${bdir}"
        ninja -C "$bdir" -j "$JOBS"
    else
        echo "[ninja] Building libvulkan_panfrost.so + panvk-kbase-powerd (jobs=${JOBS}) in ${bdir}"
        ninja -C "$bdir" -j "$JOBS" \
            src/panfrost/vulkan/libvulkan_panfrost.so \
            src/panfrost/vulkan/panvk-kbase-powerd
    fi

    local so_path="$bdir/src/panfrost/vulkan/libvulkan_panfrost.so"
    if [ -f "$so_path" ]; then
        local sha sz
        sha="$(sha256sum "$so_path" | awk '{print $1}')"
        sz="$(stat -c%s "$so_path")"
        echo "[done] profile=${prof} so=${so_path} bytes=${sz} sha256=${sha}"
    fi
    if [ "$prof" = "full" ]; then
        local art
        for art in \
            "$bdir/src/gallium/targets/dri/libgallium-${MESA_VERSION}.so" \
            "$bdir/src/gallium/targets/dril/libdril_dri.so" \
            "$bdir/src/egl/libEGL_mesa.so.0.0.0" \
            "$bdir/src/glx/libGLX_mesa.so.0.0.0"; do
            if [ -f "$art" ]; then
                echo "[done] profile=${prof} lib=${art} bytes=$(stat -c%s "$art") sha256=$(sha256sum "$art" | awk '{print $1}')"
            fi
        done
    fi
}

run_host_tests() {
    local bdir
    bdir="$(resolve_build_dir debug)"
    if [ ! -f "$bdir/build.ninja" ]; then
        build_profile debug
    fi
    echo "[test] Running pan-kmod-host unit tests in clean environment (${bdir})"
    env -u PANVK_KBASE_DEVICE \
        -u PAN_KMOD_RESTRICT_TO_BACKENDS \
        -u PANVK_KBASE_WSI_NATIVE \
        -u PANVK_KBASE_WSI_SW \
        -u PANVK_KBASE_DRI3 \
        -u PANVK_KBASE_DRI3_IDLE_FENCE \
        -u PANVK_KBASE_EXPERIMENT \
        -u PANVK_KBASE_USER_CACHE_SYNC \
        -u PANVK_KBASE_WSI_KCPU_FENCES \
        -u PANVK_KBASE_TS_QUERY_REJECT \
        -u WSI_X11_TERMUX \
        meson test -C "$bdir" --suite pan-kmod-host --print-errorlogs
}

resolve_deb_maintainer() {
    if [ -n "${PANVK_DEB_MAINTAINER:-}" ]; then
        echo "$PANVK_DEB_MAINTAINER"
        return 0
    fi
    local git_name git_email
    git_name="$(git -C "$SCRIPT_DIR" config user.name 2>/dev/null || echo "Alhkxsj")"
    git_email="$(git -C "$SCRIPT_DIR" config user.email 2>/dev/null || echo "Alhkxsj@users.noreply.github.com")"
    echo "${git_name} <${git_email}>"
}

package_deb() {
    local bdir so_path out_dir
    if [ "$BUILD_DEB_FULL" -eq 1 ]; then
        bdir="$(resolve_build_dir full)"
    else
        bdir="$(resolve_build_dir release)"
    fi
    so_path="$bdir/src/panfrost/vulkan/libvulkan_panfrost.so"
    if [ ! -f "$so_path" ]; then
        echo "Error: release binary not found at $so_path" >&2
        exit 1
    fi

    out_dir="${DEB_OUT_DIR:-$SCRIPT_DIR/build/packages}"
    mkdir -p "$out_dir"

    local base_ver date_tag pkg_ver sha stage deb_path icd_arch
    base_ver="${MESA_VERSION%%-*}"
    date_tag="${DEB_DATE:-$(date +%Y%m%d)}"
    pkg_ver="${PANVK_DEB_VERSION:-${base_ver}~devel+kbase${date_tag}-${DEB_REVISION}}"
    icd_arch="$(uname -m)"
    deb_path="${out_dir}/mesa-panvk-kbase_${pkg_ver}_${DEB_ARCH}.deb"

    stage="$(mktemp -d)"
    chmod 0755 "$stage"
    trap 'rm -rf -- "${stage:-}"; trap - RETURN' RETURN

    mkdir -p \
        "$stage/DEBIAN" \
        "$stage/usr/lib/${MULTIARCH}" \
        "$stage/usr/share/vulkan/icd.d" \
        "$stage/etc/profile.d" \
        "$stage/usr/share/doc/mesa-panvk-kbase"

    # Prefer meson install staging when available to strip build-tree RUNPATH cleanly
    local mstage=""
    if [ -f "$bdir/build.ninja" ] && command -v meson >/dev/null 2>&1; then
        mstage="$(mktemp -d)"
        if DESTDIR="$mstage" meson install -C "$bdir" --no-rebuild --quiet 2>/dev/null && \
           [ -f "$mstage/usr/lib/${MULTIARCH}/libvulkan_panfrost.so" ]; then
            so_path="$mstage/usr/lib/${MULTIARCH}/libvulkan_panfrost.so"
        elif [ -f "$mstage/${PREFIX#/}/${LIBDIR}/libvulkan_panfrost.so" ]; then
            so_path="$mstage/${PREFIX#/}/${LIBDIR}/libvulkan_panfrost.so"
        fi
    fi

    install -m 0755 "$so_path" "$stage/usr/lib/${MULTIARCH}/libvulkan_panfrost_kbase.so"
    local powerd_path="$bdir/src/panfrost/vulkan/panvk-kbase-powerd"
    if [ -x "$powerd_path" ]; then
        install -m 0755 "$powerd_path" "$stage/usr/lib/${MULTIARCH}/panvk-kbase-powerd"
    fi
    [ -n "$mstage" ] && rm -rf -- "$mstage"

    if command -v strip >/dev/null 2>&1; then
        strip --strip-debug "$stage/usr/lib/${MULTIARCH}/libvulkan_panfrost_kbase.so" 2>/dev/null || true
        if [ -f "$stage/usr/lib/${MULTIARCH}/panvk-kbase-powerd" ]; then
            strip --strip-debug "$stage/usr/lib/${MULTIARCH}/panvk-kbase-powerd" 2>/dev/null || true
        fi
    fi
    sha="$(sha256sum "$stage/usr/lib/${MULTIARCH}/libvulkan_panfrost_kbase.so" | awk '{print $1}')"

    local extra_deps=""
    if command -v readelf >/dev/null 2>&1 && \
       readelf -d "$stage/usr/lib/${MULTIARCH}/libvulkan_panfrost_kbase.so" 2>/dev/null | grep -q "libdisplay-info\.so\.2"; then
        extra_deps=", libdisplay-info2"
    fi

    cat > "$stage/usr/share/vulkan/icd.d/panfrost_kbase_icd.${icd_arch}.json" <<EOF
{
    "ICD": {
        "api_version": "1.4.352",
        "library_arch": "64",
        "library_path": "/usr/lib/${MULTIARCH}/libvulkan_panfrost_kbase.so"
    },
    "file_format_version": "1.0.1"
}
EOF

    cat > "$stage/etc/profile.d/panvk-kbase.sh" <<'EOF'
# Default runtime configuration for Mali-G925 PanVK kbase Vulkan 1.4 driver
if [ -e /dev/mali0 ]; then
    export PANVK_KBASE_DEVICE="${PANVK_KBASE_DEVICE:-/dev/mali0}"
    export PAN_KMOD_RESTRICT_TO_BACKENDS="${PAN_KMOD_RESTRICT_TO_BACKENDS:-kbase}"
    export PANVK_KBASE_WSI_NATIVE="${PANVK_KBASE_WSI_NATIVE:-1}"
    export PANVK_KBASE_DRI3="${PANVK_KBASE_DRI3:-raw}"
    export PAN_USE_KRAID="${PAN_USE_KRAID:-all}"
fi
EOF
    chmod 0644 "$stage/etc/profile.d/panvk-kbase.sh"

    if [ -f "$SCRIPT_DIR/src/panfrost/vulkan/10-panvk-kbase-defaults.conf" ]; then
        mkdir -p "$stage/usr/share/drirc.d"
        install -m 0644 "$SCRIPT_DIR/src/panfrost/vulkan/10-panvk-kbase-defaults.conf" \
            "$stage/usr/share/drirc.d/"
    fi

    if [ -d "$SCRIPT_DIR/docs/panvk-kbase" ]; then
        for doc in "$SCRIPT_DIR/docs/panvk-kbase"/*.md; do
            if [ -f "$doc" ]; then
                install -m 0644 "$doc" \
                    "$stage/usr/share/doc/mesa-panvk-kbase/$(basename "$doc")"
            fi
        done
    fi

    local installed_kb deb_maintainer
    installed_kb="$(du -sk "$stage/usr" "$stage/etc" | awk '{s+=$1} END {print s}')"
    deb_maintainer="$(resolve_deb_maintainer)"

    cat > "$stage/DEBIAN/control" <<EOF
Package: mesa-panvk-kbase
Version: ${pkg_ver}
Architecture: ${DEB_ARCH}
Maintainer: ${deb_maintainer}
Homepage: https://github.com/Alhkxsj/mesa
Installed-Size: ${installed_kb}
Provides: vulkan-icd
Conflicts: mesa-vulkan-drivers
Depends: libc6 (>= 2.38), libdrm2 (>= 2.4.108), libexpat1, libgcc-s1 (>= 3.0), libstdc++6 (>= 11), libudev1, libx11-xcb1, libxcb-dri3-0 (>= 1.17.0), libxcb-keysyms1, libxcb-present0 (>= 1.17.0), libxcb-randr0 (>= 1.13), libxcb-shm0, libxcb-sync1, libxcb-xfixes0, libxcb1 (>= 1.9.2), libxshmfence1, libwayland-client0 (>= 1.20), zlib1g (>= 1:1.1.4), libzstd1, libvulkan1${extra_deps}
Section: libs
Priority: optional
Description: Mesa PanVK Vulkan 1.4 (-O3) ICD for Mali Valhall kbase CSF
 Locally built Mesa PanVK Vulkan 1.4 driver and panvk-kbase-powerd arbiter
 for Arm Mali Valhall (Immortalis-G925 / G720) mali_kbase CSF (/dev/mali0).
 SHA256: ${sha}.
EOF

    cat > "$stage/DEBIAN/conffiles" <<'EOF'
/etc/profile.d/panvk-kbase.sh
EOF

    cat > "$stage/DEBIAN/postinst" <<'EOF'
#!/bin/sh
set -e
if [ "$1" = "configure" ]; then
    ldconfig
    pkill -x panvk-kbase-powerd 2>/dev/null || true
fi
EOF
    chmod 0755 "$stage/DEBIAN/postinst"

    (cd "$stage" && find usr etc -type f -print0 | xargs -0 md5sum > DEBIAN/md5sums)
    dpkg-deb --root-owner-group --build "$stage" "$deb_path" >/dev/null

    echo "[deb] Built ${deb_path}"
    echo "[deb] SHA256: $(sha256sum "$deb_path" | awk '{print $1}')"
    echo "[deb] Install & pin:"
    echo "      sudo dpkg -i '${deb_path}' && sudo apt-mark hold mesa-panvk-kbase"
}

package_deb_full_gl() {
    local bdir out_dir
    bdir="$(resolve_build_dir full)"
    out_dir="${DEB_OUT_DIR:-$SCRIPT_DIR/build/packages}"
    mkdir -p "$out_dir"

    local base_ver date_tag pkg_ver stage mstage deb_path
    base_ver="${MESA_VERSION%%-*}"
    date_tag="${DEB_DATE:-$(date +%Y%m%d)}"
    pkg_ver="${PANVK_DEB_VERSION:-${base_ver}~devel+kbase${date_tag}-${DEB_REVISION}}"
    deb_path="${out_dir}/mesa-panfrost-gl-kbase_${pkg_ver}_${DEB_ARCH}.deb"

    stage="$(mktemp -d)"
    mstage="$(mktemp -d)"
    chmod 0755 "$stage"
    trap 'rm -rf -- "${stage:-}" "${mstage:-}"; trap - RETURN' RETURN

    local src_lib=""
    if [ -f "$bdir/build.ninja" ] && command -v meson >/dev/null 2>&1; then
        DESTDIR="$mstage" meson install -C "$bdir" --no-rebuild --quiet
        if [ -f "$mstage/usr/lib/${MULTIARCH}/libgallium-${MESA_VERSION}.so" ]; then
            src_lib="$mstage/usr/lib/${MULTIARCH}"
        elif [ -f "$mstage/${PREFIX#/}/${LIBDIR}/libgallium-${MESA_VERSION}.so" ]; then
            src_lib="$mstage/${PREFIX#/}/${LIBDIR}"
        fi
    fi

    local dst_lib="$stage/usr/lib/${MULTIARCH}"
    mkdir -p "$stage/DEBIAN" "$dst_lib/dri" "$dst_lib/gbm"

    if [ -n "$src_lib" ]; then
        install -m 0755 "$src_lib/libgallium-${MESA_VERSION}.so" "$dst_lib/"
        install -m 0755 "$src_lib/dri/libdril_dri.so" "$dst_lib/dri/"
        install -m 0755 "$src_lib/libEGL_mesa.so.0.0.0" "$dst_lib/"
        install -m 0755 "$src_lib/libGLX_mesa.so.0.0.0" "$dst_lib/"
        install -m 0755 "$src_lib/libgbm.so.1.0.0" "$dst_lib/"
        [ -f "$src_lib/gbm/dri_gbm.so" ] && install -m 0755 "$src_lib/gbm/dri_gbm.so" "$dst_lib/gbm/"
    else
        install -m 0755 "$bdir/src/gallium/targets/dri/libgallium-${MESA_VERSION}.so" "$dst_lib/"
        install -m 0755 "$bdir/src/gallium/targets/dril/libdril_dri.so" "$dst_lib/dri/"
        install -m 0755 "$bdir/src/egl/libEGL_mesa.so.0.0.0" "$dst_lib/"
        install -m 0755 "$bdir/src/glx/libGLX_mesa.so.0.0.0" "$dst_lib/"
        install -m 0755 "$bdir/src/gbm/libgbm.so.1.0.0" "$dst_lib/"
        [ -f "$bdir/src/gbm/backends/dri/dri_gbm.so" ] && \
            install -m 0755 "$bdir/src/gbm/backends/dri/dri_gbm.so" "$dst_lib/gbm/"
    fi
    ln -s libdril_dri.so "$dst_lib/dri/panfrost_dri.so"
    ln -s libdril_dri.so "$dst_lib/dri/zink_dri.so"

    if [ -f "$SCRIPT_DIR/src/gallium/drivers/panfrost/10-panvk-kbase-gl.conf" ]; then
        mkdir -p "$stage/usr/share/drirc.d"
        install -m 0644 "$SCRIPT_DIR/src/gallium/drivers/panfrost/10-panvk-kbase-gl.conf" \
            "$stage/usr/share/drirc.d/"
    fi

    if command -v strip >/dev/null 2>&1; then
        for f in \
            "$dst_lib/libgallium-${MESA_VERSION}.so" \
            "$dst_lib/dri/libdril_dri.so" \
            "$dst_lib/libEGL_mesa.so.0.0.0" \
            "$dst_lib/libGLX_mesa.so.0.0.0" \
            "$dst_lib/libgbm.so.1.0.0" \
            "$dst_lib/gbm/dri_gbm.so"; do
            [ -f "$f" ] && strip --strip-debug "$f" 2>/dev/null || true
        done
    fi

    local gal_sha llvm_dep=""
    gal_sha="$(sha256sum "$dst_lib/libgallium-${MESA_VERSION}.so" | awk '{print $1}')"
    if command -v readelf >/dev/null 2>&1; then
        local llvm_ver
        llvm_ver="$(readelf -d "$dst_lib/libgallium-${MESA_VERSION}.so" 2>/dev/null | sed -n 's/.*libLLVM\.so\.\([0-9]\+\).*/\1/p' | head -n 1)"
        [ -n "$llvm_ver" ] && llvm_dep=", libllvm${llvm_ver}"
    fi

    local installed_kb deb_maintainer
    installed_kb="$(du -sk "$stage/usr" | awk '{s+=$1} END {print s}')"
    deb_maintainer="$(resolve_deb_maintainer)"

    cat > "$stage/DEBIAN/control" <<EOF
Package: mesa-panfrost-gl-kbase
Version: ${pkg_ver}
Architecture: ${DEB_ARCH}
Maintainer: ${deb_maintainer}
Homepage: https://github.com/Alhkxsj/mesa
Installed-Size: ${installed_kb}
Depends: mesa-panvk-kbase (= ${pkg_ver}), libgl1-mesa-dri, libegl-mesa0, libglx-mesa0, libgbm1${llvm_dep}
Section: libs
Priority: optional
Description: Mesa Gallium Panfrost + Zink OpenGL 4.6 / GLES 3.2 stack for Mali kbase CSF
 Locally built (-O3 + KRAID) Gallium Panfrost, Zink, EGL, GLX, and GBM libraries
 matching mesa-panvk-kbase, installed cleanly via dpkg-divert so Debian Mesa
 packages remain intact and reversible on uninstall.
 libgallium SHA256: ${gal_sha}.
EOF

    cat > "$stage/DEBIAN/preinst" <<EOF
#!/bin/sh
set -e
if [ "\$1" = "install" ] || [ "\$1" = "upgrade" ]; then
    divert_dir="/usr/lib/${MULTIARCH}/mesa-debian-divert"
    mkdir -p "\$divert_dir"
    for f in \
        /usr/lib/${MULTIARCH}/dri/libdril_dri.so \
        /usr/lib/${MULTIARCH}/dri/panfrost_dri.so \
        /usr/lib/${MULTIARCH}/dri/zink_dri.so \
        /usr/lib/${MULTIARCH}/libEGL_mesa.so.0.0.0 \
        /usr/lib/${MULTIARCH}/libGLX_mesa.so.0.0.0 \
        /usr/lib/${MULTIARCH}/libgbm.so.1.0.0 \
        /usr/lib/${MULTIARCH}/gbm/dri_gbm.so; do
        target="\${divert_dir}/\$(basename "\$f")"
        old="\${f}.debian-mesa"
        if dpkg-divert --list "\$f" | grep -Fq "\$old"; then
            if [ -e "\$old" ] || [ -L "\$old" ]; then
                mv -f "\$old" "\$target"
            fi
            dpkg-divert --package mesa-panfrost-gl-kbase --remove --no-rename "\$f" >/dev/null
            dpkg-divert --package mesa-panfrost-gl-kbase --add --no-rename \
                --divert "\$target" "\$f" >/dev/null
        elif ! dpkg-divert --list "\$f" | grep -Fq "\$target"; then
            dpkg-divert --package mesa-panfrost-gl-kbase --add --rename \
                --divert "\$target" "\$f" >/dev/null
        fi
    done
fi
EOF
    chmod 0755 "$stage/DEBIAN/preinst"

    cat > "$stage/DEBIAN/postinst" <<'EOF'
#!/bin/sh
set -e
if [ "$1" = "configure" ]; then
    ldconfig
    pkill -x panvk-kbase-powerd 2>/dev/null || true
fi
EOF
    chmod 0755 "$stage/DEBIAN/postinst"

    cat > "$stage/DEBIAN/postrm" <<EOF
#!/bin/sh
set -e
if [ "\$1" = "remove" ] || [ "\$1" = "abort-install" ] || [ "\$1" = "disappear" ]; then
    divert_dir="/usr/lib/${MULTIARCH}/mesa-debian-divert"
    for f in \
        /usr/lib/${MULTIARCH}/dri/libdril_dri.so \
        /usr/lib/${MULTIARCH}/dri/panfrost_dri.so \
        /usr/lib/${MULTIARCH}/dri/zink_dri.so \
        /usr/lib/${MULTIARCH}/libEGL_mesa.so.0.0.0 \
        /usr/lib/${MULTIARCH}/libGLX_mesa.so.0.0.0 \
        /usr/lib/${MULTIARCH}/libgbm.so.1.0.0 \
        /usr/lib/${MULTIARCH}/gbm/dri_gbm.so; do
        target="\${divert_dir}/\$(basename "\$f")"
        if dpkg-divert --list "\$f" | grep -Fq "\$target"; then
            dpkg-divert --package mesa-panfrost-gl-kbase --remove --rename \
                --divert "\$target" "\$f" >/dev/null
        elif dpkg-divert --list "\$f" | grep -Fq "\${f}.debian-mesa"; then
            dpkg-divert --package mesa-panfrost-gl-kbase --remove --rename \
                --divert "\${f}.debian-mesa" "\$f" >/dev/null
        fi
    done
    rmdir "\$divert_dir" 2>/dev/null || true
    ldconfig
fi
EOF
    chmod 0755 "$stage/DEBIAN/postrm"

    (cd "$stage" && find usr -type f -print0 | xargs -0 md5sum > DEBIAN/md5sums)
    dpkg-deb --root-owner-group --build "$stage" "$deb_path" >/dev/null

    echo "[deb] Built ${deb_path}"
    echo "[deb] SHA256: $(sha256sum "$deb_path" | awk '{print $1}')"
    echo "[deb] Install & pin:"
    echo "      sudo dpkg -i '${deb_path}' && sudo apt-mark hold mesa-panfrost-gl-kbase"
}

main() {
    if [ "$DEB_ONLY" -eq 1 ]; then
        command -v dpkg-deb >/dev/null 2>&1 || { echo "Error: dpkg-deb not found" >&2; exit 1; }
        package_deb
        if [ "$BUILD_DEB_FULL" -eq 1 ]; then
            package_deb_full_gl
        fi
        return 0
    fi

    check_deps
    if [ "$CHECK_DEPS_ONLY" -eq 1 ]; then
        exit 0
    fi

    if [ "$PROFILE" = "both" ]; then
        build_profile release
        build_profile debug
    else
        build_profile "$PROFILE"
    fi

    if [ "$RUN_TESTS" -eq 1 ]; then
        run_host_tests
    fi

    if [ "$BUILD_DEB" -eq 1 ]; then
        if [ "$BUILD_DEB_FULL" -eq 1 ]; then
            if [ "$PROFILE" != "full" ]; then
                build_profile full
            fi
            package_deb
            package_deb_full_gl
        else
            if [ "$PROFILE" != "release" ] && [ "$PROFILE" != "both" ]; then
                build_profile release
            fi
            package_deb
        fi
    fi
}

main
