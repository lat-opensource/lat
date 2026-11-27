The portable C implementation is from BLAKE3 1.8.2, used under CC0.
The four-way LoongArch LSX backend adapts the upstream C NEON backend.
The eight-way LASX backend adapts the upstream C AVX2 backend.
Both are compiled separately and selected only on Linux hosts advertising
their instruction sets.
