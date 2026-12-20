#include <bjit/guest/Machine.hpp>

#include "execute/BindingTable.hpp"
#include "execute/Dispatcher.hpp"
#include "execute/FaultHandler.hpp"
#include "execute/StandaloneThread.hpp"
#include "execute/StubTable.hpp"
#include "execute/ThreadTable.hpp"
#include "execute/TranslationWorkers.hpp"
#include "guest/Arena.hpp"
#include "guest/Memory.hpp"
#include "hook/Parts.hpp"
#include "support/Log.hpp"
#include "translate/BlockLinker.hpp"
#include "translate/CodeCache.hpp"
#include "translate/Dump.hpp"
#include "translate/InstructionHookTable.hpp"
#include "translate/RuleTable.hpp"
#include "translate/Translator.hpp"
#include "translate/WatchTable.hpp"
#include "xbe/Image.hpp"

#include <bjit/Magnum.hpp>

#include <Zydis/Zydis.h>
#include <asmjit/core.h>

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstring>
#include <format>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <thread>

namespace bjit
{
    namespace
    {
        /// Where the guest's 4 GB end: translated code lives above.
        constexpr std::uint64_t GuestSpaceEnd = 0x100000000;
#if !defined(__aarch64__)
        /// How large the range of translated code is: within a direct branch's reach of
        /// bJIT's own code around it.
        constexpr std::uint64_t CodeReach = guest::Arena::CodeReach;

        // The range is strict: BlockLinker links blocks only with rel32 jumps.
        static_assert(CodeReach < 0x80000000);
#endif

        /// Where translated code is placed. It is the host's, so it may live anywhere except
        /// where the guest expects its own memory: everything below 4 GB is the guest's.
        /// On AMD64, it is placed around bJIT's helpers, in a range shorter than a direct
        /// branch reaches (rel32's 2 GB), so that blocks reach each other and the execution
        /// stubs with direct branches. In a process that loads bJIT below 4 GB the range is
        /// kept above it, and calls to the helpers go through absolute addresses.
        ///
        /// @return AsmJit's allocator settings for that range.
        asmjit::JitAllocator::CreateParams GetCodeAllocatorParams() noexcept
        {
#if defined(__aarch64__)
            // Calls and links carry full addresses, so the amd64 rel32 window
            // would only constrain placement on a fragmented Android process.
            // Stay within the address space of a 39-bit AArch64 kernel.
            const std::uint64_t start = GuestSpaceEnd;
            const std::uint64_t end = std::uint64_t{ 1 } << 39;
#else
            const auto anchor = reinterpret_cast<std::uintptr_t>(&GetCodeAllocatorParams);
            const std::uint64_t half = CodeReach / 2;
            const std::uint64_t start = anchor > GuestSpaceEnd + half ? anchor - half : GuestSpaceEnd;
            const std::uint64_t end = start + CodeReach;
#endif

            asmjit::JitAllocator::CreateParams params;
            params.options = asmjit::JitAllocatorOptions::kStrictAddressRange;
            params.address_range = { static_cast<std::uintptr_t>(start), static_cast<std::uintptr_t>(end) };
            return params;
        }

        /// How many kernel ordinals the dispatcher recognizes in unbound thunk values.
        constexpr std::uint32_t KernelOrdinalCount = 0x200;
        /// What an unbound kernel thunk holds, ORed with its ordinal.
        constexpr guest::Address KernelThunkBase = 0x80000000;

        /// Checks that an ordinal is one the dispatcher recognizes.
        ///
        /// @param ordinal The ordinal.
        /// @return Nothing, or InvalidArgument where it is 0 or not below KernelOrdinalCount.
        Result<void> CheckOrdinal(std::uint32_t ordinal)
        {
            if (ordinal == 0 || ordinal >= KernelOrdinalCount)
            {
                return Fail(ErrorCode::InvalidArgument, std::format("kernel ordinal {} is out of range", ordinal));
            }
            return {};
        }
    }

