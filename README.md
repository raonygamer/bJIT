# bJIT

A dynamic recompiler for original Xbox `.xbe` executables, designed around BLACK (2006) and usable with other games.

> [!NOTE]
> bJIT is incomplete, and is not expected to become a complete Xbox recompiler. It already does what it was built for: running BLACK under bRunner.
>
> Its translation covers what that guest needs, and further work is expected to focus mainly on performance rather than on coverage. Its API may change without notice. Builds are tested on Linux.

## Target

bJIT translates the guest's i386 code at run time into amd64 code that keeps i386 semantics, and runs it natively in the embedding process, without isolating a guest from a host. Its time-stamp counter runs at the Xbox CPU's 733.33 MHz.

### Memory

- The guest's memory sits at its own fixed addresses below 4 GB, where they are free.
- Otherwise, as under Wine, it sits in 4 GB reserved anywhere in the process, which translated code adds as a base.
- Translated code lives above 4 GB.
- `setGuestAddressing` forces either.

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

With BLACK, its video playback went from 5 to 17 fps to a steady 30, and its threads from most of a core to a few percent of one.

### What a kernel builds on

bJIT does not implement the Xbox kernel. It gives a kernel what it needs to build on:

- **Bindings.** Kernel exports and guest functions bound to host functions (stdcall, cdecl and fastcall), and kernel data exports resolved.
- **Callbacks.** Calling guest code from a host function on the same thread, for callbacks such as APCs, DPCs and exception handlers, including code that unwinds past the host function.
- **Calls from any thread.** `Recompiler::call` calls guest functions from any host thread, with stack and register arguments.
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
  - Host code marks what it writes through `store`, or reports it through `GuestWrites::note`.
  - Stores through ESP are not marked, as the stack is not tracked.
  - Asking which pages were written reads the map, with no system call, on every platform.

### Hooks

For an embedder or a mod that changes the guest's own behaviour, the Recompiler's `HookManager` (`<bjit/HookManager.hpp>`) hooks the guest's code at its own addresses, with no hooking library.

**Instruction hooks** run host code before a guest instruction, every time a thread reaches it.

- They can read and change the guest's registers, flags and XMM registers, skip the instruction or go on elsewhere, and call guest functions.
- The translation jumps to a stub that saves the guest's state, runs the hooks on the host's stack and goes back into the translated code. Host code may use the host's x87 freely: translated code keeps none of the guest's state there, and code that reads the guest's x87 state finds it in the context.

**Function hooks** replace a guest function.

- They can run what they replaced through `CallFrame::callOriginal`: the hook added before them, a bound host function, or the guest's own code, which runs linked like any other.
- Hooks on one function chain, and a return hook runs host code after the function returns, with its result and arguments.

| Call | Cost over the guest's own |
| --- | --- |
| A bound host function | about 11 ns |
| A hook that calls the original | about 35 ns, however much the original calls in turn |
| An instruction hook | about 85 ns |

**Managing hooks.**

- Each hook has an ID to remove it by, and the hooks at an address can be listed.
- Adding or removing one drops the translations it changes, so threads see it at their next entry.
- A thread already in a hook runs it out. `waitForHooks` waits for those threads to leave, then destroys the removed hooks' functions, so that a hook's code can then be unloaded.
- Threads mark themselves as they enter a hook with no more than a compiler barrier. The wait, which is rare, issues a process-wide barrier (membarrier on Linux, FlushProcessWriteBuffers on Windows), so host bindings and guest code pay nothing for it.

### Translation rules

A translation rule (`<bjit/TranslationRule.hpp>`) translates a run of guest instructions its own way, where the embedder knows a faster translation than bJIT's: x87 math in SSE, for instance.

- Each rule's `match` sees every instruction of a block as bJIT decodes it, with the block around it, and returns how many instructions it covers.
- Its `translate` then emits any host code for them through AsmJit, with the guest's registers, its memory as the translation addresses it, write marks, constants and the block's exits.
- Or its `translateIR` emits them as bIL, typed values the same on every host: operations, the guest's registers, the x87 stack, the instructions' memory operands and the block's exits. bIL is used wherever bJIT lifts guest code: lowered or interpreted. Code translated directly takes only `translate`'s, and leaves the instructions of a rule that has only bIL as they are. bIL of the wrong types is not used, and the instructions are translated as they are.
- Rules are added and removed at any time with `addTranslationRule` and `removeTranslationRule`, which drop the translations they change. Removal waits for the translations in progress, so that a rule's code can then be unloaded.

AsmJit, Zydis and Zycore are shared libraries shipped beside bJIT, which rules link with it.

### Code tools

The Recompiler also:

- writes guest code and translates it again (`writeCode`), and drops translations on request (`retranslate`);
- finds the guest instruction behind translated host code, and the translation of an address;
- disassembles guest instructions;
- starts a watched guest instruction's translations with a five-byte patch point, and reports each one before any thread runs it, for a hooking library such as safetyhook to place a mid-function hook there.

