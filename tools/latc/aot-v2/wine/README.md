# Wine PE mapping manifests

For AOT v2's single-generation warm mode, LAT supplies a fresh
`LATX_AOT_V2_PE_MANIFEST` path to the standard `wine`, `wine64`,
`wine-preloader` and `wine64-preloader` launchers. Wine creates the file
on its first PE image notification. The path is `pe-map-<pid>-<id>.manifest`
in the configured AOT cache directory. The owning runner removes it on
normal exit. It is runtime metadata, not a published cache entry; an
entry left by an interrupted run is never selected by a later execution.
A cold collection round or an ordinary ELF launch does not enable this
default. No manifest is required for LAT's normal file-backed PE discovery.

The Unix-side Wine writer is required for both PE32+ and new WoW64 PE32.
Apply the companion patch to Wine 10.14 builds that do not already have
it, then rebuild Wine. In a Wine source tree:

```sh
patch --fuzz=0 -p1 < /path/to/wine-10.14-pe-manifest.patch
```

Use the same patch for the x86-64-only and `--enable-archs=i386,x86_64`
builds. It can be applied alongside the WoW64 LowBox patches; it only
touches `dlls/ntdll/unix/virtual.c`. An explicit manifest path still
selects the diagnostic path in warm mode. A cache on a physically
read-only filesystem cannot record the automatic sidecar; LAT keeps
normal file-backed PE discovery available.
