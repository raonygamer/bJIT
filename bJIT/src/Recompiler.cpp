#include <bjit/Recompiler.hpp>

#include "execute/BindingTable.hpp"
#include "execute/Dispatcher.hpp"
#include "execute/ExecutionStubTable.hpp"
#include "execute/FaultHandler.hpp"
#include "execute/StandaloneThread.hpp"
#include "execute/ThreadTable.hpp"
#include "guest/Arena.hpp"
#include "guest/Memory.hpp"
#include "hook/HookParts.hpp"
#include "magnum/Optimizer.hpp"
#include "support/Log.hpp"
#include "translate/BlockLinker.hpp"
#include "translate/CodeCache.hpp"
#include "translate/InstructionHookTable.hpp"
#include "translate/RuleTable.hpp"
#include "translate/TranslationDump.hpp"
#include "translate/Translator.hpp"
#include "translate/WatchTable.hpp"
#include "xbe/Image.hpp"

#include <bjit/Magnum.hpp>

#include <Zydis/Zydis.h>
#include <asmjit/core.h>

#include <atomic>
#include <cstdint>
#include <cstring>
#include <format>
#include <mutex>
#include <optional>
#include <stdexcept>

namespace bjit
{
    namespace
    {
        constexpr std::uint64_t s_GuestSpaceEnd = 0x100000000;
        // Leaves room for bJIT's own code around the anchor within a direct branch's reach.
        constexpr std::uint64_t s_CodeReach = guest::Arena::CodeReach;

        // Translated code is the host's, so it may live anywhere except where the guest
        // expects its own memory: everything below 4 GB is the guest's. Within that constraint
        // it is placed around bJIT's helpers, in a range shorter than a direct branch reaches
        // (rel32's 2 GB), so that blocks reach each other and the
        // execution stubs with direct branches. In a process that loads bJIT below 4 GB the
        // range is kept above it, and calls to the helpers go through absolute addresses.
        //
        // The range is strict: BlockLinker links blocks only with rel32 jumps.
        static_assert(s_CodeReach < 0x80000000);

        asmjit::JitAllocator::CreateParams codeAllocatorParams() noexcept
        {
            const auto anchor = reinterpret_cast<std::uintptr_t>(&codeAllocatorParams);
            const std::uint64_t half = s_CodeReach / 2;
            const std::uint64_t start = anchor > s_GuestSpaceEnd + half ? anchor - half : s_GuestSpaceEnd;
            const std::uint64_t end = start + s_CodeReach;

            asmjit::JitAllocator::CreateParams params;
            params.options = asmjit::JitAllocatorOptions::kStrictAddressRange;
            params.address_range = { static_cast<std::uintptr_t>(start), static_cast<std::uintptr_t>(end) };
            return params;
        }

        // Kernel ordinals the dispatcher recognizes in unbound thunk values.
        constexpr std::uint32_t s_KernelOrdinalCount = 0x200;
        constexpr guest::Address s_KernelThunkBase = 0x80000000;

        Result<void> checkOrdinal(std::uint32_t ordinal)
        {
            if (ordinal == 0 || ordinal >= s_KernelOrdinalCount)
            {
                return fail(ErrorCode::InvalidArgument, std::format("kernel ordinal {} is out of range", ordinal));
            }
            return {};
        }
    }

