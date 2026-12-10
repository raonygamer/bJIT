# Proposal: bIL, an intermediate language for bJIT

Status: accepted; steps 1 and 2 of the migration are built, in `bJIT/src/bil/` and `bJIT/src/lift/i386/`. Name: **bIL**.

## Why

The aarch64 backend translates one decoded i386 instruction at a time, straight into aarch64 (`bJIT/src/translate/aarch64/`). It reached its goal: BLACK plays on the phone. Its limits are structural, not a matter of tuning:

- **Every instruction stands alone.** The x87 stack lives in the context, so each FPU instruction loads and stores memory. Flags are computed per instruction, with only a liveness mask to skip some. Addresses are recomputed per access.
- **Ordering is paid per access.** Every load or store not through ESP or EBP carries a `DMB`, because nothing knows which accesses can be relaxed.
- **Rules are x86 code.** `TranslationRule` hands rules an x86 AsmJit assembler. bFoundry's two rules (`FloatToInteger`, `SineCosine`) therefore don't exist on aarch64, and every future rule would need a twin per architecture.
- **Magnum is x86 only.** Stack forwarding and the mark merging in `MarkPlan` are built around x86 re-encoding.
- **Testing needs the phone.** The aarch64 code can only be checked on ARM hardware or under QEMU.

An IR between decoding and emission addresses all five.

## Scope

**In scope:** a block-level IR, an i386 front end that produces it, optimization passes over it, and four back ends that lower it: amd64, aarch64, i386 and aarch32. Every host goes through the IR, so that Magnum's rewrites and translation rules are written once, against the IR, and work everywhere. This replaces both `translate/aarch64/` and `translate/amd64/`.

