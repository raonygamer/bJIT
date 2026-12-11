# The lowering

How bJIT turns a bIL block into host code: its rule, its parts, the data they exchange, how
it is checked, and the order it is built in. It replaces the block selector, whose patterns
each decided, emitted and changed shared state at once and broke one another.

## Status

Steps 0 and 1 of the order below are done, and step 2a is under way. Nothing of the first
lowering is left: the block selector, the lowering of one instruction at a time under it,
and what only they used (the lifter's string, x87 and wide-arithmetic matchers, the flag
matcher, barriers naming slots, the stubs' helper and x87 conversion, the context's value
cells).

`ExecutionMode::Lowered` runs on amd64: every block is lowered at its first translation,
through the plain version of each stage. A lowered guest leaves what an interpreted one
does, slot for slot: the gate below passes, and from here each step replaces generic forms
or plain decisions with better ones.

- Stages with code: Boundary, Cover, Schedule, Settle, FloatControl, Placement, Stacking,
  Verifier, the amd64 Encoder. Stacking has its plain version, and since 5a-5 the one
  that keeps values on the stack, see "x87 values" below; `LoweringOptimization::Stack`
  switches the latter off (`--without=stack`).
  Demand and Dependence have their first parts, below. Liveness is what Placement
  allocates by.
- f80 sums, differences, products, quotients and square roots are the host's x87's since
  5a-1, where they round in the guest's control word as it is there. Since 5a-2 so are an
  f80's negation, absolute value, rounding to an integer in the control word's rounding,
  its comparisons, its conversions from an integer and truncated to one, and the x87
  registers read and written at a computed index, and since 5a-3 an f80 made of an f32
  or an f64 and made one, with an f64's loads and stores, and an f80 constant. The
  transcendentals are handlers' still. 5a is done with these: a block's x87 values are on
  the host's stack between its instructions, and no block of the benchmarks loads a
  control word.
- bIL has a stack's operations since 5b-1, see "The guest's x87 stack" below, and since
  5b-2 the lifter's x87 instructions are those. `magnum::optimize` expands them first,
  so the lowering sees what it did before. Since 5b-3a the stubs have the two thunks
  that residency converts with, and since 5b-3b `LoweringOptimization::Resident`
  (`--without=resident`) has the guest's x87 stack in the
  host's at a block's edges: the stubs carry it, a block that does not touch it passes
  it through, and one that does stores it first and loads it where it goes on. Since
  5b-4a `LoweringOptimization::InPlace` (`--without=inplace`, on Resident) has a block
  compute in the host's stack where the host's
  `CoverStack` has an idiom for each of its stack operations, which so far are a pop,
  a push of an entry and an entry written with the top, and since 5b-4b a push of an
  f32, an f64, a signed integer or a constant, and the top stored as an f32 or an f64,
  and since 5b-4c an entry's arithmetic with the top, of the top with an f32, an f64 or
  an integer from memory, either way round, the top's sign, square root and rounding,
  and an exchange of the top with an entry, and since 5b-4d a comparison of the top with
  an entry and a read of the stack's top, and since 5b-4e of the top with memory, by
  `fcom` or `ficom` and the status word's condition bits, and since 5b-4f the top made an
  integer, by `fist`, or `fistp` and `fisttp` with the guest's pop, and the x87's functions,
  `fscale` and, with `LoweringOptimization::Transcendentals` (`--without=transcendentals`),
  the transcendentals, the vendor's in their last bits; any other block is stored as before, and the
  log's `stack` lines say what refused it. Both are among the defaults since host code
  declares what it does to the x87 (`X87Use`). An entry computed with the top and the top
  dropped right after are the x87's popping form, `fmulp st(i), st0`, with
  `LoweringOptimization::Popped` (`--without=popped`); a value moved between the x87 and
  another register goes through the context's exchange cell (`ThreadContext::Exchange`)
  rather than a frame's slot, with `LoweringOptimization::Frames` (`--without=frames`).
- Schedule moves what leaves a flags register to right before the read that names it,
  where Dependence allows; `LoweringOptimization::Schedule` switches that off
  (`--without=schedule`), which leaves bIL's order.
- Boundary keeps the guest's general registers, and since 4a-4 its XMM registers, in
  their homes within a block, and
  brings them to the context around a generic form's call and at the landing;
  `LoweringOptimization::Homes` switches that off (`--without=homes`), which leaves all of
  guest state in the context between a block's edges.
- Boundary is lazy (2e): a part of guest state moves between its home and the context
  only where something needs it on the other side, and the host's control values are
  loaded only for a handler that may compute by them;
  `LoweringOptimization::Transitions` switches that off (`--without=transitions`).
- The guest's flags are in the context at a lowered block's edges, with no `pushfq` and
  `popfq` (2e), and the flags an instruction writes are written a byte at once (2f);
  `LoweringOptimization::Writes` switches the latter off (`--without=writes`).
- Settle reads a condition from the host's flags where they still hold it, and from a
  value otherwise; `LoweringOptimization::Flags` switches that off (`--without=flags`),
  which leaves every condition a value. The comparisons and the carry and overflow forms
  name the flags they leave and the value they make of them; a `branch`, an `exitif`, a
  `faultif` and a `select` read such a condition by its flags register, and an i1's `not`
  hands the flags on by the opposite condition.
- Demand has a value its form leaves in the flags made in a register only where a form
  reads it from one; `LoweringOptimization::Demand` switches that off
  (`--without=demand`), which leaves every such value its register.
- A form takes a constant operand as its instruction's immediate where the instruction
  holds one (3): `add`, `sub`, `and`, `or` and `xor`'s second operand, what a comparison
  compares with, a store's value, and what a carry or an overflow form adds or subtracts. A
  carry or borrow in that is the constant zero is none: the form is then `add`'s flags,
  or `cmp`'s of the operands themselves, with no `bt` and no `adc` or `sbb`. A form says which of an operation's operands it
  takes so (`Form::ImmediatesRead`), by the constant and the width it computes in: any
  constant of up to 32 bits, and of 64 one that is its low 32 sign-extended. Demand has a
  constant in a register only where a form reads it from one, so one that every user
  takes as an immediate has no instruction of its own. A shift's constant count is one.
  `LoweringOptimization::Immediates` switches that off (`--without=immediates`), which
  leaves every constant loaded into a register.
- An instruction's flags are read by every operation they are a condition of (3). The
  lift has an `add`'s carry and overflow, each an operation of the same operands, and its
  zero flag, the sum compared with zero, follow the sum; each had instructions of its
  own, the add made three times and a `cmp`. The form of `add`, `sub`, `and`, `or` and
  `xor` now looks at the operations soon after its own (`FusionReach`) for those that are
  conditions of the flags its instruction leaves: a carry or borrow out and an overflow of
  the same operands with nothing carried in, of an `add` or a `sub` that computes in its
  type's own bits, and the result compared with zero. Each has the flags register the
  instruction names, and its register, where one is demanded, set by a read of them right
  after, while they stand, with a truth for Settle; its own form then makes nothing. A
  value is the same whichever instruction's flags say it, so nothing else knows of it.
  `LoweringOptimization::Fused` switches that off (`--without=fused`), which leaves each
  its own instructions.
