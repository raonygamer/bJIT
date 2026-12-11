#pragma once

#include "bil/Block.hpp"
#include "bil/Interpreter.hpp"
#include "lower/Boundary.hpp"
#include "lower/Builder.hpp"
#include "lower/Demand.hpp"
#include "lower/Host.hpp"

#include <array>
#include <cstdint>
#include <optional>
#include <span>
#include <string_view>
#include <vector>

namespace bjit::lower
{
    struct ControlReach;

    // The values a form reads in place of its operands, Form::ReadsInstead: as many as
    // sbb reads, the two it subtracts from each other and the flags it takes CF from.
    using ReadInstead = std::array<std::uint32_t, 3>;

    // What Cover covers: the bIL block, and its operations as the interpreter prepares
    // them, one for each; and the block's markers, of the guest instructions a hook or a
    // watch may see, which may change guest state there.
    struct CoverSource
    {
        const bil::Block& Code;
        const bil::PreparedBlock& Prepared;
        const Host& Target;
        std::span<const Marker> Markers{};
        // What isControlAt asks of the block, found once for it: none where it is not,
        // and isControlAt finds it for each question.
        const ControlReach* Controls = nullptr;
    };

    // For each of the host's control registers, how many operations before each of the
    // block's change the part of guest state the register is the home of, or may; and
    // where the guest instructions a hook or a watch may see start, ascending. So that
    // whether the part changes between two operations is a difference of two counts.
    struct ControlReach
    {
        std::array<std::vector<std::uint32_t>, 2> Changes;
        std::vector<Address> Seen;

        void find(const bil::Block& code, const Host& host, std::span<const Marker> markers);
    };

    // An i1 value as the host's flags have it: set where the flags register says so by
    // the host's condition. With no flags register, the value is in none.
    struct FlagRead
    {
        std::uint32_t Flags = NoRegister;
        std::uint8_t Condition = 0;
    };

    // Where a form's expansion goes: the block being built, the virtual register of each
    // of the bIL block's values that has one so far, NoRegister of the others, the flags
    // each i1 value is in where the form that made it left it so, what the users of each
    // value need of it, and the contract at the block's edges, which a form that leaves
    // the block brings guest state to.
    // Where a block goes on if an access to the guest's memory faults: its label, and where
    // guest state is at the accesses that name it.
    // The guest's status flags, the slot of bil::Type::Flags, as the block has them where
    // the next instruction goes: the flags register that is them, NoRegister where the
    // context alone has them; and whether the context's are stale, which they are while a
    // register is them and they were not stored since. The block is entered with them in
    // the host's flags, and leaves so for a block linked to it. Unspecified, they are
    // what unspecified.flags gives, which no register holds: the host's flags and the
    // context hold what they hold, and the block leaves with them as they are.
    struct StatusHeld
    {
        std::uint32_t Flags = NoRegister;
        bool Stale = false;
        bool Unspecified = false;

        friend bool operator==(const StatusHeld&, const StatusHeld&) = default;
    };

    struct Landing
    {
        Residence Held;
        StatusHeld Status;
        std::uint32_t Label = NoLabel;
    };

    struct CoverTarget
    {
        Builder& Out;
        std::vector<std::uint32_t>& RegisterOf;
        std::vector<FlagRead>& ConditionOf;
        // Of each flags value that is imaged, Demand::Imaged, the general register of its
        // image from where it is read, NoRegister before; see imageFlags.
        std::vector<std::uint32_t>& ImageOf;
        const Demand& Wanted;
        // The block's landings so far: one for each way guest state is at an access.
        std::vector<Landing>& Landings;
        const Boundary& Edge;
        // Where guest state is at the place the next instruction goes.
        Residence& Held;
        // The bits of the context's bytes that forms have written and the block has not
        // yet: each holds its value from where writeDeferred has them written. Empty
        // where nothing is deferred, Defers.
        std::vector<StateBit>& Deferred;
        bool Defers = false;
        // Whether a form takes a constant operand as its instruction's immediate where
        // it may, see Form::ImmediatesRead; else every operand is read from its register.
        bool Immediates = false;
        // Whether a store of a constant that another form made a register of stores that
        // register, LoweringOptimization::Reused.
        bool Reuses = false;
        // Whether a form that computes a value has the operations after it that are
        // conditions of the flags its instruction leaves read those flags; else each
        // makes its own.
        bool Fuses = false;
        // Whether a guest call is the host's, and its return the host's return,
        // ExitCode::Call, CallIndirect and Return; else each is an exit as a jump's.
        bool Calls = false;
        // Whether a fault's landing stores the host's flags as it finds them, where the
        // context's status is stale, LoweringOptimization::Found; else the status there.
        bool Found = false;
        // Whether a way out through the dispatcher where the context's status is stale
        // leaves it in the host's flags for the stubs' leave to store,
        // LoweringOptimization::LeftStatus; else the block stores it first.
        bool LeftStatus = false;
        // Whether write marks are as the direct translator makes them,
        // LoweringOptimization::Marks: none for stores through the guest's stack pointer,
        // and what makes them, a host's registers, made once in the block, at its first
        // marked store, in MarkRegisters. Cover emits the block's way in one line, so the
        // first's registers stand at every later store.
        bool Marks = false;
        std::array<std::uint32_t, 2> MarkRegisters = { NoRegister, NoRegister };
        // The guest's status flags where the next instruction goes, and the offset of
        // their slot's home in the context: NoSlot where the layout has no such slot.
        StatusHeld& Status;
        std::uint32_t StatusOffset = bil::NoSlot;
    };

