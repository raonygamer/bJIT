# x87 and MMX on SSE2

The plan to translate the guest's x87 and MMX code into SSE2 code whose values live in XMM registers, with the x87 stack's top known when a block is translated. No translation contains an x87 or MMX instruction once it is done. It covers the amd64 backend; aarch64 comes later, on the same model (see [aarch64](#aarch64)).

## Why

The direct translator re-encodes x87 and MMX instructions as they are, so the guest's x87 state lives in the host's x87 unit. That has three costs:

- **Boundaries.** Every entry to host code swaps the control word (`fnstcw`/`fldcw` in [ExecutionStubTable.cpp](../bJIT/src/execute/amd64/ExecutionStubTable.cpp)). A host run that may happen anywhere, such as a hook, also does `fxsave64`/`fninit`/`fxrstor64` of the whole x87/SSE state.
- **Host code.** Host code shares one x87 unit with the guest and must leave it as it found it.
- **Portability.** aarch64 has no x87, so its direct translator keeps the x87 stack in memory and tracks TOP at run time ([BlockBuilderX87.cpp](../bJIT/src/translate/aarch64/BlockBuilderX87.cpp)).

The release benchmark on main (f033f00, Ryzen 5 9600X, median of 3, ns per iteration) shows the boundary cost:

| Kernel | ns/iter |
| --- | ---: |
| call plain (baseline) | 0.901 |
| call host binding | 11.120 |
| call hookFunction | 13.010 |
| hookInstruction loop | 84.594 |
| call hookReturn | 133.2 |
| x87 (fild, fmul, fistp) | 0.423 |

`hookInstruction` and `hookReturn` run host code "anywhere", so they pay the `fxsave64`/`fxrstor64` pair. Bindings and `hookFunction` do not.

## What BLACK uses

From a linear disassembly of BLACK USA's `.text` section. Linear sweep also decodes data, so the counts are upper bounds:

- **x87:** about 12,900 instructions.
  - Most common: `fld` 3531, `fstp` 2722, `fmul` 1540, `fadd` 760, `fnstsw` 680 (+24 `fstsw`), `fsub` 537, `fild` 514, `fcomp` 461, `faddp` 316, `fabs` 294, `fst` 190, `fxch` 156, `fucompp` 113, `fcom` 99, `fcomip` 86, `fucomip` 15.
  - Transcendentals and others: `fsin` 65, `fcos` 45, `fpatan` 27, `fyl2x` 14, `fscale` 8, `frndint` 7, `fptan` 5, `f2xm1` 2, `fprem` 1.
  - Integer stores: `fisttp` 12, `fist` 9, `fistp` 7.
  - Control word: `fldcw` 10, `fnstcw` 9.
  - State and tags: `fldenv` 4, `fnstenv` 1, `fsave` 2, `frstor` 2, `ffree` 5, `fincstp` 5, `fxam` 3, `ftst` 4.
  - 80-bit memory operands: `fld tbyte` 25, `fstp tbyte` 4. No `fbld`/`fbstp`, `fxsave`/`fxrstor` or `fninit`.
- **MMX:** about 160 instructions with an MMX register operand: `movd` 57; `pand`, `pandn`, `por` and `pcmpgtd` 19 each; `movq` 12; `movntq` 11; one each of `paddq`, `cvtps2pi` and `cvttps2pi`. Also 21 `emms`. The lowering census found MMX in 207 blocks.
- **MXCSR:** BLACK sets flush-to-zero (`or eax, 0x8000` before its one `ldmxcsr`). x87 has no flush-to-zero, so x87 code emulated with SSE must not run under the guest's MXCSR (see [MXCSR](#mxcsr-the-x87-mode)).

## The model

### The register file

The x87 has eight physical registers, R0 to R7. ST(i) is R[(TOP + i) mod 8], and MMi is the low 64 bits of Ri. Each physical register gets an XMM register of its own, called its slot. With TOP known at translation time, ST(i) is a fixed slot at each instruction, so a push or a pop moves nothing. FXCH swaps which slot each name means within the block, and the block puts the slots back at its exits.

A slot holds an x87 value as an f64 in its low lane, or an MMX value as 64 integer bits in its low qword. Which one a slot holds is known at translation time from the mode (below).

Guest XMM0 to XMM7 stay in host XMM0 to XMM7. The slots and scratch registers depend on the host, by capability:

| Host | Slots R0–R7 | Vector scratch | Magnum stashes |
| --- | --- | --- | --- |
| AVX-512VL (this machine's Zen 5) | XMM16–XMM23 | XMM24–XMM31, plus XMM8–XMM11 | XMM12–XMM15, as now |
| SSE2 to AVX2 | XMM8–XMM15 | the slot of the deepest stack entry, spilled to its context home around its use | not planned in blocks that use x87 or MMX |

On AVX-512VL hosts the slot and scratch code is EVEX-encoded SSE2 arithmetic (`vaddsd xmm16, xmm16, xmm17`, and so on). Its embedded rounding (`{rz-sae}`) also gives a static rounding mode per instruction where the x87 rounding control is known. The SSE2 tier has no free XMM register, so it spills one slot when it needs scratch. The deepest entry, (TOP + 7) mod 8, is the one compiled code touches least.

The translation rule ABI changes with this: on the SSE2 tier, XMM8 to XMM15 are no longer free for rules. `TranslationEmitter` will hand rules their scratch registers and the slot of each ST(i) and MMi.

### The mode: TOP at translation time

Each translation is made for one x87 mode, which is part of what the translation is keyed by:

| Field | Bits | What it is |
| --- | ---: | --- |
| TOP | 3 | the stack's top |
| depth | 4 | how many entries hold a value, 0 to 8: the tags are R[TOP] to R[TOP + depth − 1] |
| PC | 2 | the control word's precision control |
| RC | 2 | the control word's rounding control |
| MMX | 1 | the slots hold MMX values: an MMX instruction ran since the last `emms` |

The context keeps the mode as one 16-bit field, `X87Mode`. It is current at every block boundary; inside a block, the translation knows it.

- **Blocks that do not touch the x87, MMX or the control word** are mode-agnostic. They have one translation, carry the mode through unchanged, and pay nothing.
- **Blocks that do** are translated for the mode they are entered with. Their indirect entry checks it (`cmp word [r15+X87Mode], imm16` and `jne` to the miss path). A direct jump from a block whose exit mode is known links to the variant for that mode, past the check. `BlockLinker` and the dispatcher key such blocks by (address, mode).
- **Exits:** a block whose exit mode differs from its entry mode stores the new mode (`mov word [r15+X87Mode], imm16`) before leaving.
- **Calls:** the code after a call can't know what mode the callee returns in. For example, a function returning a float leaves one more entry. Where that code depends on the mode, it checks it after the return check, and a mismatch leaves for the dispatcher at the next address.
- **`fldcw` from memory** writes a value the translation can't know. It stores the control word, computes the new mode and the x87 MXCSR at run time, and ends the block. The exit is an inline cache of up to two (mode, target) links, then the dispatcher. `_ftol`'s pair of `fldcw` becomes two such exits, each linked after its first run.
- **Variants:** compiled code keeps one stack discipline at each address, so an address almost always has one mode. The census below counts the variants to confirm it.

Depth is what makes the tags static: the tag word is "R[TOP] to R[TOP + depth − 1] valid, the rest empty". Stack overflow and underflow are then known at translation time, and get the masked response (QNaN indefinite, with IE and SF set) emitted in place. `ffree st(0)` followed by `fincstp` is a pop. Tags that are not contiguous, from `ffree st(i)` with i > 0 or `fdecstp`, have no mode. They stop the block as `UnsupportedInstruction` until the census shows one in BLACK.

### Values and precision

Values are f64 (SSE2 scalar double).

- **PC = 53 bits:** `+ − × ÷ √` give x87's results exactly, except outside f64's exponent range, where x87's wider exponent keeps a value that f64 overflows or makes denormal.
- **PC = 24 bits:** each result is rounded to f32 after its f64 operation (`cvtsd2ss` then `cvtss2sd`). Rounding twice is harmless for `+ − × ÷ √` because 53 ≥ 2 × 24 + 2, so this equals x87 with PC = 24 within f32's exponent range. Loads do not round to PC on x87 either, so a loaded f64 keeps its 53 bits until an operation rounds it.
- **PC = 64 bits** (extended): f64 is an approximation, and this is the one inexact case. Its results differ from x87 in the last bits. Where it shows up, it goes in the same class as the vendor-defined results below, and the census counts the blocks translated under PC = 64.
- **Loads:** `fld m32`/`m64` are exact (`cvtss2sd`, `movsd`). `fild m16`/`m32` are exact (`cvtsi2sd`). `fild m64` rounds as the rounding control says (`cvtsi2sd` from a 64-bit register). `fld m80` converts f80 to f64 with integer code, rounding as RC says.
- **Stores:** `fst m32` uses `cvtsd2ss`, `fst m64` uses `movsd`, and `fstp m80` converts f64 to f80 exactly with integer code.
- **Integers:**
  - `fist`/`fistp` use `cvtsd2si` under the x87 mode's rounding. Out of range, the result is the integer indefinite, as x87 gives; 16-bit stores check the range and give 0x8000.
  - `fisttp` uses `cvttsd2si`.
- **Constants:** `fld1`, `fldz`, `fldpi` and the other `fld` constants come from the block's constant pool (`BlockBuilder::constant`). `fabs` and `fchs` are `andpd`/`xorpd` with pooled masks.
- **Comparisons:**
  - `fcomi`/`fucomi` and their popping forms are `comisd`/`ucomisd`, which set ZF, PF and CF as x87 does. What each leaves in OF, SF and AF is to be confirmed against the SDM.
  - `fcom`/`fucom` must leave EFLAGS alone, since the guest's flags may be live. Where the flags are live after them (the translator's `flagsLiveAfter`), the compare is `cmpsd` into masks and `movmskpd`, combined with `lea`, none of which touch EFLAGS. Where the flags are dead, it is `ucomisd` and `setcc`. Either way C0, C2 and C3 go to the context's `FPUStatus` only where a later `fnstsw` or `fstsw` reads them.
  - The idiom `fnstsw ax` / `test ah, imm` / `jcc` (or `sahf`) within a block becomes one `ucomisd` and the matching `jcc`.

### MXCSR: the x87 mode

SSE arithmetic follows MXCSR, while x87 follows its control word. BLACK's MXCSR has flush-to-zero set, and x87 must not flush. x87 code therefore runs under an MXCSR of its own:

- **What it is:** the context's `X87MXCSR` is the guest's MXCSR with FTZ and DAZ clear, RC taken from the x87 control word, and every exception masked. Translated `ldmxcsr` and `fldcw` keep it current.
- **When it applies:** a run of x87 instructions starts with `stmxcsr [r15+MXCSR]` and `ldmxcsr [r15+X87MXCSR]`, and ends with `stmxcsr [r15+X87Sticky]` and `ldmxcsr [r15+MXCSR]`. It ends before any guest SSE instruction and at block exits. The translation knows where each run starts and ends, so a block of x87 code switches once.
- **What it gives:** the run's sticky flags are the x87 exceptions it raised: IE, DE, ZE, OE, UE and PE, the status word's bits 0 to 5. `fnstsw` reads real exception flags, which the x87-in-memory design on aarch64 does not have.
- **Static rounding:** on AVX-512VL hosts, EVEX embedded rounding gives the rounding mode per instruction. Flush-to-zero still comes from MXCSR, so the switch stays.

### What SSE2 has no instruction for

The following are host functions, compiled without x87 instructions, called through a stub that keeps the guest's registers and the slots. The lowering branch's build scan, which proved handlers x87-free, returns as a build check on those functions.

- **Transcendentals:** `fsin`, `fcos`, `fsincos`, `fptan`, `fpatan`, `fyl2x`, `fyl2xp1`, `f2xm1`, `fscale`, `fxtract`, `fprem` and `fprem1`. x87's own results for these are vendor-defined in their last bits, so a difference there is accepted, as for the vendor-inexact instructions in the coherence rules. Exact operations stay exact.
- **`frndint`:** `roundsd` with the mode's RC where SSE4.1 is there, else a host function.
- **State images:** `fsave`/`fnsave`, `frstor`, `fnstenv`, `fldenv`, `fxsave` and `fxrstor` convert between the slots and the f80 image, building the control, status and tag words from the mode. The mode is passed as an immediate. `frstor` and `fldenv` end the block, since the mode they leave is known only at run time.

### MMX

MMi is the low qword of slot i.

- **On entering MMX:** an MMX instruction sets the mode's MMX bit, TOP to 0 and depth to 8, all tags valid, as the hardware does.
- **`emms`:** sets depth to 0 and clears the MMX bit.
- **x87 reading an MMX value:** x87 code reading a slot while the MMX bit is set would see the MMX value as an f80 whose exponent is all ones. That conversion is emitted where it happens. Compiled code always runs `emms` first, and the census counts such sites.

Each MMX instruction becomes the SSE2 instruction on the low qword:

| MMX | SSE2 on the slots |
| --- | --- |
| `movd`/`movq` to or from r32, m32, m64 or mm | `movd`/`movq` xmm |
| `pand`, `pandn`, `por`, `pxor` | the same; the upper qword is never read |
| `padd*`, `psub*`, `pcmpeq*`, `pcmpgt*`, `pmullw`, `pmulhw`, `pmaddwd`, `paddq` | the same |
| `psll*`, `psrl*`, `psra*` by imm8, mm or m64 | the same; the count is the low qword |
| `punpckl*` | the same: the low halves are the 64-bit operands |
| `punpckh*`, `pack*` | `punpcklqdq` of the two operands first, then the SSE2 form, then the low qword |
| `pshufw` | `pshuflw` |
| `pmovmskb r32, mm` | `pmovmskb`, then `movzx` of the low byte |
| `movntq m64, mm` | `movq` to R14, then `movnti` |
| `cvtps2pi`, `cvttps2pi` | `cvtps2dq`/`cvttps2dq`, low two lanes |
| `cvtpi2ps` | `cvtdq2ps` into scratch, then `movsd` to merge the low two lanes |
| `maskmovq` | `maskmovdqu` with the high half of the mask zero |

An MMX instruction with an m64 operand loads it with `movq` into scratch first. SSE2's 128-bit memory operands would read 16 bytes and fault where they are not 16-byte aligned.

### Host boundaries

The stubs save and load XMM0 to XMM7 now. They will also save and load the slots, eight `movaps`, or only where the host code may read the guest's state ("anywhere" runs), and the mode is already in the context. These go:

- the control-word swap (`fnstcw`/`fldcw`) on every enter, exit, call and hook;
- `fxsave64`/`fninit`/`fxrstor64` around hooks;
- the x87 stack thunks.

Host code then never shares an x87 with the guest. MXCSR still swaps, as it does now.

The context's x87 state becomes what the aarch64 direct translation already keeps: `DoubleFPR`, `FPUTop`, `FPUStatus` and `FPUTags`. The stubs write it from the slots and the mode, and the public guest-state accessors convert f64 to f80 when they read.

### Translation rules and Magnum

Rules already emit through a backend's assembler (`bjit::BackendAssembler`). For x87 code, `TranslationEmitter` gains:
- the mode at the rule's first instruction;
- the slot of ST(i) and of MMi;
- the vector scratch registers it may use.

bFoundry's two rules emit x87 instructions today: SineCosine falls back to `fsin`/`fcos`, and FloatToInteger uses `fisttp`. They will be rewritten to emit on the slots.

Magnum's stack forwarding keeps XMM12 to XMM15 on AVX-512VL hosts. On SSE2 hosts it plans nothing in blocks that use x87 or MMX, whose slots take those registers.

## Verification

- **Census.** A static run of the translator over every block of BLACK's XBE, like the lowering census, decodes each translation's code with Zydis. It fails on:
  - any instruction of the X87 or MMX ISA sets;
  - any block stopped as unsupported where it translates now.

  It also reports the variants per address, the blocks under PC = 64, the sites where x87 reads an MMX value, and the tag patterns that have no mode. It is the gate for every step below: "I don't want to see a single MMX or x87 instruction" is its pass condition.
- **Correctness.** A unit test for each instruction, against the host's own x87 run in the test:
  - PC 24 and 53 and the four rounding modes;
  - denormals, infinities and NaNs;
  - integer stores out of range;
  - m80 round trips;
  - the status word after compares;
  - stack overflow and underflow.

  Each block is also run both ways, x87 and SSE2, on the synthetic benchmark, with checksums compared.
- **Performance.** Release builds, median of 3 runs, tables with ±% against main:
  - the micro kernels, above all `x87`, `call host binding`, `hookFunction`, `hookReturn` and `hookInstruction`;
  - the macro program's F/s and its warm passes;
  - then the game.

## Steps

Each step is switchable back to the current x87 path (`--x87=host` against `--x87=sse2`), for comparison, until the census passes.

1. **The mode.** `X87Mode` in the context; translations, the code cache and `BlockLinker` keyed by mode for the blocks that need it; entry checks, exit stores and call-return checks; `fldcw` exits. Code generation does not change yet: this step measures what the mode itself costs.
2. **The core.** The slots and the x87 MXCSR, with everything they need:
   - loads, stores, arithmetic, `fxch`, constants, `fabs`/`fchs`/`fsqrt` and comparisons;
   - the stubs saving slots in place of the x87 state.
3. **The status word.** `fnstsw`/`fstsw`, and the compare-and-branch idioms.
4. **Integers and 80-bit values.** `fild`, `fist`, `fistp`, `fisttp`, and `fld`/`fstp` of m80.
5. **Host functions.** The transcendentals, `frndint`, `fprem`, `fscale`, `fxtract` and the state images.
6. **MMX on the slots.**
7. **The census passes:** no x87 or MMX instruction in any translation of BLACK. The re-encoding of x87 and MMX instructions, and the stubs' x87 code, are removed.
8. **Rules.** The emitter's x87 helpers; bFoundry's rules emit on the slots.

## aarch64

The same mode and keying apply. The slots become NEON registers (V8 to V15, whose low halves AAPCS64 preserves, or V24 to V31 shared with the MMX values as now), in place of `DoubleFPR` with TOP tracked at run time. The aarch64 translation already computes in f64, so its semantics carry over. FPCR stands in for the x87 MXCSR: FZ off and RMode from RC.

## Open questions

- **OF, SF and AF.** What `comisd`/`ucomisd` and `fcomi` leave in OF, SF and AF, to confirm in the SDM before step 3.
- **PC = 64.** Whether BLACK ever runs with PC = 64: its 10 `fldcw` sites and the control word the kernel starts threads with say which modes it uses.
- **SSE2-tier spills.** The cost of the scratch spill, measured on a host without AVX-512 or with AVX-512 masked off.
