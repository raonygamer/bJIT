#!/usr/bin/env bash
# Runs bJIT's tests in every mode and compares what each test's guest left (--checksums):
#
#   default, based, magnum         translated directly; must agree with each other.
#   interpreted                    bIL, the reference for the modes below.
#   lowered, lowered + coherence   lowered from bIL; must agree with interpreted exactly,
#                                  undefined flags included, and coherence fails a test whose
#                                  blocks differ from the interpreter's.
#   lowered + based                lowered with based guest addressing, which the code's own
#                                  accesses to guest memory go by; agrees with interpreted too.
#   generic, generic + coherence   lowered with one of the lowering's optimizations off
#   plain-flags, plain-demand,     (--without), forms, flags, demand, schedule, homes,
#   plain-schedule, plain-homes,   registers, transitions and writes, all but the first
#   plain-registers,               with coherence: what the lowered modes stand on, which
#   plain-transitions,             must agree with interpreted as they do.
#   plain-writes
#
# The directly translated modes are not compared with interpreted: they leave the flags the
# i386 leaves undefined as the host's instructions do, where bIL defines them.
#
# Every mode runs twice. A test whose checksum differs between its own two runs (RDTSC's,
# for one) is unstable there: it is listed and left out of that mode's comparisons.
#
# A run that exits nonzero, or does not end within RUN_TIMEOUT seconds (default 600), fails
# its mode, whatever it printed: a mode that ran nothing agrees with nothing.
#
# Usage: tools/check-modes.sh [build dir]   (default out/build/linux-debug)
# Prints each mode's counts, every failure and every checksum that differs; exits nonzero
# if any run or test fails or any checksum differs.
set -uo pipefail
cd "$(git rev-parse --show-toplevel)"
build=${1:-out/build/linux-debug}
tests="$build/bin/bJITTests"
[[ -x $tests ]] || { echo "no $tests" >&2; exit 2; }

work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT

declare -A modes=(
    [default]=""
    [based]="--based"
    [magnum]="--magnum"
    [interpreted]="--interpreted"
    [lowered]="--lowered"
    [coherence]="--lowered --coherence"
    [lowered-based]="--lowered --based"
    [generic]="--lowered --without=forms"
    [generic-coherence]="--lowered --without=forms --coherence"
    [plain-flags]="--lowered --without=flags --coherence"
    [plain-demand]="--lowered --without=demand --coherence"
    [plain-schedule]="--lowered --without=schedule --coherence"
    [plain-homes]="--lowered --without=homes --coherence"
    [plain-registers]="--lowered --without=registers --coherence"
    [plain-transitions]="--lowered --without=transitions --coherence"
    [plain-writes]="--lowered --without=writes --coherence"
)
order=(default based magnum interpreted lowered coherence lowered-based generic generic-coherence plain-flags plain-demand plain-schedule plain-homes plain-registers plain-transitions plain-writes)
status=0

sums() {
    grep '^checksum ' "$1" | sed -E 's/^checksum ([0-9a-f]+) (.*)$/\2\t\1/' | sort
}

for mode in "${order[@]}"; do
    codes=()
    for run in 1 2; do
        # shellcheck disable=SC2086
        timeout "${RUN_TIMEOUT:-600}" "$tests" --checksums ${modes[$mode]} > "$work/$mode.$run.out" 2> "$work/$mode.$run.err"
        codes[run]=$?
    done
    out="$work/$mode.1.out"
    printf '%-18s pass %3d  skip %3d  fail %3d\n' "$mode" \
        "$(grep -c '^pass ' "$out")" "$(grep -c '^skip ' "$out")" "$(grep -c '^FAIL ' "$out")"
    for run in 1 2; do
        if [[ ${codes[run]} != 0 ]]; then
            status=1
            echo "    run $run: exit code ${codes[run]}"
            grep '^FAIL ' "$work/$mode.$run.out" | sed 's/^/    /'
            grep -vE '^$' "$work/$mode.$run.err" | head -20 | sed 's/^/    | /'
        fi
    done
    sums "$work/$mode.1.out" > "$work/$mode.1.sums"
    sums "$work/$mode.2.out" > "$work/$mode.2.sums"
    join -t $'\t' "$work/$mode.1.sums" "$work/$mode.2.sums" | awk -F'\t' '$2 != $3 { print $1 }' > "$work/$mode.unstable"
    if [[ -s $work/$mode.unstable ]]; then
        echo "    unstable, not compared: $(paste -sd ';' "$work/$mode.unstable" | sed 's/;/; /g')"
    fi
    grep -vxF -f "$work/$mode.unstable" <(cut -f1 "$work/$mode.1.sums") > "$work/$mode.stable" || true
    join -t $'\t' <(sort "$work/$mode.stable") "$work/$mode.1.sums" > "$work/$mode.sums"
done

# compare <mode> <reference>: every test stable in both must have the same checksum; tests
# only the mode ran are listed, not silently passed.
compare() {
    local differing only
    differing=$(join -t $'\t' "$work/$1.sums" "$work/$2.sums" | awk -F'\t' '$2 != $3 { print $1 }')
    only=$(join -t $'\t' -v 1 "$work/$1.sums" "$work/$2.sums" | cut -f1)
    if [[ -n $differing ]]; then
        status=1
        echo "$1 differs from $2:"
        echo "$differing" | sed 's/^/    /'
    fi
    if [[ -n $only ]]; then
        echo "$1: not compared, no stable $2 checksum: $(echo "$only" | paste -sd ';' | sed 's/;/; /g')"
    fi
}

compare based default
compare magnum default
compare lowered interpreted
compare coherence interpreted
compare lowered-based interpreted
compare generic interpreted
compare generic-coherence interpreted
compare plain-flags interpreted
compare plain-demand interpreted
compare plain-schedule interpreted
compare plain-homes interpreted
compare plain-registers interpreted
compare plain-transitions interpreted
compare plain-writes interpreted

[[ $status == 0 ]] && echo "all modes agree"
exit $status
