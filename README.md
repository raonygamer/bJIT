# bJIT

A dynamic recompiler for original Xbox `.xbe` executables, designed around BLACK (2006) and usable with other games.

> [!NOTE]
> bJIT is incomplete, and is not expected to become a complete Xbox recompiler. It already does what it was built for: running BLACK under bRunner.
>
> Its translation covers what that guest needs, and further work is expected to focus mainly on performance rather than on coverage. Its API may change without notice. Builds are tested on Linux.

## Target

bJIT translates the guest's i386 code at run time into x86-64 or AArch64 code that keeps i386 semantics, and runs it natively in the embedding process, without isolating a guest from a host. Its time-stamp counter runs at the Xbox CPU's 733.33 MHz.

AArch64 hosts run Linux or Android. Both backends share decoding, Magnum T1, stack forwarding analysis, translation rules and block placement. Each emits its own instructions and entry, call and exit stubs.

On AArch64, SSE1 and MMX use NEON and floating returns use scalar FP registers. The translator resolves x87 operand names while building each block. Balanced load and store pairs need no runtime stack operations. At block boundaries D8 carries ST(0). Guest code can still observe control and comparison bits. Arithmetic uses doubles with explicit significand rounding for the title's single-precision mode. Ten-byte operands are converted at memory boundaries. Transcendentals use inline approximations for game inputs. Extended precision, exception emulation and x87 debugger tag reconstruction are outside this model.

### Memory

- The guest's memory sits at its own fixed addresses below 4 GB, where they are free.
- Otherwise, as under Wine, it sits in 4 GB reserved anywhere in the process, which translated code adds as a base.
- Translated code lives above 4 GB.
- `guest::SetAddressing` forces either.

Metadata-driven widening of guest code to 64-bit pointers is planned.

### Running a guest

bJIT loads an XBE at its base address and runs the guest's threads, each on a host thread of its own, until they exit or one of them faults or reaches something not implemented yet.

**Blocks** jump straight to each other once the first pass has linked them. Guest code returns to bJIT's dispatcher only for new code and stops.

**Indirect branches** find their target in a lock-free table: three instructions at the branch, and a compare in the block it reaches that falls through into it. Where that block reads the flags before writing them, the compare leaves them alone.

Per-branch inline caches were measured against that table and dropped. The host's branch predictor already follows a branch's targets, so they slowed single-target calls and jump tables, and helped only calls with two targets.

**Calls and returns.** A guest call is a host call and its return a host return, which the processor predicts:

- A block goes on past each call, a direct one linked straight to its target.
- The return lands back in it on a compare with the address it came back to, looking that address up only where the guest changed it.
- That compare leaves the flags alone where they may be read after the call. bJIT finds those by following the flags past the call, into the function called next, and on past one that returns without writing them. The C runtime's sin and cos, for instance, branch on a test one helper returns in ZF, in the next helper they call.

**Host functions** bound to guest addresses run from translated code too, through a stub that saves the guest's state, calls them on the host's stack and returns as the guest function would, through the same table. Guest code they call in turn stays in linked code until it returns.

Bindings and function hooks use `guest::BindingTraits` to control what the call stub preserves. By default it saves the guest's XMM0 through XMM7 and EFLAGS and switches to the host's MXCSR and x87 control word for host code. A binding or hook can skip any of those operations when the calling convention allows it. A hook that calls the original function must keep the XMM registers if that function takes arguments in them.

With BLACK, its video playback went from 5 to 17 fps to a steady 30, and its threads from most of a core to a few percent of one.

### What a kernel builds on

bJIT does not implement the Xbox kernel. It gives a kernel what it needs to build on:

- **Bindings.** Kernel exports and guest functions bound to host functions (stdcall, cdecl and fastcall), and kernel data exports resolved.
- **Callbacks.** Calling guest code from a host function on the same thread, for callbacks such as APCs, DPCs and exception handlers, including code that unwinds past the host function.
- **Calls from any thread.** `guest::Machine::Call` calls guest functions from any host thread, with stack and register arguments.
  - From a host function or a hook, it runs on that guest thread and gives its registers back as they were.
  - Any other host thread is attached on its first call, with a guest thread ID, a context and a stack the kernel lays out (or bJIT, without one). It runs the guest's code itself until it returns, with no queue or switch to another thread, and is detached as it exits.
- **Threads.** Starting and stopping guest threads, with stacks and processor control regions the kernel lays out.
- **Memory.** Reserving and committing guest memory, including memory seen at two addresses, as a kernel maps physical memory twice, and loading and unloading the image's sections.
  - Memory is committed in the guest's 4 KB pages, on hosts whose pages are larger as well.
  - A host page stays committed while any of its guest pages is. A guest page decommitted beside committed ones is cleared, so that it reads as zeros when committed again.
  - The guest pages that share a committed host page can be read and written whether they are committed or not.
