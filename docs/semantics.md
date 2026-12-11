# Keeping the guest's semantics

**Preserve what the guest means, and only decompose what the host cannot execute directly.**

Until now: lift → decompose → reconstruct → emit. From here: lift → preserve → optimize →
legalize → emit.

bIL took the i386's instructions apart as it lifted them: an `add` became an add and six
separate flag computations, a scalar SSE operation an extract, the operation and an
insert, a conversion an explicit read of MXCSR's rounding bits. The lowering then had to
rebuild on amd64 what the guest instruction already said. Where it could not, it emitted
the parts: the loop below is 9 guest instructions, 10 host instructions translated
directly and about 75 lowered (sse scalar kernel, 0.41 ns against 5.39 ns an iteration).

```
mov edx, ecx / and edx, 0x3FF / cvtsi2ss xmm0, edx / mulss xmm0, xmm0
addss xmm0, xmm0 / cvttss2si edx, xmm0 / add ebx, edx / dec ecx / jnz
```

About 40 of the 75 compute EFLAGS bit by bit, assemble it, and write it to the context,
because the edges' contract has EFLAGS there; the rest are lane inserts, an MXCSR read
nothing uses, and the spills they cause.

| Part               | Contract                                                        |
| ------------------ | --------------------------------------------------------------- |
| Operations         | Keep the guest's semantics; each has one written definition      |
| Flags              | One value, resident in the host's flags, explicit dependencies   |
| Faults             | What each part of state is where an operation faults             |
| Memory             | Width and alignment, atomicity, ordering: independent contracts  |
| Unspecified values | Chosen once by each dynamic execution, stable after              |
| Interpreter        | An independent semantic reference                                |
| Lowering           | Decomposes only what the host cannot execute directly            |

## 0. Foundations

### Definitions

Every operation has one definition, in `bil/Opcode.hpp` and its tables: what it computes,
what it reads and writes of guest state, where it may fault and what state is then, and
which of its outputs are unspecified. Annotations a printer shows (the flags an operation
updates, preserves or leaves unspecified) derive from the definition; nothing writes them
separately, and the Verifier rejects an operation whose shape disagrees with its
definition. The interpreter implements the definitions; a unit test checks each against
the host CPU where it has the instruction.

What bIL already keeps stays: loads' and stores' Ordering, AtomicRMW and CmpXchg, FMin and
FMax returning operand 1 where either is NaN or both are zero, f80, and the rounding
environment as an operand.

### Decomposition is late and per host

An expand pass breaks an operation into simpler ones only where the host it lowers for
cannot execute it whole, by a legality table each host has. amd64 executes nearly all of
them whole; aarch64 expands what is the x86's alone. The flag computations the lifter
writes today become the expansion of the flag operations: that code moves, it is not
thrown away.

### Faults

An operation that may fault names, for each part of the state it changes, what that part
is when it faults:

- **progress**: what its completed steps did. A REP CMPS or SCAS pass: ESI, EDI and ECX
  by the iterations done; it restarts from there.
- **written**: memory written up to the fault, the registers as they were before the
  whole operation. REP MOVS and STOS, one copy or fill (step 6): a fault stops the
  thread, and nothing restarts it.
- **entry**: as it was before the whole operation. REPE and REPNE CMPS and SCAS: EFLAGS,
  while ESI, EDI and ECX keep their progress. Without a fault they leave the last
  comparison's flags, and an ECX of zero leaves them as they were.
- **unchanged**: not touched yet. DIV's #DE: everything.

Schedule never moves a write of guest state or a store across a fault point unless the
state there stays recoverable, and allocation keeps it findable there (the same layout
hooks need, ContextLayout). Host instructions with the same fault behaviour (`rep movs`,
`repe cmps`) keep it by themselves; a loop the lowering emits keeps the entry flags in a
register, or recomputes them, for as long as it may fault.

### Memory

An access has three independent contracts:

- **Width and alignment**: its width, and whether its alignment is proven, known or
  unknown.
- **Atomicity**: what the i386 guarantees. On the Xbox's P6, aligned 2-, 4- and 8-byte
  accesses are atomic, and so are unaligned ones within a cache line. Accesses that split
  a cache line are not guaranteed to be atomic, and neither are SSE's 16-byte accesses as
  a whole.
- **Ordering**: a TSO load, a TSO store, a locked read-modify-write, a fence.

Each host meets each contract its own way. amd64 meets TSO and the atomicity rules by
itself. aarch64 uses LDAPR and STLR where alignment is proven; where it is not, the
design separates **strict** fallbacks, which keep atomicity and ordering, from
**approximations** that trade them for speed, such as a plain unaligned access between
barriers. Approximations are an execution policy, off unless chosen, and say so where
they apply.