    // Members are destroyed in reverse order: the threads first, then what they run with.
    struct Recompiler::State
    {
        ZydisDecoder Decoder{};
        asmjit::JitAllocator::CreateParams AllocatorParams = codeAllocatorParams();
        asmjit::JitRuntime Runtime{ &AllocatorParams };
        // The executable, placed in guest memory once loaded.
        std::optional<xbe::Image> Image;
        // Serializes section loads and unloads.
        std::mutex SectionMutex;
        guest::Memory Memory;
        BindingTable Bindings;
        WatchTable Watches;
        InstructionHookTable InstructionHooks;
        RuleTable Rules;
        Log Diagnostics;
        std::optional<ExecutionStubTable> Stubs;
        CodeCache Cache;
        std::atomic<bool> StopRequested = false;
        BlockLinker Links{ Runtime.allocator(), Cache, StopRequested };
        HookActivity Activity;
        HookManager::Parts HookParts{ .Bindings = Bindings, .InstructionHooks = InstructionHooks, .Cache = Cache, .Links = Links, .Diagnostics = Diagnostics, .Activity = Activity };
        HookManager Hooks{ HookParts };
        ZydisFormatter Formatter{};
        // Outlives the translator, which tells it of blocks.
        TranslationDump Dump;
        bool Dumping = false;
        std::optional<Translator> BlockTranslator;
        std::optional<FaultHandler> Faults;
        // Stopped once the guest threads have, which tell it of their blocks.
        std::optional<magnum::Optimizer> Optimizer;
        std::optional<ExecutionEnvironment> Environment;
        std::mutex EnvironmentMutex;
        // Environment, once made.
        std::atomic<const ExecutionEnvironment*> ReadyEnvironment = nullptr;
        // Kept after it stops, so that its memory stays inspectable.
        std::optional<StandaloneThread> MainThread;
        ThreadTable Threads{ StopRequested, [this]
        {
            Links.unlinkAll();
        } };

        // Creates what guest threads run with, once an image is loaded.
        Result<const ExecutionEnvironment*> environment();
        // Describes the stubs in the code map, and has translations record their spans for
        // it. Holds EnvironmentMutex, with the environment made.
        void describeCode();
        Result<void> setThunks(std::uint32_t ordinal, guest::Address value);
    };

    Result<const ExecutionEnvironment*> Recompiler::State::environment()
    {
        // Host threads that call guest code may be the first to need it.
        if (const ExecutionEnvironment* ready = ReadyEnvironment.load(std::memory_order_acquire))
        {
            return ready;
        }
        std::scoped_lock lock(EnvironmentMutex);
        if (Environment)
        {
            return &*Environment;
        }
        if (!Image)
        {
            return fail(ErrorCode::NotLoaded, "no image is loaded");
        }
        auto stubs = ExecutionStubTable::create(Runtime, guest::GetBase(), &Dispatcher::runHooks, &Dispatcher::callHost);
        if (!stubs)
        {
            return std::unexpected(std::move(stubs.error()));
        }
        Stubs.emplace(*stubs);
        auto faults = FaultHandler::install(Cache, Stubs->exitAddress());
        if (!faults)
        {
            return std::unexpected(std::move(faults.error()));
        }
        Faults.emplace(std::move(*faults));
        Links.setMissTarget(reinterpret_cast<std::uintptr_t>(Stubs->missAddress()));
        BlockTranslator.emplace(Decoder, Runtime, *Image, Bindings, Watches, InstructionHooks, Rules, Diagnostics, Stubs->exitAddress(), Stubs->hookAddress(), Stubs->callAddress(), guest::Arena::IsBased());
        if (Cache.describing())
        {
            describeCode();
        }
        if (Dumping)
        {
            BlockTranslator->dumpTo(Dump);
        }
        if (magnum::mode() == magnum::Mode::InBackground)
        {
            Optimizer.emplace(*BlockTranslator, Cache, Links, Watches, Diagnostics, StopRequested);
        }
        const ExecutionEnvironment& made = Environment.emplace(ExecutionEnvironment{
            .BlockTranslator = *BlockTranslator,
            .Cache = Cache,
            .Links = Links,
            .Stubs = *Stubs,
            .Bindings = Bindings,
            .Watches = Watches,
            .InstructionHooks = InstructionHooks,
            .Diagnostics = Diagnostics,
            .StopRequested = StopRequested,
            .Hooks = Activity,
            .Optimizer = Optimizer ? &*Optimizer : nullptr,
            .TimeStampEpoch = std::chrono::steady_clock::now(),
        });
        ReadyEnvironment.store(&made, std::memory_order_release);
        return &made;
    }

    void Recompiler::State::describeCode()
    {
        BlockTranslator->recordSpans();
        for (const ExecutionStubTable::Part& part : Stubs->parts())
        {
            if (part.Size != 0)
            {
                Cache.describe(part.Name, part.Start, part.Size);
            }
        }
    }

