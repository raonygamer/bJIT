# bJIT

A dynamic recompiler for original Xbox `.xbe` executables, designed around BLACK (2006) and usable with other titles.

This is a scaffold: it builds and links Zydis and AsmJit, and does not translate code yet.

## Target

bJIT translates the title's code at run time into i386 code that runs natively in the embedding process, without isolating a guest from a host. Title data addresses are process addresses at fixed locations; translated code lives between 0x90000000 and 0xF0000000, which the Xbox leaves unused. The process is x86-64; the switch into and out of 32-bit mode is not written yet. Metadata-driven widening of title code to x86-64 is planned.

## Layout

| Path | Contents |
| --- | --- |
| [bJIT/](bJIT/) | The library: static (`bJIT::bJIT`) and shared (`bJIT::Shared`) |
| [runner/](runner/) | `bJITRunner`, linked statically against the library |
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

The parent project must target x86-64. When embedded, only the static library is built; set `BJIT_BUILD_SHARED=ON` to add the shared one.

## Contributing

Read [AGENTS.md](AGENTS.md) and [CONVENTIONS.md](CONVENTIONS.md).

## License

bJIT is released under the [MIT License](LICENSE). Its vendored dependencies keep their own licenses: [Zydis](vendor/zydis/LICENSE) and Zycore are MIT, [AsmJit](vendor/asmjit/LICENSE.md) is Zlib.
