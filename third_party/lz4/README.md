# LZ4 1.10.0 (lib only)

`lz4.c`, `lz4.h`, `lz4hc.c`, `lz4hc.h` and `LICENSE` from https://github.com/lz4/lz4 (tag v1.10.0,
`v1.10.0.tar.gz` sha256 537512904744b35e232912055ccf8ec66d768639ff3abe5788d90d792ec5f48b), unchanged. BSD 2-Clause.

Used by the PC side of the compressed WADs (`tools/wadz/wadz_pack.c` with `switch/source/wadz.c`, run by the
generator in its container). The NRO links the devkitPro portlib `liblz4` instead.
