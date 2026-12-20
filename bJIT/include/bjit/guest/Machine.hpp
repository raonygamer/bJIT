#pragma once

#include <bjit/Error.hpp>
#include <bjit/Export.hpp>
#include <bjit/Log.hpp>
#include <bjit/MoveOnlyFunction.hpp>
#include <bjit/guest/Debugger.hpp>
#include <bjit/guest/Execution.hpp>
#include <bjit/guest/HostCall.hpp>
#include <bjit/guest/Memory.hpp>
#include <bjit/guest/TranslationView.hpp>
#include <bjit/hook/Manager.hpp>
#include <bjit/xbe/File.hpp>

#include <cstddef>
#include <filesystem>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace bjit
{
    /// @return bJIT's version, as its build names it.
    BJIT_API std::string_view GetVersion() noexcept;

#if defined(__aarch64__)
    /// One aligned A64 instruction. Flush the instruction cache after patching.
    inline constexpr std::size_t PatchPointSize = 4;
#else
    /// The five-byte NOP at a watched instruction.
    inline constexpr std::size_t PatchPointSize = 5;
#endif

    /// Told of a translation of a watched guest instruction: the instruction's address,
    /// and the host code of the translation's patch point. See
    /// guest::Machine::WatchInstruction.
    using TranslationListener = MoveOnlyFunction<void(guest::Address address, void* patchPoint) const>;

    /// One guest instruction, as guest::Machine::Disassemble reads it.
    struct DisassembledInstruction
    {
        bjit::guest::Address Address; ///< Where it is.
        std::uint32_t Length;         ///< How many bytes it has.
        std::string Text;             ///< In Intel syntax.
    };
}

namespace bjit::translate
{
    class Rule;
    enum class RuleID : std::uint64_t;
}

namespace bjit::guest
{
    /// A registered rule without a reference to the code that implements it.
    struct TranslationRule
    {
        translate::RuleID ID; ///< Registration identity, stable while disabled.
        std::string Name;     ///< Name supplied at registration.
        bool Enabled;         ///< Whether new translations may apply the rule.
    };

    /// A translation of the guest's code: the block that starts at an address.
    struct Translation
    {
        Address Entry;              ///< The guest address the block starts at.
        const void* Code;           ///< The block's host code, where the dispatcher enters it.
        std::size_t Size;           ///< The size of the host code, in bytes.
        std::uint32_t Instructions; ///< How many guest instructions it holds.
        bool Bypass = false;        ///< Original guest code reached through CallOriginal.
    };

    /// The guest machine: runs one guest in this process, with its executable, its memory,
    /// its threads, and the translations of its code.
    ///
    /// The guest's memory occupies its own fixed addresses, so a process holds one loaded
    /// guest at a time. bJIT runs the guest's code; it does not implement the Xbox kernel. A
    /// kernel built on this class binds its exports to host functions, starts the guest's
    /// threads with the stacks and processor control regions it lays out, and allocates
    /// guest memory.
    ///
    /// The binding, thread and memory functions are thread-safe and may be called from host
    /// functions while the guest runs. Destroying the Machine stops the guest's threads
    /// first, so whatever their host functions use must outlive it.
    class Machine
    {
    public:
        /// Makes a machine with nothing loaded.
        BJIT_API Machine();
        /// Stops the guest's threads, then releases everything.
        BJIT_API ~Machine();
        /// Takes another machine's guest, leaving it empty.
        ///
        /// @param other The machine to take from.
        BJIT_API Machine(Machine&& other) noexcept;
        /// Releases this machine's guest and takes another's, leaving it empty.
        ///
        /// @param other The machine to take from.
        /// @return This machine.
        BJIT_API Machine& operator=(Machine&& other) noexcept;
        Machine(const Machine&) = delete;
        Machine& operator=(const Machine&) = delete;

        /// @name The executable
        /// @{

