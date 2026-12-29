#!/usr/bin/env bash
set -euo pipefail

usage() {
    printf '%s\n' \
        "Usage: ${0##*/} [--build-dir PATH | --system] [--all | --mode MODE] [--subtest NAME | --list]" \
        "Modes: llvmpipe, panfrost-kraid (default), panfrost-bifrost" \
        "--system uses /opt/panvk-9300-next for Panfrost and the distribution's llvmpipe."
}

die() {
    printf '%s\n' "$*" >&2
    exit 2
}

here=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd -P)
binary="$here/gl46_stage3a_test"
build_dir=/home/fengyun/mesa-panvk-9300/build-panvk-9300-v2
source_kind=
mode=
args=()
while (( $# )); do
    case "$1" in
        --build-dir)
            [[ -z $source_kind && -n ${2:-} ]] || die "Specify one Mesa build directory or --system."
            source_kind=build
            build_dir=$(cd -- "$2" && pwd -P) || die "Cannot open build directory $2"
            shift 2 ;;
        --system)
            [[ -z $source_kind ]] || die "Specify one Mesa build directory or --system."
            source_kind=system
            shift ;;
        --all)
            [[ -z $mode ]] || die "Choose --all or --mode."
            mode=all
            shift ;;
        --mode)
            [[ -z $mode ]] || die "Choose --all or --mode."
            case "${2:-}" in
                llvmpipe|panfrost-kraid|panfrost-bifrost) mode=$2 ;;
                *) die "Expected llvmpipe, panfrost-kraid or panfrost-bifrost." ;;
            esac
            shift 2 ;;
        --subtest)
            [[ ${#args[@]} == 0 && -n ${2:-} ]] || die "Choose --subtest NAME or --list."
            args=(--subtest "$2")
            shift 2 ;;
        --list)
            [[ ${#args[@]} == 0 ]] || die "Choose --subtest NAME or --list."
            args=(--list)
            shift ;;
        -h|--help) usage; exit 0 ;;
        *) usage >&2; die "Unknown option $1" ;;
    esac
done

make -s -C "$here" gl46_stage3a_test
if [[ ${args[0]:-} == --list ]]; then
    exec "$binary" --list
fi

multiarch=$(gcc -print-multiarch)
if [[ $source_kind == system ]]; then
    glx=/opt/panvk-9300-next/lib/$multiarch
    [[ -d $glx ]] || glx=/opt/panvk-9300-next/lib
    libs=$glx
    dri=$glx/dri
    gbm=$glx/gbm
else
    glx=$build_dir/src/glx
    gallium=$build_dir/src/gallium/targets
    libs=$glx:$gallium/dri:$build_dir/src/gbm:$build_dir/src/egl
    dri=$gallium/dril
    [[ -d $dri ]] || dri=$gallium/dri
    gbm=$build_dir/src/gbm/backends/dri
fi

run_mode() (
    local selected=$1
    local -a prefix=()
    export __GLX_VENDOR_LIBRARY_NAME=mesa
    export MESA_SHADER_CACHE_DISABLE=true
    export PANVK_KBASE_MTK_PROFILE=desktop
    export PANVK_KBASE_OPP_TABLE=/run/panvk-opp-table
    unset LIBGL_ALWAYS_INDIRECT LIBGL_ALWAYS_SOFTWARE MESA_LOADER_DRIVER_OVERRIDE
    unset GALLIUM_DRIVER PAN_USE_KRAID
    if [[ $selected == llvmpipe ]]; then
        if [[ $source_kind == system || ! -f $dri/swrast_dri.so ]]; then
            glx=/usr/lib/$multiarch
            libs=$glx
            dri=$glx/dri
            gbm=$glx/gbm
        fi
        export LIBGL_ALWAYS_SOFTWARE=1 GALLIUM_DRIVER=llvmpipe
        export STAGE3A_RENDERER=llvmpipe
    else
        export MESA_LOADER_DRIVER_OVERRIDE=panfrost STAGE3A_RENDERER=Panfrost
        export PAN_USE_KRAID=0
        if [[ $selected == panfrost-kraid ]]; then
            export PAN_USE_KRAID=all
        fi
        export PANVK_KBASE_DEVICE="${PANVK_KBASE_DEVICE:-/dev/mali0}"
        export PAN_KMOD_RESTRICT_TO_BACKENDS=kbase
        export PANVK_KBASE_WSI_NATIVE="${PANVK_KBASE_WSI_NATIVE:-1}"
        export PANVK_KBASE_DRI3="${PANVK_KBASE_DRI3:-raw}"
        export PAN_MESA_DEBUG="${PAN_MESA_DEBUG-gl3}"
        if [[ ! -e $PANVK_KBASE_DEVICE && -x /usr/local/bin/kbase-run ]]; then
            prefix=(/usr/local/bin/kbase-run)
        fi
    fi
    printf '\n=== %s (GLX %s, DRI %s) ===\n' "$selected" "$glx" "$dri"
    [[ -r $glx/libGLX_mesa.so.0 && -d $dri ]] || die "Missing GLX or DRI build for $selected."
    export LD_LIBRARY_PATH="$libs${LD_LIBRARY_PATH:+:$LD_LIBRARY_PATH}"
    export LIBGL_DRIVERS_PATH="$dri"
    export GBM_BACKENDS_PATH="$gbm"
    "${prefix[@]}" "$binary" "${args[@]}"
)

modes=("${mode:-panfrost-kraid}")
if [[ $mode == all ]]; then
    modes=(llvmpipe panfrost-kraid panfrost-bifrost)
fi
status=0
for selected in "${modes[@]}"; do
    if ! run_mode "$selected"; then
        printf '[FAIL] mode %s\n' "$selected" >&2
        status=1
    fi
done
exit "$status"
