# AOT v2 runtime and tests

The [design](../README.md#runtime-design) follows a guest key from collection to
execution. These files define the boundary between the compiler and runner.

| File | Responsibility |
| --- | --- |
| [lat-aot-v2.h](include/lat-aot-v2.h) | ELF note, descriptor, TB index and PC map layout |
| [module-pack.c](compiler/module-pack.c) | Turn translated code and metadata into module sections |
| [elf-validate.c](runtime/elf-validate.c) | Check the opened ELF before loading it |
| [module-loader.c](runtime/module-loader.c) | Validate the loaded descriptor and mapped ranges |
| [registry.c](runtime/registry.c) | Publish guest address ranges and retire mappings safely |

## Run tests

From the repository root, run the format, ELF mutation and registry tests.
On LoongArch the target also loads real shared-object fixtures and checks
that invalid descriptors, TB entries and PC maps are rejected.

```sh
make -C tools/latc test-aot-v2
make -C tools/latc test-aot-v2-build-id
```

Additional targets require a toolchain with the corresponding sanitizer
or fuzzing runtime.

```sh
make -C tools/latc test-aot-v2-sanitize
make -C tools/latc test-aot-v2-tsan
make -C tools/latc test-aot-v2-libfuzzer
```

The larger `make -C tools/latc test` suite also needs x86-64 guest
fixtures. On a LoongArch host, prebuild the guest executables with an
x86-64 toolchain and place them in the selected build's `tests/` directory.

To check an [installed toolchain](../README.md), provide a guest filesystem
and the x86-64 test executable expected by the installation test.

```sh
make -C tools/latc test-aot-v2-install \
    INSTALL_PREFIX="$prefix" X86_ROOTFS="$rootfs" X86_GUEST="$guest"
```

Use the [configuration migration test](../tests/test-aot-v2-config-migration.py)
with the [mixed conversion fixture](../tests/x86-config-cvt.c) to exercise
partial reuse, rejection of damaged artifacts and daemon restart.