    // The flags register that is the guest's status flags from here: loaded from the
    // context where it alone has them.
    std::uint32_t statusFlags(const CoverSource& source, CoverTarget& target, std::uint32_t operation);

    // The guest's status flags become the flags register from here, the context's stale.
    void setStatus(CoverTarget& target, std::uint32_t flags);

    // The guest's status flags become unspecified from here, StatusHeld::Unspecified.
    void unspecifyStatus(CoverTarget& target);

    // The context has the guest's status flags from here: stored where they are stale.
    void storeStatus(const CoverSource& source, CoverTarget& target, std::uint32_t operation);

    // The general register of the image of the flags value at flags, Demand::Imaged,
    // Host::ImageFlags: read where they are made, or here where they were not yet.
    std::uint32_t imageFlags(const CoverSource& source, CoverTarget& target, std::uint32_t flags, std::uint32_t operation);

    // Has the bit of the context's byte at its offset hold its value, StateBit's, from
    // where the block next has that byte read, leaves or runs what may see it: with the
    // byte's other bits written so, in one write. False where nothing is deferred, or the
    // byte is of a part of guest state that has a home: the form writes the bit itself.
    bool deferBit(const CoverSource& source, CoverTarget& target, const StateBit& written);

    // The deferred bits of the size bytes at offset in the context, written; and every
    // deferred bit.
    void writeDeferred(const CoverSource& source, CoverTarget& target, std::uint32_t offset, std::uint32_t size, std::uint32_t operation);
    void writeDeferred(const CoverSource& source, CoverTarget& target, std::uint32_t operation);

    // The label a form's access to the guest's memory names, where the block goes on if
    // the access faults: Cover has the block leave there, with guest state brought to the
    // context from where it is at the access, and the fault the thread's stop. Where the
    // status flags are a register's there, the access needs the host's flags to be it,
    // and the landing stores those it finds.
    // Found, the landing stores the host's flags as it finds them where the context's are
    // stale, and has no flags register of its own.
    inline std::uint32_t landingOf(CoverTarget& target)
    {
        const StatusHeld status = target.Found ? StatusHeld{ .Flags = NoRegister, .Stale = target.Status.Stale } : target.Status;
        for (const Landing& landing : target.Landings)
        {
            if (landing.Held == target.Held && landing.Status == status)
            {
                return landing.Label;
            }
        }
        target.Landings.push_back({ .Held = target.Held, .Status = status, .Label = target.Out.label() });
        return target.Landings.back().Label;
    }

    // The register of the part of guest state that the size bytes at offset in the
    // context are, where the part stays in its home within the block: its value is there
    // from here, loaded if it was not. Where the form writes the register, the context's
    // copy is stale after. None where they are no such part: contextPart then.
    std::optional<HostRegister> residentPart(const CoverSource& source, CoverTarget& target, std::uint32_t offset, std::uint32_t size, bool written, std::uint32_t operation);

    // The guest's value of the control register is in the register from here, loaded from
    // the context if it was not: for a form whose instruction computes by it. Whether the
    // host has the register a home of guest state: without, nothing is loaded.
    bool controlHome(const CoverSource& source, CoverTarget& target, HostRegister control, std::uint32_t operation);

    // Whether the value is the part of guest state whose home the control register is, as
    // it is where the operation at index runs: a getstate of the part, with no setstate
    // of it and no guest instruction that a hook or a watch may see between the two.
    bool isControlAt(const CoverSource& source, HostRegister control, std::uint32_t value, std::uint32_t index);

