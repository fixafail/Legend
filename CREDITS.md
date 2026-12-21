# Graphics compatibility credits

## DLSS exposure and small readbacks

The strict exposure key follows [sov87, PR #248](https://github.com/RicerBoy/DropItLikeItsHot/pull/248)
at a815f149bc2856a19c74073ac48ca8d6650de193. The default policy and readback
modes are based on [RicerBoy/DropItLikeItsHot](https://github.com/RicerBoy/DropItLikeItsHot/tree/3cce94856fcf598fb5650cbaab9a08458ea77ba6)
and its contributors (dlss.rs, rrfixes.rs, copyback/exposure.rs, GPL-3.0-or-later).
Legend uses its own submission callbacks and completion fences.

## Shallow-water target initialization

The issue was identified by larp-dan and described in
[DelusionFix 1.6.0](https://github.com/DelusionalWizard/DelusionFix/tree/1aa6a9f8e65bcebf7a19d6f239d749af8185c49a/larp-src)
and [RicerBoy/DropItLikeItsHot](https://github.com/RicerBoy/DropItLikeItsHot/tree/3cce94856fcf598fb5650cbaab9a08458ea77ba6)
(GPL-3.0-or-later). Legend resolves the actual ten readback slots and initializes the
corresponding GPU resources with copies from a single zero upload.

## Partial alias protection

The overlap bound follows hasmangreg and ivorycrayon (larpcity/larp #1816),
[skuza-oss/vodka #215](https://github.com/skuza-oss/vodka/issues/215)
and rison1337's [shoreline fix](https://github.com/skuza-oss/vodka/pull/443)
(ea14568, issues #295 and #322). Adapted from
[vodka 926b76c](https://github.com/skuza-oss/vodka/tree/926b76cb0a931daeb6f8bf04cd99907f4ff2f1cf)
and [RicerBoy/DropItLikeItsHot 3cce948](https://github.com/RicerBoy/DropItLikeItsHot/tree/3cce94856fcf598fb5650cbaab9a08458ea77ba6)
under GPL-3.0-or-later. Legend merges repeated physical ranges and measures
the aligned heap sizes against the original placement of the same members.

## Streamed levels and culling dependencies

[RicerBoy/DropItLikeItsHot 3cce948](https://github.com/RicerBoy/DropItLikeItsHot/tree/3cce94856fcf598fb5650cbaab9a08458ea77ba6)
credits the original DILIH filled-level and culling work (827990626 and
d9bfc1cf9) and NoneNameDev/SomeRandomGame 82d9a95 for copy ordering
(GPL-3.0-or-later). Legend verifies sparse reads in the upload, rotates
pending checks and reuses the existing descriptor and submission paths.

## Fused multiply-add split (`LARP_FMA_SPLIT`)

The finding that the tiled cascade shadow program `ab5455fc6abb804f` rebuilds its normal wrongly under DXIL `FMad` on NVIDIA, and the remedy of a multiply then an add
without fast-math flags, come from the bandaid larp fork (`dsvk/bandaid`, GPL-3.0-or-later) as ported to
[RicerBoy/DropItLikeItsHot 3cce948](https://github.com/RicerBoy/DropItLikeItsHot/tree/3cce94856fcf598fb5650cbaab9a08458ea77ba6)
(`crates/larp-shader/src/emit/levers.rs` `fma_split`, `Lower::fused`; GPL-3.0-or-later). Legend writes it again for its own
translator, offers the experiment only on NVIDIA hosts with explicit opt-in, and keeps `FMad` for the double-word normalisation FMA that needs one rounding.

## Wave-wide programs, scalar-load skips and ballot lanes (G07)

The two wave-wide rules (`CS_RTConstantCostShadowsTileClassificationNormalCones`, `CS_ResolveVolumetrics`) and the proven scalar-load skip
form (`LARP_EXEC_LOAD_SKIPS`: `ir::without_scalar_load_skips`, `ir::with_scalar_load_skips`, the `ends` and EXEC-slot conditions) follow
[RicerBoy/DropItLikeItsHot 3cce948](https://github.com/RicerBoy/DropItLikeItsHot/tree/3cce94856fcf598fb5650cbaab9a08458ea77ba6)
(`crates/larp-shader/src/emit/by_hash.rs`, `ir.rs`, `emit/mod.rs`; GPL-3.0-or-later), which carries larpcity/larp PR #2941 (BenjaminEmag,
local shadow classification) and PR #2978 (scalar-load skips). The ballot dword and lane-half fix in `emit/bitcode/pairs.rs` follows larpcity/larp
PR #5604. Legend adapts them to its own tables: the family default of `LARP_EXEC_LOAD_SKIPS` leaves programs that `by_hash` names to their rules, the
volumetric rule is off by default until its live check, and every part has tests of its own.

## Sun shadow alpha test (`LARP_SUN_LEAF_ALPHA`)

The idea of testing the alpha of cut-out surfaces in the ray-traced sun shadow traces, and of letting one-sided
see-through decals cast nothing from behind, comes from `zeldapkmn/larp-RT` (commits 60d5d4a16 and bb6e5732e,
`shaders/replace/sun_leaf_alpha.hlsli`; GPL-3.0-or-later) as carried by
[RicerBoy/DropItLikeItsHot 3cce948](https://github.com/RicerBoy/DropItLikeItsHot/tree/3cce94856fcf598fb5650cbaab9a08458ea77ba6)
(`docs/SWITCHES.md` `LARP_SUN_LEAF_ALPHA`, `crates/larp-gpu/src/shader_replace.rs`). Neither repository holds the
HLSL (it is built from local sources there), so Legend writes it again: `shaders/replace/sun_leaf_alpha.hlsli`
reads the record, vertex and UV data the way Legend's own light shadow body (`trace_shadow_rays.hlsli`) does, and
the twenty replacements are edited at their body sites by macros that leave the plain file unchanged. The variant
folder, its loading and its default are Legend's own.

## GI Ultra full-resolution reflections (`LARP_GI_ULTRA_REFLECT_FIX`, `LARP_RT_Q3_NAN_GUARD`)

The rewrite of the two temporal resolves' reflection cache and of the two spatial filters' stores and tiles (larpcity/larp issue #1474),
with the 16-entry layout, the three fill passes and the 4608 bytes of LDS, is by zeldapkmn
([zeldapkmn/larp-RT 60d5d4a16](https://github.com/zeldapkmn/larp-RT), GPL-3.0-or-later), taken from
[RicerBoy/DropItLikeItsHot 3cce948](https://github.com/RicerBoy/DropItLikeItsHot/tree/3cce94856fcf598fb5650cbaab9a08458ea77ba6)
(`emit/by_hash/gi_ultra_reflect.rs`, `lds_bytes.rs`, `tests/reflection_cache.rs`, `tests/reflection_filter.rs`; GPL-3.0-or-later).
Legend compared every rule's range with the title's code in the shader dump before taking it.
The Q3 guard follows sov87's Ultra RT 2.0 (PR #282, as shipped in DropItLikeItsHot 3cce948: finite Ultra row vectors, the full-resolution
switch, the Ultra-only indirect split, the aliased tile pointers cleared before `sr_destroy`); Legend re-reads every address and byte of the
1.0.2.1 image in Ghidra, checks them all before writing anything, and keeps the whole guard off if any check or hook fails.

## Local shadow atlas layout and lamp shadow fix (`LARP_SHADOW_ATLAS_LAYOUT`, `LARP_LAMP_SHADOW_FIX`)

The finding that the ray-traced local shadows' atlas byte (`min(class,3) << 6 | round(63 sqrt(v))`) is read by the
tiled lighting as `byte / 255`, so that a settled shadowed pixel is lit at 192/255, and the layout
`round(63 sqrt(v)) << 2 | min(class,3)` with the machine-code stretches of the two translated writers are
larpcity/larp PR #3096 (eipastel, GPL-3.0-or-later). The lamp form (the value itself instead of its root, one
`WaveActiveBallot` a reservation after larpcity/larp #3958, and the mean instead of the sum in the denoisers)
is zeldapkmn/larp-RT 60d5d4a16 (GPL-3.0-or-later). Both come through
[RicerBoy/DropItLikeItsHot 3cce948](https://github.com/RicerBoy/DropItLikeItsHot/tree/3cce94856fcf598fb5650cbaab9a08458ea77ba6)
(`crates/larp-shader/src/emit/by_hash/shadow_atlas.rs`, `tests/shadow_atlas.rs`, `tests/lamp_shadow_fix.rs`,
`crates/larp-gpu/src/shader_replace.rs`; GPL-3.0-or-later). Legend keeps the machine-code words of the layout form,
writes the lamp form's own (the root's slot is the shift's), builds the replacements' three forms from one
source by macros instead of fourteen files, falls back to a form all nine programs have, and checks the writers'
code and the forms through the compiler's preprocessor.

## Pipeline storage and catalog reads

The append-only packfile implementation and its recovery tests are adapted
from [larp-more-better v0.6.0](https://github.com/larp-more-better/larp-more-better/releases/tag/v0.6.0),
revision `58cf4da`, GPL-3.0-or-later, `crates/larp-pipeline/src/packfile.rs`.
The same project's `pipeline/blobs_pack.rs` and `pipeline/catalog.rs` informed
Legend's integration. Legend keeps its scoped blob identities, inner VICBLOB1
validation, warm manifest, legacy files, and catalog fingerprint checks.
The NVIDIA startup worker sizing and memory hysteresis use the same project's
pipeline/make.rs as a reference. Legend counts claimed work under its own
queue lock and keeps requested pipelines independent of the background cap.
drivercache.rs adapts the one-shot NVIDIA DXCache idea from that revision.
It checks page attributes and limits scans to the existing startup hold.
Root signature replay uses the VICROOT1 format from pipeline/roots.rs in
larp-more-better 58cf4da (GPL-3.0-or-later). Each D3D12 device has its own
live objects. Legend validates record bounds and batches new descriptions.
The offline precompile command and process-local shards are based on the
workflow in apps/larp/src/precompile.rs and pipeline/precompile.rs at the
same revision. NVIDIA function IDs match the public nvapi_interface.h.
The two-lane compile scheduling and in-play cap draw on pipeline/make.rs
in larp-more-better 58cf4da (GPL-3.0-or-later). Requested work bypasses the
background budget and render-phase barriers wake all steady workers.

## Host safety and submission handling

The upload, descriptor mirror and integrity reporting changes adapt
[fixafail/Razor 5bc2047](https://github.com/fixafail/Razor/commit/5bc2047353a2df80013212b936b541d2d444d01e)
and its skuza-oss/vodka staging fallback (GPL-3.0-or-later). Legend retries
the smaller allocation in the same submission and preserves queue type
when recovering a command list.

Descriptor retirement, placement accounting and RT structure safety adapt
[fixafail/Razor c102dfc](https://github.com/fixafail/Razor/commit/c102dfc97f956f9f1eecd16948f8cb7c1f27e91d)
and skuza-oss/vodka (GPL-3.0-or-later). Legend reserves heap capacity
before allocation and keeps the instance pool ordering on every dispatch.

Enhanced barrier grouping and descriptor uploads draw on
[fixafail/Razor e409b7c](https://github.com/fixafail/Razor/commit/e409b7c)
and [47dacdd](https://github.com/fixafail/Razor/commit/47dacdd),
including work from OceanDrive and skuza-oss/vodka (GPL-3.0-or-later).
Legend limits global combinations to one title call and shares a single
stripe-protected descriptor snapshot between comparison and decoding.

The device-local constant buffer pool adapts
[fixafail/Razor d61a4e9](https://github.com/fixafail/Razor/commit/d61a4e9)
(GPL-3.0-or-later). Returned slabs share a 32 MiB spare limit.

List tracking, view publication and table reuse adapt
[fixafail/Razor 15420c0](https://github.com/fixafail/Razor/commit/15420c0)
(GPL-3.0-or-later). Legend compares the resolved table contents, keeps
draw-only fast paths separate from writes and publishes each recent
texture read as one atomic key.

DirectStorage index batching adapts
[fixafail/Razor 6baa668](https://github.com/fixafail/Razor/commit/6baa668)
(GPL-3.0-or-later). Legend retains its original BCPack decoder and identity.

Read sharing and ordered mip transfers draw on
[fixafail/Razor 10112c7](https://github.com/fixafail/Razor/commit/10112c7)
and skuza-oss/vodka (GPL-3.0-or-later). Legend checks both frame markers
after querying the budget and preserves the exact copy source state.

Queue storage, spare upload limits and DirectStorage wakeups adapt
[fixafail/Razor 3ef9129](https://github.com/fixafail/Razor/commit/3ef9129)
(GPL-3.0-or-later). Fence and present scans still observe the queue lock.

Streaming page accounting, refusal backoff, sparse tile heaps, refill
coordination and memory reclamation adapt [fixafail/Razor 63abc93](https://github.com/fixafail/Razor/commit/63abc93)
and [20084a9](https://github.com/fixafail/Razor/commit/20084a9)
from larpcity/larp #1689 (borxR), #3746, #5691, #5692 and
skuza-oss/vodka #677 (otormund), GPL-3.0-or-later.
Legend retains near-detail protection and retries failed page releases.

Card copy synchronization, descriptor publication and timer fallbacks
adapt [fixafail/Razor 882a65e](https://github.com/fixafail/Razor/commit/882a65e)
with the relevant [4684b4b corrections](https://github.com/fixafail/Razor/commit/4684b4b)
and skuza-oss/vodka 24c529a, 7e11294, 4d323f0 (GPL-3.0-or-later).
Legend uses its checked enhanced allocation path for the constant buffers.

AVX2 XMA processing, voice masks and ordered texture preparation adapt
[fixafail/Razor ad8a2e4](https://github.com/fixafail/Razor/commit/ad8a2e4)
and skuza-oss/vodka 24c529a, 3ab56a9 (GPL-3.0-or-later). Legend routes
filled-level retries through the same FIFO and compares exceptional
floating-point cases bit for bit in the synthesis tests.

Window recovery, safe settings replacement, memory reporting, mip tracking
and wide dispatch bounds adapt [fixafail/Razor 9a53a31](https://github.com/fixafail/Razor/commit/9a53a31)
with [4684b4b](https://github.com/fixafail/Razor/commit/4684b4b),
skuza-oss/vodka v0.7.4–v0.7.5 and readmet3xt-lab/Beer-by-Foxhound b001b2f
(GPL-3.0-or-later). Legend keeps the conflicting mip transfers ordered
and suppresses tearing after fullscreen retry exhaustion.

Per-kind heap locks, descriptor slot sets and command-list recording adapt
[fixafail/Razor 3591259](https://github.com/fixafail/Razor/commit/3591259),
[4684b4b](https://github.com/fixafail/Razor/commit/4684b4b), skuza-oss/vodka
v0.7.4–v0.7.5 and larpcity/larp #888 and #6453 (GPL-3.0-or-later).
Legend uses typed D3D12 lifetime holds and scopes open-list access too.

Mapping indexes, write-watch page sets, diagnostic copy steps and replay
specialization adapt [fixafail/Razor c5d0e1b](https://github.com/fixafail/Razor/commit/c5d0e1b)
with [4684b4b](https://github.com/fixafail/Razor/commit/4684b4b), skuza-oss/vodka
v0.7.4–v0.7.5 and larpcity/larp #1260 (GPL-3.0-or-later). Legend retains
the replay counter in all builds and checks remaps against a scalar index.

Submission copy planning, ray-tracing holds, BVH scratch and draw
preparation adapt [fixafail/Razor a3d0d6e](https://github.com/fixafail/Razor/commit/a3d0d6e)
and skuza-oss/vodka v0.7.5 (GPL-3.0-or-later). Legend checks descriptor
epochs before retirement, keeps per-destination RT publication and
continues to use the remap-aware reader for packed BVH data.

The streaming pager, queue-local DirectStorage batches and sharded store
adapt [fixafail/Razor c4adfb5](https://github.com/fixafail/Razor/commit/c4adfb5)
with [4684b4b](https://github.com/fixafail/Razor/commit/4684b4b)
and skuza-oss/vodka v0.7.5 (ExzoTikStyle, larpcity/larp #6758, #2260,
#6659 and #3746, GPL-3.0-or-later). Legend retains the independent
serial writer check, the refusal epoch and retry on failed decommit.
That slots given back under a storage read must not be handed out again
while their small page lives on was reported by v8816 in skuza-oss/vodka
#4232 (GPL-3.0-or-later). Legend's fix and its tests are its own.

BC detiling, D3D12MA query caching and failure handling, scoped placement
reservations and subresource-specific frame-generation copies adapt
[fixafail/Razor a64bf95](https://github.com/fixafail/Razor/commit/a64bf95)
and [a63a53d](https://github.com/fixafail/Razor/commit/a63a53d),
skuza-oss/vodka #1310 and larpcity/larp #5479 (GPL-3.0-or-later).
Legend uses its existing mip wave planner, checks the C ABI for failed
budget queries and keeps its hardware-specific texture caps.

Per-queue stride and shift table replicas and their lifetime protection adapt
[fixafail/Razor f62581f](https://github.com/fixafail/Razor/commit/f62581f)
and [e5db685](https://github.com/fixafail/Razor/commit/e5db685)
(GPL-3.0-or-later). Legend retains its checked prelude submission, graphics
plane bridges and separate synchronization for all texture uploads.

Heap write partitioning, initialization on fault and shard draining adapt
[fixafail/Razor 4a2c21c](https://github.com/fixafail/Razor/commit/4a2c21c)
(GPL-3.0-or-later). Legend marks entire intersected component ranges by
their end points and sweeps them once to bound repeated wide queries.

Command recording, carried descriptors and heap span collection adapt
[fixafail/Razor](https://github.com/fixafail/Razor) 4ac3f04, cc91739, 1f4dd76
and f2751b2 (GPL-3.0-or-later). Legend retains serialized writes, separate
root lifetimes, exact counters and validation of constant-buffer aliases.

Submission, sparse geometry, buffer generations and streamed textures adapt
[fixafail/Razor](https://github.com/fixafail/Razor) f7792a1, d6a7e27, a061471,
87f3d38 and 5877a47 (GPL-3.0-or-later). Legend separates in-progress upload
reservations from queued bytes and requires successful invalidation before reuse.

Single-pass descriptor lookup and draw-state reuse adapt
[fixafail/Razor](https://github.com/fixafail/Razor) 2dda1f5 and cf8b8a9
(GPL-3.0-or-later). Legend uses protected snapshots for both table types
and validates generation, source words and destination before reuse.

RT input hardening draws on [Kosko4578/yotikz](https://github.com/Kosko4578/yotikz/commit/08eba51527f710ec0712b59b004f19a0b48464a5)
08eba515 (GPL-3.0-or-later). Legend keeps the native NVIDIA path, isolates
refit-capable geometry and supplies a finite identity for masked transforms.

RT decoder ordering and missing-structure handling were reviewed against
[Kosko4578/yotikz 0846d64c](https://github.com/Kosko4578/yotikz/commit/0846d64c7703d45e9a7bae8e58e8711e8e6908ed)
(GPL-3.0-or-later). Legend retains complete dispatches and binds a DXR null
acceleration structure for an unavailable query target off NVIDIA.

The native Windows AMD DRED default also draws on Kosko4578/yotikz
08eba515 (GPL-3.0-or-later). Legend scopes the automatic setting to the
runtime adapter attempt and keeps explicit user settings.

Shader cache integrity and in-memory fallback follow
[fixafail/Razor cc9017b](https://github.com/fixafail/Razor/commit/cc9017b)
and skuza-oss/vodka (Whiskey), GPL-3.0-or-later. Legend also coalesces
concurrent repairs and retains its separate PSO manifest and packfiles.

Paired single-wave LDS counters follow Logan and contributors,
larpcity/larp #132 (38d35b8a) and skuza-oss/vodka 0585b408,
GPL-3.0-or-later. Legend restricts selection to audited programs and
places explicit TGSM rendezvous outside lane-varying regions.

Explicit-level gather address and mip handling builds on
larpcity/larp #171 (Logan, b824b0d2, GPL-3.0-or-later).
Legend also supports Texture2DArray and tests all four taps.

[fixafail/Razor 6305ef3](https://github.com/fixafail/Razor/commit/6305ef31c762d2625432993be8a18a2b9e1d10c8)
(GPL-3.0-or-later) informed the finite median and fractional-part tests
and legacy square folding. Legend uses its own bounded sign and class
analysis and keeps the intermediate underflow bounds.

[fixafail/Razor 20d5248](https://github.com/fixafail/Razor/commit/20d5248)
and [skuza-oss/vodka](https://github.com/skuza-oss/vodka) (GPL-3.0-or-later)
informed the shorter half narrowing sequence. Legend bounds the input
before converting to an unsigned integer and folds literal inputs separately.

[fixafail/Razor a4b66f8](https://github.com/fixafail/Razor/commit/a4b66f8)
and Assaf112 in [skuza-oss/vodka #1711](https://github.com/skuza-oss/vodka/pull/1711)
(GPL-3.0-or-later) provided the offline DXIL validator lifetime guards,
bounded error extraction and mock tests. Legend also rejects an unwritten status.

[fixafail/Razor ee1fce8](https://github.com/fixafail/Razor/commit/ee1fce8)
and [skuza-oss/vodka](https://github.com/skuza-oss/vodka) (GPL-3.0-or-later)
identified invariant waterfall loops. Legend checks the packed keys,
the bound and the sole escaping value without changing descriptor flags.

## Native narrowing to half (`LARP_NATIVE_NARROW`)

Narrowing an f32 result to f16 with the host's own conversion, after a probe
on the device, follows larpcity/larp 0a7a86bd (PR #232, GPL-3.0-or-later).
Legend takes only the narrowing: arithmetic stays in f32, and its probe
compares all 2^32 inputs with the console's bits before the host's
conversion is used. Off by default (`crates/larp-shader/src/emit/narrow16.rs`).

## Direct constants (`LARP_SHADER_DIRECT`)

Reading a compute program's constant views at fixed offsets through root
constant buffers follows oplite/Larp-Lite (GPL-3.0-or-later,
`emit/direct.rs`, `emit/lower/directreads.rs`), which credits
larp-more-better (GPL-3.0). Legend writes it for its own translator: constant
views only, compute programs only, and a verify mode that compares both reads
on the card. Off by default (`crates/larp-shader/src/emit/direct.rs`,
`crates/larp-gpu/src/direct.rs`).

## Unpacking the title's zlib chunks (libdeflate)

[libdeflate](https://github.com/ebiggers/libdeflate) 1.27 unpacks the zlib chunks of the title's file reads
(`crates/larp-hle/src/modules/dstorage.rs`), through the [libdeflater](https://github.com/libdeflater/libdeflater)
bindings by Adam Kewley and contributors (Apache-2.0). libdeflate is under the MIT license:

> Copyright 2016 Eric Biggers
> Copyright 2024 Google LLC
>
> Permission is hereby granted, free of charge, to any person
> obtaining a copy of this software and associated documentation files
> (the "Software"), to deal in the Software without restriction,
> including without limitation the rights to use, copy, modify, merge,
> publish, distribute, sublicense, and/or sell copies of the Software,
> and to permit persons to whom the Software is furnished to do so,
> subject to the following conditions:
>
> The above copyright notice and this permission notice shall be
> included in all copies or substantial portions of the Software.
>
> THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND,
> EXPRESS OR IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF
> MERCHANTABILITY, FITNESS FOR A PARTICULAR PURPOSE AND
> NONINFRINGEMENT. IN NO EVENT SHALL THE AUTHORS OR COPYRIGHT HOLDERS
> BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER LIABILITY, WHETHER IN AN
> ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM, OUT OF OR IN
> CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
> SOFTWARE.

## Color looks in `luts`

DAEDAL Cinematic Looks 33-point .cube LUTs ([daedal.art](https://daedal.art/), CC0 1.0 Universal). The ten files are kept byte for byte;
reading them and laying them over the picture is Legend's own (`crates/larp-hle/src/cube.rs`, `crates/larp-gpu/src/lut.rs`).

## Further sources named in the code

Each is credited beside the code it contributed to.

- **Darner** (TrustNo1 and contributors): output profile, NVIDIA profile heap,
  HDR10, Streamline backend, descriptor stripes (710852a), write guard
  hold (de5c6f678), sampler order, worker stack under Wine (0a7cc751e), prompt
  fonts (tyr0nsur), map mouse (v2026.12.04.01), controller hold (with Zettrox / Z-ROX).
- **iceboerg00/larp-amd** (5d7f95f, 9fc9808): Windows AMD generations and
  descriptor heap handling.
- **ReVIctory** (staticman256, c8e29fa; 74ff043): null views, descriptor stripes.
- **Trexies/VIwork** (c62ce6f6, 5b18c7ed): measured image descriptors.
- **longroad** (630bdb4) and **VIctory-RTX** (7ef45ba4): native minimum, maximum and clamp.
- **DexNom/VIctory** (PR 62): AMD driver crash workaround, legacy frontend canvas.
- **readmet3xt-lab/Beer-by-Foxhound** (8605958, 7cfbd14): memory report, file replacement.
- **lobomfz/VIctory-xmem** (#273; 0a4aadf, 25b1a09) and **CuteBooty/victory-8gb**:
  controller haptics and triggers, movie skip (written by C-GDev, fork PR 613).
- **VGLALALA/vodka-rdna** (#80, ddxsuperman) and **VictoryX-dev/Revive** (#107):
  DirectStorage staging floor.

## Water reflections at full resolution, ray pre-pass waves and the camera's turn limit

The five rules for `CS_TemporalResolve2_Water` (`9a33a94e28209a2f`) and the dispatch of its full-size record
(`crates/larp-gpu/src/draw/water.rs`) come from [skuza-oss/vodka 0.7.3](https://github.com/skuza-oss/vodka) (8ae22b0): Nerr
(larp-nerr f73e22b) via aqu1nex (VODKA #533), the history and store rules by PoolBoyVI (VODKA #1285), and TibixDev
(larp-amd #720). Running `CS_RayPrePass_Opaque_SSR` (`7168dd781ca7efb9`) and `CS_RayPrePass_Alpha` (`d2b169b82f67ec5b`)
as whole console waves follows larpcity/larp #4059 (issue #2935). Taking away the title's limit on the camera's turn between
two frames follows larp-more-better and VODKA (larpcity/larp PR #3362). All were taken in the form 808squigg/Fidelity 1.4.2
(4d6b8d4) has them; all are GPL-3.0-or-later. Legend read the jump and the title's limit in Ghidra from the 1.0.2.1 image, and
does not run `CS_RayPrePass_Opaque` (`fd8393c7f4e0e3da`) as whole console waves: its translation keeps every branch the other two
leave out. (Its sample cycle does change, with that of `7168dd781ca7efb9`: see the raw reflections below.)

## DLSS Ray Reconstruction (`LARP_RR`)

`crates/larp-gpu/src/rr.rs` and `rr/`, the feature's making and evaluation in `dlss.rs`, the camera for it in `dlssfg.rs` and
the hooks in `draw.rs`, `list.rs`, `rt.rs`, `pipeline/host.rs` and `apps/larp/src/hooks.rs` are taken from 808squigg/Fidelity 1.4.2
(4d6b8d4), GPL-3.0-or-later. What it builds on, as its code says: Foxhound's beer 0.13.0 (readmet3xt-lab/Beer-by-Foxhound) for
the water and glass layers, the reflected objects' motion, the skin guide and the title's mask as the current-frame bias; the
G-buffer's layout as larpcity/larp PR #5866, Rick's `dlssrr.rs` and Frontier's guide decode (as sov87's patch shows it) read it;
sov87's larp-rt-ultra for the table of the ray-tracing tiers. All are GPL-3.0-or-later. The specular albedo is NVIDIA's reference
formula from the DLSS-RR programming guide; Legend ships no NVIDIA library.
Legend's own: the mask is moved outside the list's state, the pause test applies to Ray Reconstruction alone, the feature is part of
Legend's NGX shutdown and evaluation count, its textures are released when it upscales no more, and the addresses it reads
(tier, shifts, resolve byte, frame counter) were read again in Ghidra from the 1.0.2.1 image. Fidelity's rewritten sun shadow
programs for Ray Reconstruction are not taken.

The raw reflections, the rules of thirteen programs in `crates/larp-shader/src/emit/by_hash/code.rs` and `gi_ultra_reflect.rs`
("Raw reflections") with their tests `reflection_raw.rs`, `reflection_raw_rays.rs` and `reflection_hit_sign.rs`, are
808squigg/Fidelity 1.4.2's (4d6b8d4) as well, GPL-3.0-or-later; what the cull, the material mask and the pre-passes do there
follows Foxhound's beer 0.13.0. So are the two changes to the title behind `LARP_RR_FULL_GRID` (the three lower GI tiers'
reflection shifts and the opaque reflections' screen-space pick). Legend compared every rule's range and registers with the
title's code in `shaders.rpf` and read both title sites and the reset that uses them in Ghidra; the full grid is placed by Legend's
own Q3 guard, only where Ray Reconstruction is available at the start, and all of it or nothing. Legend also keeps the title's
opaque resolve (`4031c6c05fa7ec48`) and the blur after it (`dce085c07b9414b6`) at what the title does, where Fidelity runs them raw:
raw, bright reflections came out 1.5 to 3 times as bright as the title's.

- **larp-more-better/larp-more-better** (b72e757, #100, GPL-3.0-or-later) provided the separate presentation
  mutex, adapted for Streamline proxy swap chains only. Legend retains the
  original graphics queue gate for the native FG pacer.
