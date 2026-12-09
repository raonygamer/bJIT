# Proposal: bIL, an intermediate language for bJIT

Status: accepted; steps 1 and 2 of the migration are built, in `bJIT/src/bil/` and `bJIT/src/lift/i386/`. Name: **bIL**.

## Why

The A64 backend translates one decoded i386 instruction at a time, straight into A64 (`bJIT/src/translate/aarch64/`). It reached its goal: BLACK plays on the phone. Its limits are structural, not a matter of tuning:

- **Every instruction stands alone.** The x87 stack lives in the context, so each FPU instruction loads and stores memory. Flags are computed per instruction, with only a liveness mask to skip some. Addresses are recomputed per access.
- **Ordering is paid per access.** Every load or store not through ESP or EBP carries a `DMB`, because nothing knows which accesses can be relaxed.
- **Rules are x86 code.** `TranslationRule` hands rules an x86 AsmJit assembler. bFoundry's two rules (`FloatToInteger`, `SineCosine`) therefore don't exist on A64, and every future rule would need a twin per architecture.
- **Magnum is x86 only.** Stack forwarding and the mark merging in `MarkPlan` are built around x86 re-encoding.
- **Testing needs the phone.** The A64 code can only be checked on ARM hardware or under QEMU.

An IR between decoding and emission addresses all five.

## Scope

**In scope:** a block-level IR, an i386 front end that produces it, optimization passes over it, and four back ends that lower it: amd64, aarch64, i386 and aarch32. Every host goes through the IR, so that Magnum's rewrites and translation rules are written once, against the IR, and work everywhere. This replaces both `translate/aarch64/` and `translate/amd64/`.