        /// Reads an executable and places it at its base address, with its preloaded
        /// sections.
        ///
        /// @param path The .xbe file.
        /// @return Nothing, AlreadyLoaded where an executable is loaded, or the errors of
        ///         xbe::File::Open and xbe::Image::Map.
        BJIT_API Result<void> LoadXBE(const std::filesystem::path& path);

        /// Places an executable at its base address, with its preloaded sections.
        ///
        /// @param file The executable, which the machine keeps.
        /// @return Nothing, AlreadyLoaded where an executable is loaded, or the errors of
        ///         xbe::Image::Map.
        BJIT_API Result<void> LoadXBE(xbe::File file);

        /// @return The loaded executable, or null.
        BJIT_API const xbe::File* GetExecutable() const noexcept;

        /// Loads one of the executable's sections. Sections are loaded once: loading a
        /// loaded section does nothing, and counting loads is the kernel's.
        ///
        /// @param index The section's index in xbe::File::GetSections.
        /// @return Nothing, NotLoaded where no executable is, InvalidArgument where there is
        ///         no such section, or the errors of xbe::Image::LoadSection.
        BJIT_API Result<void> LoadSection(std::size_t index);

        /// Unloads one of the executable's sections, dropping the translations of its code,
        /// so that a section loaded again is translated again.
        ///
        /// @param index The section's index in xbe::File::GetSections.
        /// @return Nothing, NotLoaded where no executable is, or InvalidArgument where there
        ///         is no such section.
        BJIT_API Result<void> UnloadSection(std::size_t index);

        /// @param index The section's index in xbe::File::GetSections.
        /// @return Whether the section is loaded: false where there is no such section.
        BJIT_API bool IsSectionLoaded(std::size_t index) const noexcept;

        /// Runs the executable's entry point on a new main thread, with a minimal stack and
        /// processor control region, until the guest stops: for running a guest without a
        /// kernel. The thread's memory stays mapped until the next run or until the machine
        /// is destroyed.
        ///
        /// @return How the guest stopped; see WaitForStop. NotLoaded where no executable is.
        BJIT_API Result<StopInfo> Run();

        /// @}
        /// @name Host functions
        /// @{

        /// Calls a host function instead of guest code whenever control reaches an address.
        /// A block translated before the binding that runs straight into the address does
        /// not see it, so bind before the guest runs.
        ///
        /// @param address The guest address.
        /// @param function The host function.
        /// @param convention How the guest passes its arguments.
        /// @param argumentCount How many 32-bit stack and register arguments it takes, which
        ///        callee-cleanup conventions remove.
        /// @param traits What its calls keep of the guest's state for it.
        BJIT_API void BindFunction(Address address, HostFunction function, CallingConvention convention, std::uint32_t argumentCount, BindingTraits traits = {});

        /// Removes a host function's binding.
        ///
        /// @param address The guest address it is bound at.
        /// @return Nothing, or NotFound where nothing is bound there.
        BJIT_API Result<void> UnbindFunction(Address address);

        /// Binds a kernel function export. Calls through the executable's kernel thunk table
        /// reach it, as unbound entries keep their value, 0x80000000 | ordinal.
        ///
        /// @param ordinal The export's ordinal, below 512.
        /// @param function The host function.
        /// @param convention How the guest passes its arguments.
        /// @param argumentCount As for BindFunction.
        /// @param traits As for BindFunction.
        /// @return Nothing, or InvalidArgument where the ordinal is out of range.
        BJIT_API Result<void> BindKernelExport(std::uint32_t ordinal, HostFunction function, CallingConvention convention, std::uint32_t argumentCount, BindingTraits traits = {});

        /// Removes a kernel function export's binding.
        ///
        /// @param ordinal The export's ordinal.
        /// @return Nothing, InvalidArgument where the ordinal is out of range, or NotFound
        ///         where it is not bound.
        BJIT_API Result<void> UnbindKernelExport(std::uint32_t ordinal);

