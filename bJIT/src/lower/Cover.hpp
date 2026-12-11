#pragma once

#include "lower/Boundary.hpp"
#include "lower/Failure.hpp"
#include "lower/Form.hpp"

#include <cstdint>
#include <expected>
#include <span>
#include <vector>

namespace bjit::lower
{
    struct Covered
    {
        Block Code;
        // How many operations the generic form took.
        std::uint32_t GenericForms = 0;
        // Which of the source's operations those are, in order.
        std::vector<std::uint32_t> GenericOperations;
        // Whether a form it took is Form::Vendor.
        bool Vendor = false;
        // The form each of the source's operations took, FoldedForm for one an access
        // folded into its address, and none for one no form took because nothing reads it.
        std::vector<const Form*> Forms;
    };

    // Covers source's operations with forms, each by the cheapest of its opcode's in forms
    // that takes it, or else by the generic form, in bIL's order, and expands them into a
    // block. The block starts by bringing guest state from where boundary has it at entry
    // to where it has it within, and has a marker for each of markers before the first
    // operation of its instruction or of a later one, with the state where a hook or a
    // watch sees it around one that is hooked or watched. Where demanded, a value its form
    // leaves in the host's flags has a register only where a form reads it from one;
    // else every value has its register, the plain version. Where deferred, the bits of
    // one byte of the context that forms write with nothing between that may see them
    // are written at once, see deferBit; else each where its form is, the plain version.
    // With immediates, a form takes a constant operand as its instruction's immediate
    // where it may, and a constant read only so has no register; else every operand is
    // read from a register, the plain version. With fused, an operation that is a
    // condition of the flags an earlier one's instruction leaves reads those flags; else
    // each has instructions of its own, the plain version. With calls, a guest call is the
    // host's and its return the host's, CoverTarget::Calls; else each exits as a jump.
    // With shared, a fault's landing where guest state is at the access as at a linked
    // exit is an exit by the stubs', ExitCode::Faulted; else each stores it itself. With
    // updates, a store of an operation on a load from its address is that operation's
    // instruction on the memory, Demand::Updates; else each is its own. With merged, a
    // load an insert into a register's low bits takes, read by others too, is read from
    // those bits by them; else it is its own. With reused, a store of a constant another
    // form made a register of stores that register; else the constant, the plain version.
    // With through, a form that reads a value in an operand's place, Form::ReadsInstead,
    // may be chosen; else none is. With advanced, a copy or a fill whose form advances
    // its addresses gives the additions that compute them, Demand::Advanced. With
    // divided, a division whose form divides gives its remainder and makes the check of
    // its quotient, Demand::Divided. With imaged, of a host with images, flags whose bits
    // are packed are read whole once, Demand::Imaged, and a form that gathers may be
    // chosen, Form::Gathers; else none is.
    std::expected<Covered, Failure> cover(const CoverSource& source, std::span<const Marker> markers, const Boundary& boundary, const FormTable& forms, bool demanded = true, bool deferred = false, bool immediates = false, bool fused = false, bool calls = false, bool found = false, bool addresses = false, bool marks = false, bool indexed = false, bool absolute = false, bool shared = false, bool updates = false, bool merged = false, bool reused = false, bool through = false, bool advanced = false, bool divided = false, bool imaged = false, bool leftStatus = false, bool chained = false);
}
