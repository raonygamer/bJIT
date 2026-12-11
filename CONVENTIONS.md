# C++ conventions

Use C++23 for bJIT and its runner.

| Construct | Convention | Example |
| --- | --- | --- |
| Namespace | Lowercase letters, no separators within a name | `bjit` |
| Class, struct, enum | PascalCase | `Recompiler`, `CodeCache` |
| Freestanding function with a plain, unqualified name declared directly in the global namespace | PascalCase | `::LoadImage` |
| Free function in a named or anonymous namespace, including helpers with internal linkage | camelCase | `bjit::version`, `findBlock` |
| Member function, including static member functions | camelCase | `translateBlock`, `getAddress` |
| Public data member, including static members and function-pointer fields | PascalCase | `EntryPoint`, `Decoder` |
| Non-public instance data | `m_` followed by PascalCase | `m_State` |
| Non-public static members and internal variables with static storage | `s_` followed by PascalCase | `s_ActiveRecompiler` |
| `constexpr` variable, at any scope: namespace, class, function or template | PascalCase, without `s_` | `MaxBlockInstructions`, `IndirectEntrySize` |

A `constexpr` variable is named in PascalCase wherever it is declared, as a value fixed at compile time, rather than by the rules for its scope.

Reserve PascalCase function names for plain freestanding functions in the global namespace. Determine scope at the declaration, even when a call site uses an unqualified name. Constructors, destructors, operators and externally mandated entry point spellings such as `main` retain their language or ABI names.

Keep acronyms fully uppercase wherever they appear in identifiers and filenames. Examples include API, ABI, CPU, GPU, JIT, XBE and ID. The project is spelled bJIT. Namespace names and the `<bjit/...>` include directory stay lowercase, and macros use the `BJIT_` prefix. Preserve externally specified spellings in third-party interfaces, serialized keys and generated code.

## JSON

Use lowercase `snake_case` for project-defined JSON property names, including acronyms. For example, use `entry_point` and `image_sha1`. Preserve published field names when reading existing schemas and follow the required spelling in third-party schemas.

## Organization

The root `CMakeLists.txt` is the solution. Each project has its own directory: `bJIT/` for the library and `runner/` for the executable. Shared CMake modules and toolchains live in `cmake/`, third-party submodules in `vendor/`, scripts in `tools/`.

Executables follow the platform: lowercase words joined by hyphens on Linux, as `bjit-tests`, and the project's casing on Windows, as `bJITTests.exe`. Libraries keep the project's casing on every platform: `libbJIT.so`, `bJIT.dll`.

Design around objects with clear responsibilities and ownership. Keep invariants, resource lifetimes and cleanup with the class that owns the state. Group related types in feature subfolders. Split independently changing responsibilities such as image loading, decoding, translation, code caching and address space reservation into separate files.

Name a class for its role. A class that owns or manages things of a kind is named for what it does with them, as `HookManager` or `BindingTable`, not as their plural (`Hooks`, `Bindings`). Plural names suit a bundle of values that together describe one thing, as `Settings`, `Statistics` or `TranslationOptions`. A namespace that groups things of a kind may be their plural, as `handlers` or `slots`.

Name C++ files after the principal type or responsibility using PascalCase and the extensions `.hpp` and `.cpp`. For example, a code cache belongs in `bJIT/src/cache/CodeCache.hpp` and `CodeCache.cpp`. Put declarations in the header and implementation in the source.

Code written once for each architecture or platform goes in a subfolder named for it, under the feature's folder, with the same file names in each, never in a suffix: `bJIT/src/translate/aarch64/Translator.cpp`, not `TranslatorA64.cpp`. Architectures are named `i386` (the guest's), `amd64`, `aarch64` and `aarch32`; platforms `posix` and `windows`.

Publish library headers under `<bjit/*.hpp>`, for example `<bjit/Recompiler.hpp>`. Decorate exported symbols with `BJIT_API`. Keep Zydis and AsmJit types out of public headers, unless exposing them is useful and makes the API more flexible, as translation rules, which decode and emit with them, need. bJIT then links them publicly, as the shared libraries it ships beside itself, so that its embedders and their libraries use the same copy.