The cost is on amd64, where today most title instructions are re-encoded as they are, which is close to native. The amd64 back end must keep that quality: lowering must be coherent, putting IR that came from one i386 instruction back as that instruction, with native flags, wherever no pass changed it. See [amd64 back end](#amd64-back-end).

Translation time is not a concern. Blocks translate once, in bursts at level entry, which BLACK already stalls through, and the direct translators show no stutter even at -O0 on the phone. The IR spends its budget on the code it produces, not on translating fast: passes may take the time they need.

## Where it sits

```
XBE bytes ─► decode (Zydis, unchanged) ─► DecodedInstruction block
                                             │
                    rules (IR-emitting) ─────┤
                                             ▼
                                  lift: i386 → IR            lift/i386/
                                             │
                                  passes                      bil/passes/
                                             │
          ┌───────────┬───────────┼───────────┬───────────┐
          ▼           ▼           ▼           ▼           ▼
        amd64      aarch64      i386      aarch32    interpreter (tests only)
        lower/<architecture>/            bil/Interpreter.cpp
```

The IL itself lives in `bil/`. Lifting lives in `lift/i386/`, named for the title's architecture; lowering in `lower/amd64/`, `aarch64/`, `i386/` and `aarch32/`, named for the host's. `translate/` keeps what every host shares: the `Translator` that lifts, runs the passes and lowers, `CodeCache`, `BlockLinker`, rules and watches.

These stay as they are: decoding, block boundaries, `BlockLinker`'s linkable jumps and indirect table, the return frames and checks, the execution stubs, hooks, watches, invalidation, and `CodeCache`. The IR only changes how a block's body is produced.

## The IR

**Unit:** one block, as `Translator::decode` already delimits it. Traces across linked blocks can come later; the IR doesn't preclude them.

**Form:** SSA values in one list per block, with no control flow inside the block except side exits. Conditional moves cover the i386's in-block selects (CMOVcc, SETcc, ADC chains). Cold paths (division faults, return misses, unlinked calls) are side exits with their own state snapshot, as they are today.

**Types:** `i1`, `i8`, `i16`, `i32`, `i64`, `f32`, `f64`, `v128` and `f80`, the x87's extended format. The lifter emits x87 values as `f80`, and each lowering chooses how to compute them: on the host's x87, as exact `f64`s where it can prove them so, or approximated. The interpreter computes `f80` with `bil::Float80`, in 64-bit integers, so that every host gives the bits an x87 gives; `long double` is no `f80` on most hosts and serves only as the test's oracle on x86.

**Rounding environment.** A float op that rounds (`fadd`, `fsub`, `fmul`, `fdiv`, `fsqrt`, `fconvert`) takes the environment it rounds in as its last operand: for an `f80` the x87's control word, whose precision control sets the significand's width, its exponent's range kept, and whose rounding control the rounding; for an `f32` or `f64` MXCSR, whose rounding control, DAZ and FTZ it follows. Results round once. The lifter passes the title's control word or MXCSR, so the IR says exactly what the title's code does, and a lowering can run an op on the host's unit where the host's environment is the title's.

**No x86 in the IL.** bIL names no register, flag or instruction of any architecture. Everything specific to i386 lives in two places outside it: the lifter, which says what each instruction does in generic ops, and each lowering's state map, which says where each piece of title state lives on that host.

**Title state** is a set of numbered **slots**, declared by the lifter in a state layout: each slot's type, size, and place in the context. To bIL, slot 3 is an `i32` slot; only the i386 lifter's layout calls it EBX. State is accessed only through explicit ops, so passes can reason about it:

| Op | Meaning |
| --- | --- |
| `getstate s` / `setstate s, v` | a slot's value |
| `getstateat base, i` / `setstateat base, i, v` | a slot of an array of slots, at a computed index; a pass resolves indices that turn out constant |
| `extract v, offset, width` / `insert v, offset, width, part` | bitfields, for state narrower than its slot |

How the i386 lifter uses them:

- **Registers:** EAX…EDI are eight `i32` slots; AL, AH and AX are extracts and inserts on them.
- **Flags:** CF, ZF, SF, OF and PF are `i1` slots, DF one more. Arithmetic ops can produce a carry and an overflow alongside their result, and there are generic compares and `popcount`; the lifter computes each flag from those and stores it. A flag nobody reads is a dead store that a generic pass removes. EFLAGS as `pushfd` sees it is packed from the slots with ordinary bit ops.
- **x87:** the stack is an array of eight `f80` slots indexed by TOP, which is a slot too. Precision and rounding control are the control word, the environment of each op that rounds.
- **Vectors and control:** XMM0–7 are `v128` slots, MM0–7 `i64` slots; MXCSR and the FPU control word are slots.
- **Segments:** an FS-relative access is an add of the KPCR, which the lifter reads from its slot.

**Names.** bIL's own names are all lowercase, with no separators within a name: `getstate`, `roundfloat`, `add.i32`, and its slots `s0`, `s1`… In C++, opcodes are an enum like any other. The printer shows bIL's own name beside the layout's, so logs stay readable without the IL knowing any: `%4 = getstate s3 (EBX)`, `setstate s9 (ZF), %7`. The names come from the lifter's layout; the IL stores only slot numbers.

**Memory:** `load`, `store`, `atomicrmw` and `cmpxchg`. Each carries a width, an address value, and an **ordering class**:

- `Local`: the stack and frames (ESP- and EBP-based). Never ordered, as today.
- `Shared`: anything else. Ordered as x86 TSO requires.
- `Device`: reserved for MMIO-like regions, should they ever matter.

A store's write mark is an attribute, not separate code, so a pass can merge marks for the same page as `MarkPlan` does on amd64.

**Exits:** `jump addr` (linkable), `indirect v`, `call addr` and `callindirect v` (which push the return frame; the block continues at the return check), `return release`, `stop reason`, and `exit addr` (to the dispatcher).

**Barriers:** an instruction that is hooked or watched starts with `barrier`. Every value held in a host register is written back to its home before it, and nothing is assumed after it. This is exactly today's `DecodedInstruction::barrier()` contract.

**Host calls:** `callhelper fn, args` for what has no inline lowering (FSIN, FPATAN, 80-bit loads and stores, CPUID).

## Front end

There's one translation function per instruction group (`Arithmetic.cpp`, `Shift.cpp`, `String.cpp`, `X87.cpp`, `Vector.cpp`, `Control.cpp`), each turning a `DecodedInstruction` into IR. The semantics are those already written and tested in `aarch64/BlockBuilder*.cpp` and `amd64/Translator.cpp`, moved from A64 instructions to IR ops. The behaviours found along the way carry over as IR rules:

- x87 precision control: the control word is the environment of the ops that round, which round once to its precision, keeping f80's exponent range.
- Parity across blocks, CF inverted after subtraction (an A64 lowering detail, no longer the front end's concern), and the `FNSTSW`/`TEST` idioms.

## Passes

The passes are Magnum's, in `magnum/`: each takes a lifted block and gives back an equivalent one, bIL to bIL, for every host, and the lowerings never re-derive what they found. The first are state forwarding (a `getstate` after a `setstate` or `getstate` of the slot is the value it saw, up to a barrier), dead state (a `setstate` that nothing reads before the slot is written again, or before an exit where it is dead) and dead ops. Barriers, side exits and instructions given the generic lowering (see the amd64 back end) bound what they assume.

Ordered roughly by expected gain on BLACK, from the 2026-12-08 phone profile:

1. **State arrays in registers.** Within a block, TOP is known after the first FPU instruction, so the x87 stack's `getstateat`/`setstateat` resolve to fixed slots, and those slots become plain SSA values in FP registers. The context is written only at exits and barriers. This is the largest single cost on aarch64 today (`sin`/`cos` alone were 4.4% of title time on amd64).
2. **Dead state elimination.** A slot written and written again before anything reads it, or never read before the block ends and the next block overwrites it, is never computed: flags nobody reads cost nothing. This generalizes the current flag liveness mask. Lowerings recognise flags computed from one operation and branched on, and emit one compare and branch.
3. **Ordering elision.** `Local` accesses carry no barrier. For `Shared` accesses the back end picks the cheapest correct lowering by capability (below), and adjacent `Shared` accesses share one barrier where TSO allows it.
4. **Register state promotion.** Guest registers stay pinned to W19–W26 as now, so this mainly removes redundant extract and insert ops on partial registers, and redundant address arithmetic.
5. **Write-mark merging.** Port `MarkPlan`: stores to the same page in a block mark it once.
6. **Constant and address folding**, including FS-relative accesses to the KPCR.
7. **Stack forwarding.** Magnum's amd64 rewrite, expressed once on IR. It matters less on aarch64, which forwards narrower stores better, so it's optional.

## Back ends

All four keep the title's state in today's fixed homes for their host, so the execution stubs, hooks and the context layout don't change, and each emits through AsmJit's assembler for its architecture. Linkable jumps, literal pools, return checks and the far-branch scheme carry over from the current translators.

### amd64 back end

A block is lowered whole, after Magnum's passes: its values get host registers from an allocator, and title state is at its homes only where something outside the block's code can see it.

- **Homes.** Title registers in the host's, ESP in R9; the flags in RFLAGS; the x87's registers, TOP and tags in the host's x87, C0–C3 and the MMX registers in the context, where bIL's slots have them, the control word and MXCSR in the host's (`execute/amd64/FloatState.hpp`); XMM0–7 in the host's XMM0–7, as `amd64/Translator.cpp` keeps them now. Title state is at its homes where the block is entered, at every way out (jumps, side exits, calls, stops) and at barriers. In between, a slot's current value is wherever the allocator put it, and a home register whose slot is dead or held elsewhere is an ordinary register.
- **Faults.** A fault in title code stops its thread, and the embedder reports it: EIP is exact, from the code map, and the registers are reported as they are found. Values may therefore be away from their homes across accesses that can fault, with no maps to recover them.
- **Selection.** Patterns turn the block's ops into a list of host instructions on virtual registers: a tree of ops into one instruction, with constants, loads and address arithmetic folded into its operands, as the per-instruction selector does. Each entry says what it reads, writes and clobbers, which flags it defines, and which fixed registers its operands need: EDX:EAX for MUL and DIV, CL for shift counts, ESI, EDI and ECX for string instructions, R14 for indirect targets. The flags the lifter computes from a result are the host instruction's.
- **Allocation.** A block is straight-line code with side exits, so liveness is one backward walk and the allocator is a linear scan in order. Every host general register is allocatable but RSP, R15 (the context), R10 (the write-mark map) and R12 where addresses are based, and every XMM register. A value hints at the home of the slot it is written to last, so that an instruction no pass changed comes out as itself (`add eax, ebx` stays `add eax, ebx`). A value with no hint, or whose hint is taken, gets a register that is no slot's home first (R11, R8, R13, R14, then R12), so that homes stay free for the values written to them. A store's marks clobber R8 and R11. Spills go to the context's value cells, each taken again once its value dies; where a block would hold more values at once than there are cells, the instruction there gets the generic lowering. At each way out, one parallel move puts every slot's value home, in the side exit's own cold code for a side exit.
- **Flags.** RFLAGS is tracked flag by flag, by the value each holds. Code the lowering adds (moves, spills, address arithmetic, write marks) never changes it: MOV, LEA, SHRX. A flag needed after RFLAGS lost it is kept by SETcc and tested again; until that is built, the title instruction whose code lost it gets the generic lowering instead.
- **Generic lowering.** An instruction no block pattern takes yet runs as the per-instruction lowering runs it: by its patterns, or op by op. Its inputs come home before it, its outputs are at home after it, and the registers it uses are clobbered. Magnum leaves its ops alone and forwards nothing into it. This is how the block patterns grow without a block ever failing, and the op-by-op lowering stays as the way to run what is rare.
- **Check:** the IR path must match today's code size and speed on the bJIT benchmarks and in BLACK's uncapped frame rate before the direct translator is deleted.

### aarch64 back end

**Register allocation.** Title state keeps today's fixed homes (`aarch64/Registers.hpp`), so stubs, hooks and the context layout don't change. Temporaries get linear-scan allocation over X0–X11, X13, X16 and X17 and V0–V15 (callee-saved V8–V15 become usable only if the stubs save them). x87 values from pass 1 take V0–V15 too; across helper calls they spill to the context.

**Lowering by capability** (`HostFeatures`, detected at run time; never assumed):

| Need | Preferred | Fallback |
| --- | --- | --- |
| TSO loads and stores | FEAT_LRCPC2: `LDAPUR`/`STLUR`, unaligned within 16 bytes with FEAT_LSE2 | `DMB ISHLD` after loads, `DMB ISHST` before stores, as now |
| Locked RMW | FEAT_LSE atomics | LL/SC loops |
| Carry inversion and 8/16-bit flags | FEAT_FlagM: `CFINV`, `SETF8`, `SETF16`, `RMIF` | explicit bit work |
| Rounding and conversions | FEAT_FRINTTS where it fits | today's sequences |

The 8 Elite has all of these. Phones and boards without them still run, slower.

### 32-bit hosts: i386 and aarch32

For 32-bit x86 and ARM processes. On i386 most instructions lower to themselves, as on amd64; aarch32 lowers as aarch64 does, with A32/T32's narrower registers and NEON. Both have fewer registers than the title's state wants, so title registers live in the context and the back end allocates over the host's, as the aarch64 back end does for temporaries.

**The address space.** The title expects fixed addresses in the low 4 GB: the XBE at 0x10000, its allocations, and physical memory seen at 0x80000000 and up. In a 32-bit process the host's libraries, stacks and drivers live in that same 4 GB, and a base can't move the title aside, because a 32-bit address plus a base wraps. So on 32-bit hosts, memory ops translate the title's address into the host's: the title's regions are mapped where the host has room, and each `load`, `store`, `atomicrmw` and `cmpxchg` lowers through a region lookup.

The IR makes this cheap and contained:

- **One place.** Every title access is an explicit memory op, so the translation is one lowering step on 32-bit back ends, not a change to every instruction. 64-bit hosts keep identity or based addressing and pay nothing.
- **Folded where it's known.** Stack and frame accesses (`Local`) and accesses through a constant or a register a pass has already bounded resolve to their region at translation time, leaving a plain add. Only accesses through unknown pointers pay for the lookup.
- **Coarse regions.** The Xbox's layout has a few large ranges (the image and its allocations, the physical windows, the stack). A small table indexed by the address's top bits holds each range's host offset.
- **Fewer collisions to begin with.** The physical windows at 0x80000000 and up all see the same 64 MB of RAM, so they fold onto one host mapping.

This is a change to bJIT's execution model, where title addresses are process addresses. It applies only on 32-bit hosts, which can't hold the title's layout otherwise. Host code that reads title memory through `toPointer` and `load` goes through the same table there.

## Core passes and rules

What bJIT guarantees is expressed in bIL by **core passes**, which every translation runs, so that each lowering only selects host code for it and no host reimplements it:

- **Write marks.** After lifting, a `mark` op (address and size) follows each store that can reach tracked memory; the ported `MarkPlan` merges marks on one page and drops those of `Local` stores. `trackTitleWrites` promises that every title store is reported, so marks never depend on a rule.
- **Address translation.** Title addresses become host addresses: nothing with identity addressing, the title's base with based addressing, which lowerings fold into their addressing modes, and the table lookup on 32-bit hosts, which accesses to one page in a block share.
- **Dead state and flags**, **x87 TOP resolution** and **stack forwarding** (Magnum), as under Passes.

**Rules** are the passes bFoundry supplies: what is known of one title, its routines, races and idioms. They run through the same pass interface as the core ones and see their ops, `mark` too; a rule may remove marks where it knows the memory is untracked, at its own risk, but nothing correct depends on a rule existing.

Lowering selects host code for the result as close to the original as the host allows: title state pinned in the host's registers, values in registers within the block, flags kept in the host's flags register while they live, memory operands folded, and one host instruction where one i386 instruction's ops allow it. A helper call is only for what is rare: transcendentals, 80-bit formats and the like.

## Translation rules

`TranslationRule::translate` gets an IR emitter alongside the x86 one:

- A rule implements `translateIR(IREmitter&, count)` and runs on every host.
- The current x86 `translate` stays for amd64-only rules during migration, then goes.
- bFoundry's `FloatToInteger` and `SineCosine` move to IR first: they're short, and they prove the path.

*Implemented:* `IREmitter` is a `TranslationContext` that builds typed `IRValue`s: constants, integer and float operations, selects, conversions, rounding, the title's general registers, the x87 stack, memory operands of the rule's instructions, and the block's end through `jumpTo` or `returnFromFunction`. Both forms return whether they translated; a rule may have either or both. The lifter lifts a rule's IR in place of its instructions, wherever it lifts: interpreted, in lowered blocks, and on amd64 where the x86 form declines (as `FloatToInteger`'s does without SSE3), through the op-by-op lowering. IR of the wrong types, or that does not end a block its last instruction ends, is rolled back and the instructions are translated as they are. `RuleTest` checks each case in every mode.

This is a public API change in bJIT, so it follows the usual rule: bRunner and bFoundry are updated in the same change.

## Testing without the phone

An **IR interpreter**, built on every host, runs a block's IR against a `ThreadContext` and title memory. With it:

- **Front-end correctness** is checked on the desktop. `SemanticsTest` and `FloatingPointTest` run three ways: native amd64 (the reference), IR interpreted, and aarch64 (on the phone or in the 16 KB VM).
- **Differential testing:** random instruction sequences run natively and interpreted, with the results compared. Most front-end bugs then never reach the phone.

The interpreter is also an **execution mode**, off by default, for fun and as a reference: with it, bJIT lifts each block and interprets it instead of lowering it, and so runs a whole title, BLACK included, with nothing generated at all. It runs one handler per op from a dispatch table, as an execution unit dispatches, never one `switch`. The dispatcher keeps the lifted blocks in a cache invalidated as translations are; title calls to bound host functions, hooks, watches and host calls into title code go through the same paths as translated code. Expect it to be slow, likely tens of times slower than translation; how slow is the point. Translation stays the default and the only mode BLACK ships with.

## Migration

Every step keeps all tests passing on amd64 and aarch64. The title runs interpreted before any lowering exists, so that the lifter is checked against the whole game before code generation can add bugs of its own.

1. **IR core:** types, ops, a builder, a verifier, a printer for logs and code maps, and the interpreter. No translator uses it yet. *Done.*
2. **i386 lifter for integer code** (the old Milestone 1 set), checked through the interpreter against native amd64. *Done:* `LiftTest` runs each case natively and lifted, from four sets of registers and flags, and compares registers, defined flags and memory.
3. **x87, SSE and MMX** lifting. *Done:* `X87.cpp` and `Vector.cpp` lift every x87, SSE and MMX instruction the aarch64 translator takes, with its semantics: x87 registers as f80s, rounding in the control word, their tags kept as the i386 keeps them (a slot of eight bits, which `FXAM`, the environment's tag word and the amd64 lowering's native x87 rely on, and passes may use as which registers are dead), XMM registers as v128s, MMX ones as i64s apart from the x87's, scalar SSE arithmetic in MXCSR, MXCSR's rounding control for conversions. Neither keeps exception flags. `LiftTest` checks them against the host's x87 at every precision and rounding control (transcendentals as doubles), SSE in each MXCSR rounding and under DAZ and FTZ, and MMX; `Float80Test` checks `Float80` against the host's x87 bit for bit.
4. **The interpreter's execution mode**: the dispatcher lifts and interprets blocks instead of translating them, through the same host-call, hook and watch paths. A title access that faults must stop the thread as translated code's does, at the access's source instruction, rather than crash the host: the fault handler has to know interpreted accesses too. BLACK runs interpreted on amd64; translated code on the side stays the reference for differential checks. *Implemented:* `setExecutionMode`, with blocks cached as translated ones are and a fault recovery armed only while the interpreter runs; the unit tests pass interpreted (`--interpreted`), except those that check translated code, which skip. BLACK runs interpreted through its menus and first level, at 4 to 8 fps in the level in a release build.

Each lowering replaces its host's direct translator in place, with no switch between them: it is built beside the translator, switched in once the unit tests and `LiftTest` pass through it, and measured against the baseline recorded before the switch. The old translator stays in git history.

5. **amd64 lowering**, in three parts:
   1. every op lowered one by one, with a test switch that forces it on every block, so that the unit tests and BLACK run fully lowered. *In progress:* `lower/amd64/InstructionLowering.cpp` lowers one instruction at a time, title state at its homes before and after. Within the instruction, values live in the context's cells as the interpreter keeps them, the flags in an image of RFLAGS, and the floating state in an FXSAVE image, with the x87 registers in physical order. State, integer, memory and control ops have code of their own; every other op runs its interpreter handler through a helper stub, so float and vector semantics are not written twice. `ExecutionMode::Lowered` (tests' and bRunner's `--lowered`) lowers every instruction the lifter takes and leaves the rest re-encoded. The unit tests pass lowered, LiftTest's native side included, apart from the re-encoding tests (Magnum, code-map spans), which skip.
   2. pattern selection: the ops of each instruction lowered by patterns into host instructions as close to the title's as the homes allow, rather than re-encoded. *In progress:* `lower/amd64/Selector.cpp` plans every host instruction of a title instruction before it emits any, and gives up, having emitted nothing, where no pattern takes an op, which part 1 then lowers. A pattern takes a tree of ops into one host instruction, with getstates, constants, loads and address arithmetic folded into its operands; the flags the lifter computes from a result, which `bil::matchFlag` recognizes, are those of the host instruction computing it (a table of forms), and conditions become condition codes. Scalar and packed SSE are their host instructions by tables of forms on the XMM registers. A string instruction, lifted as one pass per element, is recognized whole by `lift::matchString` and runs as the host's, `REP` and its range of write marks included, as the direct translator ran it. An x87 instruction is recognized whole by `lift::matchX87`, from its TOP move, the registers it writes, its stores, its condition codes and its tags, which must be what the host's instruction does to them, and runs on the host's x87, where the title's stack and tags are. ROL and ROR by a constant are forms of their own, as CF and OF of the rotated result say; shifts and rotates by CL are the host's too, whose flags stay as they were where the count is zero, as the lifter's selects say. MUL and IMUL into EDX:EAX and DIV and IDIV of it, by a 32-bit register, recognized whole by `lift::matchWide`, are the host's, which leaves the flags x86 leaves undefined as it does, a division's #DE fault the title's through the fault handler. CDQ, LAHF, CMOV from memory and FS-relative accesses, through the KPCR from its home, are forms of their own. MMX instructions are the host's on the title's MM registers, which are the host's, by tables of the ops the lifter writes them as on a vector's low quadword (binary ops, unpacks, packs, shifts, moves); their TOP of zero and full tags are the host instruction's. COMISS and UCOMISS are a flags group of their own; SHUFPS, CMPPS, CMPSS, UNPCKLPS and UNPCKHPS, MOVMSKPS, the quadword moves and CVTPI2PS, CVTPS2PI and CVTTPS2PI are forms in `setVector`, `setMMX` and the stores. On the benchmarks' integer, memory, branch, call, string, SSE and x87 kernels the selected loops are the direct translator's instruction for instruction, and the blocks around them a little smaller;
   Measured on 2026-12-08 (release, one core), part 2 runs the micro kernels as fast as the direct translator; the macro program's warm passes take 6.0 ms against 5.3 ms, and its first pass, translating, 2.2 times as long. One instruction at a time, no value outlives its instruction, so title state goes home between every two. That is what part 3 is for.
   3. **whole blocks:** Magnum's first passes on the lifted block, checked interpreted on the tests and BLACK. *Passes done:* state forwarding, dead state and dead ops run on interpreted blocks, and LiftTest runs every case with and without them. BLACK runs interpreted with them to its title screen; they remove 31% of its lifted ops. Then the block lowering of the amd64 back end, with selection, allocation and emission, giving the instructions it does not take yet the generic lowering, parts 1 and 2. Patterns move from part 2 into it until part 2 is gone. *Block lowering done:* `--lowered` runs every block through it, and the tests pass, identity and based. Measured on 2026-12-08 (release, one core), its code runs as fast as the direct translator's: 3,418 samples in translated code against 3,478 over 300 macro passes. A quarter of the instructions still got the generic lowering, mostly shifts, rotates, IMUL, SSE and x87. Translation costs four times the direct translator's, in the passes, selection and allocation, so the macro program's warm passes, which keep reaching new code, take 7.1 ms against 5.2 ms. Since then it selects shifts, rotates, IMUL and setcc into inserts, puts a load, operation and store on the same address back as one read-modify-write instruction, folds extensions and truncations of values that already have the bits (Magnum's simplification pass), and makes a write's page marks as soon as the register its address came from is overwritten, so that the old value need not stay live. The translated code now retires fewer instructions than the direct translator's: 25,221 samples of 100,000 against 25,722. Then: an instruction given the generic lowering has barriers that name the slots it reads (before) and those it reads or writes (after), so that every other value and flag stays where it is across it; DIV and IDIV are selected, with title state at its homes as their #DE sees it; groups the passes cut down to CF or OF classify; and addresses split only as far as the registers left allow. Magnum gained memory forwarding (a load of what the block stored or loaded at its address is that value) and constant folding (integer ops of constants, but not those a live flag's idiom names, and selects on a constant), which with `cld` and `std` selected makes a non-repeated string instruction after them plain code. The macro benchmark then had no selection failures; what got the generic lowering was SSE, x87 and string instructions, and lowered code retired 2.5% fewer instructions than the direct translator's (25,331 samples against 25,982). Hosting them, re-encoding the decoded instruction into the block, was tried and removed: a lowering selects from bIL's semantics, never from the title's encoding. String instructions are now selected from their lifted ops, recognized whole by `lift::matchString` after the passes, through the homes of ESI, EDI, EAX and ECX with their range of write marks; the macro benchmark's 2,651 `rep stosd` and 2,592 `rep movsd` are selected, none given the generic lowering. x87 is lifted as `f80` rounding in the control word (see Types). The block selector computes `f80` trees on the host's x87, which holds nothing of the title's between them: a value is pushed where it is used, from the register cells, memory operands (FLD, FILD and the arithmetic's memory forms) and constants, and kept in a `FloatSpill` cell where it is used more than once or what it reads changes first; stores are FSTP, FISTP and, with SSE3, FISTTP; ops round where their environment is the control word as the title has it, the host's. Code that runs x87 or MMX instructions as the host's (an instruction's generic lowering, an x86 rule, a hook) gets the state copied into the host's around it. The TOP, tag and register-index arithmetic has no flag-free form, so where an earlier instruction's flags are still read, the instruction keeps RFLAGS across it. The register allocator's spills moved out of `LoweredValue`, which instructions lowered one by one use in between, into `BlockSpill`. Compares are FUCOMIP and SETcc, C0 to C3 bits of the status word in the context, the control word and MXCSR FLDCW and LDMXCSR, 80-bit memory operands FLD and FSTP m80 (or a cell, where the passes forwarded their halves), FXAM's tag test BT, and FSIN, FCOS, FPTAN, FPATAN, FYL2X, FYL2XP1, F2XM1 and FCMOV the host's. In an instruction that writes none of the title's flags, RFLAGS is kept from the first host instruction that writes them, and a condition read after is reloaded from where they are kept. FPREM and FPREM1 are a loop of the host's until C2 clears, which the emitter expands; ops in a constant control word of their own (FPREM's quotient) run in it between FLDCW and the title's restored. A select on any bit is TEST and CMOV, and FNSTENV's and FNSAVE's tag word is computed so. Magnum's simplification folds `unpackf80(packf80lo(x), packf80hi(x))` into `x`, so that FRSTOR after FNSAVE reads the registers it saved, and a mask of a value already masked within it. 64-bit integers are whole host registers, and an unsigned division of them by a constant one DIV of RDX:RAX for its quotient and remainder, so that FBLD's and FBSTP's BCD arithmetic is selected, with FILD and FISTP of quadwords. On the benchmarks and the tests, every x87 instruction is selected. MMX is selected the same way, from bIL's semantics: the lifter writes each MMX instruction as a vector op on an MM register's value in a vector's low quadword, and the block selector computes those ops with SSE2's integer instructions on XMM registers (a table of op and lanes to instruction), moving quadwords between the context's MM cells, vectors and general registers with MOVQ, MOVD, PINSRW, PEXTRW, MOVSD, MOVLHPS, MOVHLPS and SHUFPD. PSHUFW's shuffle keeps the four lanes it leaves out in place, as PSHUFLW does. Every MMX and SSE instruction of the tests is selected. Flags are reconciled with RFLAGS: a flag set from a value rather than by its host instruction (STC, CLC, CMC, SAHF, POPFD, a carry or overflow the passes forwarded) is computed as a bit and merged into RFLAGS by PUSHFQ, bit operations and POPFQ, or into the kept image where the instruction already kept it; a flag GETSTATE reads is the value it holds; DF is read from RFLAGS; and a flag RFLAGS lost is read back from the kept image. Shifts by a register count are SHLX, SHRX and SARX with BMI2, and a byte written into bits 8 to 15 is RORX around a byte move, which leave the flags as they are. PUSHFD given the generic lowering fell from 955 instructions of the tests to 12. RFLAGS is kept from the first host instruction that writes it in every instruction, flag-setting ones too, so that what code computing a bit or after a flags group does to the flags an instruction leaves alone is undone where they are read; integer multiplies of 32 bits and less are IMUL, and PF of a value no flags group computed is TEST and SETP. Then no PUSHFD, LAHF, BT, MUL or IMUL of the tests got the generic lowering. Atomics are the host's locked instructions: XADD and XCHG give memory's old value, AND, OR and XOR the locked forms where nothing reads it, and CMPXCHG goes through the accumulator, which the selector names as written since AsmJit's tables have it read only; BSF and BSR are the host's, with CMOVZ giving bIL's width for zero, and BSWAP is the host's. Shifts and rotates by CL are the host's: the flags the lifter writes as select(count == 0, the flag, what it computes) are classified on what they compute, the count goes to CL as the title's byte where it is that byte masked to five bits, which the host masks itself, and the flags kept for a zero count must be in RFLAGS once the count's code has run; a flag the title's instruction leaves undefined that the lifter wrote is held as that value, whatever the host left. DIV and IDIV of every width are the host's: AX by a byte, whose AL and AH are AX as the lifter inserts them, DX:AX by a word and EDX:EAX by a doubleword. The FS base is read from its home in the context, and the service a stop requests (RDTSC's) written there. Shifts of 32 and 64 bits by any count, and narrower ones by a count known below their width, are SHLX, SHRX and SARX, or the host's by CL; a bit of a 64-bit value is a shift of the whole register; AND, OR and XOR locked on memory whose old value only their flags group reads are the locked forms, their flags the host's; and a select of bits is a CMOV on the condition RFLAGS holds, or on a TEST of the condition's bit. An unsigned division of 32 bits by a constant is DIV, so that RCL and RCR, whose count is taken modulo the bits they rotate, are selected. JECXZ, LOOP, LOOPE and LOOPNE branch on ECX in its home by JECXZ, which leaves the flags alone, then on the flag condition where there is one. Where a flags group's host instruction leaves undefined a flag the title's keeps (AND's AF), and an op after reads it, that flag is computed as a bit first and merged back where it is read. LOCK BTS, BTR and BTC with their old bit read are the host's locked forms and SETC. Magnum gained value numbering: a pure op that computes what an earlier one computes from the same operands is that op, up to a barrier, knowing nothing of the title's or the host's architecture. The block selector takes DF's value as the last one set, which RFLAGS holds from then on. An f80 narrowed to a single or double is computed again from its operand where a reload the passes forwarded uses it, so the f80 is kept unless nothing that it reads changes before that last use: BLACK froze on its first film without that, comparing its clock against a value read from an x87 register that FLD had overwritten. Memory forwarding's value-plus-constant addresses and simplification's low bits are bIL analyses (bil/ValueForm.hpp), which the i386 string matcher uses to recognize a pointer the passes folded into a constant, for an instruction that does not repeat, and an accumulator they forwarded.
   4. measuring the benchmarks and BLACK uncapped against the baseline (`benchmarks/baseline-amd64.txt`), then deleting the direct amd64 translator.