        /// Resolves a kernel data export: its thunk table entries are set to the address
        /// where the guest will read the data.
        ///
        /// @param ordinal The export's ordinal.
        /// @param address Where the data is.
        /// @return Nothing, InvalidArgument where the ordinal is out of range, or NotLoaded
        ///         where no executable is.
        BJIT_API Result<void> BindKernelData(std::uint32_t ordinal, Address address);

        /// @}
        /// @name Threads
        /// @{

        /// Sets what the machine tells the kernel about its threads. Set before starting
        /// threads.
        ///
        /// @param callbacks The callbacks.
        /// @return Nothing, or Running while threads run.
        BJIT_API Result<void> SetExecutionCallbacks(ExecutionCallbacks callbacks);

        /// Starts a guest thread on a host thread of its own.
        ///
        /// @param start Where it starts, and its stack and processor control region.
        /// @return Its ID, NotLoaded where no executable is, or Running after a stop was
        ///         requested and until WaitForStop returns.
        BJIT_API Result<ThreadID> StartThread(const ThreadStart& start);

        /// Waits until no guest thread runs.
        ///
        /// @return How the guest stopped: the first thread to stop abnormally, which stops
        ///         the others, or the last thread to exit. Running when called from a guest
        ///         thread.
        BJIT_API Result<StopInfo> WaitForStop();

        /// Makes every guest thread end as Terminated when it next reaches the dispatcher,
        /// and calls the StopRequested callback so that blocked host functions return.
        BJIT_API void RequestStop();

        /// @return Whether a stop was requested.
        BJIT_API bool IsStopRequested() const noexcept;

        /// @return The guest thread the calling host thread runs, or zero.
        BJIT_API static ThreadID GetCurrentThread() noexcept;

        /// Calls a guest function from any host thread, and returns when it returns. The
        /// stack arguments are pushed as stdcall and cdecl expect, and the register
        /// arguments set for the call.
        ///
        /// On a guest thread, from a host function or a hook, the call runs on the thread as
        /// CallFrame::Call does, and the thread's registers are as they were afterwards, EAX
        /// and EDX among them. Any other host thread is attached the first time it calls: it
        /// gets a guest thread ID, a context and a stack in guest memory, from the
        /// ThreadAttached callback where a kernel lays them out, and keeps them until it
        /// exits, when ThreadDetached is called on it. The guest's code runs on the calling
        /// host thread itself; whatever it shares with the guest's own threads, the caller
        /// keeps safe from them. A thread that stops abnormally in the call stops the guest,
        /// as its own threads do. Calls end before the machine is destroyed.
        ///
        /// @param function The guest function's address.
        /// @param stack The stack arguments, first to last.
        /// @param registers The register arguments.
        /// @return The result in EAX and EDX, or Stopped where a stop was requested, the
        ///         thread stopped, or it could not be attached, or Escaped where the guest
        ///         unwound past the call. NotLoaded where no executable is.
        BJIT_API CallResult Call(Address function, std::span<const std::uint32_t> stack, std::span<const RegisterValue> registers = {});

        /// @}
        /// @name Translations
        /// @{

        /// Sets how many threads translate blocks ahead of the guest: those that blocks the
        /// guest reached go on to, so that it finds them translated. By default, one less
        /// than the host's processors, up to DefaultTranslationWorkers. Zero translates only
        /// on the guest's threads, as they miss blocks.
        ///
        /// @param count How many threads.
        /// @return Nothing, or Running where the machine runs guest code already.
        BJIT_API Result<void> SetTranslationWorkers(std::uint32_t count);

        /// Enables original instruction boundaries for the lifetime of this machine.
        ///
        /// @return The machine's debugger, or Running if execution has already started.
        BJIT_API Result<Debugger*> EnableDebugger();

        /// @return The debugger if enabled, otherwise null.
        BJIT_API Debugger* GetDebugger() const;

        /// The most translation workers the machine starts by default.
        static constexpr std::uint32_t DefaultTranslationWorkers = 2;

