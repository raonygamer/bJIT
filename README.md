# bJIT

A dynamic recompiler for original Xbox `.xbe` executables, designed around BLACK (2006) and usable with other titles.

This is a scaffold: it builds and links Zydis and AsmJit, and does not translate code yet.

## Target

bJIT translates the title's code at run time and executes it as ordinary code of the embedding process, without isolating a guest from a host. Title addresses are process addresses at fixed locations, within a 32-bit process's 4 GB address space, so every build is 32-bit x86. Metadata-driven widening to x86-64 is planned.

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

cmake --preset linux-x86-release
cmake --build --preset linux-x86-release
ctest --preset linux-x86-release
```

| Preset | Host | Needs |
| --- | --- | --- |
| `linux-x86-debug`, `linux-x86-release` | Linux | Ninja, 32-bit C and C++ runtimes (multilib), GCC 14 or newer |
| `windows-x86-debug`, `windows-x86-release` | Windows | Ninja, x86 developer prompt |
| `windows-x86-vs` | Windows | Visual Studio 2022 |
| `windows-x86-cross` | Linux | clang-cl, lld-link, LLVM tools, `XWIN_ROOT` set to an `xwin --arch x86 splat` output |

## Embedding

```cmake
add_subdirectory(external/bJIT)
target_link_libraries(your_target PRIVATE bJIT::bJIT)
```

The parent project must target 32-bit x86. When embedded, only the static library is built; set `BJIT_BUILD_SHARED=ON` to add the shared one.

## Contributing

Read [AGENTS.md](AGENTS.md) and [CONVENTIONS.md](CONVENTIONS.md).

## License

bJIT is released under the [MIT License](LICENSE). Its vendored dependencies keep their own licenses: [Zydis](vendor/zydis/LICENSE) and Zycore are MIT, [AsmJit](vendor/asmjit/LICENSE.md) is Zlib.