For profiling, bJIT writes a perf map of the code it translates, which perf and other profilers read. Each guest instruction is named by its address, with the write marks, return checks and indirect lookups its translation adds, and the blocks' indirect entries and the execution stubs are each named apart, so that a profile tells the guest's own work from bJIT's.

### Interpreting

`setExecutionMode(ExecutionMode::Interpreted)` (`<bjit/Execution.hpp>`) has bJIT lift guest code to bIL and interpret it instead of translating it, for every thread from then on. It is off by default and much slower, and it is there to check the lifter on whole games before code is generated from bIL. Interpreted blocks are cached and invalidated like translated ones. They go through the same bound calls and instruction hooks, and a guest access that faults stops its thread at the instruction that made it. They have no host code, so watches report no patch points for them, and only translation rules' bIL applies to them.

`ExecutionMode::Lowered` runs host code lowered from each block's bIL, as [docs/lowering.md](docs/lowering.md) describes, on amd64; on a host without a lowering the guest's run fails with `ErrorCode::Unsupported`. The lowering is being built in steps, each correct on its own. A repeated MOVS or STOS is one bIL copy or fill of its elements, which its handler makes whole and amd64 lowers to the host's `rep movs` and `rep stos` where guest addresses are flat, not a pass of its block for each: DF's bit picks the direction, and ESI and EDI are where the host's run leaves them. Every block is lowered, and every operation has a generic form, a call to the interpreter's handler for it, so a lowered guest leaves exactly what an interpreted one does. The steps replace generic forms with the host's instructions: so far constants, guest state of the integer types and of flags, `add`, `sub`, `mul`, `and`, `or`, `xor`, `not` and `neg`, shifts and rotates by a constant, extensions and truncation, `extract` and `insert`, the integer comparisons, the carry and overflow flags, `select`, integer loads from and stores to guest memory, jumps, calls, branches and conditional exits, which the dispatcher links to the next block's code, returns and indirect branches, which find theirs in the table of indirect entries, and the exits and stops that leave through the dispatcher, the guest's general registers in the host's through a block and its linked exits, and a block's other values in the host's registers between instructions, stored to the frame where a register is needed for another, at calls and where the block's ways meet. `setLoweringOptimizations` switches each of the lowering's optimizations off, which leaves the code under it: without `LoweringOptimization::Forms`, every operation is its handler's call again, and without `LoweringOptimization::Flags`, every condition is a value in a register before anything reads it. `setLoweringExpansion(LoweringExpansion::All)` has the lowering rewrite every operation it has an expansion for into simpler bIL first, as a host without instructions for them needs, the flags of each kind for now: for checking the expansions on amd64, with the flags an instruction leaves undefined then clear in the interpreter too ([docs/semantics.md](docs/semantics.md), section 7). Lowered blocks go through the same bound calls, instruction hooks, watches and translation rules' bIL, and a guest access that faults stops its thread at the instruction that made it. `LogCategory::Lowering` tells what each stage made of a block.

`setCoherenceReference(CoherenceReference::Interpreted)` checks lowered blocks against the interpreter as the guest runs. Before a block's first runs, the interpreter runs it on a copy of the thread's state, its stores journaled and undone; after it, each slot of guest state and each byte stored that differs is logged (`LogCategory::Coherence`) and made the interpreter's, so the guest runs on as the interpreter would have it. A block is linked once it has been checked, and runs on unchecked. A run that is checked comes back to the dispatcher wherever it leaves for, a return's or an indirect jump's address too, which finds no block in the table of indirect entries then, so that a block is checked where it ends. Blocks with a hooked instruction are not checked, nor what bIL does not keep, MXCSR's exception flags; every other slot is, the flags the i386 leaves undefined and the x87 registers tagged empty among them. `coherenceChecks` counts the runs checked and `coherenceDifferences` those that differed. It finds where the lowering differs from the lifter's meaning on whole games.

`setBlockComparison(BlockComparison::Direct)` translates each block lowered directly too, discards that code, and logs (`LogCategory::Comparison`) a `warning: ` where the lowered code covers other guest instructions or is larger, and a `notice: ` where it is smaller, which is most often only tighter code. It finds where the lowering emits worse code than the direct translator on whole games.

### Magnum

Magnum, bJIT's optimizer (`<bjit/Magnum.hpp>`), makes blocks run faster on the host without changing what the guest sees, and does nothing else. It owns three things: bIL's passes, when blocks are optimized, and the rewrites of the direct translator's code. Choosing, ordering and encoding host instructions, and assigning their registers, is the lowering's, which starts from the block Magnum's passes leave. The name is a revolver's.

