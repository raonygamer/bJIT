#include "Check.hpp"

#include "translate/BlockLinker.hpp"
#include "translate/CodeCache.hpp"
#include "translate/WatchTable.hpp"

#include <asmjit/a64.h>

#include <sys/mman.h>

#include <atomic>
#include <cstdint>
#include <cstring>

// BlockLinker's links on aarch64, near and out of a B's 128 MB reach, on a jump laid out as
// BlockBuilder::linkableJump lays it out.
namespace bjit::tests
{
    namespace
    {
        using Function = std::uint32_t (*)();

        // Maps code that returns value at least 1 GB from near, or returns null.
        void* mapFarReturn(std::uintptr_t near, std::uint32_t value)
        {
            constexpr std::size_t Size = 0x4000;
            for (std::uintptr_t distance = std::uintptr_t{ 1 } << 30; distance <= std::uintptr_t{ 1 } << 36; distance <<= 1)
            {
                for (const std::uintptr_t wanted : { near + distance, near - distance })
                {
                    void* hint = reinterpret_cast<void*>(wanted & ~(Size - 1));
                    void* mapped = mmap(hint, Size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0);
                    if (mapped == MAP_FAILED)
                    {
                        continue;
                    }
                    if (mapped != hint)
                    {
                        munmap(mapped, Size);
                        continue;
                    }
                    // MOVZ W0, #value; RET.
                    const std::uint32_t code[] = { 0x52800000u | ((value & 0xFFFFu) << 5), 0xD65F03C0u };
                    std::memcpy(mapped, code, sizeof(code));
                    mprotect(mapped, Size, PROT_READ | PROT_EXEC);
                    __builtin___clear_cache(static_cast<char*>(mapped), static_cast<char*>(mapped) + sizeof(code));
                    return mapped;
                }
            }
            return nullptr;
        }

        const TestCase s_FarLinks("aarch64 links reach blocks out of a B's reach through the jump's far form", []
        {
            using namespace asmjit;
            JitRuntime runtime;
            CodeHolder code;
            code.init(runtime.environment());
            a64::Assembler assembler(&code);
            // A near target, then the function with the linkable jump, which returns 1 until
            // linked.
            Label near = assembler.new_label();
            assembler.bind(near);
            assembler.mov(a64::w0, 2);
            assembler.ret(a64::x30);
            Label function = assembler.new_label();
            assembler.bind(function);
            if (assembler.offset() % 8 != 4)
            {
                assembler.nop();
            }
            Label jump = assembler.new_label();
            Label literal = assembler.new_label();
            Label unlinked = assembler.new_label();
            assembler.bind(jump);
            assembler.b(unlinked);
            assembler.ldr(a64::x17, a64::ptr(literal));
            assembler.br(a64::x17);
            assembler.bind(literal);
            assembler.embed_uint64(0);
            assembler.bind(unlinked);
            assembler.mov(a64::w0, 1);
            assembler.ret(a64::x30);

            void* placed = nullptr;
            BJIT_CHECK(runtime._add(&placed, &code) == asmjit::Error::kOk);
            if (!placed)
            {
                return;
            }
            const auto base = reinterpret_cast<std::uintptr_t>(placed);
            const std::uintptr_t jumpAt = base + code.label_offset_from_base(jump);
            BJIT_CHECK(code.label_offset_from_base(literal) - code.label_offset_from_base(jump) == BlockLinker::FarTargetOffset);
            const auto run = reinterpret_cast<Function>(base + code.label_offset_from_base(function));
            BJIT_CHECK(run() == 1);

            void* far = mapFarReturn(jumpAt, 3);
            BJIT_CHECK(far != nullptr);
            if (!far)
            {
                return;
            }

            CodeCache cache;
            WatchTable watches;
            std::atomic<bool> stopping = false;
            BlockLinker linker(runtime.allocator(), cache, stopping);
            const TranslatedBlock& nearBlock = cache.insert(TranslatedBlock{ .Entry = 0x1000, .HostStart = base + code.label_offset_from_base(near), .HostSize = 8, .IndirectStart = 0, .Instructions = {}, .Spans = {}, .ReturnChecks = {}, .PatchPoints = {}, .CounterSlot = {}, .Bypass = false }, watches).first;
            const TranslatedBlock& farBlock = cache.insert(TranslatedBlock{ .Entry = 0x2000, .HostStart = reinterpret_cast<std::uintptr_t>(far), .HostSize = 8, .IndirectStart = 0, .Instructions = {}, .Spans = {}, .ReturnChecks = {}, .PatchPoints = {}, .CounterSlot = {}, .Bypass = false }, watches).first;

            // Near: a B to the block.
            BJIT_CHECK(linker.link(jumpAt, nearBlock));
            BJIT_CHECK(run() == 2);
            const TranslatedBlock* forgottenNear[] = { &nearBlock };
            linker.forget(forgottenNear);
            BJIT_CHECK(run() == 1);

            // Far: the B goes to the far form, which loads the block's address.
            BJIT_CHECK(linker.link(jumpAt, farBlock));
            BJIT_CHECK(linker.link(jumpAt, farBlock));
            BJIT_CHECK(run() == 3);
            const TranslatedBlock* forgottenFar[] = { &farBlock };
            linker.forget(forgottenFar);
            BJIT_CHECK(run() == 1);

            munmap(far, 0x4000);
            runtime.release(placed);
        });
    }
}
