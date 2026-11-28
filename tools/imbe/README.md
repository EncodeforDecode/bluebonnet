# tools/imbe - the IMBE vocoder used by tools/p25voice.py

| what | origin | licence |
|---|---|---|
| `mbelib/` | mbelib 1.3.0, https://github.com/szechyjs/mbelib, master at commit `9a04ed5c78176a9965f3d43f7aa1b1f5330e771f` (2019-05-29). Unmodified; only the files the IMBE 7200x4400 (P25 Phase 1 full rate) decoder needs: `ecc.c`, `imbe7200x4400.c`, `mbelib.c` and their headers, and `ambe3600x2450.c` with its header: the AMBE+2 half-rate decoder of P25 Phase 2, the reference `tools/tests/test_imbe.py` holds `core/imbe/ambe_deq.c` against (not in `libimbe`). The other AMBE files and the 7100x4400 decoder are left out. | ISC, `mbelib/COPYRIGHT` |
| `imbe_shim.c` | this project: an opaque-handle interface for ctypes | as the project |
| `build.sh` | this project: `cc` -> `libimbe.dylib` (not committed; built on first use) | as the project |

`mbelib/README.md` carries mbelib's own patent notice: the IMBE algorithm may be covered by patents, and
mbelib is offered for education and research. Read it before using this for anything else.

The error correction (Golay, Hamming, de-interleaving, descrambling) is NOT done by mbelib here but by
`tools/p25_imbe.py`; mbelib only turns the 88 corrected bits of a frame into 160 samples. One reason:
mbelib's `mbe_hamming1511` maps six of the fifteen syndromes to the wrong bit (`hammingMatrix[s]` is
`1 << (s - 1)`, right only for bits 14..8, 1 and 0), so an error in bits 7..2 of a Hamming word is
"corrected" in the wrong place. `tools/tests/test_p25voice.py` cross-checks the two implementations where
they must agree.
