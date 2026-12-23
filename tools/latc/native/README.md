# Native images

A native image holds translated LoongArch code between provider export and
[AOT module packaging](../aot-v2/README.md). The daemon also retains it as
the base for incremental compilation. The guest runner loads the resulting
ELF module. The cached native image can be inspected directly.

[lat-native-image.h](include/lat-native-image.h) defines offsets, TB and
translation unit (TU) records, relocations and host-to-guest PC mappings.
The format uses numeric relocation kinds so a later process can resolve
targets without relying on the exporting process's addresses.

- [native-image.c](format/native-image.c) checks section bounds, key ordering,
  code ranges, relocations and PC maps. Several TBs can share code in a TU.
- [native-tu-plan.c](format/native-tu-plan.c) determines which units must
  be regenerated when the effective configuration changes.
- [native-tu-audit.c](format/native-tu-audit.c) checks execution metadata
  and relocation relationships.

From the repository root, inspect a native image with the installed
compiler and the test utility.

```sh
latc inspect-native --json "$image"
python3 tools/latc/tests/analyze-native-relocations.py "$image"
```

The [analyzer](../tests/analyze-native-relocations.py) reports TB counts,
TU membership, relocation kinds and target resolution. The main test suite
checks its output against a generated fixture.
