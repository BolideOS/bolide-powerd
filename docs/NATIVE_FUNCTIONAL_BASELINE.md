# Native functional battery baseline

Recorded on 2026-12-05 for Beluga, serial `231aef53`.

The user accepted this candidate as the starting point for battery work:
undocking left the screen off, all requested physical wakes worked, and
physical off stayed off every time. This is a **functional wake/off baseline**,
not a complete UI, optical-latency, or battery qualification.

Known limitations: wake remains subjectively slow but passable, and the user
reported worse Glances scrolling. Investigate those later from this checkpoint;
do not change the accepted wake/off path speculatively during battery work.
The earlier 770 ms optical wake target remains a final qualification target.
Internal renderer timing is not evidence that the visible watch face meets it.

## Reproducible checkpoint

- Base Git revision: `6f8e9b481020c106746da9a93a60f5878ef35360`, with the
  integrated working source captured separately; HEAD alone is not this build.
- Executable SHA256, identical in the canonical image, package, installed file
  and running process:
  `de3985271e60f2daf0a312dadf5c22282b7190221002cae4bece0b6ea1b93f82`.
- Source-only snapshot: `../../.scratch/native-functional-baseline-powerd-source.tar`.
  SHA256: `d827f471d9cd29a97122c5f159bc836031bff4899493f890b02b210581097319`.
  It was compared against the live source before this note was added.
- Paired multi-repository source fence:
  `../../.scratch/native-functional-baseline-source-fence.tsv`.
  SHA256: `ef86ffe7f7eb73990ddbfb0178d7dc1cd3018ba842a2f64a3691082b4a4cb345`.
  It describes the qualified build before this documentation-only update.

Keep the source snapshot as provenance, not as another implementation or a
binary rollback. Make subsequent changes in the canonical source tree.

The fix combines bounded native input/display suspend holds with
`display=preserve` for compatibility recovery after a native-handled wake.
Legacy or unavailable-renderer recovery retains display-on. Optional tracing
retains four prior wakes so reconnect cannot erase physical timing.

## Qualification boundary

The user test preserved boot and powerd/user invocations. Suspend success
advanced from 1 to 3 with zero failures. Four retained physical-input renderer
records reported first frames in 364-413 ms; these exclude any delay before
the input timestamp and do not measure the first visible watch face.

After reconnect, Week was off/applied and fault-free, with no display leases,
no lifecycle demand or held wake locks, and `autosleep=mem`. Dedicated steps
remained enabled and ten-minute HR remained armed. Current-boot step continuity,
worn HR, detached residency and battery drain still need qualification.

Remove optional native frame tracing through coordinated owner recovery before
an endurance boundary. Keep real data and original battery-history order.
Neither this source checkpoint nor a connected measurement proves battery
savings or seven-day endurance.
