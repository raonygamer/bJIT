#!/bin/sh
# Fails where a built library has an x87 instruction in any function but one of long
# double, which bJIT and its embedders never compute with: the guest's x87 stack stays in
# the host's through bJIT's own code and host code declared to leave the x87 alone, which
# must. Such functions come with the standard library's templates, as std::format's for
# long double. See bjit_check_x87 in bJIT's CMakeLists.txt.
#
# Usage: check-x87.sh OBJDUMP [--allow NAME]... LIBRARY...
#
# --allow takes a function's name, a pattern as objdump shows it demangled, that may have x87
# instructions: one known never to run on a guest's thread, which the caller says why of.
set -eu

objdump=$1
shift
allowed=""
while [ "$#" -gt 0 ] && [ "$1" = "--allow" ]; do
    allowed="$allowed|$2"
    shift 2
done

"$objdump" -d --no-show-raw-insn -C "$@" | awk -v allowed="${allowed#|}" '
    /^[0-9a-f]+ <.*>:$/ {
        function_name = $0
        name = $0
        sub(/^[0-9a-f]+ </, "", name)
        sub(/>:$/, "", name)
        exempt = allowed != "" && name ~ ("^(" allowed ")$")
        next
    }
    /^ +[0-9a-f]+:\t/ {
        split($0, part, "\t")
        mnemonic = part[2]
        sub(/ .*/, "", mnemonic)
        # Every x87 instruction is an F one; FXSAVE and FXRSTOR save the SSE state too.
        if (mnemonic ~ /^f/ && mnemonic !~ /^(fxsave|fxrstor|femms)/ && function_name !~ /long double/ && !exempt) {
            found[function_name] = found[function_name] " " mnemonic
        }
    }
    END {
        failed = 0
        for (name in found) {
            print "x87 in " name found[name]
            failed = 1
        }
        exit failed
    }
'