    // The size bytes at offset in the context hold guest state from here: a part with a
    // home that has any of them is stored there if it was not. Where the form writes
    // them, such a part's home is stale after.
    void contextPart(const CoverSource& source, CoverTarget& target, std::uint32_t offset, std::uint32_t size, bool written, std::uint32_t operation);

    // Whether a form leaves its i1 result in the host's flags: never, as a condition of
    // its own instruction's, or as operand 0's where that one is in them.
    enum class ConditionLeft : std::uint8_t
    {
        None,
        Own,
        Operand,
    };

    // A way to lower a bIL operation: whether it takes the one at an index, which reads the
    // source and nothing else, what choosing it costs against the others that take it, and
    // the instructions it is. For Demand, the operands it reads from the host's flags
    // where they are in them, a bit each, and so needs in no register; and whether it
    // leaves its result there. Such a form makes the result's register only where Demand
    // has it registered. And the operands of the operation at index that it takes as
    // immediates of its instructions, a bit each, which it so needs in no register:
    // constants its instructions can hold. A constant that every user takes so has no
    // register, and no instruction of its own. And whether it folds the address
    // its operand 0 is into its access, Demand::Addresses: always, or, of a store, where
    // the store leaves no write marks, which read the address in a register. And the operands it does not read, a bit each: an
    // environment the host's own control register holds where the form matches, or a
    // rounding mode an exact conversion has no use for.
    struct Form
    {
        std::string_view Name;
        std::uint32_t Cost = 0;
        bool (*Matches)(const CoverSource& source, std::uint32_t index) = nullptr;
        void (*Expand)(const CoverSource& source, std::uint32_t index, CoverTarget& target) = nullptr;
        std::uint8_t ConditionsRead = 0;
        ConditionLeft Left = ConditionLeft::None;
        std::uint8_t (*ImmediatesRead)(const CoverSource& source, std::uint32_t index) = nullptr;
        bool FoldsAddress = false;
        bool FoldsUnmarkedAddress = false;
        std::uint8_t Unread = 0;
        // Whether its instruction's result is the vendor's in its last bits, as the x87's
        // transcendentals are, where the interpreter's handler gives one of its own: the
        // block it is in differs from the interpreter's there, and Covered::Vendor says so.
        bool Vendor = false;
        // Whether, of an addition or a subtraction of a constant of 32 bits, it takes the
        // constants added to its operand 0 with its own, Demand::Addresses, as LEA's
        // displacement: the additions under it folded through.
        bool FoldsOffset = false;
        // Whether, of a store that marks the pages it writes, it marks them as
        // Demand::Marks has them, where stores share their marks.
        bool SharesMarks = false;
        // The operands, a bit each, that may be a load of the guest's memory it takes as
        // its instruction's memory operand, Demand::Loads.
        std::uint8_t FoldsLoad = 0;
        // Operands 0 and 1, a bit each, that its instruction reads only the bits of their
        // own type of: one that extracts a value's low bits may be that value,
        // Demand::Narrowed.
        std::uint8_t FoldsLowBits = 0;
        // Whether, of a store, it takes as its instruction the addition, the subtraction
        // or the logical operation of a load from the same address that it stores,
        // Demand::Updates.
        bool FoldsUpdate = false;
        // The values the form reads in place of its operands, values they are computed
        // from, where it reads such, and how many: as bts reads the number of the bit a
        // shift of one sets, and the value it sets it in. What computes the operands is
        // then read by none but others. None where it reads its operands themselves. Such
        // a form is chosen only with Cover's through.
        std::uint32_t (*ReadsInstead)(const CoverSource&, std::uint32_t, ReadInstead&) = nullptr;
        // Of a copy's or a fill's: whether its host instruction leaves the registers its
        // addresses were in past the elements it went over, as REP MOVS leaves ESI and
        // EDI, and the form gives the additions that compute them those registers' values,
        // Demand::Advanced.
        bool Advances = false;
        // Of a division's: whether its host instruction divides a dividend twice the
        // divisor's width and leaves the remainder too, faulting where the quotient does
        // not fit, and the form gives the remainder of the same operands its value and
        // has the check of the quotient made, Demand::Divided.
        bool Divides = false;
        // Of an or's: whether it is a tree that gathers bits of one flags value,
        // lower/Gathering.hpp, and the form packs them from the flags' image,
        // Demand::Imaged, the tree's inner operations folded. Chosen only with Cover's
        // imaged, of a host with images, Host::ImageFlags.
        bool Gathers = false;
        // Of a store of an i1 slot's: whether it takes the bit from the image of its
        // flags where Demand::ImageRead has it, reading no register of the bit's.
        bool TakesImage = false;
    };