Its passes optimize bIL, the intermediate language blocks are lifted to (see [docs/bil-proposal.md](docs/bil-proposal.md)), and know no host. They forward guest state from where a block writes it to where it reads it and memory from where it is stored to where it is loaded, simplify what other operations already compute, and remove state nobody reads before it is written again and operations whose values are unused. On BLACK they remove 31% of the lifted operations. The interpreter and the lowerings run them.

Its rewrite of the direct translator's code repairs store forwarding on the guest's stack. Code built for the console often writes a vector's lanes one at a time and reads them back with one 16-byte load, which stalls on the host. Magnum keeps the stores, copies their values into registers the guest does not have, and builds the load from them.

| Mode | Behaviour |
| --- | --- |
| `Mode::AtTranslation` | The default: optimizes blocks as they are first translated |
| `Mode::Off` | Translates blocks as they are |
| `Mode::InBackground` | Optimizes only the hot ones, on a thread of their own |

In the background mode, blocks are first translated as they are and count their entries, with three instructions that leave the flags alone. The optimizer translates those entered often again and puts them in place of the running ones, which threads still in them finish. `magnum::setMode` sets the mode.

### Logging

`Recompiler::setLog` sends what bJIT does to a sink of the embedder's, by category: translations, Magnum's rewrites, dropped translations and linked exits.

A category that is off costs nothing but a check. Builds without the `BJIT_LOGGING` option, which only debug builds have by default, leave out the categories that come for every block (`FrequentLogCategories`: translations, Magnum's rewrites, linked exits and the lowering's stages) and keep those that come seldom or only in a mode chosen for them: dropped translations, coherence and comparison. `builtLogCategories` says which a build has.

`translationThroughput()` (`<bjit/Throughput.hpp>`) counts what every thread translated: blocks, guest bytes and time, whole and by stage (decode, lift, Magnum, prepare, the lowering's stages and their checks, encode or the direct translator's re-encoding, placement). Each thread counts in counters of its own, at a clock read between stages, a fraction of a percent of the translation's time and nothing in translated code. `LogCategory::Throughput` has a line of what was translated since the last, at most once a second, in every build, and `bJITBenchmark` prints the breakdown of the macro program's first pass.

### With a kernel