## Memory layouts and addresses

The guest shares the process's address space, as described in [AGENTS.md](AGENTS.md#execution-model). A guest address converts to a process pointer unchanged. Pointer fields in guest layouts are 32 bits wide, because native pointers are 64 bits wide.

Model guest state and image formats with named types, using fixed-width members and explicit padding. Give every guest function, global or fixed address that code refers to a descriptive name, define it once on its owning type with the evidence for it, and use the name instead of a raw address. Record the executable revision or evidence for inferred layouts, and check field offsets and structure sizes at compile time where known.

## Dependencies

Dependencies are git submodules under `vendor/`, pinned to a release tag where upstream publishes one. Do not edit them. Adding a dependency is an architectural decision that needs approval.

## Building

Compile with 80% of the machine's processor cores, rounded down and at least one, so that the rest of the machine stays responsive: for example `cmake --build <build directory> -j $(( $(nproc) * 4 / 5 ))`.

## Formatting

Format project C and C++ sources with clang-format 23.1.5 and the repository's [.clang-format](.clang-format). Formatting is enforced:

- `bash tools/format.sh --write` formats the working tree, `--check` verifies it.
- The [pre-commit hook](.githooks/pre-commit) rejects unformatted staged files. Enable it once per clone with `git config core.hooksPath .githooks`.
- `ctest` runs the check as the `format` test, and CI runs it on every push and pull request.

Separate adjacent definition blocks, including struct and class definitions, with one blank line.

A braced list sits on one line, or is a full block: the opening brace ends the line, the elements follow indented one level, and the closing brace starts its own line. It never begins on one line and goes on aligned under it. With `ColumnLimit: 0` clang-format keeps the breaks it is given, so this is kept by hand. A trailing comma after the last element makes clang-format put each element on its own line; leave it out where the elements are rows, as in a lookup table.

Do not chain the conditional operator (`a ? x : b ? y : z`): clang-format always breaks such a chain across aligned lines. Choose among more than two with an `if`/`else if` chain, a `switch` or a function of its own; a single `? :` is fine. Nor make one operand of `? :` a lambda or anything else that spans lines: name it first.

## Logs

Logs are for someone reading a terminal or a log file to find what happened, not prose addressed to a reader. The documentation style of comments does not apply to them.

- Start with the subsystem as a lowercase tag, `vulkan:` or `[bKRNL file]`, then the event or state in as few words as carry it: `vulkan: HDR10 available`, not `vulkan: the window can show HDR10`.
- Name things by their technical names, not by descriptions of them: `guest mapped at native addresses`, not `guest memory: at its own addresses`.
- Put values as `name value` or `name=value` pairs, units included, after the event: `thread 24 started at 0x000259CB, stack 64 KB`.
- No full sentences, no articles or possessives that carry nothing, no explanations of why the event matters, no addressing the user.
- A warning or error says what failed and on what, then the cause where it is known: `mods: my-mod: load failed: missing symbol Foo`.
- Keep one event per line, and wording stable, so that lines can be searched and compared between runs.

## File references in agent sessions

When an agent or session message refers to a file, folder or line, write it as a Markdown link with a path relative to the repository root, so it opens from the editor:

| Reference | Form |
| --- | --- |
| File | `[Recompiler.hpp](bJIT/include/bjit/Recompiler.hpp)` |
| Line | `[Recompiler.cpp:20](bJIT/src/Recompiler.cpp#L20)` |
| Line range | `[Recompiler.cpp:20-27](bJIT/src/Recompiler.cpp#L20-L27)` |
| Folder | `[runner/](runner/)` |

Do not use backticks or HTML tags in place of a link. Link documents in the repository to each other the same way, relative to the document. Name a file outside the repository by its complete absolute path.

## Commits

Author commits as `contact@raony.dev`.
