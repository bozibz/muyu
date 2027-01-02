# Muyu UserPD compute probe

Use the listener-capable MuyuCdsp kernel and matching unsigned CDSP shell on an
isolated tablet. Run without another FastRPC client. The probe checks the global
pending call count before opening the module. It serves one trusted local ELF
and one 8 KiB heap lease. It does not install services or replace Apple frameworks.

From the repository root on Linux with Hexagon Clang 21 and LLD, then on macOS
with Xcode, respectively, build with

```sh
sh userland/cdsp-npu/dsp/build.sh "$PWD/libmuyu_vector.so"
bash userland/cdsp-npu/build-vector-test.sh "$PWD/out/cdsp-npu-arm64e"
```

Copy both libmuyu_vector.so and muyu-vector-test into a trusted directory on
the tablet and run from that directory.

* `./muyu-vector-test` checks 32 HVX additions and three seeded 32×32 integer
  matrix products against CPU reference values modulo 2^32.
* `./muyu-vector-test --hvx-fp16` checks method 7, a 32×32 by 32×64
  row-major HVX product with binary16 operands and QFloat32 accumulation.
  It reports exact matches separately from the other equally near value
  on a rounding tie. The two reference datasets use exactly representable
  float sums. Any result farther than the nearest half fails the check.
* `./muyu-vector-test --hmx-int` adds four HMX U8 × S8 matrix products
  (64×32 by 32×32), including both extreme dot products. Method 6 converts
  the same accumulator three times, returning byte planes from least to most
  significant. The host sign-extends each result and checks the full dot.
  Method 5 remains available for callers that only need the low byte.
* `./muyu-vector-test --hmx-split` adds three 32×32 binary16 products using
  the integer HMX engine. The host packs finite inputs into unsigned and
  signed digits, combines HMX dot products in exact units of 2^-48, then
  rounds once to binary16 (nearest, ties to even). All-zero planes are
  skipped. Nonfinite inputs are rejected. The original, fractional and
  exponent-range cases take 1, 4 and 30 HMX calls respectively. All 3072
  outputs matched bit for bit on SM8635. The host computes a separate
  reference only for validation.
* `./muyu-vector-test --hmx` runs the integer tests and the native HMX FP16
  instruction test. On SM8635 all 1024 native outputs remain zero, including
  944 incorrect values. This command still exits nonzero. It never switches
  to the split implementation.

Rebuild and deploy the module and host probe together. The linker rejects
images larger than the loader's two 4 KiB pages.

After module close the probe invokes method 0 of `adsp_current_process` to
wake the pending listener next2 call before joining its thread. A clean exit
requires heap release, successful process exit and DSP AEE_EBADSTATE
(`0x8000040d`) from the listener. A timeout fails the test. The kernel counts
this nonzero DSP response in invoke errors. Check that active resources return
to zero with `muyu-npu-probe --caps`.