    Result<void> Recompiler::State::setThunks(std::uint32_t ordinal, guest::Address value)
    {
        if (!Image)
        {
            return fail(ErrorCode::NotLoaded, "no image is loaded");
        }
        bool found = false;
        for (const xbe::KernelImport& import : Image->GetFile().GetKernelImports())
        {
            if (import.Ordinal == ordinal)
            {
                std::atomic_ref(*guest::ToPointer<std::uint32_t>(import.Slot)).store(value);
                guest::WriteMarks::Note(import.Slot, sizeof(std::uint32_t));
                found = true;
            }
        }
        if (!found)
        {
            return fail(ErrorCode::NotFound, std::format("the image does not import kernel ordinal {}", ordinal));
        }
        return {};
    }

    std::string_view version() noexcept
    {
        return BJIT_VERSION;
    }

    Recompiler::Recompiler() :
        m_State(std::make_unique<State>())
    {
        if (!ZYAN_SUCCESS(ZydisDecoderInit(&m_State->Decoder, ZYDIS_MACHINE_MODE_LEGACY_32, ZYDIS_STACK_WIDTH_32)))
        {
            throw std::runtime_error("failed to initialize the i386 decoder");
        }
        ZydisFormatterInit(&m_State->Formatter, ZYDIS_FORMATTER_STYLE_INTEL);
    }

    Recompiler::~Recompiler() = default;
    Recompiler::Recompiler(Recompiler&&) noexcept = default;
    Recompiler& Recompiler::operator=(Recompiler&&) noexcept = default;

    Result<void> Recompiler::loadXBE(const std::filesystem::path& path)
    {
        if (m_State->Image)
        {
            return fail(ErrorCode::AlreadyLoaded, "an image is already loaded");
        }
        auto image = xbe::File::Open(path);
        if (!image)
        {
            return std::unexpected(std::move(image.error()));
        }
        return loadXBE(std::move(*image));
    }

    Result<void> Recompiler::loadXBE(xbe::File image)
    {
        if (m_State->Image)
        {
            return fail(ErrorCode::AlreadyLoaded, "an image is already loaded");
        }
        // Identity addressing where the image's range is free, based otherwise.
        if (auto decided = guest::Arena::Decide(image.GetBaseAddress(), image.GetImageSize()); !decided)
        {
            return decided;
        }
        auto placed = xbe::Image::Map(std::move(image));
        if (!placed)
        {
            return std::unexpected(std::move(placed.error()));
        }
        m_State->Image.emplace(std::move(*placed));
        return {};
    }

    Result<StopInfo> Recompiler::run()
    {
        State& state = *m_State;
        auto environment = state.environment();
        if (!environment)
        {
            return std::unexpected(std::move(environment.error()));
        }
        const xbe::File& image = state.Image->GetFile();
        state.MainThread.reset();
        auto thread = StandaloneThread::create(image.GetEntryPoint(), image.GetStackCommit(), image.GetBaseAddress() + image.GetImageSize());
        if (!thread)
        {
            return std::unexpected(std::move(thread.error()));
        }
        state.MainThread.emplace(std::move(*thread));
        if (auto started = state.Threads.start(state.MainThread->start(), **environment); !started)
        {
            return std::unexpected(std::move(started.error()));
        }
        return state.Threads.wait();
    }

    void Recompiler::bindFunction(guest::Address address, HostFunction function, CallingConvention convention, std::uint32_t argumentCount)
    {
        State& state = *m_State;
        state.Bindings.bind(address, HostBinding{ .Function = std::move(function), .Convention = convention, .ArgumentCount = argumentCount });
        // Translated code that reaches the address must now come to the dispatcher.
        const std::vector<const TranslatedBlock*> removed = state.Cache.invalidate(address, address + 1);
        state.Links.forget(removed);
        if (!removed.empty())
        {
            state.Diagnostics.print(LogCategory::Invalidation, "dropped {} at 0x{:08X}: host function bound", removed.size(), address);
        }
    }