Nothing in bIL claims memory is thread-private: an address derived from ESP can escape to
another thread. Facts such as "derived from ESP" are kept for policies that state their
assumption, never as semantics.

### Unspecified values

An output the architecture leaves undefined (MUL's SF, ZF, AF and PF; BSF's destination
on zero) is not undefined behaviour:

- Each dynamic execution of the operation chooses its unspecified outputs once, and
  every consumer sees that choice until the value is overwritten. Nothing may assume a
  read of it away or remove what follows it.
- The host's own result is the preferred choice: amd64's MUL leaves its flags, and no
  instruction is added to compute others.
- The lowering may choose differently only where liveness proves nothing reads the
  value: MUL lowered as LEA and shifts where no flag of it is read.
- Repeating the same instruction is not assumed to repeat the choice: the architecture
  does not say what determines it. Under coherence checking, translated code captures the
  unspecified outputs that are read, and the interpreter replays them.

### The interpreter

The interpreter is the reference: it computes every defined output independently, from
the definitions. For unspecified outputs only, it may run the host's instruction (MUL for
its flags), and under coherence checking it replays the translated code's choice. That
is not hosting in the sense the lowering forbids: no guest instruction is re-encoded, and
no defined output comes from the host.

### Write marks

Write marks are an execution policy, not semantics: a store carries facts (its address
derived from ESP, its width, its segment), and a pass decides which stores mark what, as
MarkPlan does for the direct translator.

## 1. Flags

The first step, and the one the loop above measures.

### The value

A new type, `flags`: the six status flags, CF, PF, AF, ZF, SF and OF. AF is the carry out
of bit 3, PF the even parity of bits 0 to 7; the others as their names say. DF stays its
own slot. Guest state has one slot of it, `Status`, in place of the six flag slots.

A flags operation computes the flags of one operation over the same operands as the
operation that computes its result:

```
%r = sub.i32 %v, 1
%f = flags.dec.i32 %v, %f0          ; u(OF,SF,ZF,AF,PF) p(CF)
```

bIL's operations have one result; the flags are a second operation, defined as "the
flags of" its kind, not a second result. Every consumer of plain results stays as it is,
and where only one of the two is used the other is dead: `cmp` is a `flags.sub` whose
`sub` nothing reads.

Each flags operation's definition gives every flag one of:

- **computed**, by a formula its definition states (CF of `add.iN` is the carry out of bit
  N-1, OF the signed overflow, AF the carry out of bit 3, ZF the result being zero, SF bit
  N-1, PF the even parity of bits 0 to 7);
- **preserved** from the flags operand, which an operation that preserves any flag takes;
- **unspecified**, as above.

Shifts and rotates whose masked count is zero preserve every flag: their definitions say
so, as the host's instructions do it. The kinds: add, sub, adc, sbb (CF in), inc, dec, neg,
and/or/xor/test, shifts, rotates, shld and shrd, mul, imul, bsf and bsr, bt and its forms,
and the string comparisons.

### Conditions

Branches, selects and setcc read a condition of a flags value, not its bits:

```
%c = cond.ne %f
branch %c, 0x00011320, 0x0001133D
```

One condition for each of the i386's sixteen. Single flags stay readable, `flagbit %f, CF`,
for ADC's carry, PUSHFD and LAHF; `flags.from` builds one from bits, for POPFD and SAHF.
The x87's C0 to C3 get their own condition state the same way, with FCOM producing it and
FNSTSW and SAHF moving it.

### Liveness

Liveness works on flags values and the flags of them each reader reads: a condition reads
the flags it tests, a preserving operation reads the ones it preserves. What no reader
reads is dead, and an operation whose flags are all dead loses its flags operation. The
optimizer keeps none of the per-flag slots it has today.

### Lowering on amd64

- **RFLAGS is one register.** Flags values are a register class with a single register.
  Every host instruction's description says whether it defines, reads or clobbers
  RFLAGS, form internals and write marks included. Schedule orders so that a flags value
  is read before anything overwrites it; while one is live, Cover's costs prefer forms
  that leave RFLAGS alone (LEA, MOV, SHRX, RORX).
- **Where two are live at once**, allocation materializes one: recomputes it, the flags
  operation run again while its operands are in registers, or keeps the conditions its
  readers need in a general register (SETcc). Never RFLAGS whole to memory.
- **Forms.** A result and its flags operation over the same operands are one host
  instruction (`sub`, `dec`, `add`...); the flags operation alone is the comparison
  (`cmp`, `test`); the result alone is the plain one, or LEA. A condition is the host's
  condition code: `branch (cond.ne %f)` is `jnz`. A preserved flag costs nothing where the
  host instruction preserves it too, as `dec` does CF.
- **The edges.** EFLAGS's home is RFLAGS, as in the direct translator: a block is entered
  with the flags there and leaves them there for a linked block. Through the dispatcher
  the stubs already move them to and from the context. Lowered and direct blocks then
  have one contract at their edges, which tiering needs.