        /// Asks to be told of every translation of a guest instruction from now on, before
        /// any thread runs it; translations made before are dropped, so that the
        /// instruction is translated again.
        ///
        /// Each translation of a watched instruction starts with a patch point:
        /// PatchPointSize bytes of no-op that host code may overwrite with a jump to a hook
        /// of its own, as a mid-function hook does, and that never move. At the patch point
        /// the guest's state is in the host's: EAX to EDI in the low halves of RAX to RDI,
        /// which hold them zero-extended, ESP in RSP, EFLAGS in RFLAGS, and the guest's
        /// memory at the host addresses equal to its own. The stack is the guest's, and
        /// MXCSR and the x87 control word are the guest's. A hook may read and change the
        /// guest's registers and memory, and must leave every other register as it found
        /// it, R15 above all; RSP must stay below 4 GB. The host's FS is the host's own.
        ///
        /// @param address The instruction's address.
        /// @param listener Told of each translation, on the thread that made it, with the
        ///        translation cache locked: it must not call into the machine. The patch
        ///        point stays valid for the life of the machine, also once its block is
        ///        dropped.
        BJIT_API void WatchInstruction(Address address, TranslationListener listener);

        /// @param address A watched instruction's address.
        /// @return The patch points of its translations that threads may enter now. A thread
        ///         may still run in a translation dropped before.
        BJIT_API std::vector<void*> GetPatchPoints(Address address) const;

        /// Adds a rule that translates instructions in its own way, asked after those added
        /// before. Translations made before are dropped, so that the rule sees every block
        /// from then on. See translate::Rule.
        ///
        /// @param rule The rule.
        /// @return Its ID, to remove it with.
        BJIT_API translate::RuleID AddTranslationRule(std::shared_ptr<const translate::Rule> rule);

        /// @return A snapshot of rule registrations in matching order.
        BJIT_API std::vector<TranslationRule> GetTranslationRules() const;

        /// Changes a rule for future translations without removing it or reordering other rules.
        /// Use Retranslate to also discard previously translated code in a chosen range.
        ///
        /// @param id Registration to change.
        /// @param enabled Whether to ask the rule to match guest code.
        /// @return False for an unknown registration or an instruction debugger session.
        BJIT_API bool SetTranslationRuleEnabled(translate::RuleID id, bool enabled);

        /// Removes a rule, and drops the translations made before, so that what it
        /// translated is translated again without it. Waits for the translations that may
        /// still be asking it; once it returns, nothing calls the rule again, though threads
        /// may still run code it emitted, which must not depend on it.
        ///
        /// @param id The rule's ID.
        /// @return Nothing, or NotFound where it is no rule, or one already removed.
        BJIT_API Result<void> RemoveTranslationRule(translate::RuleID id);

        /// @return The hooks on the guest's functions and instructions; see hook::Manager.
        BJIT_API hook::Manager& GetHookManager() noexcept;

        /// @return The hooks on the guest's functions and instructions; see hook::Manager.
        BJIT_API const hook::Manager& GetHookManager() const noexcept;

        /// Drops the translations of a range of the guest's code, so that threads translate
        /// it again when they next reach it: for host code that changed the guest's code, or
        /// what its translation depends on. A thread already in a dropped block runs it out,
        /// but a call it made there returns to the new translation.
        ///
        /// @param address Where the range starts.
        /// @param size Its size.
        BJIT_API void Retranslate(Address address, std::uint32_t size);

        /// Writes bytes over the guest's loaded code and retranslates it.
        ///
        /// @param address Where to write.
        /// @param bytes What to write.
        /// @return Nothing, or NotLoaded where the range is not in a loaded section.
        BJIT_API Result<void> WriteCode(Address address, std::span<const std::uint8_t> bytes);

        /// @param host An address in host code.
        /// @return The guest instruction whose translation holds it, if any.
        BJIT_API std::optional<Address> GetGuestAddressAt(const void* host) const noexcept;

