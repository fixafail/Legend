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