[bKRNL](https://github.com/raonygamer/bKRNL) is the kernel built on bJIT. With bKRNL and [bRunner](https://github.com/raonygamer/bRunner), which replaces the game's Direct3D, DirectSound and XInput libraries, BLACK plays its videos, its menus and its gameplay.

Without a kernel, `run()` starts the entry point with a minimal stack and control region; BLACK then stops at its first kernel call, `PsCreateSystemThreadEx`.

The shared library is `libbJIT.so` on Linux and `bJIT.dll` on Windows.

## aarch64

bJIT also translates to aarch64, on Linux and Android, one guest instruction at a time and without an intermediate form. It covers i386 code with x87, MMX and SSE.

> [!NOTE]
> BLACK runs on it in bRunner's Android build, at about 120 frames a second on a Snapdragon 8 Elite phone. The translation is a first one, though: direct, unoptimized, and to be replaced by one through an intermediate form.

### Tested on

bJIT's own tests pass on aarch64, with guest addressing at fixed addresses and based:

- on 4 KB pages, on Android;
- on 16 KB pages, on Debian's 16 KB kernel under QEMU, which runs bJIT's code patches correctly only on single-threaded TCG (`-accel tcg,thread=single`).

### Translation

- **Registers.** The guest's registers stay in host registers.
- **Memory.** It is addressed through a base register, with every address zero-extended from 32 bits.
- **Flags.** The carry stays in the processor's own flag, inverted after a subtraction where aarch64 leaves it so, and the parity in a register. Only the flags read afterwards are computed.
- **Ordering.** Guest stores and loads that do not go through ESP or EBP are ordered with barriers, as the i386 orders them.
- **Locked instructions** use the processor's atomics (LSE) where it has them, and exclusive loads and stores where it does not.
- **Control flow.** Calls, returns, indirect branches, block linking, hooks, watches and write marks work as on amd64; a patch point is a 4-byte NOP.
- **Code placement.** Translated code goes near bJIT's own where there is room, and anywhere above the guest's 4 GB where there is not, as in an Android app's process. Blocks then reach the stubs through the thread's context, and a link to a block beyond a B's 128 MB goes through a load of its address and a BR beside the jump.
- **Android.** bJIT also runs in an app's own process.

### Floating point and vectors

- XMM registers stay in host vector registers, as do MMX ones.
- The x87 registers are held in the context as doubles. Arithmetic and square roots round to the control word's precision: 24 bits as Direct3D sets it, or FP64's 53 bits for double and extended, keeping the x87's exponent range. The rounding control applies where the x87 gives integers.
- What aarch64 has no instruction for, such as FSIN and FPATAN, and the 80-bit formats, run as host functions.
- MXCSR's rounding and flush to zero set the processor's.
- MINSS and the others take NaN, and conversions that do not fit give the integer indefinite, as the i386 does. RCPSS and RSQRTSS compute exactly what the i386 estimates.

### Not yet

- Not translated: ENTER and CPUID, instructions that read the auxiliary carry, SSE2 and later, and locked accesses not aligned to their size, which fault.
- Magnum is amd64 only. aarch64's direct translator does not apply translation rules, in either form, yet.

## Layout

| Path | Contents |
| --- | --- |
| [bJIT/](bJIT/) | The library: static (`bJIT::bJIT`) and shared (`bJIT::Shared`) |
| [runner/](runner/) | `bJITRunner <default.xbe> [--dump-translation FOLDER]`, linked statically against the library |
| [tests/](tests/) | Unit tests on a synthetic XBE, no game media needed; `--based`, `--magnum`, `--interpreted`, `--lowered` and `--coherence` rerun them with based addressing, with Magnum, interpreted, with every block lowered from bIL, and with lowered blocks checked against the interpreter, skipping those that check what that mode does not emit; `--without=<name>` switches an optimization of the lowering off, `--with=<name>` one on. `tools/check-modes.sh` runs every mode and compares what each test's guest left. `--replay=<folder>` runs no test: it replays a folder of blocks a coherence check captured, lowered against the interpreter |
| [benchmarks/](benchmarks/) | `bJITBenchmark`: micro kernels of guest code patterns, and a macro program of tens of thousands of random functions over 32 MB of data that misses the caches; `--only NAME` for some kernels, `--lowered`, `--without=forms` or `--without=flags`, `--coherence` (lowered blocks checked against the interpreter, logged to stderr), `--compare-blocks` (lowered blocks' code compared with their direct translation's, logged to stderr), `--functions`, `--seed`, `--scale`, `--dump-translation FOLDER`. `baseline-amd64.txt` holds the direct amd64 translator's results, which the bIL lowering is measured against |
| [cmake/](cmake/) | Dependency setup and toolchains |
| [vendor/](vendor/) | Zydis and AsmJit submodules |

`--dump-translation FOLDER` (`Recompiler::setTranslationDump`) writes each translation to a folder of its own, named after its entry (`0x00011370`, `0x00011370.2` for the next): `source.asm`, the guest's code; `lifted.bil` and `optimized.bil`, its bIL before and after Magnum's passes; and `target.asm`, the host's code. Each instruction names its lines in the other files by `file:line`. `linkings.json` lists every translation with the guest addresses it exits to, and every exit linked to another translation as the guest ran. A thread of its own writes them; past 256 MB waiting, blocks are dropped and counted in `dropped.txt` rather than make translation wait for the disk.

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
| `linux-aarch64-debug` | Linux on aarch64, built on amd64 | Ninja, `aarch64-linux-gnu-gcc` 14 or newer with its glibc |
| `android-aarch64-debug` | Android on aarch64 (API 31 or newer), built on amd64 | Ninja, the Android NDK, `ANDROID_NDK_HOME` set to it |

### Tests on Android

Android builds link the NDK's `libc++_shared.so`, so that bJIT and the program that embeds it share one C++ runtime.

1. Copy `libc++_shared.so` from the NDK's sysroot (`toolchains/llvm/prebuilt/linux-x86_64/sysroot/usr/lib/aarch64-linux-android`) beside the build's `bin` folder.
2. Push them to `/data/local/tmp`.
3. Run the tests there through `adb shell`, with `LD_LIBRARY_PATH=.`.

### Tests on aarch64 Linux without glibc

On an aarch64 machine with no glibc of its own, the Linux build's tests run from its `bin` folder, with the cross toolchain's `ld-linux-aarch64.so.1`, `libc.so.6`, `libm.so.6`, `libstdc++.so.6` and `libgcc_s.so.1` copied into a `lib` folder beside it:

```sh
./lib/ld-linux-aarch64.so.1 --library-path ./lib ./bJITTests
```

## Embedding

```cmake
add_subdirectory(external/bJIT)
target_link_libraries(your_target PRIVATE bJIT::bJIT)
```

- The parent project must target amd64 or aarch64 and build position-independent executables, so that nothing of its own loads below 4 GB, where guests run at their own addresses.
- When embedded, only the static library is built; set `BJIT_BUILD_SHARED=ON` to add the shared one.

## Contributing

Read [AGENTS.md](AGENTS.md) and [CONVENTIONS.md](CONVENTIONS.md).

## License

bJIT is released under the [MIT License](LICENSE). Its vendored dependencies keep their own licenses: [Zydis](vendor/zydis/LICENSE) and Zycore are MIT, [AsmJit](vendor/asmjit/LICENSE.md) is Zlib.