The cost is on amd64, where today most guest instructions are re-encoded as they are, which is close to native. The amd64 back end must keep that quality: lowering must be coherent, putting IR that came from one i386 instruction back as that instruction, with native flags, wherever no pass changed it. See [amd64 back end](#amd64-back-end).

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

The IL itself lives in `bil/`. Lifting lives in `lift/i386/`, named for the guest's architecture; lowering in `lower/`, with a folder for what is each host's own, `amd64/`, `aarch64/`, `i386/` and `aarch32/`. `translate/` keeps what every host shares: the `Translator` that lifts, runs the passes and lowers, `CodeCache`, `BlockLinker`, rules and watches.

These stay as they are: decoding, block boundaries, `BlockLinker`'s linkable jumps and indirect table, the return frames and checks, the execution stubs, hooks, watches, invalidation, and `CodeCache`. The IR only changes how a block's body is produced.

## The IR

**Unit:** one block, as `Translator::decode` already delimits it. Traces across linked blocks can come later; the IR doesn't preclude them.

**Form:** SSA values in one list per block, with no control flow inside the block except side exits. Conditional moves cover the i386's in-block selects (CMOVcc, SETcc, ADC chains). Cold paths (division faults, return misses, unlinked calls) are side exits with their own state snapshot, as they are today.

**Types:** `i1`, `i8`, `i16`, `i32`, `i64`, `f32`, `f64`, `v128` and `f80`, the x87's extended format. The lifter emits x87 values as `f80`, and each lowering chooses how to compute them: on the host's x87, as exact `f64`s where it can prove them so, or approximated. The interpreter computes `f80` with `bil::Float80`, in 64-bit integers, so that every host gives the bits an x87 gives; `long double` is no `f80` on most hosts and serves only as the test's oracle on x86.

**Rounding environment.** A float operation that rounds (`fadd`, `fsub`, `fmul`, `fdiv`, `fsqrt`, `fconvert`) takes the environment it rounds in as its last operand: for an `f80` the x87's control word, whose precision control sets the significand's width, its exponent's range kept, and whose rounding control the rounding; for an `f32` or `f64` MXCSR, whose rounding control, DAZ and FTZ it follows. Results round once. The lifter passes the guest's control word or MXCSR, so the IR says exactly what the guest's code does, and a lowering can run an operation on the host's unit where the host's environment is the guest's.

**No x86 in the IL.** bIL names no register, flag or instruction of any architecture. Everything specific to i386 lives in two places outside it: the lifter, which says what each instruction does in generic operations, and each lowering's state map, which says where each piece of guest state lives on that host.

**Guest state** is a set of numbered **slots**, declared by the lifter in a state layout: each slot's type, size, and place in the context. To bIL, slot 3 is an `i32` slot; only the i386 lifter's layout calls it EBX. State is accessed only through explicit operations, so passes can reason about it:

| Operation | Meaning |
| --- | --- |
| `getstate s` / `setstate s, v` | a slot's value |
| `getstateat base, i` / `setstateat base, i, v` | a slot of an array of slots, at a computed index; a pass resolves indices that turn out constant |
| `getstatefromtop a[k]` / `setstatefromtop a[k], v` / `pushstate a, v` / `popstate a, n` | an array of slots as a stack, reached from its top, which is a slot, as the bits that say which entries hold a value are; a pass expands them to the operations above for a lowering that keeps no stack |
| `extract v, offset, width` / `insert v, offset, width, part` | bitfields, for state narrower than its slot |

How the i386 lifter uses them:

- **Registers:** EAX…EDI are eight `i32` slots; AL, AH and AX are extracts and inserts on them.
- **Flags:** CF, ZF, SF, OF and PF are `i1` slots, DF one more. Arithmetic operations can produce a carry and an overflow alongside their result, and there are generic compares and `popcount`; the lifter computes each flag from those and stores it. A flag nobody reads is a dead store that a generic pass removes. EFLAGS as `pushfd` sees it is packed from the slots with ordinary bit operations.
- **x87:** the stack is an array of eight `f80` slots indexed by TOP, which is a slot too. Precision and rounding control are the control word, the environment of each operation that rounds.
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

There's one translation function per instruction group (`Arithmetic.cpp`, `Shift.cpp`, `String.cpp`, `X87.cpp`, `Vector.cpp`, `Control.cpp`), each turning a `DecodedInstruction` into IR. The semantics are those already written and tested in `aarch64/BlockBuilder*.cpp` and `amd64/Translator.cpp`, moved from aarch64 instructions to IR operations. The behaviours found along the way carry over as IR rules:

- x87 precision control: the control word is the environment of the operations that round, which round once to its precision, keeping f80's exponent range.
- Parity across blocks, CF inverted after subtraction (an aarch64 lowering detail, no longer the front end's concern), and the `FNSTSW`/`TEST` idioms.

## Passes

The passes are Magnum's, in `magnum/`: each takes a lifted block and gives back an equivalent one, bIL to bIL, for every host, and the lowerings never re-derive what they found. The first are state forwarding (a `getstate` after a `setstate` or `getstate` of the slot is the value it saw, up to a barrier), dead state (a `setstate` that nothing reads before the slot is written again, or before an exit where it is dead) and dead operations. Barriers and side exits bound what they assume.

Ordered roughly by expected gain on BLACK, from the 2026-12-08 phone profile:

1. **State arrays in registers.** Within a block, TOP is known after the first FPU instruction, so the x87 stack's `getstateat`/`setstateat` resolve to fixed slots, and those slots become plain SSA values in FP registers. The context is written only at exits and barriers. This is the largest single cost on aarch64 today (`sin`/`cos` alone were 4.4% of guest time on amd64).
2. **Dead state elimination.** A slot written and written again before anything reads it, or never read before the block ends and the next block overwrites it, is never computed: flags nobody reads cost nothing. This generalizes the current flag liveness mask. Lowerings recognise flags computed from one operation and branched on, and emit one compare and branch.
3. **Ordering elision.** `Local` accesses carry no barrier. For `Shared` accesses the back end picks the cheapest correct lowering by capability (below), and adjacent `Shared` accesses share one barrier where TSO allows it.
4. **Register state promotion.** Guest registers stay pinned to W19–W26 as now, so this mainly removes redundant extract and insert operations on partial registers, and redundant address arithmetic.
5. **Write-mark merging.** Port `MarkPlan`: stores to the same page in a block mark it once.
6. **Constant and address folding**, including FS-relative accesses to the KPCR.
7. **Stack forwarding.** Magnum's amd64 rewrite, expressed once on IR. It matters less on aarch64, which forwards narrower stores better, so it's optional.

## Back ends

All four keep the guest's state in today's fixed homes for their host, so the execution stubs, hooks and the context layout don't change, and each emits through AsmJit's assembler for its architecture. Linkable jumps, literal pools, return checks and the far-branch scheme carry over from the current translators.

### amd64 back end

A block is lowered whole, after Magnum's passes. Its design is [lowering.md](lowering.md): stages that each have a plain version correct on its own, the homes guest state has at a block's edges, and the order they are built in. Two things hold whatever the stages do:

- **Faults.** A fault in guest code stops its thread, and the embedder reports it: EIP is exact, from the code map, and the registers are reported as they are found. Values may therefore be away from their homes across accesses that can fault, with no maps to recover them.
- **Check:** the IR path must match today's code size and speed on the bJIT benchmarks and in BLACK's uncapped frame rate before the direct translator is deleted.

### aarch64 back end

**Register allocation.** Guest state keeps today's fixed homes (`aarch64/Registers.hpp`), so stubs, hooks and the context layout don't change. Temporaries get linear-scan allocation over X0–X11, X13, X16 and X17 and V0–V15 (callee-saved V8–V15 become usable only if the stubs save them). x87 values from pass 1 take V0–V15 too; across helper calls they spill to the context.

**Lowering by capability** (`HostFeatures`, detected at run time; never assumed):

| Need | Preferred | Fallback |
| --- | --- | --- |
| TSO loads and stores | FEAT_LRCPC2: `LDAPUR`/`STLUR`, unaligned within 16 bytes with FEAT_LSE2 | `DMB ISHLD` after loads, `DMB ISHST` before stores, as now |
| Locked RMW | FEAT_LSE atomics | LL/SC loops |
| Carry inversion and 8/16-bit flags | FEAT_FlagM: `CFINV`, `SETF8`, `SETF16`, `RMIF` | explicit bit work |
| Rounding and conversions | FEAT_FRINTTS where it fits | today's sequences |

The 8 Elite has all of these. Phones and boards without them still run, slower.

### 32-bit hosts: i386 and aarch32

For 32-bit x86 and ARM processes. On i386 most instructions lower to themselves, as on amd64; aarch32 lowers as aarch64 does, with aarch32/T32's narrower registers and NEON. Both have fewer registers than the guest's state wants, so guest registers live in the context and the back end allocates over the host's, as the aarch64 back end does for temporaries.

**The address space.** The guest expects fixed addresses in the low 4 GB: the XBE at 0x10000, its allocations, and physical memory seen at 0x80000000 and up. In a 32-bit process the host's libraries, stacks and drivers live in that same 4 GB, and a base can't move the guest aside, because a 32-bit address plus a base wraps. So on 32-bit hosts, memory operations translate the guest's address into the host's: the guest's regions are mapped where the host has room, and each `load`, `store`, `atomicrmw` and `cmpxchg` lowers through a region lookup.

The IR makes this cheap and contained:

- **One place.** Every guest access is an explicit memory operation, so the translation is one lowering step on 32-bit back ends, not a change to every instruction. 64-bit hosts keep identity or based addressing and pay nothing.
- **Folded where it's known.** Stack and frame accesses (`Local`) and accesses through a constant or a register a pass has already bounded resolve to their region at translation time, leaving a plain add. Only accesses through unknown pointers pay for the lookup.
- **Coarse regions.** The Xbox's layout has a few large ranges (the image and its allocations, the physical windows, the stack). A small table indexed by the address's top bits holds each range's host offset.
- **Fewer collisions to begin with.** The physical windows at 0x80000000 and up all see the same 64 MB of RAM, so they fold onto one host mapping.

This is a change to bJIT's execution model, where guest addresses are process addresses. It applies only on 32-bit hosts, which can't hold the guest's layout otherwise. Host code that reads guest memory through `toPointer` and `load` goes through the same table there.

## Core passes and rules

What bJIT guarantees is expressed in bIL by **core passes**, which every translation runs, so that each lowering only selects host code for it and no host reimplements it:

- **Write marks.** After lifting, a `mark` operation (address and size) follows each store that can reach tracked memory; the ported `MarkPlan` merges marks on one page and drops those of `Local` stores. `trackGuestWrites` promises that every guest store is reported, so marks never depend on a rule.
- **Address translation.** Guest addresses become host addresses: nothing with identity addressing, the guest's base with based addressing, which lowerings fold into their addressing modes, and the table lookup on 32-bit hosts, which accesses to one page in a block share.
- **Dead state and flags**, **x87 TOP resolution** and **stack forwarding** (Magnum), as under Passes.

**Rules** are the passes bFoundry supplies: what is known of one guest, its routines, races and idioms. They run through the same pass interface as the core ones and see their operations, `mark` too; a rule may remove marks where it knows the memory is untracked, at its own risk, but nothing correct depends on a rule existing.

Lowering selects host code for the result as close to the original as the host allows: guest state pinned in the host's registers, values in registers within the block, flags kept in the host's flags register while they live, memory operands folded, and one host instruction where one i386 instruction's operations allow it. A helper call is only for what is rare: transcendentals, 80-bit formats and the like.

## Translation rules

`TranslationRule::translate` gets an IR emitter alongside the x86 one:

- A rule implements `translateIR(IREmitter&, count)` and runs on every host.
- The current x86 `translate` stays for amd64-only rules during migration, then goes.
- bFoundry's `FloatToInteger` and `SineCosine` move to IR first: they're short, and they prove the path.

*Implemented:* `IREmitter` is a `TranslationContext` that builds typed `IRValue`s: constants, integer and float operations, selects, conversions, rounding, the guest's general registers, the x87 stack, memory operands of the rule's instructions, and the block's end through `jumpTo` or `returnFromFunction`. Both forms return whether they translated; a rule may have either or both. The lifter lifts a rule's IR in place of its instructions, wherever it lifts: lowered or interpreted. Code translated directly takes only a rule's amd64 form. IR of the wrong types, or that does not end a block its last instruction ends, is rolled back and the instructions are translated as they are. `RuleTest` checks each case in the modes that lift.

This is a public API change in bJIT, so it follows the usual rule: bRunner and bFoundry are updated in the same change.

## Testing without the phone

An **IR interpreter**, built on every host, runs a block's IR against a `ThreadContext` and guest memory. With it:

- **Front-end correctness** is checked on the desktop. `SemanticsTest` and `FloatingPointTest` run three ways: native amd64 (the reference), IR interpreted, and aarch64 (on the phone or in the 16 KB VM).
- **Differential testing:** random instruction sequences run natively and interpreted, with the results compared. Most front-end bugs then never reach the phone.

The interpreter is also an **execution mode**, off by default, for fun and as a reference: with it, bJIT lifts each block and interprets it instead of lowering it, and so runs a whole guest, BLACK included, with nothing generated at all. It runs one handler per operation from a dispatch table, as an execution unit dispatches, never one `switch`. The dispatcher keeps the lifted blocks in a cache invalidated as translations are; guest calls to bound host functions, hooks, watches and host calls into guest code go through the same paths as translated code. Expect it to be slow, likely tens of times slower than translation; how slow is the point. Translation stays the default and the only mode BLACK ships with.

## Migration

Every step keeps all tests passing on amd64 and aarch64. The guest runs interpreted before any lowering exists, so that the lifter is checked against the whole game before code generation can add bugs of its own.

1. **IR core:** types, operations, a builder, a verifier, a printer for logs and code maps, and the interpreter. No translator uses it yet. *Done.*
2. **i386 lifter for integer code** (the old Milestone 1 set), checked through the interpreter against native amd64. *Done:* `LiftTest` runs each case natively and lifted, from four sets of registers and flags, and compares registers, defined flags and memory.
3. **x87, SSE and MMX** lifting. *Done:* `X87.cpp` and `Vector.cpp` lift every x87, SSE and MMX instruction the aarch64 translator takes, with its semantics: x87 registers as f80s, rounding in the control word, their tags kept as the i386 keeps them (a slot of eight bits, which `FXAM`, the environment's tag word and the amd64 lowering's native x87 rely on, and passes may use as which registers are dead), XMM registers as v128s, MMX ones as i64s apart from the x87's, scalar and packed SSE arithmetic in MXCSR, a lane at a time, MXCSR's rounding control for conversions. Neither keeps exception flags. `LiftTest` checks them against the host's x87 at every precision and rounding control (transcendentals as doubles), SSE in each MXCSR rounding and under DAZ and FTZ, and MMX; `Float80Test` checks `Float80` against the host's x87 bit for bit.
4. **The interpreter's execution mode**: the dispatcher lifts and interprets blocks instead of translating them, through the same host-call, hook and watch paths. A guest access that faults must stop the thread as translated code's does, at the access's source instruction, rather than crash the host: the fault handler has to know interpreted accesses too. BLACK runs interpreted on amd64; translated code on the side stays the reference for differential checks. *Implemented:* `setExecutionMode`, with blocks cached as translated ones are and a fault recovery armed only while the interpreter runs; the unit tests pass interpreted (`--interpreted`), except those that check translated code, which skip. BLACK runs interpreted through its menus and first level, at 4 to 8 fps in the level in a release build.

Each lowering replaces its host's direct translator in place, with no switch between them: it is built beside the translator, switched in once the unit tests and `LiftTest` pass through it, and measured against the baseline recorded before the switch. The old translator stays in git history.

5. **amd64 lowering.** A first one was built in three parts, each instruction's operations one by one, then patterns for each instruction, then whole blocks through a selector, an allocator and an emitter, and was removed on 2026-12-09: its patterns each decided, emitted and changed shared state at once, so that fixing one broke others, and its blocks differed from the interpreter's in flags, x87 precision and MXCSR. [lowering.md](lowering.md) is the design that replaces it, the order it is built in and how far it is: its first step lowers every block, each operation by a call to its interpreter handler. Magnum's passes came with the third part and stay: state forwarding, dead state, dead operations, memory forwarding, constant folding, simplification and value numbering, checked interpreted on the tests and BLACK, where they remove 31% of the lifted operations. Last, the benchmarks and BLACK uncapped are measured against the baseline (`benchmarks/baseline-amd64.txt`), and the direct amd64 translator is deleted.
6. **aarch64 lowering**, with pass 1 (x87 in registers), replacing the direct aarch64 translator. Then BLACK on the phone, compared against today's baseline (~120 fps at 720p, translated guest code 0.61 cores).
7. **Remaining passes**, then capability-based ordering.
8. **Magnum's stack forwarding as a bIL pass**, its stash registers given up to the allocator.
9. **IR rules:** the `TranslationRule` IR form; bFoundry's two rules ported. *Done:* see Translation rules. Both rules are x87 and float work: on amd64 their IR needs the lowering's x87 and float forms, step 5, and on aarch64 step 6. Until then their x86 forms are what translated code runs.
10. **i386 and aarch32 lowerings**, with address translation for 32-bit hosts.

## Open decisions

1. **Block or trace:** start with blocks (this proposal), or form traces across linked blocks from the start, which helps x87 and flags across short blocks but complicates invalidation.
2. **Rule API shape:** IR as a second method on `TranslationRule` (this proposal), or a new rule type.
3. **TSO strictness:** keep full TSO for `Shared` accesses (this proposal), or offer a per-guest relaxed mode, which some emulators use for speed but which risks the kind of race BLACK already showed with its disc jobs.