    std::string_view GetVersion() noexcept
    {
        return BJIT_VERSION;
    }
}

namespace bjit::guest
{
    /// Everything a Machine owns. Members are destroyed in reverse order: the threads
    /// first, then what they run with.
    struct Machine::State
    {
        ZydisDecoder Decoder{}; ///< Decodes the guest's i386 code.
        /// Where AsmJit places translated code; see GetCodeAllocatorParams.
        asmjit::JitAllocator::CreateParams AllocatorParams = GetCodeAllocatorParams();
        asmjit::JitRuntime Runtime{ &AllocatorParams };   ///< Holds translated code.
        std::optional<xbe::Image> Image;                  ///< The executable, once loaded.
        std::recursive_mutex SectionMutex;                ///< Serializes access to image and standalone thread mappings.
        guest::Memory Memory;                             ///< The memory the kernel allocates.
        execute::BindingTable Bindings;                   ///< Host functions bound at guest addresses.
        translate::WatchTable Watches;                    ///< Watched instructions.
        translate::InstructionHookTable InstructionHooks; ///< Hooks on single instructions.
        translate::RuleTable Rules;                       ///< Translation rules.
        Log Diagnostics;                                  ///< The log.
        std::optional<execute::StubTable> Stubs;          ///< The host code between bJIT and translated code.
        translate::CodeCache Cache;                       ///< Translated blocks.
        std::atomic<bool> StopRequested = false;          ///< See IsStopRequested.
        /// Links blocks' exits to the blocks they reach.
        translate::BlockLinker Links{ Runtime.allocator(), Cache, StopRequested };
        hook::Activity Activity; ///< Which threads are inside hooks.
        /// What the hook manager changes.
        hook::Manager::Parts HookParts{ .Bindings = Bindings, .InstructionHooks = InstructionHooks, .Cache = Cache, .Links = Links, .Diagnostics = Diagnostics, .Activity = Activity };
        hook::Manager Hooks{ HookParts };                     ///< See GetHookManager.
        ZydisFormatter Formatter{};                           ///< Formats instructions for Disassemble.
        translate::Dump Dump;                                 ///< Outlives the translator, which tells it of blocks.
        bool Dumping = false;                                 ///< Whether SetTranslationDump was called.
        std::optional<translate::Translator> BlockTranslator; ///< Translates blocks.
        std::optional<execute::FaultHandler> Faults;          ///< Turns faults in translated code into stops.
        std::optional<execute::Environment> Environment;      ///< What guest threads run with.
        std::unique_ptr<Debugger> Debug;                      ///< Owns instruction stops when requested before execution.
        /// How many translation workers to start; see SetTranslationWorkers.
        std::uint32_t WorkerCount = std::min(DefaultTranslationWorkers, std::max(std::thread::hardware_concurrency(), 1u) - 1);
        /// Translate ahead of the guest; stopped before what they translate with is gone.
        std::optional<execute::TranslationWorkers> Workers;
        std::mutex EnvironmentMutex; ///< Guards making Environment.
        /// Environment, once made.
        std::atomic<const execute::Environment*> ReadyEnvironment = nullptr;
        /// The thread Run starts; kept after it stops, so that its memory stays
        /// inspectable.
        std::optional<execute::StandaloneThread> MainThread;
        /// The guest's threads.
        execute::ThreadTable Threads{ StopRequested, [this]
        {
            if (Debug)
            {
                Debug->Wake();
            }
            Links.UnlinkAll();
        } };

        /// Creates what guest threads run with, once an executable is loaded. Host threads
        /// that call guest code may be the first to need it.
        ///
        /// @return What they run with, or NotLoaded where no executable is.
        Result<const execute::Environment*> GetEnvironment();

        /// Describes the stubs in the code map, and has translations record their spans for
        /// it. Holds EnvironmentMutex, with the environment made.
        void DescribeCode();