    Result<void> Recompiler::unbindFunction(guest::Address address)
    {
        State& state = *m_State;
        if (!state.Bindings.unbind(address))
        {
            return fail(ErrorCode::NotFound, std::format("nothing is bound at {:#x}", address));
        }
        // The address's translation calls what was bound there.
        const std::vector<const TranslatedBlock*> removed = state.Cache.invalidate(address, address + 1);
        state.Links.forget(removed);
        return {};
    }

    Result<void> Recompiler::bindKernelExport(std::uint32_t ordinal, HostFunction function, CallingConvention convention, std::uint32_t argumentCount)
    {
        if (auto valid = checkOrdinal(ordinal); !valid)
        {
            return valid;
        }
        // Undo a data binding, so that the thunks lead to the function again.
        if (m_State->Image)
        {
            static_cast<void>(m_State->setThunks(ordinal, s_KernelThunkBase | ordinal));
        }
        bindFunction(s_KernelThunkBase | ordinal, std::move(function), convention, argumentCount);
        return {};
    }

    Result<void> Recompiler::unbindKernelExport(std::uint32_t ordinal)
    {
        if (auto valid = checkOrdinal(ordinal); !valid)
        {
            return valid;
        }
        return unbindFunction(s_KernelThunkBase | ordinal);
    }

    Result<void> Recompiler::bindKernelData(std::uint32_t ordinal, guest::Address address)
    {
        if (auto valid = checkOrdinal(ordinal); !valid)
        {
            return valid;
        }
        return m_State->setThunks(ordinal, address);
    }

    Result<void> Recompiler::setExecutionCallbacks(ExecutionCallbacks callbacks)
    {
        return m_State->Threads.setCallbacks(std::move(callbacks));
    }

    Result<ThreadID> Recompiler::startThread(const ThreadStart& start)
    {
        auto environment = m_State->environment();
        if (!environment)
        {
            return std::unexpected(std::move(environment.error()));
        }
        return m_State->Threads.start(start, **environment);
    }

    Result<StopInfo> Recompiler::waitForStop()
    {
        return m_State->Threads.wait();
    }

    void Recompiler::requestStop()
    {
        m_State->Threads.requestStop();
    }

    bool Recompiler::stopRequested() const noexcept
    {
        return m_State->StopRequested.load();
    }

    ThreadID Recompiler::currentThread() noexcept
    {
        return ThreadTable::current();
    }

    GuestCallResult Recompiler::call(guest::Address function, std::span<const std::uint32_t> stack, std::span<const RegisterValue> registers)
    {
        if (Dispatcher* const active = Dispatcher::active())
        {
            return active->call(function, stack, registers);
        }
        State& state = *m_State;
        auto environment = state.environment();
        if (!environment)
        {
            return { GuestCallStatus::Stopped, 0, 0 };
        }
        const xbe::File& image = state.Image->GetFile();
        return state.Threads.callAttached(**environment, image.GetBaseAddress() + image.GetImageSize(), function, stack, registers);
    }

    Result<guest::Address> Recompiler::reserveGuestMemory(guest::Address low, guest::Address high, std::uint32_t size)
    {
        return m_State->Memory.Reserve(low, high, size);
    }

    Result<guest::Address> Recompiler::reserveGuestMemoryAt(guest::Address base, std::uint32_t size)
    {
        return m_State->Memory.ReserveAt(base, size);
    }

    Result<guest::Address> Recompiler::reserveMirroredGuestMemoryAt(guest::Address base, guest::Address mirror, std::uint32_t size)
    {
        return m_State->Memory.ReserveMirroredAt(base, mirror, size);
    }

    Result<void> Recompiler::commitGuestMemory(guest::Address address, std::uint32_t size)
    {
        return m_State->Memory.Commit(address, size);
    }

    Result<void> Recompiler::decommitGuestMemory(guest::Address address, std::uint32_t size)
    {
        return m_State->Memory.Decommit(address, size);
    }

    Result<void> Recompiler::releaseGuestMemory(guest::Address base)
    {
        return m_State->Memory.Release(base);
    }

    Result<void> Recompiler::trackGuestWrites(guest::Address address, std::uint32_t size)
    {
        return m_State->Memory.TrackWrites(address, size);
    }

