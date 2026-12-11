#include <bjit/Recompiler.hpp>

#include "bil/Flags.hpp"
#include "execute/BindingTable.hpp"
#include "execute/Dispatcher.hpp"
#include "execute/ExecutionStubTable.hpp"
#include "execute/FaultHandler.hpp"
#include "execute/StandaloneThread.hpp"
#include "execute/ThreadTable.hpp"
#include "hook/HookParts.hpp"
#include "magnum/Optimizer.hpp"
#include "memory/GuestArena.hpp"
#include "memory/GuestMemory.hpp"
#include "support/Log.hpp"
#include "translate/BlockLinker.hpp"
#include "translate/BlockSurvey.hpp"
#include "translate/CodeCache.hpp"
#include "translate/InstructionHookTable.hpp"
#include "translate/RuleTable.hpp"
#include "translate/TranslationDump.hpp"
#include "translate/Translator.hpp"
#include "translate/WatchTable.hpp"
#include "xbe/ImageMapping.hpp"

#include <bjit/Magnum.hpp>

#include <Zydis/Zydis.h>
#include <asmjit/core.h>

#include <array>
#include <atomic>
#include <bit>
#include <cstddef>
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
        constexpr std::uint64_t s_CodeReach = GuestArena::CodeReach;

        // Translated code is the host's, so it may live anywhere except where the guest
        // expects its own memory: everything below 4 GB is the guest's. Within that constraint
        // it is placed around bJIT's helpers, in a range shorter than a direct branch reaches
        // (rel32's 2 GB on amd64, B's 128 MB on aarch64), so that blocks reach each other and the
        // execution stubs with direct branches. In a process that loads bJIT below 4 GB the
        // range is kept above it, and calls to the helpers go through absolute addresses.
        //
        // On amd64 the range is strict: BlockLinker links blocks only with rel32 jumps. On
        // aarch64 it is only preferred, since 128 MB around bJIT may be taken, as it is in an
        // Android app's process: code goes elsewhere once it is, where the system places
        // mappings, above the guest's 4 GB. Blocks reach the stubs through the context, and
        // BlockLinker links blocks out of a B's reach through the jump's far form.
#if defined(__aarch64__) || defined(_M_ARM64)
        static_assert(s_CodeReach < 0x8000000);
#else
        static_assert(s_CodeReach < 0x80000000);
