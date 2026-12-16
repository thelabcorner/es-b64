# ESB64 performance qualification — 2026-12-15

Candidate: perf/esb64-next, isolated from the existing maturity worktree. Native cache version 3. No deployment or publication.

## Accepted optimizations

- Exact-string two-tier bounded MRU cache; clear both tiers. Correct reset-on-read benchmark timing.
- Single-pass clean Base64 validation and corrected WHATWG UTF-8 replacement state machine. Guard URI conversion against ExtendScript's silent malformed-surrogate truncation and non-round-tripping decode results.
- Native encoder: ASCII direct-input path, vectorized Latin1 UTF-8 compaction, SSSE3/AVX2 encode kernels, scalar tails and checked output sizes.
- Native decoder: vectorized high-bit/NUL scan and exact-sized UTF-8 expansion; whitespace compaction for the five permitted ASCII whitespace characters, without altering the clean path. Cache OS-aware CPU dispatch.
- Accelerated UTF-8 facade composition, identity-safe global installation, and stable bindings in the minified bundle. MSVC fallback retained.

## Windows benchmark

Same compiler, prior experimental SIMD decoder candidate versus final SIMD candidate, 7 randomized paired rounds, seed 4123. Native call including allocation/free with prepared ctypes arguments, excluding result-copy timing; correctness checked outside timed loops. Units are microseconds at 1 MiB of payload. Speedup is paired statistic, not necessarily the quotient of displayed medians.

| Operation / input | Prior | Final | Paired speedup |
|---|---:|---:|---:|
| Encode ASCII | 974.30 | 331.17 | 2.93x |
| Encode sparse Latin1 | 1347.50 | 395.77 | 3.37x |
| Encode mixed Latin1 | 4362.83 | 708.47 | 6.15x |
| Encode dense Latin1 | 1942.87 | 919.13 | 2.09x |
| Decode ASCII | 802.60 | 438.53 | 1.83x |
| Decode sparse Latin1 | 1417.20 | 514.97 | 2.79x |
| Decode mixed Latin1 | 4187.23 | 596.87 | 7.11x |
| Decode dense Latin1 | 1876.60 | 574.03 | 3.29x |
| Decode MIME | 4607.63 | 654.80 | 7.07x |
| Decode dense whitespace | 6260.70 | 1419.30 | 3.91x |

The earlier stage-by-stage comparisons independently accepted encoder, transport, and whitespace changes. The final comparison covers 256 B through 8 MiB; all tested distributions improved. These are not benchmarks against the published release.

## Illustrator live qualification

ExtendScript 4.5.6; five distinct cold inputs per operation. Median microseconds, optimized ES3 compared with the final accelerated candidate.

| Operation | ES3 | Native | Minified native |
|---|---:|---:|---:|
| btoa (55296 chars) | 52772 | 1098 | 832 |
| atob (73728 chars) | 84246 | 827 | 825 |
| encodeUtf8 (24576 chars) | 47414 | 7638 | 7315 |
| decodeUtf8 (57344 chars) | 65933 | 12534 | 12604 |

The earlier ES3-only baseline comparison measured 4766 -> 598 us ASCII UTF-8 encode, 111922 -> 13030 us mixed UTF-8 decode, and 1007.3 -> 5.2 us for a same-string 1 MiB warm memo hit. Cold atob improvement was small (125878 -> 122891 us), not a robust large gain.

## Correctness and reproducibility

- Typecheck; 426 unit checks; 345536 seeded differential checks, zero divergences.
- 179193 independent oracle inputs per final Windows DLL: 90770 encode, 88203 decode, 220 binary file checks; both final compiler lanes passed. Includes malformed inputs, boundaries, whitespace, non-NUL C-string inputs, binary output, and non-mutation on malformed file decode.
- 3929 live oracle vectors per artifact: vendor ES3, native, minified native. All three passed; native tests checked actual mode, global installation, direct DLL behavior, binary file output, and exact extracted DLL hash.
- Clang SIMD DLL 18432 bytes, SHA-256 663ddebbfd61740fade80f247b07a1665b546f3bf4166d5fc491d551147f3ad1.
- MSVC scalar DLL 12800 bytes, SHA-256 740f72354aa90cfaed5370eb2132ec6b40cedcafcac2cc8005c6f3031fcd6fbd.
- Both PE import tables: KERNEL32.dll only.

Harnesses: tests/native-pipeline.py and tests/qualification-live.mjs. Set ESTC_ROOT and ESMIN_ROOT to installed qualified tools; set ESB64_ACCEL_DIR to a dedicated test cache before building --accel. Build native DLL using native/build.ps1 with CLANG_PATH and LLD_PATH pointing at LLVM executables, or use MSVC fallback. Run the existing typecheck, unit and fuzz scripts. Run qualification-live.mjs against the generated artifacts; it requires a live Illustrator COM environment. Run native-pipeline.py --help for benchmark and oracle options.