        /// @param entry A guest address.
        /// @return The translation threads enter there now, if there is one.
        BJIT_API std::optional<Translation> GetTranslationAt(Address entry) const;

        /// Finds the nearest active entry covering an instruction, including instructions
        /// folded into a rule. Never enumerates or sorts the cache.
        ///
        /// @param address Guest instruction address.
        /// @param bypass Search original translations behind host bindings instead.
        /// @return The matching entry, if any.
        BJIT_API std::optional<Translation> GetTranslationContaining(Address address, bool bypass = false) const;

        /// Copies the code and actual translation decisions for an active entry.
        ///
        /// @param entry Guest block entry.
        /// @param bypass Inspect the CallOriginal translation instead of the normal entry.
        /// @param baseline Optional output for a plain lowering of the post-T1 guest code without
        ///        hooks, probes, rules, links or T2. Never published or executed. Empty if unavailable.
        /// @return An owned snapshot, or nothing if it is not cached.
        BJIT_API std::optional<TranslationView> InspectTranslation(Address entry, bool bypass = false, TranslationView* baseline = nullptr) const;

        /// Translates one loaded executable block through the normal dispatcher path without running it.
        ///
        /// @param entry Guest instruction at which to start.
        /// @return The active translation, or an error for unavailable code or translation failure.
        BJIT_API Result<Translation> EmitBlock(Address entry);

        /// Retires both variants at each specified block entry in one invalidation.
        ///
        /// @param entries Guest entry addresses. Duplicates and absent entries are ignored.
        /// @return Number of active translations dropped.
        BJIT_API std::size_t RetireBlocks(std::span<const Address> entries);

        /// @return Snapshot of active blocks in guest address order, including CallOriginal entries.
        /// @note Explicit refresh only. The machine retains the original code until destruction,
        ///       but a later dispatch may use a different translation.
        BJIT_API std::vector<Translation> GetTranslations() const;

        /// @param address A guest address.
        /// @return The loaded guest instruction there, if it decodes.
        BJIT_API std::optional<DisassembledInstruction> Disassemble(Address address) const;

        /// @}
        /// @name Diagnostics
        /// @{

        /// Sends the log's lines of some categories to a sink, from now on. May be called
        /// while the guest runs. Builds without the log send nothing; see LogBuilt.
        ///
        /// @param sink Where the lines go; an empty sink turns the log off, as it starts.
        /// @param categories Which lines; none turns the log off.
        BJIT_API void SetLog(LogSink sink, LogCategories categories);

        /// Describes the code translated from now on in a perf map, as perf and other
        /// profilers read `/tmp/perf-<pid>.map`: `guest_<address>` for each guest instruction's
        /// code, `guest_<address>.marks` for the write marks its translation adds,
        /// `guest_<address>.lookup` for an indirect branch's or a return's lookup of its
        /// target, `guest_<entry>.indirect` for a block's indirect entry, and bjit_ names for
        /// the execution stubs.
        ///
        /// @param path Where to write the map.
        /// @return Nothing, or FileNotWritable where it cannot be written.
        BJIT_API Result<void> SetCodeMap(const std::filesystem::path& path);

        /// Writes each block translated from now on to a folder of its own: its guest
        /// instructions in source.asm and its host code in target.asm, each instruction
        /// naming its line in the other as file:line. Written on a thread of its own, which
        /// translations never wait for; past a backlog, blocks are left out and counted
        /// there. Once only.
        ///
        /// @param folder Where to write the blocks, made if missing.
        /// @return Nothing, or FileNotWritable where it cannot be written.
        BJIT_API Result<void> SetTranslationDump(const std::filesystem::path& folder);

        /// @}
        /// @name Guest memory
        /// @{