On aarch64 the same: NZCV is a one-register class, AF and PF live in general registers
where they are read, and flags operations expand where their flags have no NZCV form.

### The interpreter and coherence

The interpreter computes each flags operation from its definition. MUL's and the other
unspecified flags come from the host's instruction on amd64, and are replayed from the
translated code under coherence checking. Coherence compares the defined flags, and
reports a read of an unspecified one as its own kind of report, with the instruction
that left it.

### Implementation, by file

Old assumptions are removed as each part lands, not kept beside the new ones.

1. `bil/Type.hpp`: `Type::Flags`. `bil/Opcode.hpp`: `FlagsOf` (kind in Auxiliary,
   operands as its operation's, the previous flags last where it preserves any),
   `Condition` (the i386 condition number in Immediate, i1), `FlagBit`, `FlagsFrom`; the
   definitions table (per kind and flag: computed, preserved or unspecified, and the
   formula). `AddCarry`, `AddOverflow`, `SubBorrow` and `SubOverflow` stay only for the
   expansion. Verifier and Printer (printing u/p/x from the table).
2. `lift/i386/GuestLayout.cpp`: one `Status` slot in place of CF, PF, AF, ZF, SF and OF,
   kept in the context's EFLAGS. `lift/i386/Lifter.hpp/.cpp`: `flag`/`setFlag`/
   `setResultFlags`/`setAdjustFlag`/`setFlagUnlessZero` and `condition` give way to one
   FlagsOf per instruction and `Condition`. Then Arithmetic, Shift, Control, String, X87
   (FCOMI) and RuleLifting.
3. `bil/Interpreter.cpp`: the flags value as EFLAGS's bits; FlagsOf from the table, its
   unspecified flags from the host's instruction on amd64; Condition, FlagBit, FlagsFrom.
4. The optimizer's dead state elimination: flags liveness per reader (conditions read
   what they test, preserving FlagsOf what they preserve).
5. Lowering: `lower/Block.hpp`'s Flags class becomes the guest's flags value with one
   register; `lower/amd64/Host.hpp` (the flags no home today: RFLAGS becomes EFLAGS's
   home) and `lower/Boundary.*` (Entry and Linked in the home, Dispatched in the context);
   `lower/amd64/Form.cpp` pairs a result and its FlagsOf into one host instruction, and
   FlagsOf alone into CMP or TEST; `lower/Schedule.cpp` keeps a flags value's readers
   before anything that overwrites RFLAGS; `lower/Allocation.cpp` recomputes or keeps
   conditions in a general register where two are live; `lower/Settle.cpp` and
   `lower/Demand.cpp` lose what they did for per-flag slots.
6. The suite in every mode with the coherence gate; then the release benchmark against
   direct, with the sse scalar loop's dump.

### Done when

- The suite passes in every mode, with the coherence gate, as before.
- The sse scalar loop's flags cost what the direct translator's do: `dec` and `jnz`, the
  edge a jump. Measured on the release benchmark against direct, with the rest of the
  table.

### Where it stands

Done, bJIT b984434. The sse scalar loop's flags are `add`, `dec` and `jz`, the edge a
linked jump. Where it went otherwise than planned:

- Two flags values live at once are not recomputed: Settle reads the one it needs again
  whole (PUSHFQ right after its writer) and restores it (POPFQ) before its reader. POPFQ
  is slow, so what keeps the status standing matters more than the plan said.
- What keeps it standing: plain markers leave the flags; labels and landings have the
  flags every way to them has; a landing stores the status from its own flags value, so
  an access needs no flags of its own; and forms that compute no flags take LEA and, with
  BMI2, SHRX, the write marks included.