- **Write tracking.** Tracking which pages of guest memory are written, through either of its addresses, and by the host as well as the guest, so that an embedder can keep copies of guest data, such as a GPU's, and refresh only what changed.
  - Translated code marks exactly the pages each store writes in a map, after the store, with instructions that branch nowhere and leave the flags alone: three for a byte store, and five for a wider one, which marks the pages of its first and last bytes. SHRX shifts the addresses where the processor has BMI2.
  - Stores in a block through registers it does not change between them, within a page's length of each other, share one mark after the last of them.
  - Host code marks what it writes through `guest::Store`, or reports it through `guest::WriteMarks::Note`.
  - Stores through ESP skip marking. ARM64 T2 also skips marks for absolute stores contained in the XBE. The image and stacks live outside the reservations that `Machine::TrackWrites` can observe.
  - Asking which pages were written reads the map, with no system call, on every platform.

### Hooks

For an embedder or a mod that changes the guest's own behaviour, the `guest::Machine`'s `hook::Manager` (`<bjit/hook/Manager.hpp>`) hooks the guest's code at its own addresses, with no hooking library.

**Instruction hooks** run host code before a guest instruction, every time a thread reaches it.

- They can read and change the guest's registers, flags and XMM registers, skip the instruction or go on elsewhere, and call guest functions. `InstructionContext::GetFPUControl()` reads the guest's saved x87 control word, including the precision and rounding mode in force before the hook.
- The translation jumps to a stub that saves the guest's state, runs the hooks on the host's stack and goes back into the translated code. The x87's registers are not saved: host code leaves them as it finds them, and may use those that hold no value; host code that needs more keeps the guest's aside with `guest::SaveFloatingState` and puts them back with `guest::LoadFloatingState`, or empties the x87 with `guest::EmptyFloatingState` where the guest needs none of it. In BLACK, the x87 holds no value where host code runs; Direct3D's two push-buffer calls return without EMMS, leaving MMX's state, in which no register is free. `LogCategory::Hooks` tells which hooks find the x87 in use.

**Function hooks** replace a guest function.

- They can run what they replaced through `guest::CallFrame::CallOriginal`: the hook added before them, a bound host function, or the guest's own code, which runs linked like any other.
- Hooks on one function chain, and a return hook runs host code after the function returns, with its result and arguments.