- Forms (2a, so far): constants of the integer types and i1; `getstate` and `setstate` of
  slots of the integer types and of i1, a bit of its byte; `add`, `sub`, `mul`, `and`, `or`,
  `xor`, `not` and `neg`; shifts and rotates by a constant, and shifts by a count in a
  register where the processor shifts so with the flags left (BMI2's `shlx`, `shrx` and
  `sarx`: a narrow type's count cut to its bits first, as bIL counts; a rotate by such a
  count, and every such shift on another processor, is the handler's); `getstate` and
  `setstate` of an XMM register, a copy of its 16 bytes; `extractlane` of an f32 lane, the
  register itself for the lowest and `pshufd` for another, and `insertlane` of the lowest,
  `movss` between registers (4a-1: an f32 is a vector register's low 32 bits, whatever the
  rest holds, and a host instruction says the class of register each operand is, which
  the Verifier holds it to); `fadd`, `fsub`, `fmul`, `fdiv` and `fsqrt` of f32s, the host's
  `addss` and so on, where the environment the operation rounds in is the guest's MXCSR as
  it is there (4a-2, see Floating point); `fmin` and `fmax` of f32s, `minss` and `maxss`;
  the same of f32 lanes, `vfadd`, `vfsub`, `vfmul`, `vfdiv` and `vfsqrt` by `addps` and so
  on under the same rule, `vmin` and `vmax` by `minps` and `maxps`, and a v128's `vand`,
  `vor`, `vxor` and `vandn` by `andps`, `orps`, `xorps` and `andnps` (4a-5); `vfcmp` by `cmpps`, whose predicates are
  numbered as bIL's, `vshuffle` of f32 lanes by `shufps` where its two low lanes are operand
  0's and its two high ones operand 1's, `vunpacklo` and `vunpackhi` of f32 lanes by
  `unpcklps` and `unpckhps`, and `signmask` of them by `movmskps` (4a-6). `frecip`, `frsqrt`
  and their lanes' stay the handler's: bIL has the console's estimates, and a host's `rcpps`
  and `rsqrtps` are its own; a v128's integer lanes, which MMX's operations lift to, by
  SSE2's instructions where amd64 has one for the lanes before SSE4.1: `vadd` and `vsub`
  (`paddb` to `paddq`, `psubb` to `psubq`), their saturating ones of bytes and words,
  `vmul`, `vmulhi`, `vmulhiu` and `vmaddpairs` of words, `vavgu`, `vsad`, `vcmpeq` and
  `vcmpgt` of bytes, words and doublewords, `vpacks` and `vpacku`, `vunpacklo` and
  `vunpackhi` of every lane, `vmin` and `vmax` of words and `vminu` and `vmaxu` of bytes
  (4b-1); `vshl`, `vshr` and `vsar` of words, doublewords and quadwords by `psllw` and so
  on, the count moved to a vector register, which counts as bIL does past a lane's width;
  `vshuffle` of words by `pshuflw` where the four high ones stay, as PSHUFW lifts;
  `extractlane` and `insertlane` of a word by `pextrw` and `pinsrw`; `vitof` by `cvtdq2ps`
  and `vftoi` by `cvtps2dq` where the mode is the guest's MXCSR's as it is there, and by
  `cvttps2dq` where it is toward zero (4b-2). An MMX register is its i64 slot in the context still, moved to a vector
  register and back around each operation;
  the four f32 comparisons, `ucomiss` and a read of its flags, two for equal; `itof` of an
  i32 or an i64 to an f32 rounded by the guest's MXCSR, `cvtsi2ss`, and `ftoi` of an f32 to
  an i32 or an i64, `cvttss2si` (4a-3); `load` and `store` of an f32 and of a v128, `movss`
  and `movups`, a store with its marks as an integer's; the v128 constant zero, `pxor`,
  made only where a form reads it from a register; `extractlane` of an i32 or an i64 lane,
  `movd` and `movq`, after a `pshufd` for one that is not the lowest; `insertlane` of the
  lowest i32 or i64 lane, the move alone into the zero vector, as the lifter has a load of
  4 bytes or 8 to a register, and of an i64x2's high lane, `punpcklqdq`; `zext`, `sext`
  and `trunc`;
  `extract` and `insert`; the six integer comparisons; the carry, borrow and overflow
  flags; `select` of the integer types and i1; `load` and `store` of the integer types, but
  a device's; `jump` and `call`, a linked exit; `branch`, a test and a jump between two
  linked exits; `exitif`, a linked exit jumped over; `indirect`, `callindirect` and
  `return`, an exit by the table of indirect entries; `exit`, an exit through the
  dispatcher; `stop`, and `faultif` where its condition is set, an exit that makes the
  stop the thread's. Every other operation has its generic form.
  `LoweringOptimization::Forms` switches them off (`--without=forms` in the tests and
  benchmarks), which leaves step 1's code.
- Placement allocates (2d-2b): a block's values stay in the host's temporaries from one
  instruction to the next, and a value copied from a home is the home until the home is
  written; `LoweringOptimization::Registers` switches that off (`--without=registers`),
  which leaves the plain Placement, every virtual register in a spill slot and an
  instruction's operands in the temporaries only while it runs.
- A value that ends in a guest register is written in the register's home where the home
  is free until then (2d-2c); `LoweringOptimization::Targets` switches that off
  (`--without=targets`), which leaves it written in a temporary and copied. A value
  stays across a handler's call in a temporary the call does not change;
  `LoweringOptimization::Kept` switches that off (`--without=kept`).
- A jump is a linked exit, and so are a call, a branch's two ways and an exitif's: the
  dispatcher links each to the next block's code, as it links directly translated blocks.
  Returns and indirect branches find their block in the table of indirect entries. The
  other ways out of a block (`exit`, `stop`, a fault) leave through the dispatcher, by
  code of the block's own: every terminator has a form. Hooked and watched instructions go through the execution stubs' hook stub
  and patch points, with the state at its homes around them.
- A translation rule's bIL applies wherever blocks are lifted, lowered or interpreted. Code
  translated directly takes only a rule's amd64 form: the two keep the x87's registers in
  different places, so a lowered block cannot stand among directly translated ones, and a
  rule of bIL alone leaves its instructions as they are there until the lowering replaces the
  direct translator. RuleTest's tests of such rules run in the lifted modes only.
- The regression corpus replays: `bJITTests --replay=<folder>` runs each captured block
  lowered against the interpreter, with amd64's forms and with the generic form alone.

## The rule

Correctness is mandatory; optimization is incremental.

- **bIL is the only authority on what the guest sees.** A lowered block leaves exactly the
  state, memory and exits the interpreter leaves for the same bIL, flags the i386 leaves
  undefined included: where the lifter keeps a flag or gives it a value, the lowering does
  too, whatever a host instruction does to it. The guest's encoding is never consulted.
- **Every stage has a plain version that is correct on its own**, built first. An
  optimization only replaces one plain decision with a better one, and has a switch that
  puts the plain one back:

  | Stage | Plain version | Optimization |
  |---|---|---|
  | Cover | the generic form of every operation | specialized forms |
  | Schedule | bIL's order | reordering over Dependence |
  | Boundary | guest state synchronized with its homes at every edge | residency across edges |
  | Settle | flags are values, stored to their slots | flags kept in host flags |
  | FloatControl | control word and MXCSR loaded around every use | known values, hoisted and merged writes |
  | Allocation | every virtual register in a spill slot | register assignment |
  | Stacking | every x87 value loaded and stored around its use | values kept on the stack |

- **Optimizations never depend on one another's state.** They meet only in data: the Block,
  the Demand plan and Boundary's edge contract. Any one turned off leaves a correct block;
  the gate checks each one off on its own.

## What is the lowering's

Magnum owns bIL's passes and decides when blocks are optimized; it knows no host. The
lowering starts from the block Magnum leaves and owns everything host-specific: choosing
host instructions, ordering them, assigning registers and the x87 stack, and encoding.

## When it runs

Tier 0: every block is lowered when it is first translated, in `ExecutionMode::Lowered`
(`--lowered`). No tiering yet: hot-block tiers in the background come later, measured
against this.

## Layout

Everything that is not specific to one host is in `src/lower/`, namespace `bjit::lower`,
written against a host description. A host's folder has only what is its own.

| Name | Kind | Role |
|---|---|---|
| `Block`, `Instruction` | data | a block in the lowering's form: instructions over virtual registers |
| `Builder` | tool | appends instructions and virtual registers |
| `Printer` | tool | a block as text, for dumps and logs |
| `Verifier` | tool | a block's invariants, checked after every stage |
| `Boundary` | stage | the contract at each edge of the block |
| `Demand` | analysis | what each bIL value's users need |
| `Cover` | stage | forms covering the bIL, cheapest first, expanded into a Block |
| `Dependence` | analysis | what orders instructions: data, memory, flags, control words, ordering points |
| `Schedule` | stage | the order, from Dependence only |
| `Settle` | stage | flag conditions kept in host flags or made values |
| `FloatControl` | stage | control-word and MXCSR writes where the needed value changes |
| `Liveness` | analysis | where each virtual register is live |
| `Placement`, `Spill` | stage | host registers for virtual ones, and the spills that make it fit |

`src/lower/amd64/`: the host description (register file, flag conditions, mode registers,
calling convention, instruction effects), the form entries, `Stacking` (x86 hosts only) and
`Encoder`. The hook's entry stub is with the other stubs in `execute/`, one for every way
code is made.

## Pipeline

    Boundary → Demand → Cover → Schedule → Settle → FloatControl → Placement+Spill → Stacking → Encoder

Dependence feeds Schedule, Settle and FloatControl; Liveness feeds allocation. Verifier runs
between every two stages. Each stage logs under `LogCategory::Lowering`, its lines starting
with its name (`cover`, …), writes its block to the translation dump, and fails only by
returning a failure, never by emitting part of a block:

    Failure { Stage, Operation, Form, Reason }

A failure fails the translation, and the guest's run with it. Nothing falls back to the
direct translator: its code re-encodes the guest's instructions, which passes over the
rules' bIL and hides the block from Magnum. With a generic form for every operation, only a
defect makes a failure.

## Data

**Instruction.** A kind, a host instruction code the host description interprets, up to four
operands and its effects:

- kinds: host instruction, copy (one register class), guest-instruction marker (code map,
  hooks, patch points), call (with a clobber mask), exit, label;
- operands: virtual register, host register, immediate, memory (base and index virtual
  registers, scale, displacement, whether the guest's);
- effects, from the host description: registers read and written, flags read and written,
  control words read, memory loaded or stored, ordering, x87 stack effect;
- the bIL operation it came from, as information for logs and dumps, never as input to a
  decision.

**Virtual registers** have a class: general (32 or 64 bits), vector, x87 value. Stacking
turns x87 values into stack positions; allocation the others into host registers.

A general register holds its value zero-extended from its type's bits to the register's 64,
as an interpreter's cell does, so a spill slot is a cell whichever instruction wrote it, a
form's or a handler's. An i1 is 0 or 1. It holds where an operation's instructions end:
among them, the register they compute may hold more until one drops it, as an 8-bit sum
does before its `movzx`. The verifier holds host instructions to it: none only writes fewer
than 32 bits of a register, which would leave the rest; one that reads the register too,
as a `setcc` of a zeroed one, keeps what it read. Only a cell's low half is a general
register's; what a handler leaves in the high half is nothing's value.

**Host instructions** are named by the host's codes (`amd64/Instruction.hpp`). The host
description says, for each, its name, how many operands it has, which it reads and writes,
what each may be (a register, memory, an immediate, a label), the bits of each where they are not
the instruction's width, and what it does with the flags: leaves them, writes them, reads
them. The stages that are not the host's own know an instruction by that alone.

**Flags** between host instructions are the host's own, and nothing's value: bIL's flags
are i1s in their slots. An instruction may read them only as a host instruction before it
left them, with nothing between that has its own way with them: a marker, a call, an exit,
a label, a copy of the flags themselves. Copies of other registers, to and from slots too,
leave them, and so does making the frame, so a placed `cmp` and its `setcc` still meet.

A **flags register** is a virtual register of its own class: the flags as one instruction
of the block left them. The instruction names the register it leaves, and a conditional
instruction anywhere after it may name the one it reads, whatever is between: that is a
form saying which flags it means, not that they are still the host's. Settle makes it true.
An instruction that names none reads the flags as the instruction before it left them, as
a form's own `bt` and `adc` do. A **truth** says a general register holds what a flags
register says by a condition, 1 or 0: the form that made both records it, so that nothing
makes the value twice.

**Memory** is addressed by a register, the host's or one of the block's own, which the
instruction reads whatever it does with the memory. The guest's memory is at a guest
address, an i32 in a register of the block's own, with no displacement: an address wraps
at 32 bits, and the register holds it wrapped. The host reaches it by the guest's base
where addressing is based. A host instruction that accesses it may fault, and names its
**landing**: a label after it, where the block goes on if it does.

**Labels** are numbered, and bound once, after every instruction that names them: a block
has no way back, so one pass over it sees every way to a place before the place. An exit
always taken ends the block or is followed by a label, which is reached only by what names
it. The verifier follows that: at a label a register is written only if it is wherever the
label is gone to from, so a landing cannot read what the access that faulted would have
written, and the flags there are no instruction's.

**Conditional instructions** read the flags by one of the host's conditions, which the
instruction carries beside its code: amd64's `set`, `cmov` and `j`, each of its sixteen
conditions. One's name ends with its condition's (`sete`, `cmovne`, `jb`).

**Jumps** within a block are host instructions with a label as an operand, where the host
description says the instruction takes one: `j` on amd64, a conditional instruction.
One goes on at its label or at the next instruction. It is of no width, and prints as its
name and its label.

**Placed**, a block has no virtual register as an operand: each is a host register, memory,
an immediate or a spill slot. Flags registers stay named, for the verifier. The plain Placement gives every virtual register a slot of its
own; around a host instruction it copies the operands read from their slots into the host's
temporaries, which hold nothing between two instructions, and the operands written back
after it; a register that addresses memory is read so. Calls take the slots themselves.

## Forms

A form is data: the bIL shape it matches (a root operation and operand subtrees it folds),
a predicate over bIL and Demand, a cost, and an expansion through Builder into instructions.
Matching never emits and never touches resources. A host's forms are a table by the root
operation's opcode (`amd64/Form.cpp`), so Cover asks an operation only of its own.

Cover tiles each tree of the block: operations whose value has more than one user, or that
must happen where they are (state, memory, exits), are roots; others may be folded into their
user's form. It picks the cheapest tiling by dynamic programming, and every operation is
covered exactly once.

Demand is what the users of each value need of it, computed once every operation has its
form, which the source alone chooses. So far it is of conditions: a form says which
operands it reads from the host's flags where they are in them (`ConditionsRead`), and
whether it leaves its result there, as its own instruction's condition or as its
operand's (`Left`). A value is conditional where its form leaves it so, and registered
where any form reads it otherwise; a form that leaves a condition makes the value's
register only where it is registered. A read Settle cannot keep still finds a value:
Settle makes one where the flags register is left. The plain version has every value
registered.

The fallback is built in: **every bIL operation has a generic form**, shared by every host,
which runs the operation's interpreter handler as the interpreter's loop does: a call with
the operation as the interpreter prepares it and a frame whose cells are the spill slots of
the operation's virtual registers, then, for an operation that may end the block, an exit
taken where the handler did. The handler records how it ended, so terminators, conditional
exits and faults have their generic form too: the exit leaves through the dispatcher, for
where the record says. bIL tells what an operation does beyond computing (`bil::effects`:
whether it reads or writes guest state, may end the block, accesses the guest's memory), by
its shape, which is what the form goes by for what its call needs around it. It
takes whatever the interpreter prepares, so an operation without one is a block the
interpreter cannot run either. The census counts generic forms chosen, and the
lowering's log has a line for each, `cover 0x…: generic <opcode>.<type>`, which a run's log
sorted and counted is the list of forms a title still lacks; the goal for BLACK is zero, but a block with generic forms is a correct block.

## Dependence and Schedule

Dependence is what orders a block's instructions, found from the Block alone. The
instructions are in groups that stay whole: one that reads the host's flags and names no
flags register stays with the instruction that wrote them, and all between. A group stays
after the groups before it that it depends on:

- **data**: it reads a register one of them writes, or writes one it reads or writes. A
  flags register is one, so a read by name stays after what leaves it, and no more: where
  the host's flags have gone by then is Settle's to mend;
- **memory**: the same of the bytes of the thread's context, by the bytes two accesses
  share, and of all other memory, the guest's and the write marks, as one place;
- **faults**: an access that may fault leaves the block there with guest state as it is,
  so nothing that writes memory crosses it, nor another such access;
- **ordering points**: nothing crosses a marker, a call, an exit, a label, a jump to one,
  or a copy of a register of the host's own, which the boundary's are.

Any order of the groups that keeps each after those it depends on does what the block
does. Schedule makes one, and fails if what it made does not hold by Dependence
(`holds`), on every block: the check is the stage's, not a test's. It chooses from the
block's end to its start, each group once all that depend on it are placed: the group
that leaves the flags register wanted where the placed ones start, where it can go there;
else the last in the block's own order. With nothing wanted that is bIL's order, which is
also the plain version. So a comparison only a branch reads goes right before the branch,
past the writes of the guest's flags that the lift puts between them, and Settle keeps
the read.

Control words, the x87 stack and register pressure are not Dependence's yet: no form
has a value in them. They come with the steps that add those forms.

## Settle

A comparison's result is a condition of the host's flags before it is a value, and what
reads it next (a jump, a conditional move, a set) reads flags. A form says so with a flags
register: the comparing instruction names the register it leaves, and the instruction
that reads the condition names it too, however far after. Settle then decides, for each
such read, where the condition is read from:

- **a value**, the plain version: a general register that holds the condition as 1 or 0,
  the one a truth names or one Settle makes where the flags register is left (`MakeValue`,
  the host's instructions for it, which leave the flags). The read becomes the host's test
  of that register (`TestValue`) and the same instruction by the condition the test
  leaves where the value is set. A truth of the opposite condition (`Opposite`) serves
  too, read where its value is clear: a branch that jumps where a comparison does not
  hold tests the comparison's own value;
- **the flags themselves**, the optimization: where the register the read names is still
  what the host's flags hold, the read stays as it is. Nothing between the two has its own
  way with the flags, or writes them: Settle walks the block as the verifier does, with
  its own tests counted.

A test Settle adds writes the flags, so a read after it that named what stood before is
of a value too. One that names no register and would read past such a test is a form's
defect, and fails the stage.

Settled, a block's reads of a flags register are all of the flags that stand, and the
verifier holds every later stage to it: FloatControl and Placement add copies, which leave
the flags. `LoweringOptimization::Flags` switches the optimization off (`--without=flags`),
which leaves every condition a value.

Guest flags are not Settle's yet: bIL's flags are i1s stored to their slots' bits, each
from its own value. Keeping them in the host's flags across a block's edge, where a linked
exit has them at home, comes with Boundary's home registers (2c).

## Boundary

The edge contract says, at entry, at each exit and at each instruction a hook or a watch
may see: where each part of guest state is (a host register, the x87 stack, the context) and
what is known of it (x87 depth, whether flags are live).

The stubs fix part of it. A block is entered as the direct translator's are, from the enter
stub, the indirect table or a linked jump, with what the stubs carry at its home: the
guest's registers in the host's 32-bit ones, ESP in R9, XMM0 to XMM7, MXCSR and the x87
control word in the host's, R15 the context. The flags are not among them, see "The
flags" below. A hook's stub and the code
written over a patch point find them there too. What no stub carries stays in the context's
slots between blocks, as when the guest is interpreted: the x87 registers with their top,
tags and condition bits, and the MMX registers, which bIL keeps apart from them.

The plain Boundary has every part in its slot within the block: it stores the homes there at
entry, and around a hooked or watched instruction loads them back and stores them again. An
exit through the dispatcher leaves with the state in the context, by the stubs' leave, and
loads nothing: an exit as a handler recorded it, an `exit`'s, for its target, and one that
stops the thread, whose code makes the stop the thread's from the block's record of it
(why, which fault, at which guest instruction), as a recorded one is made. Residency, the
optimization, leaves parts where they are: home registers through the block and its
linked exits, x87 values on the host's stack (5b).

The resident Boundary has the guest's general registers and its XMM registers, the
registers that hold values, in their homes within the block
too (`boundary(host, true)`), so `synchronize` has nothing to do for them at entry, around
a hooked or watched instruction and at a linked exit: a block of forms that is entered and
left by linked jumps never has them in the context. A form of a `getstate` or a `setstate`
asks `residentOf` for the register its slot is in, and copies between it and the value's
register; with none, it reads or writes the context as before. Where the context is read,
the registers are brought there, by the same `synchronize`:

- a generic form's handler that touches guest state, may end the block or may fault finds
  the state in the context and leaves it there, so the registers are stored before its
  call and loaded after it, past the exit taken where the handler ended the block. A
  handler with none of those effects only computes: around its call only the parts
  whose homes a call of the host's functions may change are in the context, by the
  platform's convention (`Host::Clobbered`, `Boundary::Changed`);
- the landing stores them, so that a faulting access stops the thread with its state in
  the context, as an exit through the dispatcher and a stop do.

Nothing writes a home across an access that may fault: Dependence has a home as a place, and
its write as one of guest state. The temporaries are no part's home (on amd64 R8, R10, R11
and R13), so an instruction's operands never take a register a part is in. The flags, the
vector registers and the control registers stay in the context within a block for now.
`LoweringOptimization::Homes` switches residency off (`--without=homes`), which leaves the
plain Boundary.

**Transitions.** Both of those bring every part to where the block has it as soon as it
is elsewhere: at entry, after every call, around every hooked instruction. Most of that
is for nothing: a block that calls no handler never needs the vector registers or the
control registers in the context, and a handler that computes integers needs neither the
host's control values nor the guest's stored. The lazy Boundary
(`boundary(host, resident, true)`) keeps, as Cover builds the block, where each part is:
in its home, in the context, or in both (`Residence`). A form says where it needs a part
(`residentPart`, `contextPart`, `bring`) and what it changes, and a copy is made only
where the part is not there yet:

- at entry nothing moves;
- a `getstate` of a part that stays in its home loads the home only where a call left it
  stale, and a `setstate` leaves the context's copy stale; a form that reads or writes
  the context has the parts those bytes are of stored first;
- before a call that only computes, the homes the call may change are stored where the
  context does not have them already, and none is loaded after: the next form that
  needs one loads that one. A handler that touches guest state finds all of it in the
  context, stored the same way;
- the host's control values are loaded (FloatControl) only for a call whose handler may
  compute by them, `GenericCall::HostControls`: every handler but one with no effects
  that makes an integer of integers. Only around such a call are the guest's stored;
- a way out of the block that is jumped over (an `exitif`, a branch's first way, a
  `faultif`) brings the parts on that way alone, and the block goes on as it was;
- an access that may fault names a landing for where the parts are at that access, one
  for each way they are, which stores what the context lacks there;
- the context's EIP is stored at a guest instruction's marker only where something may
  read it before the next one (`Marker::Stored`): a hook, what is written over a patch
  point, or a handler, which may fault or end the block. A fault of the block's own
  code has its address from the fault's site, and every exit stores where it goes.

Apart from the contract, the encoder sets up what handlers find their frame by only in a
block that calls one.

`LoweringOptimization::Transitions` switches it off (`--without=transitions`), which
leaves a part in one place at a time, brought to where the block has it at once: the
contracts above, copy for copy.

**The flags.** The guest's flags have no home. Every instruction of the host's may change
the host's flags, so a block could keep the guest's there only by storing them where it
is entered (`pushfq`) and loading them where it leaves (`popfq`), and those two are the
slowest instructions a block of forms would run. So at a lowered block's edges the
guest's flags are in the context, whole, the direction flag and the system's bits with
them, and the host's flags are no one's: within a block they are its instructions' own,
and its direction flag is clear throughout, as the host's ABIs have it. The stubs that
serve lowered code are made so (`EdgeFlags::Context`): they neither load nor store the
flags, and a handler, a hook or the interpreter finds them where it always did. One place
has them in the host's still: a watched instruction's patch point, where what host code
writes over it is promised them there (`Recompiler::watchInstruction`). The encoder
loads them right before the patch point and stores them right after, and nowhere else.
This is the contract in every mode, not an optimization with a switch: there is nothing under it
to fall back to that would be simpler.

What it leaves is the cost of each flag a guest instruction writes: bIL has one
`setstate` a flag, each an `and` and an `or` on the context's byte, and the parity flag a
count of bits. Step 2f takes those in parts.

The count of bits has a form where the processor has one (`popcnt`), so parity is no
call.

The bits of one byte are written at once (`LoweringOptimization::Writes`). A form that
writes an i1 slot gives Cover the bit and its value (`deferBit`) and writes nothing;
Cover has the byte's deferred bits written together (`writeDeferred`, by the host's
`WriteBits`: the values gathered in one register, then an `and` and an `or` on the
byte) before anything that may see them: a form that reads or writes those bytes of the
context (`contextPart`), a generic form's handler, an access to the guest's memory, which
may fault, what may leave the block, and an instruction a hook or a watch may see. So no
landing and no way out of a block ever has a bit deferred, and a bit written twice with
nothing between is written once, with the later value. A bit of a part of guest state
that has a home is never deferred. Without the switch each form writes its bit where it
is, the plain version.

What is left after that is a flag written at a block's end that the next block writes
again before anything reads it. Where every way a block leaves by goes on at code that
writes all the status flags before it reads one, as `Translator::flagsWrittenFrom`
decides it for the direct translator's returns, the lifter stores `unspecified.flags` to
the status slot before the terminator (`LoweringOptimization::ExitFlags`): Magnum's dead
state elimination drops what computed the flags only for that way out, and Cover leaves
them as the host's flags hold them, with nothing kept or restored (`StatusHeld::Unspecified`).
The code that decided it is in the block's `TranslatedBlock::Decided`, invalidated with it;
a hook placed there, a barrier, is code `flagsWrittenFrom` does not look past. The
interpreter takes the flags as undefined there, so the coherence check counts no
difference in them, and reports a later read of them as one of flags no definition gave.
Every other optimization that needs more than the block or a pass of its own (dead code
elimination across blocks among them) is phase 7's.

Within a block, a `flagsof` and the `setstate` of the status slot after it move down, in
bIL before Cover, to just past the last operation that may change the host's flags before
their first reader (`lower/Sinking`, with `LoweringOptimization::Schedule`): what
computes between, the x87's bookkeeping above all, no longer finds them in the host's
flags to keep. One an earlier operation computes, which its instruction leaves, stays.

A linked exit is where the next block is entered, so the contract there is the entry's: a
form that leaves so has the homes loaded first (`bring`), then the
exit, whose code drops the frame and has the jump `BlockLinker` links: a jump to the code
right after it, which leaves by the exit stub with the jump's address for the dispatcher,
until the dispatcher has found the block it leads to. The exit stub stores the homes, which
hold what the context has. FloatControl leaves such an exit alone: the control registers
are homes, and hold the guest's values there. A linked edge carries the homes and nothing
else: lowered code does not keep the write marks' map in a register, as directly translated
code does, so the two are never linked to each other; a guest runs as one or the other.
Linking is the dispatcher's, with what it already decides: nothing is linked while the
guest is stopping, and a block is linked only once checked where coherence is enforced.

A call is a linked exit to the function it calls: the return address is guest state, which
the operations before it pushed. An exit to a computed address (an indirect branch's, an
indirect call's, a return's) has the same contract, and finds its block in `BlockLinker`'s
table of indirect entries, as directly translated code does. Its form copies the address to
the host's exit target register (R14 on amd64, which the stubs and the indirect entries
take it in) before the homes are loaded, while a home may still hold a register of the
block's; the verifier holds the exit to that copy, with nothing but copies after it. The
exit's code drops the frame and looks the address up. A block's indirect entry checks that
the address is its block's; the table's other entries, and an entry that finds another
address, lead to the stubs' miss code, which leaves for the dispatcher. The table has a
block only once the dispatcher has remembered it, so where coherence is enforced a block
not yet checked is reached through the dispatcher. A return is not predicted yet: return
frames on the host's stack, which the direct translator's calls push, come later, as an
optimization over this.

## Liveness and allocation

Step 2d-2, in three parts, each gated on its own. The plain Placement stays under them: a
switch, `LoweringOptimization::Registers` (`--without=registers`), puts it back.

**What there is to allocate.** On amd64 the guest's eight registers have eight of the
host's as their homes, RSP is the host's stack, R15 the context, R14 the exit's target and
the encoder's scratch, R12 the guest's base where addressing is based. That leaves four
general registers, the temporaries, for every value of a block that is not a guest
register. Lowered code is as fast as directly translated code only where a value that
comes from a guest register, or goes to one, is in that register and nowhere else: the
homes are most of what allocation has, and using them is most of its gain.

**Liveness** (2d-2a) is an analysis: for each virtual register, the last instruction that
reads it, and for each home, where the value it holds is still needed. A block's jumps go
forward only, which the verifier holds, so one backward walk is exact: what is live at a
jump is what is live at its label, already seen, with what is live after the jump. A home
is needed wherever guest state is read from it: by a copy from it, at an exit by a linked
jump, around a hooked or watched instruction, and at an access that may fault, whose
landing stores every home. Between its last such read and the copy that next writes it, a
home is free. And for each label, the virtual registers live where it is: those that
some way on from it reads before writing, fewer than those read after it in the block's
order.

**Allocation** (2d-2b) walks the block once, in order, as LLVM's fast allocator does a
basic block: it knows which register or spill slot each live virtual register is in, and
at each instruction gives the instruction's operands registers.

- A register read takes the virtual register's own register; one in its slot is loaded
  into a free register first. A register written takes a free register.
- With none free, a virtual register that the instruction does not name gives its
  register up, and is stored to its slot unless the slot already holds it or Liveness has
  it dead. An instruction names four registers at most and a class has at least four, so
  this always succeeds.
- A virtual register that Liveness has dead after the instruction frees its register,
  with no store.
- A copy from a home makes no instruction: the virtual register is the home for as long
  as the home is not written, and gets a register of its own only at that write, if it
  still lives, or where an instruction writes the virtual register itself. A home is
  written by an instruction that names it so, by a call where the host's convention does
  not keep it, and by a hooked or watched instruction, whose stub loads every home. Only
  a home that holds its part whole (`Home::Whole`) is read so: ESP's, on amd64, holds a
  pointer where addressing is based, and is copied, by the encoder, which knows.
- Where the block's ways part or meet, each has the same. Before an instruction that may
  go on at a label (a jump, an access that may fault) the virtual registers live at the
  label are stored; before a label that is fallen into, the same; and past a label every
  virtual register is in its slot and in no register. A block's one landing has none
  live, so an access costs no store.
- A call's handler takes its operands from slots and leaves its result in one, and
  nothing is in a temporary across the call. A hooked or watched instruction has nothing
  in any register across it. An exit needs nothing: no virtual register lives past it.
- The instructions allocation adds are copies, between a register and a slot or between
  two registers, which leave the flags.

A spill slot is a virtual register's own, as in the plain Placement, so a store to it is
never of another's value, and the frame has slots only for the registers that were ever
stored.

**Writes to homes, and calls** (2d-2c). A virtual register whose value ends in a copy to a
home is written in that home, and the copy then makes no instruction: `add eax, 4` is
`add` on the home. An instruction that writes a virtual register writes it there where

- the first copy of the register after the instruction is to a home that holds its part
  whole;
- Liveness has the home free from the instruction to that copy: no exit, landing, hooked
  or watched instruction or copy from the home reads guest state from it meanwhile. A
  landing's homes are live before the access that may fault, not after it: a fault
  writes nothing, so the access itself may write the home, as a pop loads into it; and
- the instruction does not need the home after it writes it: it does not name the home,
  and no other virtual register still read is the home, which would cost the copy saved;
  or it only writes the register, and only reads the home and what is in it there and
  read nowhere after. An instruction of the host's is one instruction, which reads its
  operands before it writes: `lea eax, [rax+7]`.

The virtual register is then the home as one copied from it is, and whatever writes the
home before the copy finds it a temporary or its slot the same way, so nothing else in
allocation knows of it. `LoweringOptimization::Targets` switches it off
(`--without=targets`), which leaves every value written in a temporary.

A virtual register that lives across a call stays in a register the call does not change,
where it has one. The host says which those are (`Host::Clobbered`): of amd64's
temporaries, R13 by either convention, and XMM8 to XMM11 by Windows' only. So

- a call stores and gives up only the temporaries it changes; its operands are stored to
  their slots as before, and one in a kept temporary is there after the call too;
- a virtual register that is a home the call changes, and is read after the call, goes to
  a kept temporary where one is free, and to its slot otherwise;
- a virtual register takes a kept temporary by choice where a call is between the
  instruction and its last read, and one the call changes otherwise, which leaves the kept
  ones for those that need them.

`LoweringOptimization::Kept` switches it off (`--without=kept`), which leaves nothing in a
temporary across a call.

Measured at 2d-2c (2026-12-09): writing in the home shortens blocks by a few copies and
shows in no kernel beyond what a run varies by, as a copy between registers costs the
processor next to nothing. One kernel went the other way, `sse scalar`, 44 ns to 82 ns,
with shorter code and the same count of instructions run: the processor restarts six
times a pass, nearly all in the handler of `insertlane.f32x4`, whose loads it pairs
wrongly with the block's stores, as it did the control word's at 2d-2b. The handler's
calls go with SSE's forms (phase 4), and the cause is not looked for further before.

Each part is measured on release builds against `benchmarks/baseline-amd64.txt`: the
direct translator's speed is the goal, and then to pass it.

Measured at 2d-2b (2026-12-09, `bJITBenchmark`, one core): the macro program's warm pass
is 52.5 ms lowered against 77.7 ms with `--without=registers` and 5.3 ms directly
translated, so allocation takes a third off and lowered code is still ten times the
direct translator's. Allocation is not what the rest is: a block still stores and loads
the flags, the vector registers and both control registers at its edges and around every
generic call, and the flags are bytes in the context between. That traffic also makes
the micro kernels unsteady: `alu chain` runs a third fewer instructions allocated and
takes 52 ns against 21 ns, because with fewer stores between them the processor pairs
the load of the flags' quadword (`push`, `popfq`) and of the control word (`fldcw`) with
the stores before them, wrongly, and restarts at each, twice a pass
(`bp_redirects.ex_redir` on Zen 5). It goes with the traffic: the flags kept in the
host's, and FloatControl's known values.

Measured at 2e (same day): with lazy transitions the warm pass is 45.0 ms and `alu chain`
12 ns; with the flags in the context at the edges, 38.3 ms and 6.0 ns, against 5.5 ms and
1.1 ns directly translated. The kernels of handlers that compute floating point went the
other way, 60 ns to 125 ns: FloatControl loaded the host's control values before each of
their calls, whatever the registers held, and with the flags' stores gone each load
restarted (twelve a pass). FloatControl now loads one only where the register may hold
something else (`writeControls`' known, under `Transitions`).

## Frame and faults

A block has a frame on the host's stack, below the return frames: the interpreter's frame,
the exit a handler records, and the spill slots, a cell each. It is made where the block
starts, so every way through the block has it, by instructions that leave the flags the
block was entered with. On amd64 a block is entered as a function is after its call, the
stack 8 bytes below a 16-byte boundary (the enter stub's frame ends on one, and the
sentinel is under it), so the frame's size alone leaves the stack aligned for the handlers'
calls; forms that push return frames will keep that. An exit through the dispatcher drops
the frame with the return frames, and a linked exit drops it before its jump, by an
instruction that leaves the flags: the next block makes its own.

A handler's fault in guest memory is host code's fault. The dispatcher's loop recovers it as
it does when interpreting, armed while lowered code runs and not while a binding or a hook
does: the guest's state is in the context, and EIP too, which the block stores at each
instruction before the instruction's handlers run.

A fault in a block's own access to the guest's memory is an exit of the block. The encoder
tells the code cache each such instruction's code and its landing (`GuardedAccess`); the
fault handler, finding the program counter in one, makes the fault the thread's stop, at
the guest instruction the code is of, and resumes the thread at the landing. Cover binds
one landing for the block, after its last instruction, with an exit that leaves by the
stubs' leave with the stop as it is (`ExitCode::Stopped`). It is an exit always taken like
any other to the stages: FloatControl gives it the host's control values, and what was
stored to the state before the access is there, as it is where the interpreter's handler
faults. Nowhere else in a lowered block is a fault the guest's: the exit stub that recovers
directly translated code would read the guest's registers from host registers that do not
hold them, so such a fault is left to the host, a defect's crash.

A store's form marks the pages it wrote in `GuestWrites`' map, as the host's `store` does
for the interpreter: after the store, so that whoever sees a mark sees what was written,
the page of its first byte and of its last, the stack's stores too. The last byte's address
is computed in 64 bits, so a store that runs past the guest's 4 GB marks the map's trailing
byte, no page's, where `store` marks nothing. A store that faults marks nothing.

## Host calls and hooks

A host call is an instruction with a clobber mask: allocation saves only live values in
clobbered registers, and FloatControl switches the control word and MXCSR to the host's only
where it cannot prove they already are. A hook adds such a call at its address when its
block is retranslated (HookManager's `retranslate`), so code without hooks pays nothing. The
call goes through the execution stubs' hook stub (`ExecutionStubTable`, `bjit_hook_stub`),
the one the direct translator's code goes through: it stores the homes to the context,
runs the hooks on that, and loads the homes back with what a hook changed. A hooked
instruction has the state at its homes as Boundary has it there, and nothing of the
block's in any register across it; a watched one has its patch point, the same way.

The stub was to be the lowering's own (2d-3), with a `ContextLayout` telling it where each
register of the hook's InstructionContext is within the block, so that a block need not
bring the state to its homes first. It is not built. Measured at 2d-2c, a hooked
instruction costs 96 ns lowered against 85 ns directly translated, and what it costs is
the stub's own work, which any stub has: the x87 and vector state saved and restored
around host code that may run anywhere, and the hooks' dispatch. Bringing the state to
its homes is a few stores a hook, and a second stub with a layout of its own would be more
to keep right than those are worth. The context is the layout.

## Floating point

x87 stays x87 on amd64, transcendentals included: exact, never SSE. Gains come from exact
changes only: FISTTP for truncation, FloatControl's merged control-word writes, Stacking's
fewer exchanges and memory round trips. SSE has flat registers and goes through allocation;
MIN, MAX and CMP are never commuted, RCP and RSQRT are the host's instructions, DAZ is never
set, FMA never fused. MMX is lowered to SSE2's integer instructions, its effect on the x87
state (TOP zero, tags valid, EMMS) modelled in bIL and produced only where something reads
it.

### x87 values

An f80 is a virtual register of its own class, and the host has instructions of such
values (`addf80`, …), which forms expand to as they do to any other: operand 0 becomes
operands 1 and 2 added. The host has no register to keep one in between instructions, so
both placements leave an x87 value in its spill slot, and the instruction's operand is the
slot: a cell holds an f80 in its first 10 bytes, as `fld` and `fstp` read and write one,
and as a handler leaves it. What the cell holds above them is nothing's value: `fstp`
leaves it as it was, so the handlers that read an f80 read its 80 bits, and those that
bring one to its home in guest state or from it copy its 10 bytes and no more.

Stacking, the host's own stage (`Host::Stack`, `amd64/Stacking.cpp`), then makes each such
instruction the x87 stack's: plain, it pushes the values read from their slots, in the
operands' order, runs the stack's instruction, and pops the value written into its slot.
The stack is empty before each and after, so nothing of a block's is on it where a
handler, a hook or the next block runs. The verifier counts the stack's registers through
a block (`HostInstruction::Popped`, `Pushed`): an instruction finds what it takes, the
stack never holds more than it has, and it is empty at a marker, a call, an exit, a label
and whatever names a label or a landing. Once stacked, no instruction of x87 values is
left; the encoder has none.

Kept (`amd64/StackKeeping.cpp`, `LoweringOptimization::Stack`), a value stays on the stack
from the instruction that makes it to those that read it: it is on the stack or in its
slot, never both. Stacking follows what each register of the stack holds through the
block. An instruction takes a value that is on the stack in place, where it is where the
instruction pops it and nothing reads it after, and as a copy of its register (`fld st(i)`)
otherwise; one in its slot is pushed from there. What the instruction makes stays on top.
After each instruction, a register whose value nothing reads again is dropped: the top
popped, one below it replaced by the top (`fstp st(i)`). The stack is emptied, the values
still read popped into their slots, before whatever the verifier has it empty at, before
an instruction that reads such a value in its slot, and where an instruction would push
past its eighth register. A marker nothing may run at, one neither hooked nor watched,
needs no empty stack, so a value crosses the guest's instructions.

Whether a value is read again is whether an instruction after this one in the block
names its slot to read: more than is so where a slot holds another value later, which
only stores one that needed none. That is the order things run in only where every jump
goes forward, so a block with a label before an instruction that names it has the plain
version.

What is not a value's goes through memory, as the x87 has it. An integer becomes an f80 by
`fild` from the value's own slot, where Stacking first stores it; an f80 truncates by
`fisttp` (SSE3) into a slot of Stacking's own, the block's last, which the register is then
loaded from. A comparison pushes both values and leaves the host's flags by `fucomip`,
which the comparison's form reads as it does `ucomiss`'s. An x87 register of the guest's
is `fld` or `fstp` of its 10 bytes in the context: at a constant index the address is the
context's, and at a computed one the form masks and scales the index into a register.
An f32 or an f64, which is a vector register's, becomes an f80 as an integer does: stored
to the value's slot by `movss` or `movsd` and pushed from there by `fld` of its width,
which is exact and makes a NaN quiet as bIL does. An f80 becomes one by `fstp` of that
width into Stacking's slot, rounded as the control word says, and the register's load
from it; the form takes it where the environment is the guest's control word as it is
there. An f80 constant is computed by nothing: its form makes the 80 bits in a vector
register (`movq`, `pinsrw`), and Stacking stores the register whole to the value's slot.
A slot named by any other instruction of the host's is its cell as memory.

An f80 operation's environment is the x87 control word, whose precision and rounding the
host's x87 computes by: a form takes the operation where that value is the guest's control
word as it is there, as below for MXCSR, and has it in the host's by `controlHome`.

### The guest's x87 stack

Between blocks the guest's x87 registers are to stay in the host's (5b), the host's top
the guest's. The lowering learns of the stack from bIL alone, so bIL says it: a slot array
may be a stack, of a slot that numbers the entry at its top and a slot whose bits say
which entries hold a value, and five operations reach it from the top.

| Operation | Meaning |
| --- | --- |
| `getstatefromtop a[k]` | the entry `k` entries from the top |
| `setstatefromtop a[k], v` | that entry becomes `v`, and holds a value |
| `pushstate a, v` | the top moves one entry down, which becomes `v` and holds a value |
| `popstate a, n` | the `n` entries from the top hold none, and the top moves up past them |
| `holdstate a, n` | the stack's depth: the `n` entries from the top hold a value and the others none; the top and every entry's value stay |

Entries are numbered modulo the array's length, a power of two. Nothing faults: a push
onto an entry that holds a value writes over it, and a read of one that holds none gives
what it last held, as the lifter's own operations did.

`magnum::expandStackOperations` rewrites the five as the `getstate`, `setstate`,
`getstateat` and `setstateat` that compute the same, which is both what they mean, checked
against the interpreter's own handlers over random blocks, and the foundation under 5b: a
lowering that keeps no host stack for the guest's expands them, and lowers what it did
before. The passes take them as they are, without following the top: a write from the top
may be of any entry.

The i386 lifter reads, writes, pushes and pops the x87's registers by them, and says the
depth where the instruction sets it: none after FNINIT and EMMS, all eight on entering
MMX. It does not say it at a call: MSVC's `_ftol` and `_CI` functions take their operands
on the stack. What they do not say stays state operations of FPUTop, FPUTags and the
registers: FFREE, FINCSTP and FDECSTP, FXAM's tag, the status word's top, FNINIT's and
MMX's top, the environment loaded and stored, and FRSTOR's registers.

Resident, `holdstate a, 0` is eight `ffree`s; the x87 has no instruction that makes an
empty register hold a value, so any other depth is not in place.

#### Residency, as designed (5b-3 on)

Each paragraph is a step or a decision of one. Built so far: the contract, the stubs
that carry it, the thunks, and the blocks that pass the stack through or store it (5b-3).
Resident blocks are 5b-4. `LoweringOptimization::Resident` (`--with=resident`) switches
all of it on, and is not among the defaults until resident blocks make it faster than
the stack in the context at every edge, which is what stays under it.

**The contract.** At every edge of a lowered block the host's x87 holds the guest's: its
top is the guest's, physical register for physical register, and a register is tagged
empty exactly where the guest's entry holds no value. C0 to C3 and the MMX registers stay
in the context. The context's FPR, FPUTop and FPUTags are stale while that holds.

**Stubs carry it.** Where lowered code meets other code, a stub converts: `enter` loads
the host's x87 from the context, `exit` stores it and leaves the host's stack empty, and
the hook and call stubs do both around the host code they run. Between lowered blocks,
by linked exits, the indirect table and return frames, nothing converts. The stubs'
`leave`, which a block goes to with all of guest state in the context, converts nothing:
the x87 is a part of the Boundary, a home of a register class of its own
(`RegisterClass::FloatStack`), in the context where the block leaves through the
dispatcher and around a call of a handler, which the host's convention lets use the x87
and enter with its stack empty. A handler that touches no guest state and computes
integers from integers has no code of the x87's, and is called with the part where it
is. The part is moved, not copied (`Boundary::Moved`): it is in one place only, and
brought to where the block has it as soon as it is elsewhere, lazy or not, since nothing
reads it by its bytes in the host's. A copy of it is where Stacking has the host's stack
empty of the block's own values, and the verifier holds it to that.

**Where the stack is outside lowered code (5b-5).** A round trip of the thunks costs as
much as tens of lowered instructions, and the stubs converted at every exit and call:
the warm benchmark ran 8% slower with the stack resident, a third of its time in the
thunks. The stack now stays in the host's x87 outside lowered code in two places only,
and converts at every other. The context says where it is (`ThreadContext::FloatStackHome`):
`enter` and the call stub load it where it is in the context, the thunks keep the field.

1. *The dispatcher's own path back into lowered code*: an exit whose next block is
   translated already, with nothing to link, and entering it. The loop stores the stack
   before anything else it does: translating, linking (once an exit), interpreting, a
   coherence check, a service, every host function the call stub runs, and
   every stop, which returns to the embedder (a kernel call that nothing binds is one).
   bJIT's library has x87 code (libstdc++'s formatter of `long double`, and GCC's `fprem`
   for an interpreter handler's `fmod`), none on that path.
2. *A host function bound or hooked with `X87Use::None`*: it neither reads the guest's x87
   state nor runs an x87 instruction, nor does anything it calls, directly or not. Every
   other binding is `X87Use::Any`, the default, and finds the stack in the context and
   the host's empty, as the host's convention has it. A hook layer under it, reached by
   `callOriginal`, is judged by its own. A guest call such a function makes runs on the
   stack where it is; one that returns into a frame of `X87Use::Any` stores it again.
   Instruction hooks run where the lowering's own values may be on the stack, and
   convert, as before.

Where it re-enters lowered code with the stack still in the host's, a debug build
compares FNSAVE's whole image, the registers' bits, the control, status and tag words and
the last instruction's addresses, with the one it took where the stack left lowered code,
and stops the thread with an error where they differ: any x87 instruction between,
balanced or not, changes the addresses. Release builds trust the declarations.

**Two thunks convert.** One stores the host's x87 to the context and leaves the stack
empty, one loads it; a block calls them where Boundary brings the part, and the stubs
where they carry it. Both keep every register, the flags (LAHF and SETO, no `popfq`) and
the control word. The image is FNSAVE's and FRSTOR's, which touch nothing of SSE: its
registers are in stack order, copied to and from the context's by their physical numbers
from the top, and its tag word's two bits a register are FPUTags' one, by shifts and
masks either way, which every amd64 host has. They are `ExecutionStubTable`'s
`storeStackAddress` and `loadStackAddress`, null on a host without an x87.

**A block is resident or stored, whole.** A block that touches no x87 state and has no
f80 passes the host's x87 through untouched (`touchesStack`, `StackResidence::Passed`).
One that does is resident where every one of its operations of the stack has an
instruction of the host's that does it in place (below), and stored otherwise: its stack
operations expanded, the host's x87 stored to the context by a thunk before the block's
first instruction of x87 and loaded by one before every way out, and in between what the
lowering did before 5b, on an empty host stack. Stored is the foundation, always correct
and two thunks slower than the stack in the context throughout. A census of what makes
blocks stored drives them to none, as the generic forms' did.

**Resident, the block computes in place (5b-4).** `LoweringOptimization::InPlace`
(`--with=inplace`), a switch of its own over Resident: without it every block that
touches the stack is stored. A resident block has the guest's stack in the host's
throughout (`StackResidence::Resident`), and no x87 value of its own: no register of the
host's stack is known free, since the guest may hold a value in all eight, so nothing is
pushed that the guest does not push. Each operation of the stack is an instruction of
the x87 on the entries where they are, an idiom: `fld st(j)` for a push of an entry,
`fst st(i)` for an entry written with the top's, `fstp st0` for a pop, `fadd st(i), st0`
for an entry written with its sum with the top, `fld` and `fild` of memory for a push of
what a narrower float or an integer becomes, and so on, one for each instruction the x87
has. The stack's own bookkeeping, its top and which entries hold a value, is the
processor's.

The host says which operations it takes so (`Host::CoverStack`, `amd64/StackCover.cpp`),
from bIL alone: for each operation a role, the idiom it is the root of, or that its
value is read in place by one. A root is an operation that changes the stack or leaves a
value that is no f80; the operations whose f80 it computes with are taken by it, and have
no register and no instruction. A read of an entry is taken where the entry is still
what was read when the root's instruction runs: no operation between the two writes the
stack, and no instruction a hook or a watch may see starts between them. The block is
resident where every operation that names the stack or has an f80 is a root or taken by
every operation that reads it, and the forms have an in-place form (`Form::InPlace`) for
each, which Cover then holds the block to. Otherwise it is stored, and the log says which
operation made it so. The idioms are forms as any other: an in-place instruction names
the host's stack as one, an operand of `RegisterClass::FloatStack`, so nothing is
scheduled across it, and the verifier has none of the block's own values on the stack
where one is.

An instruction that exchanges with a register that is not the stack's, an integer or a
narrower float, goes through memory, as the x87 has it: Stacking has the register stored
to a slot of its own before the instruction, or loaded from it after (`EntryExchange`),
and the instruction is of the slot. One that writes a register says what the register
holds after, all of it: the f32's or f64's vector register with the rest zero, the
status word zero-extended. It has no encoding; Stacking makes it an instruction that
writes only the slot's bits, and a load that writes the whole register. Where its
register is not one Stacking can exchange, it stays, and the verifier and the encoder
refuse it: the block fails, rather than leave the rest of a register or slot stale.

A comparison of the top with an entry is `fucomi st(j)`, whose flags are `ucomiss`'s. One
with memory, the top first, is `fcom` or `ficom` of the slot, which leaves the status
word's C3, C2 and C0, and `fnstsw` reads them: unordered is all three, less C0, equal C3.
The x87 has no comparison with memory that leaves no exception where a value is a quiet
NaN; with the invalid operation masked, the result is the same, and a guest that unmasks
it has the host's instruction raise it, as its own `fcom` does. Each bIL comparison is
its own instruction: three of them compare three times.

The top made an integer is `fist` of the slot, rounded by RC; of 64 bits there is only
`fistp`, and truncated only `fisttp` (where the processor has SSE3), which pop. Those take
the guest's own pop where it is the next operation of the stack, with nothing between that
names it (`Popped`): the conversion's instruction pops there, as `fxch` is both of an
exchange's writes. An integer read back is zero-extended to the whole register. Without
such a pop the block is stored: pushing a copy to pop it again takes an entry the guest
never did, which a full stack has not.

The x87's functions are its own instructions, which compute in place: `fscale` of the top
by entry 1, exactly; and with `LoweringOptimization::Transcendentals`
(`--without=transcendentals`), `fsin`, `fcos` and `f2xm1` of the top
(`set[0] = fsub(fexp2(get[0]), 1)`), `fptan` and `fsincos`, whose push of 1, or of the
cosine of the same angle, is the guest's next operation of the stack (`Pushed`), and
`fyl2x`, `fyl2xp1` and `fpatan`, which write entry 1 and pop the top, the guest's pop
`Popped` as a conversion's is. Each under the guest's control word, the host's. Their
last bits are the vendor's: the interpreter computes the transcendentals as f64s, the
host as the x87 it is, as directly translated code does. A form says so (`Form::Vendor`),
the block says so (`TranslatedBlock::Vendor`), and the coherence check logs what differs
in such a block, `vendor's`, and counts it apart (`coherenceVendorDifferences`), so that
the gate fails only on what is exact. Without the switch, they are the handlers', and a
block with one is stored, which costs an `fnsave` and an `frstor` each run: the intro's
video decoder runs one in its inner loop.

A value a push makes an entry of, an f80 made of a
narrower float or an integer, or a constant, is taken by the push as an entry read is:
it is nowhere, and the push's instruction makes it of what it is made of. So is what is
computed on an entry, by the write of it: `set[i] = fop(get[i], get[0])` is
`fop st(i), st0`, `set[0] = fop(get[0], fconvert(m32))` is `fop dword [slot]`, the
other way round `fopr`; and an exchange is two writes, the first of which is the root
of `fxch`, the second's role saying it is done.

The translator lifts a block with its stack operations as they are where the lowering
may take them in place, asks the lowering whether the block is resident
(`residesInPlace`), and lifts it again with them expanded where it is not: a stored
block is lowered from what the passes make of the state operations, as before.

**What makes a block stored.** An operation of the stack with no idiom: a handler that
computes with an f80 (the transcendentals without `Transcendentals`, `fprem`), a state operation of FPUTop, FPUTags or the registers, a value that needs a register of
the stack to be in (a copy between two entries neither of which is the top). Should the
census ask for those, temporaries come after: in a register the block knows empty,
because the guest popped it or is about to push it.

**What bIL gives up.** An entry that holds no value has no value to speak of: the
interpreter keeps what it last held, and the host's instruction that reads an empty
register computes with a NaN. And a push onto an entry that holds a value, which bIL has
written over, leaves a NaN there in the host's. Neither happens in code compiled for the
console, which never overflows the stack nor reads what it did not write; which entries
hold a value is the same either way.

### The environment

A bIL float operation names the environment it rounds in, a value. The host's instruction
rounds by the host's MXCSR, so a form of one takes the operation only where that value is
the guest's MXCSR as it is there (`isControlAt`): a `getstate` of it, with no `setstate` of
it, nothing else that writes guest state but a slot's or an array's `setstate` or a
stack's own operations, whose top and held bits are other slots, and no
guest instruction a hook or a watch may see between the two. Any other environment, a
constant or the register's value from before a write, is the handler's. The form has the
guest's value in the host's register from there (`controlHome`), by the boundary's own
bookkeeping: it is there from the block's entry, a handler's call that runs with the
host's own leaves it in the context alone, and the next form that rounds by it loads it
again. The copy that loads it is an ordering point, as a call is, so Schedule moves no
instruction that rounds across either.

Three things differ from the interpreter, and are the direct translator's too, which runs
the guest's instructions with the guest's MXCSR. The host's instruction sets MXCSR's
exception flags, which the interpreter's handlers leave: the gate compares every slot but
those. A guest that unmasks an exception has the host's instruction raise it. And a
comparison, a lesser or a greater has no environment in bIL, and compares exactly, where
the host's instruction reads a denormal as zero if the MXCSR it runs with has DAZ set, as
the guest's instruction would on a processor that has DAZ; the console's has none, and
faults on a write that sets it.

## Verification

Every phase step passes, before it is pushed:

1. **Unit tests.** bJIT's suite in all its modes, and tests of each stage on hand-built bIL:
   Cover's choices, Schedule against Dependence, allocation under pressure, Stacking, edge
   contracts at links, Verifier rejecting broken blocks, every operation having its form.
   Forms run against the interpreter on bIL the tests build, over each type they take and
   the values at each width's ends (`BothWays`), lowered with every optimization and
   again with forms alone; each switch on its own is the modes' to run, below.
2. **Differential checksums**, `tools/check-modes.sh`. Each test's guest runs are hashed as
   they stop: the stop, the registers, and the image's loaded sections. Lowered must equal
   interpreted exactly, undefined flags included; the directly translated modes must equal
   one another, and are not compared with interpreted, as they leave undefined flags as the
   host does. Every mode runs twice, and a test whose checksum differs between its own runs
   is listed and not compared. The same holds with based guest addressing, which the
   code's own accesses to guest memory go by, and with the optimizations switched off, a
   stage's together, with coherence: `generic` runs lowered `--without=forms`,
   `plain-conditions` without `flags`, `demand`, `schedule`, `immediates` and `fused`, `plain-boundary` without
   `homes` and `transitions`, `plain-registers` without `registers`, and `plain-writes`
   without `writes`, `targets` and `kept`. That is twelve modes, which run side by side, a core
   each; where one differs, a run with a single `--without` tells which switch it is.
3. **Coherence.** `--lowered --coherence` checks every lowered block's first runs against
   the interpreter, every slot of guest state but MXCSR's exception flags, and a test whose
   blocks differ fails (`coherenceDifferences`), as does a run that checked nothing
   (`coherenceChecks`). A run that is checked comes back to the dispatcher wherever it
   leaves for: its linked exits are not linked yet, and it runs with a table of indirect
   entries that has no block, so that what is compared is what the block left and nothing
   a block after it did. BLACK boots the same way, with no difference up to Press Start.
4. **The regression corpus.** Blocks where the block selector diverged from bIL, each its
   bIL, the guest state it was entered with and the memory the interpreter read or stored,
   replayed lowered against the interpreter. Coherence captures them where
   `setCoherenceCapture` names a folder (`--capture=<folder>` in the tests, bRunner's
   `--capture-coherence=<folder>`): a file for each block whose run differs, named by its
   address and a hash of its bIL (`CapturedBlock`). BLACK's are the game's code and data, so
   they stay on the machine that captured them, outside the repository.
   `bJITTests --replay=<folder>` replays a folder (`--only=<text>` those whose names have
   the text, `--based` with based addressing): each block from its captured state, its
   memory placed where it was in a guest with no image, by amd64's forms and by the generic
   form alone. A block differs where a slot of guest state does, where the guest goes on or
   why it stops, a byte of a page the capture names, or which of those pages were marked as
   written; a block that cannot be read or placed fails the replay too, as does a folder
   with none.
5. **BLACK's headless boot** to its Press Start page.

The block selector, measured so on 2026-12-09 before it was removed, failed coherence in 7
tests (72 differing x87 block runs among them) and differed from the interpreter's checksums
in 3; BLACK's boot to Press Start gave 138 coherence reports: flags a host MUL changed where
bIL keeps them, x87 results under the wrong precision control, SSE denormals flushed by the
host's MXCSR. Those blocks are the corpus.

Speed is measured on release builds of everything: the benchmarks against the direct
translator, warm-up included, and the time to Press Start.

## Order

| Step | Adds |
|---|---|
| 0 | renames, gate tooling, this document; the block selector removed |
| 1 | the skeleton: every stage's plain version, every operation by its generic form; rules' bIL applied again |
| 2a | integer, memory and control forms, with Settle |
| 2b | Dependence and Schedule |
| 2c | Boundary's home registers |
| 2d-1 | the host's calling convention, Boundary's `Called`, bIL's effects |
| 2d-2 | Liveness, allocation with spilling, values kept across calls |
| 2e | lazy transitions: guest state brought only where needed; the flags in the context at a block's edges, with no `pushfq` and `popfq` |
| 2f | flags: parity by the processor's count of bits, a byte's bits written at once |
| 2d-3 | hooks through the execution stubs' hook stub, shared with the direct translator; no stub or layout of the lowering's own, see Host calls and hooks |
| 3 | richer integer forms, costs: immediates, an instruction's flags read by what they are a condition of, shifts by a register's count |
| 4a-1 | XMM registers and their f32 lanes: vector registers as host instructions' operands |
| 4a-2 | f32 arithmetic by the host's, with the guest's MXCSR in the host's where the operation rounds in it |
| 4a-3 | conversions and comparisons; loads and stores of floats and vectors |
| 4a-4 | XMM registers resident within a block |
| 4a-5 | packed f32 arithmetic, which bIL rounds in its environment since; lesser, greater and bitwise forms |
| 4a-6 | packed comparisons, shuffles and unpacks, sign masks |
| 4b-1 | MMX as SSE2, its x87 effect being bIL's already: integer lanes' sums, products, comparisons, packs and unpacks |
| 4b-2 | lanes' shifts, word shuffles and moves, conversions |
| 5a-1 | x87 values as instructions' operands, in their slots; Stacking's plain version; f80 arithmetic in the guest's control word |
| 5a-2 | an f80's sign, rounding, comparisons and integer conversions; the x87 registers at a computed index; Stacking's own slot |
| 5a-3 | an f80 from and to an f32 and an f64; an f64's loads and stores |
| 5a-4 | an f80 constant, its bits stored to its slot |
| 5a-5 | Stacking's kept version: values on the stack from what makes them to what reads them, within a block |
| 5b-1 | bIL's stack operations, and their expansion to state operations |
| 5b-2 | the lifter's x87 stack through them, expanded before the passes |
| 5b-3a | the thunks that store the host's x87 to the context and load it |
| 5b-3b | the x87 as a part of the boundary: the stubs carry it, blocks store it |
| 5b-4a | resident blocks compute in place: the host's stack cover, in-place forms, the block lifted again where it is stored; pops, pushes of an entry, an entry written with the top |
| 5b-4b | in-place pushes of narrower floats, integers and constants, and the top stored narrower, through Stacking's slot: what BLACK's boot asks for first |
| 5b-4c | in-place arithmetic of entries and of the top with memory, either way round; the top's sign, square root and rounding; exchanges |
| 5b-4d | in-place comparisons of the top with an entry, by `fucomi`; the stack's top read from the status word |
| 5b-4e | in-place comparisons of the top with memory, by `fcom` and `ficom` and the status word |
| 5b-4f | in-place integers of the top, by `fist`, and `fistp` or `fisttp` with the guest's pop |
| 5b-5a | the stack stays in the host's on the dispatcher's path back into lowered code; FloatStackHome; the debug comparison |
| 5b-5b | `X87Use::None` bindings and hooks keep it there |
| 5b | x87 values resident across edges |
| 6 | BLACK's generic forms to zero, speed |
| 7 | regions, tuning; flag writes the next block overwrites, dead code elimination, and the other optimizations that need more than one block |

One stage or decision per step, each through every gate.

What step 3 left to later ones, and why. Division and remainder need RAX and RDX, the
homes of the guest's EAX and EDX, vacated around the host's `div`, and a test for what
faults: a form of step 6, where BLACK's census says how often it runs. The sign and parity
flags as conditions of the instruction's own flags save nothing while the operations they
replace are still made, a parity's count of bits among them; they come with dead code
elimination in step 7. Address arithmetic folded into a memory operand needs a second
address register in every stage that names one, and a store needs its address in a register
for the marks either way; measured against what a block spends writing the flags to the
context at its end, it is tuning, step 7's too.