6. **aarch64 lowering**, with pass 1 (x87 in registers), replacing the direct aarch64 translator. Then BLACK on the phone, compared against today's baseline (~120 fps at 720p, translated title code 0.61 cores).
7. **Remaining passes**, then capability-based ordering.
8. **Magnum's stack forwarding as a bIL pass**, its stash registers given up to the allocator.
9. **IR rules:** the `TranslationRule` IR form; bFoundry's two rules ported. *Done:* see Translation rules. Both rules are x87 and float work: on amd64 their IR needs the block selector's x87 and float patterns, or it runs through the op-by-op helpers, slower than the title's code they replace; on aarch64 it needs step 6. Until then the x86 rules run in lowered blocks as they are, between lowered segments.
10. **i386 and aarch32 lowerings**, with address translation for 32-bit hosts.

## Open decisions

1. **Block or trace:** start with blocks (this proposal), or form traces across linked blocks from the start, which helps x87 and flags across short blocks but complicates invalidation.
2. **Rule API shape:** IR as a second method on `TranslationRule` (this proposal), or a new rule type.
3. **TSO strictness:** keep full TSO for `Shared` accesses (this proposal), or offer a per-title relaxed mode, which some emulators use for speed but which risks the kind of race BLACK already showed with its disc jobs. A SCAS whose block loaded AL, AX or EAX before it is no longer taken for a CMPS: the matcher calls it a compare only when its difference loads both elements. A repeated string's step may now be a folded constant: after the host's instruction, the selector binds each register the instruction writes to the host register, as at block entry, instead of the value one pass leaves. With that, no string instruction BLACK reaches needs the generic lowering. Magnum's dead-state pass now removes indexed writes too: a setstateat whose slot a later write reaches at an index of the same form, as wide, before the array is read. Forms come from bil::indexOf, the index modulo the array's length through constant adds and masks that keep its low bits, so an x87 result written at TOP+k and overwritten there by the next instruction no longer reaches the context. Since 2026-12-08 the title's x87 stays in the host's x87 across lowered blocks, as the direct translator keeps it: the stubs convert it to and from the context at entry, exit and hooks, and only C0–C3 and the MMX registers stay in the context. The block selector models the host's stack by position (a physical number less TOP where an epoch began), resolving TOP, the tags and the register indices from the ops that compute them, without code. It keeps its own f80s in registers the title has empty, computes in place over an operand nothing wants after, spills to cells only where no register is free, and leaves the stack as the title has it at exits, barriers and around generic lowering. A register named by a constant index, where the passes folded a TOP made constant (FNINIT, MMX), begins an epoch of physical numbers, found from bIL alone. A rounding whose value FISTP stores is fused into it, so the benchmark's x87 kernel is FILD, FMUL ST0,ST0, FISTP: 0.56 ns an iteration against the direct translator's 0.44, from 3.1. A pure op that reads a load the selector folds into its operand is computed at its own place, not where its value is first used, so that a store between them to the same address no longer changes what it reads: the macro benchmark's checksum differed from the direct translator's before. Checking it against the interpreter (`--coherence`) then found no difference in the benchmarks or the tests. Carries and overflows the passes forwarded as bits (ADC, SBB of a computed carry) are computed on a scratch copy of the operand at its own width. Of the tests' instructions, 60 still get the generic lowering, from 245: CVTPS2PI, CVTSS2SI and SUBSS of SSE; shifts, rotates, PUSHFD and SETcc where a flag is read in a way no group classifies; FRSTOR, whose TOP comes from memory; FPREM, for the quotient bits it leaves in C0, C1 and C3; and FNSTENV and FNSAVE after a constant TOP, whose tags are not known.