    // Whether a store leaves write marks: all but those through the guest's stack
    // pointer, which is not tracked, where the marks are the direct translator's,
    // LoweringOptimization::Marks.
    inline bool leavesMarks(const bil::Operation& store, bool marks)
    {
        return !marks || (store.Auxiliary & bil::ThroughStackPointer) == 0;
    }

    // The forms a host has, by the opcode of the operation each takes: Cover asks only an
    // operation's own of it. An empty table has every operation take the generic form.
    using FormTable = std::array<std::span<const Form>, bil::OpcodeCount>;

    // The form every operation has, whatever the host: its interpreter handler's call, on
    // the operation as prepared and the spill slots of its values, then an exit taken where
    // the handler ended the block. It costs more than any form a host has.
    extern const Form GenericForm;

    // What Covered::Forms names for an operation an access folded into its address: no
    // form of its own, and no instruction.
    extern const Form FoldedForm;

    // What a form that leaves the block for a guest address the dispatcher may link it to
    // ends with, for the operation at index: guest state brought to where the boundary has
    // it at a linked exit, then that exit.
    void exitLinked(const CoverSource& source, std::uint32_t index, CoverTarget& target, Address to);

    // The forms below are of operations that end a block, on every host that links its
    // blocks. A host takes one by having it in its table, at the operation's opcode.
    bool matchesExit(const CoverSource& source, std::uint32_t index);

    // A jump's: the linked exit for its target.
    void expandLinkedExit(const CoverSource& source, std::uint32_t index, CoverTarget& target);
    inline constexpr Form LinkedJumpForm{ .Name = "linked jump", .Cost = 1, .Matches = &matchesExit, .Expand = &expandLinkedExit, .ConditionsRead = 0, .Left = ConditionLeft::None };

    // A call's: the exit by a call, ExitCode::Call, for the function it calls, where
    // CoverTarget::Calls; else, and where it calls the address it returns to, which only
    // pushes that, the linked exit, and the return finds its block as any computed
    // address's is found. The return address is guest state, pushed by the operations
    // before it, either way.
    void expandLinkedCall(const CoverSource& source, std::uint32_t index, CoverTarget& target);
    inline constexpr Form LinkedCallForm{ .Name = "linked call", .Cost = 1, .Matches = &matchesExit, .Expand = &expandLinkedCall, .ConditionsRead = 0, .Left = ConditionLeft::None };

    // An indirect branch's: the address, the i32 operand 0, copied to the host's exit
    // target register, guest state brought to where the boundary has it at a linked exit,
    // then the exit to a computed address. An indirect call's and a return's are the
    // same, with the exit by a call to it and by a return where CoverTarget::Calls.
    void expandIndirectExit(const CoverSource& source, std::uint32_t index, CoverTarget& target);
    void expandIndirectCall(const CoverSource& source, std::uint32_t index, CoverTarget& target);
    void expandReturn(const CoverSource& source, std::uint32_t index, CoverTarget& target);
    inline constexpr Form IndirectJumpForm{ .Name = "indirect jump", .Cost = 1, .Matches = &matchesExit, .Expand = &expandIndirectExit };
    inline constexpr Form IndirectCallForm{ .Name = "indirect call", .Cost = 1, .Matches = &matchesExit, .Expand = &expandIndirectCall };
    inline constexpr Form ReturnForm{ .Name = "return", .Cost = 1, .Matches = &matchesExit, .Expand = &expandReturn };

    // An exit's, which nothing links: guest state brought to where the boundary has it at
    // an exit through the dispatcher, then that exit, for the operation's target.
    void expandDispatchedExit(const CoverSource& source, std::uint32_t index, CoverTarget& target);
    inline constexpr Form DispatchedExitForm{ .Name = "dispatched exit", .Cost = 1, .Matches = &matchesExit, .Expand = &expandDispatchedExit };

    // What a form that stops the thread at the operation at index ends with: guest state
    // brought to where the boundary has it at an exit through the dispatcher, then the
    // exit that stops the thread, for the reason, with the fault where it is one, at the
    // operation's source instruction.
    void exitStopping(const CoverSource& source, std::uint32_t index, CoverTarget& target, StopReason reason, FaultKind fault);

    // A stop's: that exit, for the operation's reason.
    void expandStop(const CoverSource& source, std::uint32_t index, CoverTarget& target);
    inline constexpr Form StopForm{ .Name = "stop", .Cost = 1, .Matches = &matchesExit, .Expand = &expandStop };
}
