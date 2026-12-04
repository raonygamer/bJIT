# bJIT

A dynamic recompiler for original Xbox `.xbe` executables, designed around BLACK (2006) and usable with other titles.

## Target

bJIT translates the title's i386 code at run time into x86-64 code that keeps i386 semantics, and runs it natively in the embedding process, without isolating a guest from a host. The title's memory sits at its own fixed addresses below 4 GB; translated code lives above 4 GB. Metadata-driven widening of title code to 64-bit pointers is planned.

It loads an XBE at its base address and runs its entry point on a translated main thread, block by block, until the thread faults, returns, or reaches something not implemented yet. Kernel exports are not implemented: BLACK stops at its first kernel call, `PsCreateSystemThreadEx`, which would start the thread that runs `main`.

## Layout

| Path | Contents |
| --- | --- |
| [bJIT/](bJIT/) | The library: static (`bJIT::bJIT`) and shared (`bJIT::Shared`) |
| [runner/](runner/) | `bJITRunner <default.xbe>`, linked statically against the library |
| [tests/](tests/) | Unit tests on a synthetic XBE, no game media needed |
| [cmake/](cmake/) | Dependency setup and toolchains |
| [vendor/](vendor/) | Zydis and AsmJit submodules |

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

The parent project must target x86-64 and build position-independent executables, so that nothing of its own loads below 4 GB. When embedded, only the static library is built; set `BJIT_BUILD_SHARED=ON` to add the shared one.

## Contributing

Read [AGENTS.md](AGENTS.md) and [CONVENTIONS.md](CONVENTIONS.md).

## License

bJIT is released under the [MIT License](LICENSE). Its vendored dependencies keep their own licenses: [Zydis](vendor/zydis/LICENSE) and Zycore are MIT, [AsmJit](vendor/asmjit/LICENSE.md) is Zlib.