    Result<void> Recompiler::takeGuestWrites(guest::Address address, std::uint32_t size, std::vector<guest::AddressRange>& written)
    {
        return m_State->Memory.TakeWrites(address, size, written);
    }

    void Recompiler::watchInstruction(guest::Address address, TranslationListener listener)
    {
        State& state = *m_State;
        state.Watches.watch(address, std::move(listener));
        // Translations made before have no patch point.
        const std::vector<const TranslatedBlock*> removed = state.Cache.invalidate(address, address + 1);
        state.Links.forget(removed);
        if (!removed.empty())
        {
            state.Diagnostics.print(LogCategory::Invalidation, "dropped {} at 0x{:08X}: instruction watched", removed.size(), address);
        }
    }

    std::vector<void*> Recompiler::patchPointsOf(guest::Address address) const
    {
        return m_State->Cache.patchPointsOf(address);
    }

    HookManager& Recompiler::hookManager() noexcept
    {
        return m_State->Hooks;
    }

    const HookManager& Recompiler::hookManager() const noexcept
    {
        return m_State->Hooks;
    }

    TranslationRuleID Recompiler::addTranslationRule(std::shared_ptr<const TranslationRule> rule)
    {
        State& state = *m_State;
        const std::string name(rule->name());
        const TranslationRuleID id = state.Rules.add(std::move(rule));
        const std::vector<const TranslatedBlock*> removed = state.Cache.invalidate(0, 0xFFFFFFFFu);
        state.Links.forget(removed);
        state.Diagnostics.print(LogCategory::Invalidation, "dropped {}: rule {} added", removed.size(), name);
        return id;
    }

    Result<void> Recompiler::removeTranslationRule(TranslationRuleID id)
    {
        State& state = *m_State;
        if (!state.Rules.remove(id))
        {
            return fail(ErrorCode::NotFound, std::format("no translation rule {}", std::uint64_t(id)));
        }
        const std::vector<const TranslatedBlock*> removed = state.Cache.invalidate(0, 0xFFFFFFFFu);
        state.Links.forget(removed);
        state.Diagnostics.print(LogCategory::Invalidation, "dropped {}: rule {} removed", removed.size(), std::uint64_t(id));
        return {};
    }

    void Recompiler::retranslate(guest::Address address, std::uint32_t size)
    {
        State& state = *m_State;
        const guest::Address end = size > 0xFFFFFFFFu - address ? 0xFFFFFFFFu : address + size;
        const std::vector<const TranslatedBlock*> removed = state.Cache.invalidate(address, end);
        state.Links.forget(removed);
        if (!removed.empty())
        {
            state.Diagnostics.print(LogCategory::Invalidation, "dropped {} at 0x{:08X}-0x{:08X}: retranslation requested", removed.size(), address, end);
        }
    }

    Result<void> Recompiler::writeCode(guest::Address address, std::span<const std::uint8_t> bytes)
    {
        State& state = *m_State;
        if (!state.Image)
        {
            return fail(ErrorCode::NotLoaded, "no image is loaded");
        }
        if (bytes.empty())
        {
            return {};
        }
        if (state.Image->GetReadableBytes(address) < bytes.size())
        {
            return fail(ErrorCode::InvalidArgument, std::format("{:#x} to {:#x} is not all loaded guest code", address, address + bytes.size()));
        }
        std::memcpy(guest::ToPointer<void>(address), bytes.data(), bytes.size());
        guest::WriteMarks::Note(address, static_cast<std::uint32_t>(bytes.size()));
        retranslate(address, static_cast<std::uint32_t>(bytes.size()));
        return {};
    }

    std::optional<guest::Address> Recompiler::guestAddressAt(const void* host) const noexcept
    {
        return m_State->Cache.guestAddressAt(reinterpret_cast<std::uintptr_t>(host));
    }

    std::optional<Translation> Recompiler::translationAt(guest::Address entry) const
    {
        const TranslatedBlock* block = m_State->Cache.find(entry);
        if (!block)
        {
            return std::nullopt;
        }
        return Translation{
            .Entry = block->Entry,
            .Code = reinterpret_cast<const void*>(block->HostStart),
            .Size = block->HostSize,
            .Instructions = static_cast<std::uint32_t>(block->Instructions.size()),
        };
    }

