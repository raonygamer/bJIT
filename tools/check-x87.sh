#!/bin/sh
# Fails where a built library of bJIT's has an x87 instruction in any function but one of
# long double, which bJIT never computes with: the guest's x87 stack stays in the host's
# through bJIT's own code, which must leave the x87 alone. Such functions come with the
# standard library's templates, as std::format's for long double.
#
# Usage: check-x87.sh OBJDUMP LIBRARY...
set -eu

objdump=$1
shift

"$objdump" -d --no-show-raw-insn -C "$@" | awk '
    /^[0-9a-f]+ <.*>:$/ {
        function_name = $0
        next
    }
    /^ +[0-9a-f]+:\t/ {
        split($0, part, "\t")
        mnemonic = part[2]
        sub(/ .*/, "", mnemonic)
        # Every x87 instruction is an F one; FXSAVE and FXRSTOR save the SSE state too.
        if (mnemonic ~ /^f/ && mnemonic !~ /^(fxsave|fxrstor|femms)/ && function_name !~ /long double/) {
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
