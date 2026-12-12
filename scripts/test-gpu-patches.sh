#!/bin/bash
# SPDX-License-Identifier: GPL-3.0-or-later

# Checks gpu/patches as what it is, a series of commits for each source, apart from the APK's
# build, which sees only what the whole series leaves:
#   series    the patches apply to the pinned commits in working copies of this check's own
#             (build/gpu-patches, cloned where missing), and read as scripts/gpu-sources.sh
#             save would write them: a patch edited by hand, or left behind by a save not
#             committed, fails here
#   commits   each commit of the two series compiles by itself, tests included (cargo check):
#             metal2vulkan's translator and runtime, and reims-vgpu's Vulkan and graphics
#             crates, the ones a Linux host builds with no window system and no NDK. A
#             reims-vgpu commit is checked against metal2vulkan's whole series, which its
#             build takes from beside it.
#   tests     runs host unit tests (cargo test) at the tip of both series: metal2vulkan,
#             metal2vulkan-validation's pinned enable chains (opened_chains.txt),
#             metal2vulkan-runtime, reims-vgpu-graphics, and reims-vgpu-vulkan's offline
#             unit tests.
#   android   cross-compiles reims-vgpu and gpu-host for aarch64-linux-android via
#             scripts/build-gpu.sh lib host (needs ANDROID_NDK and the aarch64-linux-android
#             rustup target).
#
#   scripts/test-gpu-patches.sh [series] [commits] [tests] [android]
#       default: series commits where none is named
#
# The toolchains are the ones the sources' rust-toolchain.toml files name (rustup installs
# them). IDROID_GPU_CHECK names another directory than build/gpu-patches.
set -eu
. "$(dirname "$0")/../gpu/env.sh"
SRC=${IDROID_GPU_CHECK:-$REPO/build/gpu-patches}
[ $# -gt 0 ] || set -- series commits
sources() { IDROID_GPU_SRC=$SRC "$REPO/scripts/gpu-sources.sh" "$@"; }

require_sources() {
    local name
    for name in reims-vgpu metal2vulkan; do
        if [ ! -d "$SRC/$name/.git" ]; then
            echo "test-gpu-patches.sh: no $SRC/$name (the series check makes it)" >&2
            exit 1
        fi
    done
}

series() {
    mkdir -p "$SRC"
    # Twice: the first clones or brings a kept copy up to the patches, the second says whether
    # what is there now reads as them.
    sources reims-vgpu metal2vulkan
    sources reims-vgpu metal2vulkan
    # And a save changes no file: what is committed is what the commits give, byte for byte
    # but for a hunk's function name, which a save leaves as it was written.
    sources save reims-vgpu metal2vulkan
    if [ -n "$(git -C "$REPO" status --porcelain -- gpu/patches)" ]; then
        echo "test-gpu-patches.sh: a save changes gpu/patches:" >&2
        git -C "$REPO" status --short -- gpu/patches >&2
        exit 1
    fi
}

# commits NAME PACKAGE...: cargo check of the packages and their tests at each commit of NAME's
# series, the working copy back on its branch at the end.
commits() {
    local name=$1 dir=$SRC/$1 n=0 failed=0 c
    shift
    for c in $(git -C "$dir" rev-list --reverse refs/idroid/base..idroid); do
        n=$((n + 1))
        git -C "$dir" checkout -q --detach "$c"
        if (cd "$dir" && CARGO_TARGET_DIR=$SRC/target-$name cargo check -q --tests \
            $(printf -- '-p %s ' "$@")) > "$SRC/check.log" 2>&1; then
            printf '%s %2d ok    %s\n' "$name" "$n" "$(git -C "$dir" log -1 --format=%s)"
        else
            printf '%s %2d FAIL  %s\n' "$name" "$n" "$(git -C "$dir" log -1 --format=%s)"
            grep -E -A12 '^error' "$SRC/check.log" | head -60
            failed=1
        fi
    done
    git -C "$dir" checkout -q idroid
    return $failed
}

# Host unit tests at the tip of both series (no physical GPU required).
run_tests() {
    local failed=0 llvm_env=
    require_sources
    # Portable `.ll` fixtures require LLVM 21+ `llvm-as`. Prefer an explicit
    # METAL2VULKAN_LLVM_AS override, then versioned `llvm-as-21`, then `llvm-as` on PATH,
    # and require pinned LLVM so portable fixtures always run rather than skipping silently.
    if [ -n "${METAL2VULKAN_LLVM_AS:-}" ]; then
        llvm_env=$METAL2VULKAN_LLVM_AS
    elif command -v llvm-as-21 >/dev/null 2>&1; then
        llvm_env=$(command -v llvm-as-21)
    elif command -v llvm-as >/dev/null 2>&1; then
        llvm_env=$(command -v llvm-as)
    else
        echo "test-gpu-patches.sh: llvm-as-21 or llvm-as not found (install llvm-21 or set METAL2VULKAN_LLVM_AS)" >&2
        return 1
    fi
    echo "== metal2vulkan: device, golden_hashes, public_fixtures_engine (llvm-as=$llvm_env)"
    if ! (cd "$SRC/metal2vulkan" && \
        CARGO_TARGET_DIR="$SRC/target-metal2vulkan" \
        METAL2VULKAN_LLVM_AS="$llvm_env" \
        METAL2VULKAN_TEST_REQUIRE_PINNED_LLVM=1 \
        cargo test -p metal2vulkan --lib device:: -- --quiet && \
        CARGO_TARGET_DIR="$SRC/target-metal2vulkan" \
        METAL2VULKAN_LLVM_AS="$llvm_env" \
        METAL2VULKAN_TEST_REQUIRE_PINNED_LLVM=1 \
        cargo test -p metal2vulkan --lib tests::golden_hashes -- --quiet && \
        CARGO_TARGET_DIR="$SRC/target-metal2vulkan" \
        METAL2VULKAN_LLVM_AS="$llvm_env" \
        METAL2VULKAN_TEST_REQUIRE_PINNED_LLVM=1 \
        cargo test -p metal2vulkan --lib tests::public_fixtures_engine -- --quiet); then
        failed=1
    fi
    echo "== metal2vulkan-validation: opened_chains"
    if ! (cd "$SRC/metal2vulkan" && \
        CARGO_TARGET_DIR="$SRC/target-metal2vulkan" \
        cargo test -p metal2vulkan-validation --lib every_committed_profiles_context_enables_its_pinned_chain -- --quiet); then
        failed=1
    fi
    echo "== metal2vulkan-runtime: unit tests"
    # Skip upstream's one_path source scan, which flags iDroid's M2V_DUMP_SPIRV diagnostic
    # and Qualcomm proprietary driver workaround in patches 0001/0003.
    if ! (cd "$SRC/metal2vulkan" && \
        CARGO_TARGET_DIR="$SRC/target-metal2vulkan" \
        cargo test -p metal2vulkan-runtime --lib -- --skip one_path::the_product_sources_take_one_path_for_every_device --quiet); then
        failed=1
    fi
    echo "== reims-vgpu-graphics: unit and integration tests"
    if ! (cd "$SRC/reims-vgpu" && \
        CARGO_TARGET_DIR="$SRC/target-reims-vgpu" \
        cargo test -p reims-vgpu-graphics -- --quiet); then
        failed=1
    fi
    echo "== reims-vgpu-vulkan: offline host unit tests"
    # Skip tests that require a live Vulkan driver (on_vulkan) or single-process global
    # trace/logger installation (which require nextest's one-process-per-test isolation).
    if ! (cd "$SRC/reims-vgpu" && \
        CARGO_TARGET_DIR="$SRC/target-reims-vgpu" \
        cargo test -p reims-vgpu-vulkan --lib -- \
            --skip on_vulkan \
            --skip core::trace::tests \
            --skip rt_platform::argument::tests::a_function_s_argument_buffer_answers_the_layout_its_translation_reads \
            --skip rt_platform::export::tests \
            --skip rt_platform::surface::tests::each_refusal_and_copy_form_is_counted_and_logged_once_a_kind \
            --skip rt_platform::surface::tests::rt_s_refusals_of_one_class_are_one_kind \
            --skip rt_platform::tests::a_trace_run_writes_events \
            --skip rt_platform::window_times::tests::the_trip_line_s_times_are_counted_apart_from_the_summary_s \
            --test-threads=1 \
            --quiet); then
        failed=1
    fi
    return $failed
}

# Cross-compile reims-vgpu and gpu-host for aarch64-linux-android with the Android NDK.
run_android() {
    require_sources
    if [ ! -d "$NDK_BIN" ]; then
        echo "test-gpu-patches.sh: Android NDK not found at $NDK (set ANDROID_NDK)" >&2
        exit 1
    fi
    (cd "$SRC/reims-vgpu" && rustup target add aarch64-linux-android >/dev/null)
    IDROID_GPU_SRC="$SRC" RVG_COMMITTED_METALLIBS=1 "$REPO/scripts/build-gpu.sh" lib host
}

status=0
for what in "$@"; do
    case $what in
    series) series ;;
    commits)
        require_sources
        commits metal2vulkan metal2vulkan metal2vulkan-runtime || status=1
        commits reims-vgpu reims-vgpu-vulkan reims-vgpu-graphics || status=1
        ;;
    tests)
        run_tests || status=1
        ;;
    android)
        run_android || status=1
        ;;
    *)
        echo "test-gpu-patches.sh: $what is not one of series, commits, tests, android" >&2
        exit 2
        ;;
    esac
done
exit $status