| Call | Cost over the guest's own |
| --- | --- |
| A bound host function | [11.4 ns with default traits, 8.4 ns with all three disabled](https://github.com/raonygamer/bJIT/commit/9c0f8b6f5de2eda58d02f8b9c0a3bfe8bfc2f309) |
| A hook that calls the original | about 35 ns, however much the original calls in turn |
| An instruction hook | [12.5 ns in the instruction hook benchmark](https://github.com/raonygamer/bJIT/commit/d41bca9d888549528ed7614ab21fcc4b664e3c11) |

**Managing hooks.**

- Each hook has an ID to remove it by, and the hooks at an address can be listed.
- Adding or removing one drops the translations it changes, so threads see it at their next entry.
- A thread already in a hook runs it out. `WaitForHooks` waits for those threads to leave, then destroys the removed hooks' functions, so that a hook's code can then be unloaded.
- Threads mark themselves as they enter a hook with no more than a compiler barrier. The wait, which is rare, issues a process-wide barrier (membarrier on Linux, FlushProcessWriteBuffers on Windows), so host bindings and guest code pay nothing for it.

### Translation rules

A translation rule (`translate::Rule`, `<bjit/translate/Rule.hpp>`) translates a run of guest instructions its own way, where the embedder knows a faster translation than bJIT's: x87 math in SSE, for instance.

- `Rule::Match` examines an instruction and its surrounding block and returns the number of instructions the rule covers.
- `Rule::Translate` emits host code through AsmJit. It has access to guest registers, memory operands, write marks, constants and block exits. If it declines, bJIT translates the instructions normally.
- Rule matching is shared. Emit code for the build host using the register convention in [Rule.hpp](bJIT/include/bjit/translate/Rule.hpp).
- Rules are added and removed at any time with `AddTranslationRule` and `RemoveTranslationRule`, which drop the translations they change. Removal waits for the translations in progress, so that a rule's code can then be unloaded.

AsmJit, Zydis and Zycore are shared libraries shipped beside bJIT, which rules link with it.

### Code tools

The `guest::Machine` also:

- writes guest code and translates it again (`WriteCode`), and drops translations on request (`Retranslate`);
- finds the guest instruction behind translated host code, and the translation of an address;
- disassembles guest instructions;
- starts a watched guest instruction's translations with a five-byte patch point, and reports each one before any thread runs it, for a hooking library such as safetyhook to place a mid-function hook there.

For profiling, bJIT writes a perf map of the code it translates, which perf and other profilers read. Each guest instruction is named by its address, with the write marks, return checks and indirect lookups its translation adds, and the blocks' indirect entries and the execution stubs are each named apart, so that a profile tells the guest's own work from bJIT's.

### Instruction debugger

Call `guest::Machine::EnableDebugger()` before running the first guest code. The returned debugger belongs to the machine. Its probe checks run before each original i386 instruction, including linked loop iterations. This mode skips translation rules and Magnum rewrites. Ordinary translations contain no probes.

Use `Pause()` to request stops, `GetThreads()` to see pending requests and host bindings, and `Wait(id, after, timeout)` on an independent host thread to get a new stop. An ID of zero targets all threads for pause and resume, and any thread for a wait or breakpoint. Use `GetBreakpoints()` for a consistent list of all global and per-thread stops across controllers. A stop sequence number orders snapshots across threads. A snapshot owns its registers. Its host resume address names translated code, while EIP names the guest instruction about to run. Shared memory can still change on other threads.

`Step` follows a branch or call. `Over` runs a call to its fallthrough at the original stack depth. `Out` follows a return that unwinds the current frame. Both assume ordinary stack discipline. An intervening breakpoint takes priority. Host functions run to the next translated boundary, including any nested guest calls. `Pace` sets a per-thread instruction rate. `Resume` cancels pending steps and pacing.

Keep the controlling thread independent of guest execution. No operation forcibly suspends a thread in host code or alters kernel suspension. `RequestStop` interrupts parked threads. Call `Debugger::Close()` before tearing down the controller so later cleanup calls into guest code cannot park.

### Translation workers

Worker threads translate blocks ahead of the guest: the first time a guest thread reaches a block, the blocks its exits and direct calls go to are queued, and workers assemble those, one layer and no deeper: nothing of the image is scanned or translated past where the guest goes. A block is placed in executable memory only once the guest reaches it, so translated code lies in the order the guest first runs it, as without workers, and blocks never reached take no code memory. A guest thread that misses a block a worker is assembling waits for it rather than translating it twice. `SetTranslationWorkers` sets how many, two by default, before guest code runs; zero translates on the guest's threads only. In the synthetic benchmark, two workers take the first pass from 380 ms to 214 ms, with the warm passes unchanged.

### Magnum

Magnum, bJIT's optimizer (`<bjit/Magnum.hpp>`), makes blocks run faster on the host without changing what the guest sees, and does nothing else. It owns when blocks are optimized and the rewrites of the translator's code. The name is a revolver's.

It works in two stages, each named in the log:

- **Magnum T1** rewrites a block's i386 into i386 that does the same faster, before anything is lowered to the host. It runs its passes again and again until none changes anything. It leaves alone what hooks, watches, translation rules and the block's exit depend on, and it keeps every store. It narrows a dword stack argument load to a zero-extended word when the next AND discards the upper half. This lets a saved x87 control word forward directly from its two-byte store. The mask, flags and x87 operations stay intact.
- **Magnum T2** works on the i386 that T1 left, and plans how the backend lowers it for the host. It has two rewrites. The first repairs store forwarding on the guest's stack. Code built for the console often writes a vector's lanes one at a time and reads them back with one 16-byte load, which stalls on the host. Magnum keeps the stores, copies their values into registers the guest does not have, and builds the load from them. When a scalar conversion feeds only a stashed store, T2 converts into the stash directly. AVX hosts can also interleave lanes without copying the first operand. The second merges the moves of the guest's stack pointer. The guest's ESP lives in a host register, so each push or pop is a store or load plus a move of that register. Pushes, pops and direct calls in a row store and load where ESP will be and move it once, before anything else sees it, hooks and watches included.

| Mode | Behaviour |
| --- | --- |
| `Mode::AtTranslation` | The default: optimizes blocks as they are first translated |
| `Mode::T1Only` | Runs only guest instruction rewrites |
| `Mode::T2Only` | Runs only host lowering optimizations |
| `Mode::Off` | Translates blocks as they are |

`magnum::SetMode` selects the stages for new translations. Use `Machine::Retranslate` to retire existing blocks in a chosen range. Debugger mode always preserves the original instructions.

`magnum::GetMode` returns the selected mode, and `magnum::GetStatistics` tells what each stage did. With `--dump-translation`, a block that T1 changed also has a `guest.asm` with the guest's own code, and the instructions T1 made are marked in `source.asm`.

### Live inspection

Use `Machine::ReadMemory` to copy a guest range under the mapping lock. Reads fail for unmapped pages and ranges crossing a reservation or section boundary. Other guest threads can still write to the allocation. Stop the relevant threads to compare values across a single instruction.

`Machine::InspectTranslation` snapshots an active block. Pass a second `TranslationView` as its optional baseline to compare the cached AMD64 bytes with plain lowering of the post-T1 instructions. The comparison buffer is non-executable and owned by the caller. It never calls a translation rule, publishes code, changes an optimization counter or links an exit. The cache records 16-byte marks for applied changes and shares each distinct rule name across blocks. T1 text is reconstructed on demand from loaded guest instructions. A missing baseline leaves the cached view available.

`Machine::GetTranslations` lists active blocks by guest entry, including the original bodies of hooked functions. Use `GetTranslationRules` to see matching order and `SetTranslationRuleEnabled` to change future translations. The rule retains its ID and position while disabled. To apply changed rule or Magnum settings to a cached block, call `Retranslate(entry, 1)`. Code already running may finish. Repeated full invalidations retain old code until machine destruction.

`Machine::GetHookManager().GetHooks()` lists instruction and function hooks, including disabled registrations. `SetEnabled(id, enabled)` republishes the active chain and invalidates translations at its address. Re-enabling preserves installation order. Disabling a hook keeps its callback alive. To unload its owner, remove the hook and wait for active calls to drain as usual.

### Logging

`guest::Machine::SetLog` sends what bJIT does to a sink of the embedder's, by category: translations, Magnum's rewrites, dropped translations and linked exits.

A category that is off costs nothing but a check. Builds without the `BJIT_LOGGING` option, which only debug builds have by default, leave the log out altogether.

### With a kernel

[bKRNL](https://github.com/raonygamer/bKRNL) is the kernel built on bJIT. With bKRNL and [bRunner](https://github.com/raonygamer/bRunner), which replaces the game's Direct3D, DirectSound and XInput libraries, BLACK plays its videos, its menus and its gameplay.

Without a kernel, `guest::Machine::Run()` starts the entry point with a minimal stack and control region. BLACK then stops at its first kernel call, `PsCreateSystemThreadEx`.

The shared library is `libbJIT.so` on Linux and `bJIT.dll` on Windows.

## Layout

| Path | Contents |
| --- | --- |
| [bJIT/](bJIT/) | The library: static (`bJIT::bJIT`) and shared (`bJIT::Shared`) |
| [runner/](runner/) | `bJITRunner <default.xbe> [--dump-translation FOLDER]`, linked statically against the library |
| [tests/](tests/) | Unit tests on a synthetic XBE, no game media needed; `--based` and `--magnum` rerun them with based addressing and with Magnum |
| [benchmarks/](benchmarks/) | `bJITBenchmark`: micro kernels of guest code patterns, and a macro program of tens of thousands of random functions over 32 MB of data that misses the caches; `--only NAME` for some kernels, `--functions`, `--seed`, `--scale`, `--dump-translation FOLDER`. `baseline-amd64.txt` holds the amd64 translator's results |
| [cmake/](cmake/) | Dependency setup and toolchains |
| [vendor/](vendor/) | Zydis and AsmJit submodules |

`--dump-translation FOLDER` (`guest::Machine::SetTranslationDump`) writes each translation to a folder of its own, named after its entry (`0x00011370`, `0x00011370.2` for the next): `source.asm`, the guest's code, and `target.asm`, the host's. Each instruction names its line in the other file by `file:line`. `linkings.json` lists every translation with the guest addresses it exits to, and every exit linked to another translation as the guest ran. A thread of its own writes them; past 256 MB waiting, blocks are dropped and counted in `dropped.txt` rather than make translation wait for the disk.

## Building

```sh
git submodule update --init --recursive
git config core.hooksPath .githooks

cmake --preset linux-release
cmake --build --preset linux-release
ctest --preset linux-release
```

| Preset | Runs on | Needs |
| --- | --- | --- |
| `linux-debug`, `linux-release` | Linux | Ninja, GCC 14 or newer |
| `windows-debug`, `windows-release` | Windows | Ninja, x64 developer prompt |
| `windows-vs` | Windows | Visual Studio 2022 |
| `windows-cross` | Linux | clang-cl, lld-link, LLVM tools, `XWIN_ROOT` set to an `xwin splat` output |

## Embedding

```cmake
add_subdirectory(external/bJIT)
target_link_libraries(your_target PRIVATE bJIT::bJIT)
```

- The parent project must target x86-64 or AArch64 and build position-independent executables, so that nothing of its own loads below 4 GB, where guests run at their own addresses.
- When embedded, only the static library is built; set `BJIT_BUILD_SHARED=ON` to add the shared one.

## Contributing

Read <a href="AGENTS.md">AGENTS.md</a> and <a href="CONVENTIONS.md">CONVENTIONS.md</a>.

## License

bJIT is released under the [MIT License](LICENSE). Its vendored dependencies keep their own licenses: [Zydis](vendor/zydis/LICENSE) and Zycore are MIT, <a href="vendor/asmjit/LICENSE.md">AsmJit</a> is Zlib.