Reference for the v73 module and HMX conventions
[Snapdragon-Hackintosh](https://github.com/sqlsec/Snapdragon-Hackintosh/tree/287888cab4aa6b9285dd2ace34a462cb0f1e3ffe/tools/cdsp-npu).

## Application API

Include `muyu_compute.h` and link against `libcdsprpc.dylib`. The synchronous
`muyu_hmx_gemm_f16_split` entry point takes a trusted path to the matching
DSP module, M, N, K and three dense row-major arrays of binary16 bits with
element capacities. The caller needs access to the UserClient and unsigned
shell. Use it exclusively while other CDSP clients are idle. It serializes
calls within the library and opens its own UserPD, independent of npud.

The implementation pads partial tiles with zeros and accumulates exact
partial products over the K dimension before rounding. Large jobs resume
across bounded UserPD sessions. A zero tile skips the HMX call. A transport,
module or shutdown failure leaves the destination unchanged. This API uses
the integer HMX path only. It does not advertise native FP16 support.

Build the library and a separate example client from the repository root.

```sh
out="$PWD/out/cdsp-npu-arm64e"
bash userland/cdsp-npu/build-macos-arm64e.sh "$out"
bash userland/cdsp-npu/tests/build-gemm-device.sh "$out"
```

On the tablet put `muyu-gemm-test`, the rebuilt `libcdsprpc.dylib` and
`libmuyu_vector.so` together in a trusted directory and run `./muyu-gemm-test`
there. It checks a rectangular product, cancellation across K tiles and
cancellation across sessions using the exported library function.


## Arithmetic capabilities

Run `./muyu-npu-probe --compute-caps ./libmuyu_vector.so` with the matching
dylib and DSP module. The public `muyu_compute_probe` query runs all-ones
and signed patterns in one UserPD. Each expected element is nonzero.
A successful query means all RPCs and teardown succeeded. Check each
match count before using that engine. On the tested SM8635, HMX U8 × S8
and HVX half/QFloat each matched 4096/4096. Native HMX half matched 0/2048
with 2048 zero outputs. A board presence flag alone cannot qualify a dtype.
The separate `--hmx` vector test remains a strict native arithmetic gate.

A separate SM8635 diagnostic prefilled all 1024 VTCM output halfwords
with 0x3555 before each native tile. Replacing only the final after.hf
store with a nop left all 2048 elements nonzero across both tiles.
Restoring the store yielded 2048 zeros. Moving the bias load immediately
before the store and then testing a packed scale and bias of 0x3c003c00
also produced 2048 zeros in each run. Integer HMX and HVX each passed
4096/4096 in all four runs. This rules out an untouched output buffer
but does not distinguish silicon support from firmware configuration.
The diagnostic modules were isolated from the installed worker.

This native FP16 result is treated as a hardware capability boundary on the
tested board. The Qualcomm AI Runtime 2.33.0 partner release lists `HTP_FP16`
as `-` for the listed 8s Gen 3 (SM8635) networks while reporting ordinary HTP
results. That agrees with the direct instruction probe and with the exact
integer-HMX split-FP16 path being the usable implementation on SM8635. The
probe labels an all-zero native result as `unsupported-or-disabled` instead of
presenting it as a working FP16 engine.

Source: [Qualcomm QAIRT 2.33.0 Partner Release Notes](https://docs.qualcomm.com/doc/KBA-250421151446/KBA-250421151446_REV_1_QAIRT_2_33_0_Partner_Release_Notes.pdf#page=13).

## Signed INT8 and verified benchmarks

`muyu_hmx_gemm_i8` takes two signed, dense row-major INT8 matrices and
returns INT32 results. It shifts each activation by 128 for HMX U8 × S8,
then subtracts 128 times the corresponding weight column sum. It accumulates
K tiles in 64 bits and returns `-ERANGE` without publishing any output if
a final dot product does not fit in INT32.

Use the matching probe and library. By default the CLI loads
`/var/db/muyu-npu/libmuyu_vector.so` for `--bench --hmx`. Pass a trusted
local file explicitly with `--module` to test a separate build.

```sh
./muyu-npu-probe --bench --hmx --dtype int8 --dim 97 --iters 2 --module ./libmuyu_vector.so
./muyu-npu-probe --bench --hmx --dtype fp16 --dim 65 --iters 2 --module ./libmuyu_vector.so
```

These commands compare every output on every iteration to a deterministic
reference. The FP16 case measures split products on integer HMX. The timer
covers the whole API call including session setup, loading, packing, RPCs,
recombination and shutdown. It excludes the reference and comparison.
A missing module or a mismatch fails the command. Explicit `--skel` selects
the separate graph dispatch protocol and cannot be combined with `--module`.

## Ordered matrix graphs

`muyu_npu_execute_graph` in `muyu_npu_graph.h` runs several operations in a
shared UserPD. Build the independent client with the same output directory
as the library and run it on the device alongside the matching ELF.

```sh
bash userland/cdsp-npu/tests/build-graph-device.sh "$out"
# On the tablet, in the directory with the three artifacts
./muyu-graph-test
```

The application owns the graph descriptors and bindings for the whole call.
Use a separate execution statistics object. Each binding gives a base
address and byte capacity. Tensors use external, aligned, nonoverlapping
ranges, dense row-major dimensions `{rows, cols, 0, 0}` and exact byte sizes.
Weights may be shared by referencing the same tensor ID. Initialize
unused input IDs to `MUYU_NPU_GRAPH_UNUSED_TID` and reserved fields to zero.
The implementation queries board readiness and HMX presence. It rejects
unverified ISA requirements, VTCM arena bindings and unsupported operations.

* `GEMM_F16` uses finite binary16 storage and split HMX integer products.
  Bias and ReLU apply to the exact sum before the single output rounding.
* `GEMM_W8A8` uses signed INT8 inputs and INT32 bias and output. A final
  result outside INT32 range fails the graph.
* Set `params[0..2]` to M, N, K. Inputs are A[M,K] and B[K,N], or B[N,K]
  with `TRANSB`. With `HAS_BIAS`, input 2 has shape [1,N]. Activation is
  NONE or RELU. The host packs tiles, combines HMX results and applies the
  bias and activation. All matrix multiplications use HMX U8 × S8.

Order operations by dependency. Each output has one producer. Intermediate
results are kept private until every operation and session shutdown succeeds.
The executor can resume within the K dimension across bounded sessions.
Statistics include attempted HMX calls, opened module sessions and completed
operations. On error these counts describe progress only, and all tensor
outputs remain unchanged. See `tests/graph_device.c` for a two-layer example,
failure isolation, grouped timing and a multi-session signed product chain.

## Streaming HMX power lifetime

Install the matching libmuyu_vector.so, libcdsprpc.dylib and
muyu-ane-model-worker together. Streaming method 8 handles one product.
Method 10 handles up to six products per FastRPC request. Method 9 has
no arguments and releases the power vote. Standalone method 6 still
votes on and off for each product.

The host packs separate arrays of unsigned activations, signed weights
and output planes with strides of 2048, 1024 and 6144 bytes respectively.
Six products use 55296 bytes of the 65536-byte inline allowance. The DSP
derives the count from the first buffer and checks all three lengths
before acquiring VTCM and the HVX and HMX locks once per request.
Only the power vote survives across requests in one serialized UserPD.
The worker checks release before close even after a failed request.
Module close retries an outstanding vote if release fails.

For streaming dense FP16, each product retains its digit shifts, sign
layout and zero-point correction until the result planes arrive.
The host drains pending products before writing an output tile or
changing sessions. A failed request aborts the graph before publication.
The 512-unit session budget still counts logical products and skipped
tiles. Sparse and signed integer paths keep their single-product calls.

The worker writes the PID and cumulative successful matrix RPC count
to products.stats before publishing idle.stats. Use deltas from one
worker PID. HMX product totals in idle.stats and fp32.stats count the
underlying matrix operations. A quiet successful run adds one successful
invoke per matrix RPC plus twelve lifecycle invokes per clean UserPD exit.

### Mapped dense batches

Method 11 (two inputs, one output) accepts 1–224 U8 × S8 products in
one of three 2,064,384-byte session mappings. The host supplies offsets 0,
458752 and 688128 for A, B and the three result planes respectively.
Each argument covers only the active product count. The mapped graph API
requires a matching DSP module. Method 10 retains its six-product limit.

The mapped path records completed output boundaries within each RPC and
merges the results in order into a single exact accumulator. It drains
before crossing an operator or 4096-unit work slice. Only mapped sessions
can span up to 65536 units, with the same 128-frame and two-second expiry
checks. The original inline path retains its 512-unit session budget.

The owner packs the next bank while one worker submits the previous
bank to method 11 and another merges earlier replies in submission
order. The packer waits for a free bank before reusing any DMA or
metadata. A failed pack, invoke or merge drains outstanding work before
the graph can release its staged tensors. Both workers join before
power release and module teardown. Sparse and integer calls remain
synchronous. The system worker uses mapped batches for tiled image
convolutions, resident multi-row linear models and resident spatial
graphs where a multi-row projection spans at least 128 logical tiles.
Other graphs retain inline transport.

### Reuse across activation rows

In a mapped NEON work slice the packer can retain at most 64 packed
weight tiles indexed by output column block and K block. Only row bands
with more than 32 live rows participate. Every cached tile carries the
weight column sums even when the first activation band was nonnegative.
A later signed band needs these sums for its zero-point correction.
All DMA banks own copies. Failure to allocate the cache leaves direct
packing enabled, and the cache is released before the slice returns.

Activation packing now uses NEON for mapped bands above 32 rows even
when several weight digits share a narrow output tile. For those tiles
the right operand retains its scalar packed-column layout.

### Optional three-projection companion

With the v73 toolchain on PATH, build the original module and a separate
companion in a new output directory. Both keep the two-page ELF lease.

    sh dsp/build.sh "$out/libmuyu_vector.so" "$out/libmuyu_dense3.so"

Method 12 accepts 64 rows of 256 binary16 values and three output
widths of 256, 256 and 128. Both hidden results pass through ReLU.
Weights are signed integers in units of 1/32 with magnitude at most
three. All three biases must be zero. The host recognizes the actual
operations and coefficients. It never dispatches by model name.

Each request uses a single session mapping. Input, coefficients and reply
start at offsets 0, 49152 and 212992. Only 32896, 163840 and 16512 bytes
respectively are passed to the DSP. The gap prevents sharing SMQ pages.
The request and reply carry a version and sequence. A successful batch
retains its power vote until method 9, and never retains a VTCM or HMX
lock across RPCs. The kernel module API is unchanged.

All three projections and both intermediate activations run in a single
128 KiB VTCM allocation. A centered activation digit uses seven bits.
Unsigned digits use eight. Each 32-term signed product fits in two
bytes because 32 times 255 times 3 is 24480. The DSP restores the
centering correction, accumulates in Q29 and rounds to nearest even at
each layer boundary. The host independently verifies all three product
counts and each of the 8192 output halfwords. Nonfinite inputs, stale
or malformed replies, mismatches and RPC errors cannot publish a frame.
A later batch shutdown failure must still be checked by the owner.

The host suite drives the real listener codec, mapped argument packing,
the kernel SMQ packet builder and the module entry. It substitutes a
scalar tile for physical HMX, checks both signs at every half midpoint
and injects resource, mapping, shutdown and corrupted data failures.
The actual v73 two-plane conversion, continuous VTCM allocation and
latency require tablet validation. The original vector module and
default worker mode remain available for a control run.

### Ordered FP16 companion

Method 13 is a separate numerical contract for three FP16 row projections.
It rounds each multiply-add in ascending column order. It keeps the same
three buffers and the two-page lease, with a separate module URI and ABI
version. Build all three libraries with the existing v73 toolchain.

    sh dsp/build.sh "$out/libmuyu_vector.so" "$out/libmuyu_dense3.so" "$out/libmuyu_dense3_step.so"

Each nonnegative significand m is split into m mod 16 and floor(m/16).
Two HMX lanes multiply these by q and 16q. The sum is exactly mq, with
m at most 2047 and |q| at most 3. Both weights fit in signed bytes.
For each 64 by 32 output tile, the DSP restores the sign and power of
two per row, adds the preceding half value in Q29 and rounds once to the
nearest half, breaking ties to even. The zero bias is added after the
reduction. Opposite signed zeros therefore produce positive zero. Both
hidden layers use ReLU. Invalid inputs and intermediate overflow fail.

When a whole activation matrix consists of zero and the two signs of
one power of two in [2^-19, 2^11], every prefix is at most 768 units
in magnitude. The unit is at least the minimum half subnormal and the
largest absolute sum is at most 49152. Consequently no partial sum
can need rounding. In this case HMX reduces sixteen signed terms per
tile, using separate positive and negative activation lanes.

For the six retained samples the ordered version performs 3,200 or
5,120 matrix tile operations per prediction. Method 12 uses 192 to
528. Both issue one mapped computation RPC. The added operations are
a cost of matching the observed CPU arithmetic. There is no tablet
performance result yet.

The host verifier uses native ARM FP16 FMA where its FP environment
permits, with an independent scalar integer path otherwise. It checks
all 8,192 halfwords and derives all three tile counts from the input
and its own intermediate activations. A failure prevents publication.
The original layer-rounded API is unchanged.

### Compact ordered projections

Method 14 has the same arithmetic as method 13, with a separate ABI,
URI and ELF. Build the four companions together.

    sh dsp/build.sh "$out/libmuyu_vector.so" "$out/libmuyu_dense3.so" \
        "$out/libmuyu_dense3_step.so" "$out/libmuyu_dense3_compact.so"

For each set of sixteen consecutive input columns HMX multiplies a
64 by 32 digit matrix by a block diagonal matrix, producing m and 3m
for each activation significand m. The two digits of m are its low four
bits and its high seven bits. HVX selects the exact products for the
actual output channels. It doubles m for magnitude two, applies signs
and exponents, and performs the ordered binary16 rounding. Zero inputs
can be skipped because the final +0 bias canonicalizes zero signs.
Only identical products are reused. Each nonzero input still contributes
in increasing column order.

There are 16 HMX calls per layer and 48 per frame. This is a change
in the division of work between HMX and HVX. Tile counts alone do not
measure runtime. With the six retained samples, method 13 used 24,960
tiles in total and method 14 uses 288. Both require one mapped compute
RPC per frame and a separate host comparison of all 8,192 outputs.
The batch lifetime budget still charges the full ordered workload.

The logical weights stay unchanged. For weights q/32 where all q
are odd, the payload stores (q+3)/2 in two bits. Otherwise it stores
q+3 in four bits and rejects codes above six. The request carries
40,960 or 81,920 weight bytes. The reply starts at byte 131,072 in
both cases. The host independently checks each layer's tile count, the
ABI version, transaction and final result. A failure retires the batch.

The host suite checks the codec and injects incorrect tile data before
the ordered reduction. On Apple Silicon it also compares every finite
binary16 operand and accumulator for all seven coefficient codes against
ARM FP16 FMA. Overflow is checked separately. This covers 28,215,083,008
single steps. It cannot establish physical HVX or HMX behavior.
