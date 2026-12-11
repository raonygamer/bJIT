#pragma once

#include "bil/Block.hpp"
#include "bil/Interpreter.hpp"
#include "execute/ExecutionStubTable.hpp"
#include "execute/ThreadContext.hpp"
#include "lower/Form.hpp"
#include "support/Log.hpp"

#include <bjit/Execution.hpp>

#include <asmjit/x86.h>

#include <cstddef>
#include <cstdint>
#include <expected>
#include <functional>
#include <optional>
#include <string>
#include <vector>

namespace bjit::tests
{
    // Runs bIL blocks both ways from one state: by the interpreter, and as amd64 code
    // lowered with forms, entered through execution stubs of its own. A block that
    // accesses guest memory needs the guest's placed before the stubs are made, which
    // have its base; no access of these faults, for no cache has their code.
    class BothWays
    {
    public:
        // What a way left besides the guest's state: memory's bytes, and which pages it
        // marked as written.
        struct Left
        {
            std::vector<std::byte> Memory;
            std::vector<bool> Marked;
        };

        BothWays();

        // What a way left besides the guest's state, asked after each: the blocks must
        // leave the same of it too, but that with LoweringOptimization::Marks, a store
        // through the guest's stack pointer marks nothing, as the direct translator's. It
        // puts back what the next way must find.
        void observe(std::function<Left()> left);

        // What code, from start, leaves that differs between the two ways, or nothing
        // where it leaves the same: every slot of guest state but MXCSR's exception
        // flags, which bIL does not keep, where the guest goes on or why it stops, and
        // what observe is told. A block that cannot be run both ways differs, and so does
        // one that leaves another count of its operations to the generic form than
        // generic, where that is given. The block is lowered with forms and every other
        // optimization of the lowering, then with those the process starts with, then
        // with forms alone, and must leave the same each time.
        std::optional<std::string> difference(const bil::Block& code, const ThreadContext& start, const lower::FormTable& forms, std::optional<std::uint32_t> generic = std::nullopt);

        // Whether it leaves the same, with generic of its operations left to the generic
        // form.
        bool agree(const bil::Block& code, const ThreadContext& start, const lower::FormTable& forms, std::uint32_t generic);

        // What a lowered block left: the guest's state, and whether a form it took is
        // the vendor's, lower::Lowering::Vendor.
        struct Run
        {
            ThreadContext State;
            bool Vendor = false;
        };

        // code lowered with forms and the optimizations the process starts with, run
        // from start; why not, where it cannot be.
        std::expected<Run, std::string> lowered(const bil::Block& code, const ThreadContext& start, const lower::FormTable& forms);

    private:
        // What the interpreter left: the state, and what observe is told of it.
        struct Reference
        {
            ThreadContext State;
            Left Observed;
            // The flags of EFLAGS no definition gave a value: either way's own.
            std::uint32_t UndefinedStatus = 0;
        };

        // The difference of the block lowered with optimizations from the reference.
        std::optional<std::string> differenceFrom(const Reference& reference, const bil::Block& code, const bil::PreparedBlock& prepared, const ThreadContext& start, const lower::FormTable& forms, std::optional<std::uint32_t> generic, LoweringOptimizations optimizations);

        // The stubs a block is entered through, and the table of indirect entries as
        // BlockLinker has it with no block in it, which leads to their miss code.
        struct Edge
        {
            ExecutionStubTable Stubs;
            std::vector<std::uint64_t> Table;
        };

        std::optional<Edge> makeEdge();

        // code lowered with optimizations, run from start: with generic, of its
        // operations that many by the generic form, or not run.
        std::expected<Run, std::string> run(const bil::Block& code, const bil::PreparedBlock& prepared, const ThreadContext& start, const lower::FormTable& forms, std::optional<std::uint32_t> generic, LoweringOptimizations optimizations);

        asmjit::JitRuntime m_Runtime;
        std::optional<Edge> m_Edge;
        bil::Interpreter m_Interpreter;
        Log m_Log;
        std::function<Left()> m_Left;
    };
}