    std::optional<DisassembledInstruction> Recompiler::disassemble(guest::Address address) const
    {
        const State& state = *m_State;
        const std::size_t readable = state.Image ? state.Image->GetReadableBytes(address) : 0;
        ZydisDecodedInstruction instruction;
        ZydisDecodedOperand operands[ZYDIS_MAX_OPERAND_COUNT];
        if (readable == 0 || !ZYAN_SUCCESS(ZydisDecoderDecodeFull(&state.Decoder, guest::ToPointer<const void>(address), std::min<std::size_t>(readable, ZYDIS_MAX_INSTRUCTION_LENGTH), &instruction, operands)))
        {
            return std::nullopt;
        }
        char text[256];
        if (!ZYAN_SUCCESS(ZydisFormatterFormatInstruction(&state.Formatter, &instruction, operands, instruction.operand_count_visible, text, sizeof(text), address, nullptr)))
        {
            return std::nullopt;
        }
        return DisassembledInstruction{ .Address = address, .Length = instruction.length, .Text = text };
    }

    void Recompiler::setLog(LogSink sink, LogCategories categories)
    {
        m_State->Diagnostics.set(std::move(sink), categories);
    }

    Result<void> Recompiler::setCodeMap(const std::filesystem::path& path)
    {
        State& state = *m_State;
        std::scoped_lock lock(state.EnvironmentMutex);
        if (!state.Cache.describeTo(path))
        {
            return fail(ErrorCode::FileNotWritable, std::format("cannot write {}", path.string()));
        }
        if (state.Environment)
        {
            state.describeCode();
        }
        return {};
    }

    Result<void> Recompiler::setTranslationDump(const std::filesystem::path& folder)
    {
        State& state = *m_State;
        std::scoped_lock lock(state.EnvironmentMutex);
        if (state.Dumping || !state.Dump.open(folder))
        {
            return fail(ErrorCode::FileNotWritable, std::format("cannot dump translations to {}", folder.string()));
        }
        state.Dumping = true;
        if (state.BlockTranslator)
        {
            state.BlockTranslator->dumpTo(state.Dump);
        }
        return {};
    }

    Result<void> Recompiler::loadSection(std::size_t index)
    {
        State& state = *m_State;
        if (!state.Image)
        {
            return fail(ErrorCode::NotLoaded, "no image is loaded");
        }
        if (index >= state.Image->GetFile().GetSections().size())
        {
            return fail(ErrorCode::InvalidArgument, std::format("the image has no section {}", index));
        }
        std::scoped_lock lock(state.SectionMutex);
        return state.Image->LoadSection(index);
    }

    Result<void> Recompiler::unloadSection(std::size_t index)
    {
        State& state = *m_State;
        if (!state.Image)
        {
            return fail(ErrorCode::NotLoaded, "no image is loaded");
        }
        if (index >= state.Image->GetFile().GetSections().size())
        {
            return fail(ErrorCode::InvalidArgument, std::format("the image has no section {}", index));
        }
        std::scoped_lock lock(state.SectionMutex);
        if (state.Image->IsSectionLoaded(index))
        {
            const xbe::Section& section = state.Image->GetFile().GetSections()[index];
            state.Image->UnloadSection(index);
            const std::vector<const TranslatedBlock*> removed = state.Cache.invalidate(section.VirtualAddress, section.VirtualAddress + section.VirtualSize);
            state.Links.forget(removed);
            if (!removed.empty())
            {
                state.Diagnostics.print(LogCategory::Invalidation, "dropped {} in section {}: unloaded", removed.size(), section.Name);
            }
        }
        return {};
    }

    bool Recompiler::isSectionLoaded(std::size_t index) const noexcept
    {
        const State& state = *m_State;
        return state.Image && index < state.Image->GetFile().GetSections().size() && state.Image->IsSectionLoaded(index);
    }

    const xbe::File* Recompiler::image() const noexcept
    {
        return m_State->Image ? &m_State->Image->GetFile() : nullptr;
    }
}