        /// Reserves a range at the lowest free address within bounds, rounded up to the
        /// host's allocation granularity.
        ///
        /// @param low The lowest address it may start at.
        /// @param high The address it must end by.
        /// @param size Its size.
        /// @return Where it starts; see guest::Memory::Reserve.
        BJIT_API Result<Address> ReserveMemory(Address low, Address high, std::uint32_t size);

        /// Reserves a range at an address, rounded up to the host's allocation granularity.
        ///
        /// @param base Where it starts.
        /// @param size Its size.
        /// @return Where it starts; see guest::Memory::ReserveAt.
        BJIT_API Result<Address> ReserveMemoryAt(Address base, std::uint32_t size);

        /// Reserves a range whose pages are also seen at a second address, as one memory
        /// seen at two addresses: what is committed, written or decommitted at one is so at
        /// the other. Commits and decommits may name either range; ReleaseMemory names base.
        ///
        /// @param base Where it starts.
        /// @param mirror Where its pages are also seen.
        /// @param size Its size.
        /// @return Where it starts; see guest::Memory::ReserveMirroredAt.
        BJIT_API Result<Address> ReserveMirroredMemoryAt(Address base, Address mirror, std::uint32_t size);

        /// Copies a range for inspection, keeping its mapping alive across the copy. Other
        /// running threads may change its contents. Stop them for a consistent snapshot.
        ///
        /// @param address First guest byte.
        /// @param bytes Destination, unchanged on failure.
        /// @return True for a nonempty range in one loaded section or one committed guest allocation.
        BJIT_API bool ReadMemory(Address address, std::span<std::byte> bytes) const;

        /// Commits the 4 KB pages covering a range, which must lie in one reservation.
        /// Committed pages can be read and written, and start zeroed.
        ///
        /// @param address Where the range starts.
        /// @param size Its size.
        /// @return Nothing; see guest::Memory::Commit.
        BJIT_API Result<void> CommitMemory(Address address, std::uint32_t size);

        /// Decommits the 4 KB pages covering a range, which must lie in one reservation.
        ///
        /// @param address Where the range starts.
        /// @param size Its size.
        /// @return Nothing; see guest::Memory::Decommit.
        BJIT_API Result<void> DecommitMemory(Address address, std::uint32_t size);

        /// Releases a whole reservation.
        ///
        /// @param base Where it starts.
        /// @return Nothing, or NotFound where no reservation starts there.
        BJIT_API Result<void> ReleaseMemory(Address base);

        /// Starts tracking writes to the 4 KB pages of a range that lie in reservations,
        /// which the range may span: from now on, TakeWrites reports those of them that are
        /// written, through either address of mirrored memory. Committing or decommitting a
        /// page counts as writing it.
        ///
        /// Writes are marked in WriteMarks as they are made, whether pages are tracked or
        /// not: by translated code after each store, except stores through ESP, as the
        /// stack is not tracked; and by host code that writes through Store, or reports what
        /// it wrote otherwise, or had the host's kernel write, through WriteMarks::Note.
        /// Marks are exact: a page is reported only where something was written to it.
        ///
        /// @param address Where the range starts.
        /// @param size Its size.
        /// @return Nothing, or NotFound where no part of it is reserved.
        BJIT_API Result<void> TrackWrites(Address address, std::uint32_t size);

        /// Takes the pages of a range written since tracking started or since they were
        /// last reported, and tracks them again. Thread-safe, also with the guest's writes:
        /// a write that races with the report is reported now or by the next one.
        ///
        /// @param address Where the range starts.
        /// @param size Its size.
        /// @param written Where to append the pages, in runs, at the addresses of the range
        ///        given, whichever of a mirrored reservation's two it names, in any order.
        /// @return Nothing, or Unsupported where part of the range is reserved but not
        ///         tracked.
        BJIT_API Result<void> TakeWrites(Address address, std::uint32_t size, std::vector<AddressRange>& written);

        /// @}

    private:
        struct State;
        /// Everything the machine owns, behind a pointer so that the header needs none of it.
        std::unique_ptr<State> state;
    };
}