#endif

        asmjit::JitAllocator::CreateParams codeAllocatorParams() noexcept
        {
            const auto anchor = reinterpret_cast<std::uintptr_t>(&codeAllocatorParams);
            const std::uint64_t half = s_CodeReach / 2;
            const std::uint64_t start = anchor > s_GuestSpaceEnd + half ? anchor - half : s_GuestSpaceEnd;
            const std::uint64_t end = start + s_CodeReach;

            asmjit::JitAllocator::CreateParams params;
#if !defined(__aarch64__) && !defined(_M_ARM64)
            params.options = asmjit::JitAllocatorOptions::kStrictAddressRange;
#endif
            params.address_range = { static_cast<std::uintptr_t>(start), static_cast<std::uintptr_t>(end) };
            return params;
        }

        // Kernel ordinals the dispatcher recognizes in unbound thunk values.
        constexpr std::uint32_t s_KernelOrdinalCount = 0x200;
        constexpr Address s_KernelThunkBase = 0x80000000;

        Result<void> checkOrdinal(std::uint32_t ordinal)
        {
            if (ordinal == 0 || ordinal >= s_KernelOrdinalCount)
            {
                return fail(ErrorCode::InvalidArgument, std::format("kernel ordinal {} is out of range", ordinal));
            }
            return {};
        }

        std::atomic<ExecutionMode> s_ExecutionMode = ExecutionMode::Translated;
        std::atomic<CoherenceReference> s_CoherenceReference = CoherenceReference::None;
        std::mutex s_CoherenceCaptureMutex;
        std::filesystem::path s_CoherenceCapture;
        std::atomic<BlockComparison> s_BlockComparison = BlockComparison::None;
        std::atomic<LoweringOptimizations> s_LoweringOptimizations = DefaultLoweringOptimizations;
        std::atomic<LoweringExpansion> s_LoweringExpansion = LoweringExpansion::Legal;
        std::atomic<LoweringCheck> s_LoweringCheck = LoweringCheck::Result;

        // In the order of LoweringOptimization's bits.
        constexpr std::array<std::string_view, 30> LoweringOptimizationNameTable = { "forms", "flags", "demand", "schedule", "homes", "registers", "transitions", "writes", "targets", "kept", "immediates", "fused", "stack", "resident", "inplace", "status", "calls", "found", "addresses", "marks", "indexed", "absolute", "frames", "popped", "transcendentals", "landings", "borrowed", "exitflags", "remade", "narrowed" };
    }

    std::string_view loweringOptimizationName(LoweringOptimization optimization) noexcept
    {
        const auto bit = static_cast<std::size_t>(std::countr_zero(static_cast<LoweringOptimizations>(optimization)));
        return bit < LoweringOptimizationNameTable.size() ? LoweringOptimizationNameTable[bit] : std::string_view();
    }

    LoweringOptimizations loweringOptimizationNamed(std::string_view name) noexcept
    {
        for (std::size_t bit = 0; bit < LoweringOptimizationNameTable.size(); bit++)
        {
            if (LoweringOptimizationNameTable[bit] == name)
            {
                return LoweringOptimizations{ 1 } << bit;
            }
        }
        return 0;
    }

    void setLoweringOptimizations(LoweringOptimizations optimizations) noexcept
    {
        s_LoweringOptimizations.store(optimizations & AllLoweringOptimizations, std::memory_order_relaxed);
    }

    LoweringOptimizations loweringOptimizations() noexcept
    {
        return s_LoweringOptimizations.load(std::memory_order_relaxed);
    }

    void setLoweringExpansion(LoweringExpansion expansion) noexcept
    {
        s_LoweringExpansion.store(expansion, std::memory_order_relaxed);
        // Expansions leave the flags a definition does not define clear, and on amd64 the
        // instructions they replace leave them otherwise: the interpreter's, which
        // coherence compares with, leave them as the expansions do.
        bil::setUnspecifiedFlags(expansion == LoweringExpansion::All ? bil::UnspecifiedFlags::Clear : bil::UnspecifiedFlags::Host);
    }

    LoweringExpansion loweringExpansion() noexcept
    {
        return s_LoweringExpansion.load(std::memory_order_relaxed);
    }

    void setLoweringCheck(LoweringCheck check) noexcept
    {
        s_LoweringCheck.store(check, std::memory_order_relaxed);
    }

    LoweringCheck loweringCheck() noexcept
    {
        return s_LoweringCheck.load(std::memory_order_relaxed);
    }

    void setExecutionMode(ExecutionMode mode) noexcept
    {
        s_ExecutionMode.store(mode, std::memory_order_relaxed);
    }

    ExecutionMode executionMode() noexcept
    {
        return s_ExecutionMode.load(std::memory_order_relaxed);
    }

    void setCoherenceReference(CoherenceReference reference) noexcept
    {
        s_CoherenceReference.store(reference, std::memory_order_relaxed);
    }

    CoherenceReference coherenceReference() noexcept
    {
        return s_CoherenceReference.load(std::memory_order_relaxed);
    }

    void setCoherenceCapture(std::filesystem::path folder)
    {
        const std::scoped_lock lock(s_CoherenceCaptureMutex);
        s_CoherenceCapture = std::move(folder);
    }

    std::filesystem::path coherenceCapture()
    {
        const std::scoped_lock lock(s_CoherenceCaptureMutex);
        return s_CoherenceCapture;
    }

    void setBlockComparison(BlockComparison comparison) noexcept
    {
        s_BlockComparison.store(comparison, std::memory_order_relaxed);
    }

    BlockComparison blockComparison() noexcept
    {
        return s_BlockComparison.load(std::memory_order_relaxed);
    }

    // Members are destroyed in reverse order: the threads first, then what they run with.
    struct Recompiler::State
    {
        ZydisDecoder Decoder{};
        asmjit::JitAllocator::CreateParams AllocatorParams = codeAllocatorParams();
        asmjit::JitRuntime Runtime{ &AllocatorParams };
        // Declared before the mapping, which refers to it.
        std::optional<XBEImage> Image;
        std::optional<ImageMapping> Mapping;
        // Serializes section loads and unloads.
        std::mutex SectionMutex;
        GuestMemory Memory;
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
        Result<void> setThunks(std::uint32_t ordinal, Address value);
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
        const ExecutionMode mode = executionMode();
        if (mode == ExecutionMode::Lowered && !Translator::lowers())
        {
            return fail(ErrorCode::Unsupported, "ExecutionMode::Lowered has no lowering for this host");
        }
        // Lowered code has the guest's status flags in the host's at its edges, and its x87
        // stack in the host's where the lowering keeps it there.
        const LoweringOptimizations optimizations = loweringOptimizations();
        const bool resident = mode == ExecutionMode::Lowered && (optimizations & static_cast<LoweringOptimizations>(LoweringOptimization::Resident)) != 0;
        auto stubs = ExecutionStubTable::create(Runtime, GuestSpace::base(), &Dispatcher::runHooks, &Dispatcher::callHost, mode == ExecutionMode::Lowered ? EdgeFlags::Status : EdgeFlags::Host, resident ? EdgeStack::Carried : EdgeStack::Kept);
        if (!stubs)
        {
            return std::unexpected(std::move(stubs.error()));
        }
        Stubs.emplace(*stubs);
        auto faults = FaultHandler::install(Cache, Stubs->exitAddress(), Stubs->exitStatusAddress());
        if (!faults)
        {
            return std::unexpected(std::move(faults.error()));
        }
        Faults.emplace(std::move(*faults));
        Links.setMissTarget(reinterpret_cast<std::uintptr_t>(Stubs->missAddress()));
        BlockTranslator.emplace(Decoder, Runtime, *Mapping, Bindings, Watches, InstructionHooks, Rules, Diagnostics, Stubs->exitAddress(), Stubs->exitStatusAddress(), Stubs->hookAddress(), Stubs->callAddress(), Stubs->leaveAddress(), Stubs->storeStackAddress(), Stubs->loadStackAddress(), GuestArena::based(), optimizations, loweringExpansion(), loweringCheck());
        if (Cache.describing())
        {
            describeCode();
        }
        if (Dumping)
        {
            BlockTranslator->dumpTo(Dump);
        }
        if (Translator::optimizes() && magnum::mode() == magnum::Mode::InBackground && mode == ExecutionMode::Translated)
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
            .Mode = mode,
            .Coherence = mode == ExecutionMode::Lowered ? coherenceReference() : CoherenceReference::None,
            .CoherenceCapture = mode == ExecutionMode::Lowered ? coherenceCapture() : std::filesystem::path(),
            .Comparison = mode == ExecutionMode::Lowered ? blockComparison() : BlockComparison::None,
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

    Result<void> Recompiler::State::setThunks(std::uint32_t ordinal, Address value)
    {
        if (!Image)
        {
            return fail(ErrorCode::NotLoaded, "no image is loaded");
        }
        bool found = false;
        for (const XBEKernelImport& import : Image->kernelImports())
        {
            if (import.Ordinal == ordinal)
            {
                std::atomic_ref(*toPointer<std::uint32_t>(import.Slot)).store(value);
                GuestWrites::note(import.Slot, sizeof(std::uint32_t));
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
        auto image = XBEImage::open(path);
        if (!image)
        {
            return std::unexpected(std::move(image.error()));
        }
        return loadXBE(std::move(*image));
    }

    Result<void> Recompiler::loadXBE(XBEImage image)
    {
        if (m_State->Image)
        {
            return fail(ErrorCode::AlreadyLoaded, "an image is already loaded");
        }
        // Identity addressing where the image's range is free, based otherwise.
        if (auto decided = GuestArena::decide(image.baseAddress(), image.imageSize()); !decided)
        {
            return decided;
        }
        const XBEImage& loaded = m_State->Image.emplace(std::move(image));
        auto mapping = ImageMapping::map(loaded);
        if (!mapping)
        {
            m_State->Image.reset();
            return std::unexpected(std::move(mapping.error()));
        }
        m_State->Mapping.emplace(std::move(*mapping));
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
        const XBEImage& image = *state.Image;
        state.MainThread.reset();
        auto thread = StandaloneThread::create(image.entryPoint(), image.stackCommit(), image.baseAddress() + image.imageSize());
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

    void Recompiler::bindFunction(Address address, HostFunction function, CallingConvention convention, std::uint32_t argumentCount, HostTraits traits)
    {
        State& state = *m_State;
        state.Bindings.bind(address, HostBinding{ .Function = std::move(function), .Convention = convention, .ArgumentCount = argumentCount, .Traits = traits });
        // Translated code that reaches the address must now come to the dispatcher.
        const std::vector<const TranslatedBlock*> removed = state.Cache.invalidate(address, address + 1);
        state.Links.forget(removed);
        if (!removed.empty())
        {
            state.Diagnostics.print(LogCategory::Invalidation, "dropped {} at 0x{:08X}: host function bound", removed.size(), address);
        }
    }

    Result<void> Recompiler::unbindFunction(Address address)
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

    Result<void> Recompiler::bindKernelExport(std::uint32_t ordinal, HostFunction function, CallingConvention convention, std::uint32_t argumentCount, HostTraits traits)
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
        bindFunction(s_KernelThunkBase | ordinal, std::move(function), convention, argumentCount, traits);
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

    Result<void> Recompiler::bindKernelData(std::uint32_t ordinal, Address address)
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

    GuestCallResult Recompiler::call(Address function, std::span<const std::uint32_t> stack, std::span<const RegisterValue> registers)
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
        const XBEImage& image = *state.Image;
        return state.Threads.callAttached(**environment, image.baseAddress() + image.imageSize(), function, stack, registers);
    }

    Result<Address> Recompiler::reserveGuestMemory(Address low, Address high, std::uint32_t size)
    {
        return m_State->Memory.reserve(low, high, size);
    }

    Result<Address> Recompiler::reserveGuestMemoryAt(Address base, std::uint32_t size)
    {
        return m_State->Memory.reserveAt(base, size);
    }

    Result<Address> Recompiler::reserveMirroredGuestMemoryAt(Address base, Address mirror, std::uint32_t size)
    {
        return m_State->Memory.reserveMirroredAt(base, mirror, size);
    }

    Result<void> Recompiler::commitGuestMemory(Address address, std::uint32_t size)
    {
        return m_State->Memory.commit(address, size);
    }

    Result<void> Recompiler::decommitGuestMemory(Address address, std::uint32_t size)
    {
        return m_State->Memory.decommit(address, size);
    }

    Result<void> Recompiler::releaseGuestMemory(Address base)
    {
        return m_State->Memory.release(base);
    }

    Result<void> Recompiler::trackGuestWrites(Address address, std::uint32_t size)
    {
        return m_State->Memory.trackWrites(address, size);
    }

    Result<void> Recompiler::takeGuestWrites(Address address, std::uint32_t size, std::vector<AddressRange>& written)
    {
        return m_State->Memory.takeWrites(address, size, written);
    }

    void Recompiler::watchInstruction(Address address, TranslationListener listener)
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

    std::vector<void*> Recompiler::patchPointsOf(Address address) const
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

    void Recompiler::retranslate(Address address, std::uint32_t size)
    {
        State& state = *m_State;
        const Address end = size > 0xFFFFFFFFu - address ? 0xFFFFFFFFu : address + size;
        const std::vector<const TranslatedBlock*> removed = state.Cache.invalidate(address, end);
        state.Links.forget(removed);
        if (!removed.empty())
        {
            state.Diagnostics.print(LogCategory::Invalidation, "dropped {} at 0x{:08X}-0x{:08X}: retranslation requested", removed.size(), address, end);
        }
    }

    Result<void> Recompiler::writeCode(Address address, std::span<const std::uint8_t> bytes)
    {
        State& state = *m_State;
        if (!state.Mapping)
        {
            return fail(ErrorCode::NotLoaded, "no image is loaded");
        }
        if (bytes.empty())
        {
            return {};
        }
        if (state.Mapping->readableBytes(address) < bytes.size())
        {
            return fail(ErrorCode::InvalidArgument, std::format("{:#x} to {:#x} is not all loaded guest code", address, address + bytes.size()));
        }
        std::memcpy(toPointer<void>(address), bytes.data(), bytes.size());
        GuestWrites::note(address, static_cast<std::uint32_t>(bytes.size()));
        retranslate(address, static_cast<std::uint32_t>(bytes.size()));
        return {};
    }

    std::optional<Address> Recompiler::guestAddressAt(const void* host) const noexcept
    {
        return m_State->Cache.guestAddressAt(reinterpret_cast<std::uintptr_t>(host));
    }

    std::optional<Translation> Recompiler::translationAt(Address entry) const
    {
        const TranslatedBlock* block = m_State->Cache.find(entry);
        // An interpreted block is no host code.
        if (!block || block->Interpreted)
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

    std::optional<DisassembledInstruction> Recompiler::disassemble(Address address) const
    {
        const State& state = *m_State;
        const std::size_t readable = state.Mapping ? state.Mapping->readableBytes(address) : 0;
        ZydisDecodedInstruction instruction;
        ZydisDecodedOperand operands[ZYDIS_MAX_OPERAND_COUNT];
        if (readable == 0 || !ZYAN_SUCCESS(ZydisDecoderDecodeFull(&state.Decoder, toPointer<const void>(address), std::min<std::size_t>(readable, ZYDIS_MAX_INSTRUCTION_LENGTH), &instruction, operands)))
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

    Result<BlockSurvey> Recompiler::survey(Address entry)
    {
        if (executionMode() != ExecutionMode::Lowered)
        {
            return fail(ErrorCode::Unsupported, "a survey lowers: it needs ExecutionMode::Lowered");
        }
        auto environment = m_State->environment();
        if (!environment)
        {
            return std::unexpected(std::move(environment.error()));
        }
        return surveyBlock((*environment)->BlockTranslator, entry);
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
        if (index >= state.Image->sections().size())
        {
            return fail(ErrorCode::InvalidArgument, std::format("the image has no section {}", index));
        }
        std::scoped_lock lock(state.SectionMutex);
        return state.Mapping->loadSection(index);
    }

    Result<void> Recompiler::unloadSection(std::size_t index)
    {
        State& state = *m_State;
        if (!state.Image)
        {
            return fail(ErrorCode::NotLoaded, "no image is loaded");
        }
        if (index >= state.Image->sections().size())
        {
            return fail(ErrorCode::InvalidArgument, std::format("the image has no section {}", index));
        }
        std::scoped_lock lock(state.SectionMutex);
        if (state.Mapping->isSectionLoaded(index))
        {
            const XBESection& section = state.Image->sections()[index];
            state.Mapping->unloadSection(index);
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
        return state.Image && index < state.Image->sections().size() && state.Mapping->isSectionLoaded(index);
    }

    const XBEImage* Recompiler::image() const noexcept
    {
        return m_State->Image ? &*m_State->Image : nullptr;
    }
}