        /// Sets every kernel thunk table entry that imports an ordinal.
        ///
        /// @param ordinal The ordinal.
        /// @param value What the entries hold from now on.
        /// @return Nothing, NotLoaded where no executable is, or NotFound where it does not
        ///         import the ordinal.
        Result<void> SetThunks(std::uint32_t ordinal, guest::Address value);
    };

    Result<const execute::Environment*> Machine::State::GetEnvironment()
    {
        // Host threads that call guest code may be the first to need it.
        if (const execute::Environment* ready = ReadyEnvironment.load(std::memory_order_acquire))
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
            return Fail(ErrorCode::NotLoaded, "no image is loaded");
        }
        auto stubs = execute::StubTable::Create(Runtime, guest::GetBase(), &execute::Dispatcher::RunHooks, &execute::Dispatcher::CallHost);
        if (!stubs)
        {
            return std::unexpected(std::move(stubs.error()));
        }
        Stubs.emplace(*stubs);
        auto faults = execute::FaultHandler::Install(Cache, Stubs->GetExitAddress());
        if (!faults)
        {
            return std::unexpected(std::move(faults.error()));
        }
        Faults.emplace(std::move(*faults));
        Links.SetMissTarget(reinterpret_cast<std::uintptr_t>(Stubs->GetMissAddress()));
        BlockTranslator.emplace(Decoder, Runtime, *Image, Bindings, Watches, InstructionHooks, Rules, Diagnostics, Stubs->GetExitAddress(), Stubs->GetHookAddress(), Stubs->GetCallAddresses(), guest::Arena::IsBased());
        if (Cache.IsDescribing())
        {
            DescribeCode();
        }
        if (Dumping)
        {
            BlockTranslator->DumpTo(Dump);
        }
        const execute::Environment& made = Environment.emplace(execute::Environment{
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
            .Workers = nullptr,
            .TimeStampEpoch = std::chrono::steady_clock::now(),
            .Debug = Debug.get(),
        });
        if (WorkerCount != 0)
        {
            Environment->Workers = &Workers.emplace(made, WorkerCount);
        }
        ReadyEnvironment.store(&made, std::memory_order_release);
        return &made;
    }

    void Machine::State::DescribeCode()
    {
        BlockTranslator->RecordSpans();
        for (const execute::StubTable::Part& part : Stubs->GetParts())
        {
            if (part.Size != 0)
            {
                Cache.Describe(part.Name, part.Start, part.Size);
            }
        }
    }

    Result<void> Machine::State::SetThunks(std::uint32_t ordinal, guest::Address value)
    {
        if (!Image)
        {
            return Fail(ErrorCode::NotLoaded, "no image is loaded");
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
            return Fail(ErrorCode::NotFound, std::format("the image does not import kernel ordinal {}", ordinal));
        }
        return {};
    }

    Machine::Machine() :
        state(std::make_unique<State>())
    {
        if (!ZYAN_SUCCESS(ZydisDecoderInit(&state->Decoder, ZYDIS_MACHINE_MODE_LEGACY_32, ZYDIS_STACK_WIDTH_32)))
        {
            throw std::runtime_error("failed to initialize the i386 decoder");
        }
        ZydisFormatterInit(&state->Formatter, ZYDIS_FORMATTER_STYLE_INTEL);
    }

    Machine::~Machine() = default;
    Machine::Machine(Machine&&) noexcept = default;
    Machine& Machine::operator=(Machine&&) noexcept = default;

    Result<void> Machine::LoadXBE(const std::filesystem::path& path)
    {
        if (state->Image)
        {
            return Fail(ErrorCode::AlreadyLoaded, "an image is already loaded");
        }
        auto image = xbe::File::Open(path);
        if (!image)
        {
            return std::unexpected(std::move(image.error()));
        }
        return LoadXBE(std::move(*image));
    }

    Result<void> Machine::LoadXBE(xbe::File image)
    {
        if (state->Image)
        {
            return Fail(ErrorCode::AlreadyLoaded, "an image is already loaded");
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
        state->Image.emplace(std::move(*placed));
        return {};
    }

    Result<StopInfo> Machine::Run()
    {
        auto environment = state->GetEnvironment();
        if (!environment)
        {
            return std::unexpected(std::move(environment.error()));
        }
        const xbe::File& image = state->Image->GetFile();
        std::unique_lock lock(state->SectionMutex);
        state->MainThread.reset();
        auto thread = execute::StandaloneThread::Create(image.GetEntryPoint(), image.GetStackCommit(), image.GetBaseAddress() + image.GetImageSize());
        if (!thread)
        {
            return std::unexpected(std::move(thread.error()));
        }
        state->MainThread.emplace(std::move(*thread));
        const auto start = state->MainThread->Start();
        lock.unlock();
        if (auto started = state->Threads.Start(start, **environment); !started)
        {
            return std::unexpected(std::move(started.error()));
        }
        return state->Threads.Wait();
    }

    void Machine::BindFunction(guest::Address address, HostFunction function, CallingConvention convention, std::uint32_t argumentCount, BindingTraits traits)
    {
        state->Bindings.Bind(address, execute::HostBinding{ .Function = std::move(function), .Convention = convention, .ArgumentCount = argumentCount, .Traits = traits });
        // Translated code that reaches the address must now come to the dispatcher.
        const std::vector<const translate::Block*> removed = state->Cache.Invalidate(address, address + 1);
        state->Links.Forget(removed);
        if (!removed.empty())
        {
            state->Diagnostics.Print(LogCategory::Invalidation, "Invalidate: dropped {} at 0x{:08X}: host function bound", removed.size(), address);
        }
    }

    Result<void> Machine::UnbindFunction(guest::Address address)
    {
        if (!state->Bindings.Unbind(address))
        {
            return Fail(ErrorCode::NotFound, std::format("nothing is bound at {:#x}", address));
        }
        // The address's translation calls what was bound there.
        const std::vector<const translate::Block*> removed = state->Cache.Invalidate(address, address + 1);
        state->Links.Forget(removed);
        return {};
    }

    Result<void> Machine::BindKernelExport(std::uint32_t ordinal, HostFunction function, CallingConvention convention, std::uint32_t argumentCount, BindingTraits traits)
    {
        if (auto valid = CheckOrdinal(ordinal); !valid)
        {
            return valid;
        }
        // Undo a data binding, so that the thunks lead to the function again.
        if (state->Image)
        {
            static_cast<void>(state->SetThunks(ordinal, KernelThunkBase | ordinal));
        }
        BindFunction(KernelThunkBase | ordinal, std::move(function), convention, argumentCount, traits);
        return {};
    }

    Result<void> Machine::UnbindKernelExport(std::uint32_t ordinal)
    {
        if (auto valid = CheckOrdinal(ordinal); !valid)
        {
            return valid;
        }
        return UnbindFunction(KernelThunkBase | ordinal);
    }

    Result<void> Machine::BindKernelData(std::uint32_t ordinal, guest::Address address)
    {
        if (auto valid = CheckOrdinal(ordinal); !valid)
        {
            return valid;
        }
        return state->SetThunks(ordinal, address);
    }

    Result<void> Machine::SetTranslationWorkers(std::uint32_t count)
    {
        std::scoped_lock lock(state->EnvironmentMutex);
        if (state->Environment)
        {
            return Fail(ErrorCode::Running, "translation workers are set before guest code runs");
        }
        state->WorkerCount = count;
        return {};
    }

    Result<Debugger*> Machine::EnableDebugger()
    {
        std::scoped_lock lock(state->EnvironmentMutex);
        if (state->Environment)
        {
            return Fail(ErrorCode::Running, "enable the debugger before guest code runs");
        }
        if (!state->Debug)
        {
            state->Debug.reset(new Debugger(state->StopRequested));
        }
        return state->Debug.get();
    }

    Debugger* Machine::GetDebugger() const
    {
        std::scoped_lock lock(state->EnvironmentMutex);
        return state->Debug.get();
    }

    Result<void> Machine::SetExecutionCallbacks(ExecutionCallbacks callbacks)
    {
        return state->Threads.SetCallbacks(std::move(callbacks));
    }

    Result<ThreadID> Machine::StartThread(const ThreadStart& start)
    {
        auto environment = state->GetEnvironment();
        if (!environment)
        {
            return std::unexpected(std::move(environment.error()));
        }
        return state->Threads.Start(start, **environment);
    }

    Result<StopInfo> Machine::WaitForStop()
    {
        return state->Threads.Wait();
    }

    void Machine::RequestStop()
    {
        state->Threads.RequestStop();
    }

    bool Machine::IsStopRequested() const noexcept
    {
        return state->StopRequested.load();
    }

    ThreadID Machine::GetCurrentThread() noexcept
    {
        return execute::ThreadTable::GetCurrent();
    }

    CallResult Machine::Call(guest::Address function, std::span<const std::uint32_t> stack, std::span<const RegisterValue> registers)
    {
        if (execute::Dispatcher* const active = execute::Dispatcher::GetActive())
        {
            return active->Call(function, stack, registers);
        }
        auto environment = state->GetEnvironment();
        if (!environment)
        {
            return { CallStatus::Stopped, 0, 0 };
        }
        const xbe::File& image = state->Image->GetFile();
        return state->Threads.CallAttached(**environment, image.GetBaseAddress() + image.GetImageSize(), function, stack, registers);
    }

    Result<guest::Address> Machine::ReserveMemory(guest::Address low, guest::Address high, std::uint32_t size)
    {
        return state->Memory.Reserve(low, high, size);
    }

    Result<guest::Address> Machine::ReserveMemoryAt(guest::Address base, std::uint32_t size)
    {
        return state->Memory.ReserveAt(base, size);
    }

    Result<guest::Address> Machine::ReserveMirroredMemoryAt(guest::Address base, guest::Address mirror, std::uint32_t size)
    {
        return state->Memory.ReserveMirroredAt(base, mirror, size);
    }

    bool Machine::ReadMemory(guest::Address address, std::span<std::byte> bytes) const
    {
        if (bytes.empty() || bytes.size() > UINT32_MAX || bytes.size() > GuestSpaceEnd - address)
        {
            return false;
        }
        {
            std::scoped_lock lock(state->SectionMutex);
            if (state->Image && state->Image->GetReadableBytes(address) >= bytes.size())
            {
                std::memcpy(bytes.data(), guest::ToPointer<const void>(address), bytes.size());
                return true;
            }
            if (state->MainThread && state->MainThread->Read(address, bytes))
            {
                return true;
            }
        }
        return state->Memory.Read(address, bytes);
    }

    Result<void> Machine::CommitMemory(guest::Address address, std::uint32_t size)
    {
        return state->Memory.Commit(address, size);
    }

    Result<void> Machine::DecommitMemory(guest::Address address, std::uint32_t size)
    {
        return state->Memory.Decommit(address, size);
    }

    Result<void> Machine::ReleaseMemory(guest::Address base)
    {
        return state->Memory.Release(base);
    }

    Result<void> Machine::TrackWrites(guest::Address address, std::uint32_t size)
    {
        return state->Memory.TrackWrites(address, size);
    }

    Result<void> Machine::TakeWrites(guest::Address address, std::uint32_t size, std::vector<guest::AddressRange>& written)
    {
        return state->Memory.TakeWrites(address, size, written);
    }

    void Machine::WatchInstruction(guest::Address address, TranslationListener listener)
    {
        state->Watches.Watch(address, std::move(listener));
        // Translations made before have no patch point.
        const std::vector<const translate::Block*> removed = state->Cache.Invalidate(address, address + 1);
        state->Links.Forget(removed);
        if (!removed.empty())
        {
            state->Diagnostics.Print(LogCategory::Invalidation, "Invalidate: dropped {} at 0x{:08X}: instruction watched", removed.size(), address);
        }
    }

    std::vector<void*> Machine::GetPatchPoints(guest::Address address) const
    {
        return state->Cache.GetPatchPoints(address);
    }

    hook::Manager& Machine::GetHookManager() noexcept
    {
        return state->Hooks;
    }

    const hook::Manager& Machine::GetHookManager() const noexcept
    {
        return state->Hooks;
    }

    translate::RuleID Machine::AddTranslationRule(std::shared_ptr<const translate::Rule> rule)
    {
        const std::string name(rule->GetName());
        const translate::RuleID id = state->Rules.Add(name, std::move(rule));
        const std::vector<const translate::Block*> removed = state->Cache.Invalidate(0, 0xFFFFFFFFu);
        state->Links.Forget(removed);
        state->Diagnostics.Print(LogCategory::Invalidation, "Invalidate: dropped {}: rule {} added", removed.size(), name);
        return id;
    }

    std::vector<TranslationRule> Machine::GetTranslationRules() const
    {
        const translate::RuleTable::Reading reading(state->Rules);
        std::vector<TranslationRule> rules;
        rules.reserve(reading.GetRules().size());
        for (const auto& entry : reading.GetRules())
        {
            rules.push_back({ entry.ID, *entry.Name, entry.Enabled && !GetDebugger() });
        }
        return rules;
    }

    bool Machine::SetTranslationRuleEnabled(translate::RuleID id, bool enabled)
    {
        return !GetDebugger() && state->Rules.SetEnabled(id, enabled);
    }

    Result<void> Machine::RemoveTranslationRule(translate::RuleID id)
    {
        if (!state->Rules.Remove(id))
        {
            return Fail(ErrorCode::NotFound, std::format("no translation rule {}", std::uint64_t(id)));
        }
        const std::vector<const translate::Block*> removed = state->Cache.Invalidate(0, 0xFFFFFFFFu);
        state->Links.Forget(removed);
        state->Diagnostics.Print(LogCategory::Invalidation, "Invalidate: dropped {}: rule {} removed", removed.size(), std::uint64_t(id));
        return {};
    }

    void Machine::Retranslate(guest::Address address, std::uint32_t size)
    {
        const guest::Address end = size > 0xFFFFFFFFu - address ? 0xFFFFFFFFu : address + size;
        const std::vector<const translate::Block*> removed = state->Cache.Invalidate(address, end);
        state->Links.Forget(removed);
        if (!removed.empty())
        {
            state->Diagnostics.Print(LogCategory::Invalidation, "Invalidate: dropped {} at 0x{:08X}-0x{:08X}: retranslation requested", removed.size(), address, end);
        }
    }

    Result<void> Machine::WriteCode(guest::Address address, std::span<const std::uint8_t> bytes)
    {
        if (!state->Image)
        {
            return Fail(ErrorCode::NotLoaded, "no image is loaded");
        }
        if (bytes.empty())
        {
            return {};
        }
        std::unique_lock lock(state->SectionMutex);
        if (state->Image->GetReadableBytes(address) < bytes.size())
        {
            return Fail(ErrorCode::InvalidArgument, std::format("{:#x} to {:#x} is not all loaded guest code", address, address + bytes.size()));
        }
        std::memcpy(guest::ToPointer<void>(address), bytes.data(), bytes.size());
        guest::WriteMarks::Note(address, static_cast<std::uint32_t>(bytes.size()));
        lock.unlock();
        Retranslate(address, static_cast<std::uint32_t>(bytes.size()));
        return {};
    }

    std::optional<guest::Address> Machine::GetGuestAddressAt(const void* host) const noexcept
    {
        return state->Cache.GetGuestAddressAt(reinterpret_cast<std::uintptr_t>(host));
    }

    namespace
    {
        /// @param block Translation kept by the cache.
        /// @return Its public code description.
        Translation Describe(const translate::Block& block)
        {
            return {
                .Entry = block.Entry,
                .Code = reinterpret_cast<const void*>(block.HostStart),
                .Size = block.HostSize,
                .Instructions = static_cast<std::uint32_t>(block.Instructions.size()),
                .Bypass = block.Bypass,
            };
        }
    }

    std::optional<Translation> Machine::GetTranslationAt(guest::Address entry) const
    {
        if (const auto* block = state->Cache.Find(entry))
        {
            return Describe(*block);
        }
        return std::nullopt;
    }

    std::optional<Translation> Machine::GetTranslationContaining(Address address, bool bypass) const
    {
        constexpr auto MaxBytes = translate::Translator::MaxBlockInstructions * ZYDIS_MAX_INSTRUCTION_LENGTH;
        for (Address distance = 0; distance < MaxBytes && distance <= address; ++distance)
        {
            const auto entry = address - distance;
            const auto* block = bypass ? state->Cache.FindBypass(entry) : state->Cache.Find(entry);
            if (!block)
            {
                continue;
            }
            if (std::ranges::any_of(block->Instructions, [address](const auto& item)
            {
                return item.second == address;
            }) ||
                std::ranges::any_of(block->Changes, [address](const auto& change)
            {
                return change.Stage == TranslationStage::Rule && change.First <= address && address <= change.Last();
            }))
            {
                return Describe(*block);
            }
        }
        return std::nullopt;
    }

    std::optional<TranslationView> Machine::InspectTranslation(Address entry, bool bypass, TranslationView* baseline) const
    {
        if (baseline)
        {
            *baseline = {};
        }
        const auto* block = bypass ? state->Cache.FindBypass(entry) : state->Cache.Find(entry);
        if (!block)
        {
            return std::nullopt;
        }
        TranslationView view = {
            .Host = block->HostStart,
            .Code = state->Links.CopyCode(*block),
            .Instructions = block->Instructions,
            .Changes = {},
            .Debug = block->Debug,
            .T1 = block->T1,
            .T2 = block->T2,
        };
        if (baseline || !block->Changes.empty())
        {
            std::scoped_lock lock(state->SectionMutex);
            state->BlockTranslator->Inspect(*block, view.Changes, baseline);
        }
        return view;
    }

    Result<Translation> Machine::EmitBlock(Address entry)
    {
        const auto* file = GetExecutable();
        if (!file)
        {
            return Fail(ErrorCode::NotLoaded, "no executable");
        }
        // Keep the mapping through assembly. Rules on this thread may inspect guest memory.
        std::scoped_lock lock(state->SectionMutex);
        const auto sections = file->GetSections();
        const bool executable = std::ranges::any_of(sections, [entry](const xbe::Section& section)
        {
            return section.Has(xbe::SectionFlags::Executable) && entry >= section.VirtualAddress && entry - section.VirtualAddress < section.VirtualSize;
        });
        if (!executable || !Disassemble(entry))
        {
            return Fail(ErrorCode::InvalidArgument, "entry is not a decodable instruction in loaded executable memory");
        }
        if (const auto active = GetTranslationAt(entry))
        {
            return *active;
        }
        auto environment = state->GetEnvironment();
        if (!environment)
        {
            return std::unexpected(std::move(environment.error()));
        }
        auto translated = execute::TranslateBlock(**environment, entry, false);
        if (!translated)
        {
            return std::unexpected(std::move(translated.error()));
        }
        if (!*translated)
        {
            return Fail(ErrorCode::NotLoaded, "entry is no longer loaded");
        }
        return Describe(**translated);
    }

    std::size_t Machine::RetireBlocks(std::span<const Address> entries)
    {
        const auto removed = state->Cache.Retire(entries);
        state->Links.Forget(removed);
        return removed.size();
    }

    std::vector<Translation> Machine::GetTranslations() const
    {
        const auto active = state->Cache.GetActive();
        std::vector<Translation> result;
        result.reserve(active.size());
        for (const auto* block : active)
        {
            result.push_back(Describe(*block));
        }
        std::ranges::sort(result, {}, [](const Translation& block)
        {
            return std::pair{ block.Entry, block.Bypass };
        });
        return result;
    }

    std::optional<DisassembledInstruction> Machine::Disassemble(guest::Address address) const
    {
        std::scoped_lock lock(state->SectionMutex);
        const std::size_t readable = state->Image ? state->Image->GetReadableBytes(address) : 0;
        ZydisDecodedInstruction instruction;
        ZydisDecodedOperand operands[ZYDIS_MAX_OPERAND_COUNT];
        if (readable == 0 || !ZYAN_SUCCESS(ZydisDecoderDecodeFull(&state->Decoder, guest::ToPointer<const void>(address), std::min<std::size_t>(readable, ZYDIS_MAX_INSTRUCTION_LENGTH), &instruction, operands)))
        {
            return std::nullopt;
        }
        char text[256];
        if (!ZYAN_SUCCESS(ZydisFormatterFormatInstruction(&state->Formatter, &instruction, operands, instruction.operand_count_visible, text, sizeof(text), address, nullptr)))
        {
            return std::nullopt;
        }
        return DisassembledInstruction{ .Address = address, .Length = instruction.length, .Text = text };
    }

    void Machine::SetLog(LogSink sink, LogCategories categories)
    {
        state->Diagnostics.Set(std::move(sink), categories);
    }

    Result<void> Machine::SetCodeMap(const std::filesystem::path& path)
    {
        std::scoped_lock lock(state->EnvironmentMutex);
        if (!state->Cache.DescribeTo(path))
        {
            return Fail(ErrorCode::FileNotWritable, std::format("cannot write {}", path.string()));
        }
        if (state->Environment)
        {
            state->DescribeCode();
        }
        return {};
    }

    Result<void> Machine::SetTranslationDump(const std::filesystem::path& folder)
    {
        std::scoped_lock lock(state->EnvironmentMutex);
        if (state->Dumping || !state->Dump.Open(folder))
        {
            return Fail(ErrorCode::FileNotWritable, std::format("cannot dump translations to {}", folder.string()));
        }
        state->Dumping = true;
        if (state->BlockTranslator)
        {
            state->BlockTranslator->DumpTo(state->Dump);
        }
        return {};
    }

    Result<void> Machine::LoadSection(std::size_t index)
    {
        if (!state->Image)
        {
            return Fail(ErrorCode::NotLoaded, "no image is loaded");
        }
        if (index >= state->Image->GetFile().GetSections().size())
        {
            return Fail(ErrorCode::InvalidArgument, std::format("the image has no section {}", index));
        }
        std::scoped_lock lock(state->SectionMutex);
        return state->Image->LoadSection(index);
    }

    Result<void> Machine::UnloadSection(std::size_t index)
    {
        if (!state->Image)
        {
            return Fail(ErrorCode::NotLoaded, "no image is loaded");
        }
        if (index >= state->Image->GetFile().GetSections().size())
        {
            return Fail(ErrorCode::InvalidArgument, std::format("the image has no section {}", index));
        }
        std::scoped_lock lock(state->SectionMutex);
        if (state->Image->IsSectionLoaded(index))
        {
            const xbe::Section& section = state->Image->GetFile().GetSections()[index];
            state->Image->UnloadSection(index);
            const std::vector<const translate::Block*> removed = state->Cache.Invalidate(section.VirtualAddress, section.VirtualAddress + section.VirtualSize);
            state->Links.Forget(removed);
            if (!removed.empty())
            {
                state->Diagnostics.Print(LogCategory::Invalidation, "Invalidate: dropped {} in section {}: unloaded", removed.size(), section.Name);
            }
        }
        return {};
    }

    bool Machine::IsSectionLoaded(std::size_t index) const noexcept
    {
        return state->Image && index < state->Image->GetFile().GetSections().size() && state->Image->IsSectionLoaded(index);
    }

    const xbe::File* Machine::GetExecutable() const noexcept
    {
        return state->Image ? &state->Image->GetFile() : nullptr;
    }
}