- An address's scale, a left shift by 1 to 3 bits, is LEA too.
- Open: a block that clobbers the host's flags without computing the status still
  restores them at its exits; REP's iterations, a block each, pay it on every one. The
  release benchmark against the parent, lowered, ns an iteration: alu 1.77 to 1.26
  (-29%), memory 1.66 to 0.39 (-77%) and 3.18 to 1.98 (-38%), branch 5.68 to 3.02 (-47%),
  call 2.27 to 1.10 (-52%), sse 5.39 to 4.48 (-17%), x87 5.84 to 5.77 (-1%); rep movsd
  64 to 314 (+387%), call indirect 3.57 to 7.43 (+108%, which moves with the code's
  layout, 4.6 a build before with the same hot path but for its restores) and the macro
  program 23.9 to 31.9 ms a pass (+33%). Candidates: REP whole (step 6), a cheaper restore
  (SAHF needs AH, which is EAX's home), fewer forms that clobber.
- The flags whole now move by LAHF, SETO and SAHF, RAX kept on the host's stack
  (LoweringOptimization::Status, `--without=status` for PUSHFQ and POPFQ). Release,
  lowered, three runs each, ns an iteration:

  | kernel | without | with | change |
  |---|---|---|---|
  | rep movsd 256 B | 314.7 | 127.9 | -59% |
  | macro, ms a pass | 30.6 | 29.0 | -5% |
  | call indirect | 7.30 | 7.53 | +3% (noise) |
  | others | | | within ±2% |

  rep movsd stays twice its cost before the flags step (64), and the macro program 21%
  over its 23.9: REP whole, step 6, is what is left of it.
- The flags of a shift, a rotate and a bit test by a constant, of 32 bits, are the host
  instruction's on the flags before, as the interpreter computes them, so the forms run
  it in place of calling the interpreter's flagsof (the `forms` switch). IMUL's are not:
  the host keeps SF, ZF, AF and PF from the flags before, which the interpreter takes as
  zero, so it stays with the interpreter until its flags take the ones before. The
  macro program, release, lowered, three runs each: 24.9 to 17.2 ms a pass (-31%).
- A fault stops its thread with the state as found (bil-proposal.md), so a landing whose
  status is stale stores the host's flags as the access found them
  (LoweringOptimization::Found, `--without=found` for the status standing at every
  access). Magnum already drops status writes before an access that may fault, so the
  landing had the block's entry flags, which every block with such an access read at
  entry (LAHF and its sequence) and kept in a slot. Release, lowered, median of three:

  | kernel | without | with | change |
  |---|---|---|---|
  | memory random 16 MB | 1.79 | 1.12 | -37% |
  | hookInstruction loop | 119.6 | 83.9 | -30% |
  | macro, ms a pass | 17.18 | 16.52 | -4% |
  | others | | | within ±3% |
- A shift or a rotate by a constant, of 32 bits, and its flagsof soon after are one
  instruction where the forms fuse (`fused`): the value's own instruction had overwritten
  the flags before, which the flagsof reads, so Settle kept them through LAHF and SAHF.
  The macro program, median of three: 16.97 to 15.58 ms a pass (-8%); others within ±2%.
- Magnum computes a truncation of a 64-bit operation of extensions in the narrow type,
  where its low bits are its operands' own: the lift's IMUL by a constant (a product of
  sign extensions) and SHR (a shift of a zero extension) are one 32-bit instruction each.
  The macro program 15.54 to 15.22 ms a pass (-2%).
- Open: call hookReturn is 40 ns alone, and 40 or 120 within the whole benchmark, with or
  without a change; some state the kernels before it leave, the return stack's likely.

## 2. Calls and returns

`call target, continuation` and `ret` as operations, lowered to the host's CALL and RET
and their return prediction, as the direct translator does with its return frames.
Lowered direct calls measure 2.32 ns against 0.92.

### Where it stands

bIL had the operations already (`call`, `callindirect`, `return`); the lowering made them
jumps and table look-ups. Now, with LoweringOptimization::Calls (`--without=calls` for
the jumps):

- A call is the host's CALL, linked as a jump is, or through the table for a computed
  target. The return frame is 16 bytes, its pad keeping callees entered as every block
  is. Its return comes back after it and checks R14D against the address the call
  returns to: `cmp` where the code there writes the flags before it reads them (decided
  from its first instructions, which invalidate the caller with them), else a `jrcxz`
  check that leaves them. On to that block by a linked jump, else looked up.
- A return is the host's RET.
- Lowered blocks keep frames below the return frames, so running out of host stack
  must fault where nothing is lost: each call reads the stack a page below first, and
  frames over a page read theirs at entry; a fault in such a read drops the return
  frames to the sentinel and reads again (FaultSite::Resume::Unwind).
- The stubs enter guest code by a call, so that the sentinel's frame is a predicted
  return: a function called in a nested run (a return hook's original) returned to it
  unpredicted, and every host return after it mispredicted.

Release, lowered, three runs each, ns an iteration:

| kernel | without | with | change | direct |
|---|---|---|---|---|
| call indirect | 7.46 | 1.93 | -74% | 1.28 |
| call host binding | 18.46 | 12.06 | -35% | 12.05 |
| call hookFunction | 20.69 | 14.01 | -32% | 14.18 |
| call hookReturn | 121.2 | 59.6 | -51% | 39.7 |
| call direct | 1.10 | 1.29 | +17% | 0.91 |
| macro, ms a pass | 29.0 | 28.3 | -3% | 6.2 |
| others | | | within ±5% | |

A direct call in a loop costs more as CALL and RET than as two jumps, both predicted
there; across call sites, only the return stack predicts returns. hookReturn without
calls was 43: entering by a call costs the plain boundary's exits, whose RET from the
stub no longer matches. The macro program is still 4.6 times the direct translator's;
what costs it is steps 3 to 6.

## 3. Addresses and store facts

`address base, index, scale, displacement`, wrapping at 4 GB, folded into one host
addressing mode. Stores carry their facts; write marks move to a pass.

### Where it stands

The address stays the lifter's additions and shift: Magnum's forwarding and numbering
reason about those (`offsetOf`), and an `address` operation would hide them. The lowering
folds them instead (LoweringOptimization::Addresses, `--without=addresses`):

- A load's address, a register plus constants or a register shifted left by 1 to 3 bits
  plus constants, each operation used only there, is one memory operand of 32-bit
  address size, which wraps at 4 GB as the guest's does; the operations it folds have no
  instruction (Demand::Folded).
- Not with based guest addressing, whose base takes the address's 64-bit part
  (`amd64::encodable`).
- A store's address folds the same where the store leaves no write marks, which read
  the address in a register: one through the guest's stack pointer, with the marks the
  direct translator's (Form::FoldsUnmarkedAddress, `leavesMarks`). Release, lowered,
  median of three: memory random 1.03 to 1.00 (-3%), others within ±2% (the hook
  kernels are bimodal, as step 1 has it).
- Two registers, `[ebx+ecx*4+8]`: an addition of two values under the constants, one
  of them shifted left by 1 to 3 bits or neither, folds too (LoweringOptimization::Indexed,
  `--without=indexed`). Guest memory adds a second, unscaled register, `Memory::Added`,
  which every stage names through `forEachAddressing`. Release, lowered, median of
  three: the macro program 14.56 to 14.40 ms a pass (-1%); others within ±1.6%, none
  of the kernels indexing.
- A constant address below 2 GB, with the constants added to it, is the access's memory
  operand alone, `[disp32]`, which the processor sign-extends, so the guest's
  zero-extended address (LoweringOptimization::Absolute, `--without=absolute`;
  `Memory::Absolute`, no register). One at or above 2 GB stays a register's. Release,
  lowered, median of three: the macro program 14.43 to 14.33 ms a pass (-1%); others
  within ±1% but hookReturn, bimodal in both builds and with the switch off.
- Open: marked stores, whose marks read the address in a register.

Release, lowered, median of three: memory random 1.10 to 0.99 (-10%), memory sequential
0.38 to 0.36 (-6%), call indirect 1.91 to 1.83 (-4%); the macro program 16.47 to 16.45 ms
a pass; others within ±1.5%.

A store carries its first fact: `bil::ThroughStackPointer`, where the lifter's operand
is based on ESP (a push's too), above the ordering in its Auxiliary. The stack is not
tracked, as the direct translator has it, so such a store leaves no write marks
(LoweringOptimization::Marks, `--without=marks` for marks on every store). Release,
lowered, median of three: x87 5.44 to 4.34 (-20%), call indirect 1.84 to 1.63 (-12%), the
macro program 15.18 to 14.37 ms a pass (-5%); others within ±3%.

The same switch loads the mark map's address and the page shift once in a block, at its
first marked store, where each store loaded both (CoverTarget::MarkRegisters; the block's
forms are one line, so the first's registers stand at every later store). Release, macro
program, median of three: 14.54 to 14.39 ms a pass (-1%, within noise).

## 4. SSE

Scalar operations name the lanes they keep (`fadd.f32 lane 0`, lanes 1 to 3 kept), one
`addss`. Conversions and arithmetic take their rounding and DAZ/FTZ from the environment
operand they already have, without extracting its bits where the host instruction reads
MXCSR itself. MIN, MAX and the comparisons keep their operand order: never commuted, by
Magnum or by an expansion. RCP and RSQRT are the vendor's estimates.

### Where it stands

The scalar operations stay extractlane, the f32 operation and insertlane: Magnum reads
a lane where it was inserted, and an insertion over one of the same lane replaces it
(`extractLane`, `insertLane` in Simplification), so a chain of scalar operations reads
its values directly and writes the register once, `mulss` and `addss` on the lane with
no copies of the vector between.

The environment is not extracted where the host's instruction reads MXCSR itself: a
form names the operands it does not read (Form::Unread), the environment of the
rounded forms, SSE's and the x87's, and the rounding of the exact conversions, and
Demand folds what nothing reads, from the last (`foldUnread`; with the demand switch,
not in the plain version), so no `stmxcsr` and no extraction of RC. Release, lowered,
median of three: sse scalar 4.48 to 1.72 ns (-62%, the direct translator's 1.70), x87
4.34 to 3.78 (-13%); others within ±2%.

## 5. x87

The explicit stack operations (push, pop, entries from the top, tags), precision and
rounding from the control word, the C0 to C3 condition state, f80, and the transcendental
operations whole, as the host's instructions.

Being replaced: the x87 as f64 on every host, ST(0) in XMM8 on amd64, the host's x87 left
to host code. docs/x87.md has the definition, what it changes and its order; what follows
is the model it replaced, which its stage 4 deleted: none of it is in the code.

### Where it stands

The lifter's x87 is a stack already (push, pop, entries from the top), and the lowering
computes on the host's stack in place with LoweringOptimization::Resident and InPlace,
defaults since bKRNL's exports and bRunner's replaced libraries declare Leaves where they
leave the x87 alone, which spares them the raw save. With both: x87 3.78 to 1.08 ns (-71%), release, lowered,
median of three; what they cost is the stack's store and load, about 70 ns, wherever
host code runs:

- Host code, a binding or a hook, declares what it does with the x87 (HostTraits::X87,
  an X87Use, through everything it calls), and the dispatcher keeps the guest's stack from
  it accordingly. Leaves: the stack stays in the host's, and a debug build compares the
  whole x87 state around the call. Arbitrary, the default: the host's x87 state is set
  aside raw (FNSAVE, FRSTOR) around the call, so that any host code is safe, a mod's
  among it; a guest call it makes gets the stack back raw, and the host code's own x87
  state is set aside meanwhile, never converted. Guest: the stack is stored into the
  context for code that reads it there; directly translated code keeps the condition
  codes in the host's x87 alone, so the thread stops there instead.
- Handlers leave the x87 alone, so a generic call stores the stack only where its
  operation names the stack's slots. Proven at build time: GCC builds bJIT with
  -mno-fancy-math-387, and tools/check-x87.sh fails the build where the library has an
  x87 instruction outside a function of long double. It found GCC's FPREM loops for fmod
  and remainder in the FRem handlers, which compute through Float80 now. A fault in guest
  memory in a handler leaves the stack where it was: the POSIX fault handler goes back to
  the recovery point past the signal's return, as the Windows one does, which puts back
  the x87 the handler interrupted.
- Short benchmark, release, median of three, resident and in place against before: rep
  movsd 77.8 to 9.1 ns (-88%), hookInstruction 149.4 to 15.5 ns (-90%), hookReturn
  42.7 to 43.5 ns (+2%), macro 14.02 to 13.09 ms a pass (-7%). Direct's declared hooks
  86.6 to 15.3 ns (-82%), as its hook stub no longer saves the x87 itself.
- The debug build's comparison leaves out the last instruction's pointers (FIP, FCS,
  FOP, FDP, FDS): Linux on AMD loads a dummy value before it restores a thread's x87, so
  that FXSAVE leaks nothing, which changes them across any context switch.

## 6. The rest

Partial registers as writes of their bits that keep the others (`mov al`, `mov ah`);
string operations whole, on step 0's fault outcomes, lowered to the host's `rep` forms;
the i386's integer rules in their definitions (masked counts, the wide multiply's two
halves, DIV's #DE, BSF's unspecified destination, SHLD and SHRD); locked operations
whole, never a load and a store.

### Where it stands

- REP MOVS and STOS are one `copymemory` or `fillmemory` of ECX elements, counted
  negative where DF is set, after which ESI, EDI and ECX are set from the count: the
  instruction no longer ends its block. Each element reads what the ones before it
  wrote, as the i386's do over themselves; the handler copies whole runs with memmove
  where none does, and marks their pages once. On amd64 they lower to `rep stos` and
  `rep movs` with 32-bit addressing, which wraps as the i386's does, where the guest's
  addresses are flat (see "Copies and fills" in lowering.md). REP CMPS, SCAS and LODS
  stay one element a pass.
- rep movsd 256 B, lowered: 115 to 9.0 ns (-92%), direct 10.9.
- Partial registers were already inserts that keep the other bits. A part at a value's
  low 8 or 16 bits now lowers to a mov of that width into its register (MovMerge), and
  one taken from there to a movzx: one instruction for seven, and one for three. The
  macro program: 13.69 to 13.61 ms a pass (-0.6%).
- The integer rules were already in their definitions: masked counts, the wide
  multiply's halves, DIV's #DE as a faultif before anything changes, BSF, SHLD and
  SHRD; locked operations are whole atomicrmw and cmpxchg.
- What a lowered boot to Press Start still covers with the generic form: 431 of
  353486 operations. copymemory and fillmemory 223, the i64 divisions and remainders
  of DIV and IDIV 90, flagsof 69 (shifts by a register count, multiplies, bit scans),
  the x87's transcendentals 18, barriers 22. Their host forms take operands in fixed
  registers (RSI, RDI and RCX; RAX and RDX; CL), which allocation does not place yet:
  with the heavier lowering work of section 7. Divisions now lower to div and idiv:
  the guest state homed in RAX and RDX goes to the context while they divide, and the
  handler's stops (a zero divisor, the least value by -1) come before; the boot's
  generic operations 431 to 341, none of them a division. The flags of shifts and
  rotates by a register count are the host's by CL, RCX's guest state in the context
  while it holds the count, and IMUL's the host's imul on the status flags all clear,
  as the interpreter runs both; the macro program 13.60 to 12.98 ms a pass (-4.6%).
  Copies and fills are now the host's `rep` forms, DF set around a downward one and
  cleared by the fault handler where a fault resumes at a landing, and a loop of the
  encoder's marks the pages: census, 692 generic forms gone, -87.1 KB in 441 blocks,
  +0.9 KB in 21.
  BT of a bit a register numbers is
  `bt r, r` on the flags before; none of the 69 at boot were one.
- An expansion of the other flag kinds into bIL cannot leave the unspecified flags the
  interpreter takes from the host's instruction (IMUL's, BSF's, a shift's past the
  width): it waits for step 0's capture and replay of unspecified values under
  coherence, which section 7 needs for aarch64 too.

## 7. Expansion

The expand pass and the legality tables. Designed here; built in the steps below, the
last of them with aarch64's lowering.

### What it is

An operation a host cannot execute whole, by any form of its own, is rewritten into
simpler bIL before its block is covered: only for that host, only where its legality
table says so. Nothing else decomposes: the lifter writes each guest operation whole,
and Magnum's passes keep it so.

### Where it runs

In the lowering, on its own copy of the block, after Magnum and after the interpreter's
block is prepared. The interpreter and coherence keep the block as Magnum left it, so a
coherence check compares each expansion with the definition it expands, never with
itself. The copy is prepared again for the generic forms of what its expansions made.

### The legality table

Each Host has one: for an operation, by its opcode, type and, for flagsof, kind, whether
the host takes it **whole** (by a form, or by the handler's call) or **expands** it.
An operation the table expands that has no expansion stays whole: legality never fails a
block, it only chooses. amd64's table is all whole: every operation has a form there, or
is the handler's on purpose (section 6's census).

### Expansions

Host-neutral, in `lower/Expansion.cpp`, one function for each family, each written from
the definition it expands (bil/Flags.cpp, the interpreter's handlers):

- **flagsof**, by kind: the flags a host has no register for, from integer operations;
  on aarch64, NZCV from the operation where it has an S form, AF and PF in general
  registers where something reads them (FlagBit, Condition, FlagsBits). The lifter's
  flag computations before section 1 are where they start.
- **f80**: on aarch64, as decided for its direct translator, f64 with the precision
  control's 24 and 53 bits rounded in integer operations.
- **Vector operations** NEON has no instruction for.
- Copies and fills, the x87's transcendentals and barriers stay whole everywhere: the
  handler is their form.

An expansion leaves the flags its definition leaves unspecified clear: see below.

### Unspecified values, first

The interpreter takes the unspecified flags from the host's instruction on amd64, and
leaves them clear elsewhere; coherence compares every slot and every store. An expansion
leaves the flags its definition does not define clear, as the interpreter does on every
host but amd64; with `LoweringExpansion::All`, the interpreter leaves them clear on amd64
too (`bil::setUnspecifiedFlags`), so coherence compares each expansion with its
definition exactly. That costs an expansion little: the shifts' and rotates' CF and OF
are masked by their counts, and the other kinds' unspecified flags are clear already.

Exactness is what lets coherence see through PUSHF and LAHF: the flags become integer
bits there, stored to memory or a register, where a mask beside a flags value cannot
follow without tracking it through every integer operation. Masks were the first plan,
and the interpreter keeps them still: each flags value's undefined bits beside it, from
the definitions' Defined, the status slot compared under them, and a read of an
unspecified flag (a Condition or FlagBit of a bit not defined) logged as its own kind of
report, with the operation that left it, as section 1 says. A host whose instructions
leave unspecified flags otherwise than clear, as amd64's, compares under them.

The gate's checksums across modes take EFLAGS whole: the expanded mode is not compared
with the interpreted one, which leaves those flags as the host does, but checked block by
block by coherence.

### Tested on amd64 before aarch64

A setting, not an optimization: `LoweringExpansion::All` has the lowering expand every
operation an expansion exists for, on amd64 too, legal or not. A gate mode runs the
tests so, lowered and coherence-checked, so every expansion is checked on the host we
have before a host needs it.

### Steps

1. The interpreter's defined bits of each flags value; coherence under them, and its
   report of a read of an unspecified flag.
2. `Host::Legality`, the lowering's copy, its preparation again, and `LoweringExpansion::All`;
   amd64's table all whole, nothing expanded by default.
3. The flags kinds' expansions, each through the gate's expanded mode.
4. aarch64's table and forms, with its lowering.

### Where it stands

- Step 1 is done. A flags value in the interpreter holds its undefined bits in its
  cell's High: the flags its definition leaves unspecified, those it keeps from flags
  that were, and for ADC and SBB every flag where CF was; and the guest instruction that
  left them so. getstate and setstate of the flags slot carry them through the block. A
  condition or flag bit that reads one is noted, the block's first, and coherence logs it
  once a block as its own kind of report, not a difference: on amd64 the interpreter's
  unspecified flags are the host's, so such a read is still coherent. Coherence and the
  tests' both-ways comparison take the status slot under the defined bits. A lowered
  block's frame keeps no note, and its flags no undefined bits. BLACK's boot to Press Start
  reads no unspecified flag.
- Step 2 is done. `Host::Legal` is the legality table, none on amd64: every operation
  whole. `lower::expand` (lower/Expansion.cpp) copies a block with each operation its
  table expands, or with `LoweringExpansion::All` (`setLoweringExpansion`, the tests'
  `--expand-all`) each that has an expansion, rewritten by it; the translator prepares
  the copy again and lowers it, and the interpreter's block stays as Magnum left it.
- Step 3 is done for flagsof, every kind at every width: lower/Expansion.cpp writes each
  from bil/Flags.cpp's definition in integer operations, AddCarry and SubBorrow, Extract
  and PopCount, and selects the flags before where a count of zero keeps them. A unit
  test runs each kind's flagsof and its expansion in the interpreter over edge and random
  operands, the unspecified flags clear, and they agree exactly. The gate's expanded
  mode, in place of its coherence mode, lowers the suite with `--expand-all` under
  coherence; bRunner takes
  `--lowering-expand-all`.

### aarch64, as designed (step 4)

Written before any of it is built, as the amd64 lowering's design was; built only where
its code can run: on the S25 through adb, or under qemu-user. Neither is here as this is
written, and neither is installed without the user.

**Layout**, the direct translator's (translate/aarch64/Registers.hpp), so that the stubs
and the bindings stand: EAX to EDI in W19 to W26, the homes; X27 the context, X28 the
guest's base; XMM0 to 7 in V16 to V23, MM0 to 7 in V24 to V31; the x87 registers in the
context's DoubleFPR. X0 to X11, X13, X16 and X17 are the temporaries; X18 is never
touched.

**Flags.** NZCV is the flags register class, holding ZF, SF, OF and CF. aarch64's C is CF
after an addition and its inverse after a subtraction: a form that leaves C inverted says
so, and Settle inverts it, by CFINV where the host has FEAT_FlagM (HostFeatures), by MRS,
EOR and MSR elsewhere, only where something reads CF. PF and AF have no bit: a flags value
is NZCV only where nothing reads its PF or AF.

**The table** is the first that needs more than the operation: whether a flagsof's PF or
AF is read is its users' (Condition P and NP, FlagBit PF and AF, FlagsBits, and the flags
it is kept in by the kinds that preserve them). `Host::Legal` then takes the block and the
operation's index. aarch64's table:

- flagsof add, sub, adc, sbb, inc, dec, neg and logic of i32, PF and AF unread: whole, by
  ADDS, SUBS, ADCS, SBCS and ANDS; of i8 and i16, by the same on operands shifted to the
  top of the register (LSL 24 or 16), which ZF, SF, CF and OF then are of.
- Every other flagsof, and those whose PF or AF is read: expanded.
- Integer operations, loads, stores and the atomics: whole, by forms.
- f80 operations: expanded into f64 ones, the precision control's 24 and 53 bits rounded
  in integer operations. The interpreter then runs the x87 in f64 too, as with the flags'
  clear convention: a setting `LoweringExpansion::All` takes on amd64, so the expansion is
  checked there exactly first.
- Vector operations NEON has an instruction for, or a short sequence a form makes
  (PMADDWD by SMULL and ADDP, PSADBW by UABDL and an add across): whole; any other
  expanded into lane operations.
- Copies, fills, barriers and the transcendentals: whole, by the handler's call.

**Steps**, each gated by the twelve modes on the device, with coherence:

1. Every operation by its handler's call: aarch64's Host with the codes the stages need
   (moves, loads and stores of the context, calls, exits), its encoder and its stack
   frame; the status in the context at every edge (Boundary's plain path), composed and
   decomposed as the direct translator does. The correct baseline.
2. Integer forms, the homes in W19 to W26, the registers between instructions.
3. The flags table above, NZCV kept across a block, then across its linked edges.
4. NEON forms and the vector table.
5. The x87 in f64, by the f80 expansions.

Each switch stays switchable, as amd64's are; BLACK boots on the device coherence-checked
after each step.

### Done when

Every expansion passes the expanded gate mode and a coherence-checked boot with
`LoweringExpansion::All`; amd64's default code is unchanged; aarch64 lowers BLACK through its
table.

## Order

0 and 1 first; 1 is benchmarked as soon as it passes, before anything after it is
designed further.
