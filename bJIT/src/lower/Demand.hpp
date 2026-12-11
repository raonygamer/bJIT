#pragma once

#include <array>
#include <cstdint>
#include <span>
#include <vector>

namespace bjit::lower
{
    struct CoverSource;
    struct Form;

    // What the users of each of a bIL block's values need of it, by the forms that take
    // the block's operations.
    struct Demand
    {
        // For each operation: whether its value is an i1 its form leaves in the host's
        // flags, which a form that reads conditions reads there.
        std::vector<bool> Conditional;
        // For each operation: whether its value is needed in a register. One that is not
        // is conditional, and read only by forms that read it from the flags, or a
        // constant that every form which reads it takes as an immediate.
        std::vector<bool> Registered;
        // For each operation: whether it is an addition, a subtraction of a constant or a
        // left shift of 1 to 3 bits, of 32 bits, that an access's address folds, and so
        // has no instruction.
        std::vector<bool> Folded;

        // For each operation whose form folds the address its operand 0 is, where it
        // does: that address as the value of an operation, shifted left by Scale, plus
        // that of the operation Added where it is not NoFold, plus Displacement, in 32
        // bits; Register is NoFold where it does not.
        struct Address
        {
            std::uint32_t Register = UINT32_MAX;
            std::int32_t Displacement = 0;
            std::uint8_t Scale = 0;
            std::uint32_t Added = UINT32_MAX;
            // Whether the address is Displacement alone, below 2 GB, Register NoFold.
            bool Absolute = false;
            // Of an addition whose form computes it as LEA: whether the address is the
            // whole sum, operand 1 too, Added not NoFold; its operands are read through it.
            bool Sum = false;
        };

        std::vector<Address> Addresses;
        static constexpr std::uint32_t NoFold = UINT32_MAX;

        // How a store that marks the pages it writes marks them, where stores share their
        // marks, as the direct translator's MarkPlan has them: stores at constants from
        // one value, which no form folds, within a page's length of each other, are marked
        // once, after the last of them, the pages of the first byte of the lowest and of
        // the last byte of the highest, which are exactly the pages they wrote. Their
        // marks come later than each store's own would, but before anything may see them:
        // an exit, a handler, a hook or a watch marks what was gathered before it. A fault
        // leaves without them, and stops the thread.
        struct Marked
        {
            enum class Kind : std::uint8_t
            {
                // The store marks the pages it writes itself, from its address.
                Own,
                // A later store marks the pages this one writes.
                Later,
                // After the store, the pages of [Base's value plus First, that plus Size)
                // are marked, its own among them, in 32 bits; of [First, First plus Size)
                // where Base is NoFold.
                Span
            };

            Kind Mark = Kind::Own;
            std::uint32_t Base = UINT32_MAX;
            std::int32_t First = 0;
            std::int32_t Size = 0;
        };

        // For each operation, where marks are shared: Own but for the stores that share.
        std::vector<Marked> Marks;
        // For each operation, the load its form takes as its memory operand, of the
        // operand Form::FoldsLoad names: one of the same guest instruction, which nothing
        // else reads, and no operation between the two has an effect. The load is
        // folded, and its address read where its user is. NoFold of the others.
        std::vector<std::uint32_t> Loads;
        // For each operation, of its operands 0 and 1 that Form::FoldsLowBits names: the
        // value whose low bits the operand extracts, which the form reads in its place, an
        // i32 or an i64 the extraction takes from bit 0 as many bits as its own type has.
        // NoFold of the others.
        std::vector<std::array<std::uint32_t, 2>> Narrowed;

        // Of a store whose form takes an update, Form::FoldsUpdate: the addition, the
        // subtraction or the logical operation whose value it stores, of a load from the
        // same address, and which of that operation's operands is the other than the load.
        // Its instruction is on the memory itself; the load and the operation are folded.
        // Operation is NoFold where there is none. Flags is the flagsof of the guest's
        // flags the instruction leaves, where they are read: of its kind, over the
        // operation's operands or of its value, or an increment's or a decrement's, inc's
        // or dec's, which keep CF of the flags before. The flagsof is folded too, and the
        // instruction made where it is, UpdateAt: after all it reads. NoFold where none.
        struct Update
        {
            std::uint32_t Operation = UINT32_MAX;
            std::uint8_t Other = 0;
            std::uint32_t Flags = UINT32_MAX;
        };

