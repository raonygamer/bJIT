#pragma once

#include <bjit/Error.hpp>
#include <bjit/Execution.hpp>
#include <bjit/Export.hpp>
#include <bjit/HookManager.hpp>
#include <bjit/HostCall.hpp>
#include <bjit/Log.hpp>
#include <bjit/MoveOnlyFunction.hpp>
#include <bjit/Survey.hpp>
#include <bjit/xbe/XBEImage.hpp>

#include <cstddef>
#include <filesystem>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace bjit
{
    BJIT_API std::string_view version() noexcept;

    // The size of the no-op that starts each translation of a watched instruction: amd64's
    // five-byte NOP, or aarch64's NOP.
#if defined(__aarch64__) || defined(_M_ARM64)
    inline constexpr std::size_t PatchPointSize = 4;
#else
    inline constexpr std::size_t PatchPointSize = 5;
#endif

    // Told of a translation of a watched guest instruction: its address and the host code
    // of the translation's patch point. See Recompiler::watchInstruction.
    using TranslationListener = MoveOnlyFunction<void(Address address, void* patchPoint) const>;

    // One guest instruction, as Recompiler::disassemble reads it.
    // See TranslationRule.hpp, which declares them whole.
    class TranslationRule;
    enum class TranslationRuleID : std::uint64_t;

    struct DisassembledInstruction
    {
        bjit::Address Address;
        std::uint32_t Length;
        // In Intel syntax.
        std::string Text;
    };

    // Runs one guest in this process. The guest's memory occupies its own fixed addresses,
    // so a process holds one loaded guest at a time.
    //
    // bJIT runs the guest's code; it does not implement the Xbox kernel. A kernel built on
    // this class binds its exports to host functions, starts the guest's threads with the
    // stacks and processor control regions it lays out, and allocates guest memory.
    //
    // The binding, thread and memory functions are thread-safe and may be called from host
    // functions while the guest runs. Destroying the Recompiler stops the guest's threads
    // first, so whatever their host functions use must outlive it.
    class Recompiler
    {
    public:
        BJIT_API Recompiler();
        BJIT_API ~Recompiler();
        BJIT_API Recompiler(Recompiler&&) noexcept;
        BJIT_API Recompiler& operator=(Recompiler&&) noexcept;
        Recompiler(const Recompiler&) = delete;
        Recompiler& operator=(const Recompiler&) = delete;

        // Maps the image at its base address with its preloaded sections.
        BJIT_API Result<void> loadXBE(const std::filesystem::path& path);
        BJIT_API Result<void> loadXBE(XBEImage image);

        // The loaded image, or null.
        BJIT_API const XBEImage* image() const noexcept;

        // Loads or unloads one of the image's sections, by its index in XBEImage::sections.
        // Sections are loaded once: loading a loaded section does nothing, and reference
        // counting across loads is the kernel's. Unloading discards translations of the
        // section's code, so a section loaded again is translated again.
        BJIT_API Result<void> loadSection(std::size_t index);
        BJIT_API Result<void> unloadSection(std::size_t index);
        BJIT_API bool isSectionLoaded(std::size_t index) const noexcept;

        // Runs the loaded image's entry point on a new main thread, with a minimal stack and
        // processor control region, until the guest stops: see waitForStop. For running a
        // guest without a kernel. The thread's memory stays mapped until the next run or
        // until the Recompiler is destroyed.
        BJIT_API Result<StopInfo> run();

        // Host functions

        // Calls function instead of guest code whenever control reaches address. A block
        // that was translated before the binding and runs straight into address does not
        // see it, so bind before the guest runs. argumentCount is the number of 32-bit
        // stack and register arguments, which callee-cleanup conventions remove; traits what
        // function declares it leaves alone.
        BJIT_API void bindFunction(Address address, HostFunction function, CallingConvention convention, std::uint32_t argumentCount, HostTraits traits = {});
        BJIT_API Result<void> unbindFunction(Address address);

        // Binds a kernel function export. Calls through the image's kernel thunk table reach
        // it, as ordinals below 512 stay at their thunk value, 0x80000000 | ordinal.
        BJIT_API Result<void> bindKernelExport(std::uint32_t ordinal, HostFunction function, CallingConvention convention, std::uint32_t argumentCount, HostTraits traits = {});
        BJIT_API Result<void> unbindKernelExport(std::uint32_t ordinal);

        // Resolves a kernel data export: its thunk table entries are set to address, where
        // the guest will read the data. Needs a loaded image.
        BJIT_API Result<void> bindKernelData(std::uint32_t ordinal, Address address);

        // Threads

        // Set before starting threads; fails with Running while threads run.
        BJIT_API Result<void> setExecutionCallbacks(ExecutionCallbacks callbacks);

        // Starts a guest thread on a host thread of its own. Needs a loaded image. Fails with
        // Running after a stop was requested and until waitForStop returns.
        BJIT_API Result<ThreadID> startThread(const ThreadStart& start);

        // Waits until no guest thread runs. Returns how the guest stopped: the first thread
        // to stop abnormally, which stops the others, or the last thread to exit. Fails with
        // Running when called from a guest thread.
        BJIT_API Result<StopInfo> waitForStop();

        // Makes every guest thread end as Terminated when it next reaches the dispatcher,
        // and calls the StopRequested callback so that blocked host functions return.
        BJIT_API void requestStop();
        BJIT_API bool stopRequested() const noexcept;

        // The guest thread the calling host thread runs, or zero.
        BJIT_API static ThreadID currentThread() noexcept;

        // Calls the guest function at function from any host thread, and returns when it
        // returns. The stack arguments are pushed as stdcall and cdecl expect, the register
        // arguments set for the call, and the result is in EAX and EDX.
        //
        // On a guest thread, from a host function or a hook, the call runs on the thread as
        // CallFrame::call does, and the thread's registers are as they were afterwards, EAX
        // and EDX among them. Any other host thread is attached the first time it calls: it
        // gets a guest thread ID, a context and a stack in guest memory, from the
        // ThreadAttached callback where a kernel lays them out, and keeps them until it
        // exits, when ThreadDetached is called on it. The guest's code runs on the calling
        // host thread itself; whatever it shares with the guest's own threads, the caller
        // keeps safe from them.
        //
        // Needs a loaded image. Returns Stopped where a stop was requested, the thread
        // stopped, or it could not be attached, and Escaped where the guest unwound past the
        // call; a thread that stops abnormally in it stops the guest, as its own threads do.
        // Calls end before the Recompiler is destroyed.
        BJIT_API GuestCallResult call(Address function, std::span<const std::uint32_t> stack, std::span<const RegisterValue> registers = {});

        // Translations

        // Asks to be told of every translation of the guest instruction at address from now
        // on, before any thread runs it; translations made before are dropped, so that the
        // instruction is translated again. Each translation of a watched instruction starts
        // with a patch point: PatchPointSize bytes of no-op that host code may overwrite with
        // a jump to a hook of its own, as a mid-function hook does, and that never move.
        //
        // At the patch point the guest's state is in the host's: EAX to EDI in the low halves
        // of RAX to RDI, which hold them zero-extended, ESP in RSP, EFLAGS in RFLAGS, and the
        // guest's memory at the host addresses equal to its own. The stack is the guest's,
        // and MXCSR and the x87 control word are the guest's. A hook may read and change the
        // guest's registers and memory, and must leave every other register as it found it,
        // R15 above all; RSP must stay below 4 GB. The host's FS is the host's own. On an
        // aarch64 host, the state is where its translated code keeps it instead: EAX to EDI in
        // W19 to W26, the context in X27, the guest's base in X28, and the flags in NZCV, CF
        // as C, with PF in W12's parity; a hook keeps every other register but the scratch
        // ones X0 to X11, X13, X16 and X17.
        //
        // The listener runs on the thread that translated the instruction, with the
        // translation cache locked: it must not call into the Recompiler. The patch point
        // stays valid for the life of the Recompiler, also once its block is dropped.
        BJIT_API void watchInstruction(Address address, TranslationListener listener);

        // The patch points of the translations of a watched instruction that threads may
        // enter now. A thread may still run in a translation that was dropped before.
        BJIT_API std::vector<void*> patchPointsOf(Address address) const;

        // Adds a rule that translates instructions in its own way, asked after those added
        // before. Translations made before are dropped, so that the rule sees every block
        // from then on. See TranslationRule.
        BJIT_API TranslationRuleID addTranslationRule(std::shared_ptr<const TranslationRule> rule);

        // Removes a rule, and drops the translations made before, so that what it
        // translated is translated again without it. Waits for the translations that may
        // still be asking it; once it returns, nothing calls the rule again, though threads
        // may still run code it emitted, which must not depend on it. Fails with NotFound
        // where id is no rule, or one already removed.
        BJIT_API Result<void> removeTranslationRule(TranslationRuleID id);

        // Hooks on the guest's functions and instructions; see HookManager.
        BJIT_API HookManager& hookManager() noexcept;
        BJIT_API const HookManager& hookManager() const noexcept;

        // Drops the translations of the guest's code in [address, address + size), so that
        // threads translate it again when they next reach it: for host code that changed
        // the guest's code, or what its translation depends on. A thread already in a
        // dropped block runs it out, but a call it made there returns to the new
        // translation.
        BJIT_API void retranslate(Address address, std::uint32_t size);

        // Writes bytes over the guest's loaded code at address and retranslates it.
        BJIT_API Result<void> writeCode(Address address, std::span<const std::uint8_t> bytes);

        // The guest instruction whose translation holds the host code at host, if any.
        BJIT_API std::optional<Address> guestAddressAt(const void* host) const noexcept;

        // The translation threads enter at entry now, if there is one.
        BJIT_API std::optional<Translation> translationAt(Address entry) const;

        // The loaded guest instruction at address, if it decodes.
        BJIT_API std::optional<DisassembledInstruction> disassemble(Address address) const;

        // What the block at entry is lowered and translated directly, each translation
        // timed and then freed: nothing runs it, and the cache is left as it was. For a
        // census of a title's code, with ExecutionMode::Lowered, on one thread while no
        // other translates: the times are what every thread translated in between.
        BJIT_API Result<BlockSurvey> survey(Address entry);

        // Diagnostics

        // Sends the lines of the categories given to sink, from now on; an empty sink or no
        // categories turn the log off, as it starts. May be called while the guest runs.
        // Categories not built in send nothing; see builtLogCategories.
        BJIT_API void setLog(LogSink sink, LogCategories categories);

        // Profiling
        // Describes the code translated from now on in a perf map at path, as perf and other
        // profilers read /tmp/perf-<pid>.map: guest_<address> for each guest instruction's
        // code, guest_<address>.marks for the write marks its translation adds,
        // guest_<address>.lookup for an indirect branch's or a return's lookup of its target,
        // guest_<entry>.indirect for a block's indirect entry, and bjit_ names for the
        // execution stubs. Fails with FileNotWritable where path cannot be written.
        BJIT_API Result<void> setCodeMap(const std::filesystem::path& path);

        // Writes each block translated from now on to folder, made if missing, in a folder of
        // its own named after its entry: its guest instructions in source.asm, its bIL before
        // and after Magnum's passes in lifted.bil and optimized.bil where it was lifted, and
        // its host code in target.asm, each instruction naming its lines in the others as
        // file:line.
        // Written on a thread of its own, which the translations never wait for; past a
        // backlog, blocks are left out and counted there. Once only; fails with
        // FileNotWritable where folder cannot be written.
        BJIT_API Result<void> setTranslationDump(const std::filesystem::path& folder);

        // Guest memory

        // Reserves size bytes at the lowest free address within [low, high), or at base.
        // Reservations are rounded up to the host's allocation granularity.
        BJIT_API Result<Address> reserveGuestMemory(Address low, Address high, std::uint32_t size);
        BJIT_API Result<Address> reserveGuestMemoryAt(Address base, std::uint32_t size);
        // Reserves size bytes at base whose pages are also seen at mirror, as one memory
        // seen at two addresses: what is committed, written or decommitted at one is so at
        // the other. Commits and decommits may name either range; release names base.
        BJIT_API Result<Address> reserveMirroredGuestMemoryAt(Address base, Address mirror, std::uint32_t size);
        // Commits or decommits the 4 KB pages covering the range, which must lie in one
        // reservation. Committed pages read and write and start zeroed.
        BJIT_API Result<void> commitGuestMemory(Address address, std::uint32_t size);
        BJIT_API Result<void> decommitGuestMemory(Address address, std::uint32_t size);
        BJIT_API Result<void> releaseGuestMemory(Address base);

        // Starts tracking writes to the 4 KB pages of the range that lie in reservations,
        // which the range may span: from now on, takeGuestWrites reports those of them that
        // are written, through either address of mirrored memory. Committing or decommitting
        // a page counts as writing it.
        //
        // Writes are marked in GuestWrites' map as they are made, whether pages are tracked
        // or not: by translated code after each store, except stores through ESP, as the
        // stack is not tracked; and by host code that writes through store, or reports what
        // it wrote otherwise, or had the host's kernel write, through GuestWrites::note. Marks
        // are exact: a page is reported only where something was written to it.
        BJIT_API Result<void> trackGuestWrites(Address address, std::uint32_t size);
        // Appends to written the pages of the range written since tracking started or since
        // they were last reported, and tracks them again. Ranges are at the addresses of the
        // range given, whichever of a mirrored reservation's two it names, and may come in
        // any order. Fails with Unsupported where part of the range is reserved but not
        // tracked. Thread-safe, also with the guest's writes: a write that races with the
        // report is reported now or by the next one.
        BJIT_API Result<void> takeGuestWrites(Address address, std::uint32_t size, std::vector<AddressRange>& written);

    private:
        struct State;
        std::unique_ptr<State> m_State;
    };
}