Raw evidence on this workstation: ../evidence/esb64-{encoder-windows,transport-windows,whitespace-windows,final-abi,final-vs-prior}.json; dist/*.qualification.txt.

## Historical candidate limits (superseded by the v1.4.0 qualification below)

This is a qualified local candidate, not a release. The complete repository release gate and migration of the separate maturity tooling changes remain outstanding. ESPACK shared discovery currently expects v2; a coordinated cache-version rollout must precede distribution of v3. Tests used a dedicated cache and did not replace the production DLL. C-string native ABI cannot represent embedded NUL directly; existing fallback/file route remains. Fused register-resident pipeline and final integrated sanitizer coverage remain future work. Include the native third-party notice in binary distributions.

## v1.4.0 release qualification

The build now pins ESTC 0.2.0, ESMIN 1.0.0 and ESPACK 0.5.0 with
compatibility commit `a7c16163fe1b0bb717356df2897bb1acf780bb5b`.
Accelerator v3 uses a separate shared cache subdirectory. Live verification
confirmed that both v2 and v3 retained their exact expected bytes.

Additional native changes: strict direct UTF-8 encode/decode ABI methods,
static immutable classification, split free extents, overflow guards, and
serialized allocator metadata. The facade excludes surrogate-bearing text
from direct encoding because Adobe's argument marshal silently truncates
some valid supplementary characters. The ES3 URI path checks supplementary
round trips before accepting the native URI result. Malformed or NUL-bearing
decoded UTF-8 uses the replacement/fallback path.

### Published v1.3.0 DLL versus final v1.4.0 DLL

The v1.3.0 release asset was independently downloaded and verified against
its pinned SHA-256 (f40f00cd79e479df2419fb77a84b1390e53671016186ee5c10aa6b7fa9cace88).
Seven randomized paired rounds; 1 MiB payloads; prepared ctypes arguments,
allocation/free included, result copy excluded. All numbers in microseconds.

| Operation | v1.3.0 | v1.4.0 | Paired speedup |
|---|---:|---:|---:|
| Encode ASCII | 1546.37 | 488.40 | 3.17x |
| Encode mixed Latin1 | 4364.60 | 897.07 | 5.02x |
| Decode ASCII | 1469.63 | 479.33 | 3.20x |
| Decode mixed Latin1 | 6262.97 | 646.43 | 9.62x |
| Decode dense Latin1 | 5015.17 | 607.50 | 8.46x |
| Decode MIME | 6254.83 | 674.03 | 9.38x |
| Decode dense whitespace | 6642.23 | 1053.70 | 6.38x |

At 64 KiB, mixed Latin1 decode achieved 10.02x. The 256-byte mixed encode
case was effectively neutral (0.99x), reflecting ABI overhead.

### Live Illustrator 31.0.1, ExtendScript 4.5.6

| Operation | ES3 median (ms) | Minified native median (ms) | Ratio |
|---|---:|---:|---:|
| btoa, 55296 chars | 59.740 | 0.838 | 71.3x |
| atob, 73728 chars | 82.224 | 0.833 | 98.7x |
| encodeUtf8, 24576 chars, includes supplementary characters | 51.838 | 8.485 | 6.11x |
| decodeUtf8, 57344 Base64 chars | 93.653 | 0.643 | 145.6x |

The previous experimental minified candidate decoded the same Unicode
workload in 12.604 ms; direct UTF-8 transport eliminated the Latin1
round-trip and URI decode on valid input (19.6x lower measured latency).

### Final gate

- Full local release gate passed (typecheck, 426 unit checks, 135536 default
  fuzz checks, vendor gates, static and live ESTC checks, composition
  contract, six toolchain tests and final live qualification).
- Both Clang and MSVC DLLs passed 179193 Base64/file oracle comparisons,
  160053 strict Unicode comparisons and 18000 concurrent codec calls each.
- 5999 independent live vectors passed per artifact (ES3, unminified
  native, minified native); direct exports, installation semantics,
  extracted native digest and binary file bytes verified.
- Native Clang release DLL: 19968 bytes, SHA-256
  affe595e0c17426527b87b7313cd0c06f9ed0630ef18eacdff8efc7ae92abf68.
  Two same-machine builds produced identical bytes.
- Final MSVC fallback: 16896 bytes, SHA-256
  6a5f867c17ffb3f864dd5dbeb888d7575a0921d34ac3d5dde8ad5fc37cb74104.

Remaining limits: C-string native ABI cannot directly represent embedded
NUL; the old fallback/file route remains. Full integrated ASan/UBSan
instrumentation and a fused register-resident transport pipeline have not
been qualified. The performance comparisons are workstation-specific.