        // For each operation: the update its form takes, where it takes one.
        std::vector<Update> Updates;
        // For each operation: the store whose update's instruction is made where it is,
        // that update's flagsof. NoFold of the others.
        std::vector<std::uint32_t> UpdateAt;
        // For each copy or fill whose form advances its addresses, Form::Advances: the
        // additions after it of its operand 0, and of a copy's operand 1, with its count
        // truncated to 32 bits and shifted left by the log of its element's bytes, the
        // address one past the last element where it is upward. The form gives them
        // their values, and they are folded. NoFold where there is none.
        std::vector<std::array<std::uint32_t, 2>> Advanced;

        // For each division whose form divides, Form::Divides: the remainder after it of
        // the same operands, and the fault after both where the quotient does not fit in
        // the divisor's width, which the host's division raises itself; and the
        // truncations of the quotient and the remainder to that width. The form gives the
        // remainder and the truncations their values; all are folded. NoFold where there
        // is none.
        struct Division
        {
            std::uint32_t Remainder = UINT32_MAX;
            std::uint32_t Check = UINT32_MAX;
            std::uint32_t QuotientLow = UINT32_MAX;
            std::uint32_t RemainderLow = UINT32_MAX;
        };

        std::vector<Division> Divided;
        // Of each flags value, whether it is read whole once where it is made, its image,
        // Host::ImageFlags: where a tree of ors gathers two or more of its bits, a form
        // that gathers taking it, Form::Gathers, or two or more of its bits are stored to
        // i1 slots. Of each store of an i1 slot whose value is a bit of an imaged flags
        // value, that value: the store takes the bit from the image, and reads no
        // register of the bit's. NoFold of the others.
        std::vector<bool> Imaged;
        std::vector<std::uint32_t> ImageRead;
        // Whether the markers' plan has a store mark a span that its operation cannot:
        // the plan does not stand, and the translation is to be lowered without it.
        bool Unplanned = false;

        // Each of count operations demanded nothing yet, registered where plain; the
        // vectors keep what they hold, so that one demand made again allocates nothing
        // once it has been of a block as large.
        void start(std::size_t count, bool plain);
    };

    // The demand of source's operations, each taken by its form in chosen. A value is
    // conditional where its form leaves a condition, or hands on that of an operand that
    // is; it is registered where a form reads it, and neither as a condition nor, with
    // immediates, as an immediate. Plain, every value is registered: what a form leaves
    // in the flags it makes a value of too. With addresses, a form that folds an address
    // takes the constants added to it, an addition of two values under them, and a left
    // shift of 1 to 3 bits of one of those or of the address, where it is their only
    // user, and so each of those is folded; a store's where it leaves no write marks, as
    // marks has them, or shares them. With marks, stores whose form shares them do,
    // Form::SharesMarks, gathered as the markers' plan has them where they carry one.
    // With indexed, an addition of two values is
    // folded; else none is, the plain version. With absolute, a constant address below
    // 2 GB is the access's alone; else it is a register's, the plain version. With
    // updates, as well as addresses, a store whose form takes an update takes one,
    // Demand::Updates; else none does, the plain version. With fused too, one whose flags
    // are read; else only one whose flags nothing reads. With merged, as well as
    // addresses, a load an insert of all its bits at bit 0 takes as its memory operand
    // may be read by others too, each reading the insert's low bits in its place,
    // Demand::Narrowed, where its form reads only those; else it is the insert's only.
    // With advanced, a copy or a fill whose form advances its addresses gives the
    // additions that compute them, Demand::Advanced; else none does, the plain version.
    // With divided, a division whose form divides gives the remainder of its operands
    // and has the check of its quotient made, Demand::Divided; else each is its own.
    // With imaged, of a host with images, flags values whose bits are packed are imaged,
    // Demand::Imaged; else none is.
    // Made into demanded, started anew.
    void demand(const CoverSource& source, std::span<const Form* const> chosen, Demand& demanded, bool plain, bool immediates, bool addresses = false, bool marks = false, bool indexed = false, bool absolute = false, bool updates = false, bool fused = false, bool merged = false, bool advanced = false, bool divided = false, bool imaged = false);
}
