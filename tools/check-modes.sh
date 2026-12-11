#!/usr/bin/env bash
# Runs bJIT's tests in every mode and compares what each test's guest left (--checksums):
#
#   default, based, magnum         translated directly; must agree with each other.
#   interpreted                    bIL, the reference for the modes below.
#   lowered                        lowered from bIL; must agree with interpreted exactly,
#                                  undefined flags included.
#   lowered + based                lowered with based guest addressing, which the code's own
#                                  accesses to guest memory go by; agrees with interpreted too.
#   generic                        lowered with some of the lowering's optimizations off
#   plain-conditions               (--without), and coherence, which fails a test whose blocks
#   plain-boundary                 differ from the interpreter's: what the lowered modes stand
#                                  on, which must agree with interpreted as they do. Twelve
#   plain-registers                modes, so that a stage's switches go together: generic is
#   plain-writes                   without forms; conditions without flags, demand,
#                                  immediates, fused, schedule, status and reused; boundary
#                                  without homes, transitions, calls, found, landings,
#                                  exitflags, shape, leftstatus, leftcontrols and chained; registers without registers, frames, popped,
#                                  addresses, indexed, absolute, updates, merged,
#                                  through and advanced; writes
#                                  without writes, targets, kept, marks, borrowed, remade and
#                                  narrowed. Which switch of a mode that differs it is, a run
#                                  with one --without tells.
#   expanded                       lowered with every operation an expansion exists for
#                                  expanded (--expand-all), and coherence: each expansion
#                                  against the interpreter's definition, exactly, as the
#                                  interpreter then leaves the flags a definition does not
#                                  define clear, as expansions do. Not compared with
#                                  interpreted, which leaves those as the host does.
#
# The directly translated modes are not compared with interpreted: they leave the flags the
# i386 leaves undefined as the host's instructions do, where bIL defines them.
#
# Every mode runs twice, the runs side by side, JOBS at once (default: every core). A test whose checksum differs between its own two runs (RDTSC's,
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
    [lowered-based]="--lowered --based"
    [generic]="--lowered --without=forms --coherence"
    [plain-conditions]="--lowered --without=flags --without=demand --without=schedule --without=immediates --without=fused --without=status --without=reused --coherence"
    [plain-boundary]="--lowered --without=homes --without=transitions --without=calls --without=found --without=landings --without=exitflags --without=shape --without=leftstatus --without=leftcontrols --without=chained --coherence"
    [plain-registers]="--lowered --without=registers --without=frames --without=popped --without=addresses --without=indexed --without=absolute --without=updates --without=merged --without=through --without=advanced --without=divided --without=imaged --coherence"
    [plain-writes]="--lowered --without=writes --without=targets --without=kept --without=marks --without=borrowed --without=remade --without=narrowed --coherence"
    [expanded]="--lowered --expand-all --coherence"
)
order=(default based magnum interpreted lowered expanded lowered-based generic plain-conditions plain-boundary plain-registers plain-writes)
status=0

sums() {
    grep '^checksum ' "$1" | sed -E 's/^checksum ([0-9a-f]+) (.*)$/\2\t\1/' | sort
}

# Every run is a process of its own, JOBS of them at once.
jobs=${JOBS:-$(nproc)}
for mode in "${order[@]}"; do
    for run in 1 2; do
        while (( $(jobs -rp | wc -l) >= jobs )); do
            wait -n
        done
        (
            # shellcheck disable=SC2086
            timeout "${RUN_TIMEOUT:-600}" "$tests" --checksums ${modes[$mode]} > "$work/$mode.$run.out" 2> "$work/$mode.$run.err"
            echo $? > "$work/$mode.$run.code"
        ) &
    done
done
wait

for mode in "${order[@]}"; do
    codes=()
    for run in 1 2; do
        codes[run]=$(cat "$work/$mode.$run.code" 2> /dev/null || echo 1)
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
compare lowered-based interpreted
compare generic interpreted
compare plain-conditions interpreted
compare plain-boundary interpreted
compare plain-registers interpreted
compare plain-writes interpreted

[[ $status == 0 ]] && echo "all modes agree"
exit $status
