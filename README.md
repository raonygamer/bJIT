# bJIT

A dynamic recompiler for original Xbox `.xbe` executables, designed around BLACK (2006) and usable with other titles.

This is a scaffold: it builds and links Zydis and AsmJit, and does not translate code yet.

## Target

bJIT translates the title's code at run time into i386 code that runs natively in the embedding process, without isolating a guest from a host. Title data addresses are process addresses at fixed locations; translated code lives between 0x90000000 and 0xF0000000, which the Xbox leaves unused. The process itself may be x86-64 or 32-bit x86; the mode switch an x86-64 process needs is not written yet. Metadata-driven widening of title code to x86-64 is planned.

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

cmake --preset linux-x64-release
cmake --build --preset linux-x64-release
ctest --preset linux-x64-release
```

Presets exist for `x64` and `x86`.

| Preset | Runs on | Needs |
| --- | --- | --- |
| `linux-<arch>-debug`, `linux-<arch>-release` | Linux | Ninja, GCC 14 or newer; multilib runtimes for `x86` |
| `windows-<arch>-debug`, `windows-<arch>-release` | Windows | Ninja, developer prompt for that architecture |
| `windows-<arch>-vs` | Windows | Visual Studio 2022 |
| `windows-<arch>-cross` | Linux | clang-cl, lld-link, LLVM tools, `XWIN_ROOT` set to an xwin splat with that architecture |

## Embedding

```cmake
add_subdirectory(external/bJIT)
target_link_libraries(your_target PRIVATE bJIT::bJIT)
```

The parent project must target x86-64 or x86; a 32-bit Windows executable must be linked large address aware. When embedded, only the static library is built; set `BJIT_BUILD_SHARED=ON` to add the shared one.

## Contributing

Read [AGENTS.md](AGENTS.md) and [CONVENTIONS.md](CONVENTIONS.md).

## License

bJIT is released under the [MIT License](LICENSE). Its vendored dependencies keep their own licenses: [Zydis](vendor/zydis/LICENSE) and Zycore are MIT, [AsmJit](vendor/asmjit/LICENSE.md) is Zlib.
