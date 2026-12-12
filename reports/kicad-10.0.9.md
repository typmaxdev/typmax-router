# KiCad 10.0.9: patch release, prepared on `update/kicad-10.0.9`

tools/kicad_watch.sh created `update/kicad-10.0.9` and ran `tools/update_kicad.sh 10.0.9` there. Nothing was merged. Review the branch, then follow MAINTAINING.md, "Updating to a new KiCad release".

## Update

`update_kicad.sh` exit **0**: done, gates green.

```
tag 10.0.9 = commit dbb37d93a26b6d60541c95be4c5ef2bf992c1ab3 (2026-12-11)
patch 1 applies: 0001-shove-search-arc-obstacles.patch
patch 2 applies: 0002-archull-margin-covers-polyline-error.patch
patch 3 applies: 0003-obstacle-order-by-item-serial.patch
patch 4 applies: 0004-virtual-vias-in-a-stable-order.patch
patch 5 applies: 0005-dp-continuation-gateways.patch
patch 6 applies: 0006-dp-meander-placer-state-protected.patch
vendor/kicad: 10.0.8 (e432beac2668) -> 10.0.9 (dbb37d93a26b): 4 changed, 0 added, 0 removed
vendor/kicad is now 10.0.9 (dbb37d93a26b6d60541c95be4c5ef2bf992c1ab3); review with: git status vendor/ && git diff --stat
gate synthetic: PASS
gate determinism: PASS
gate fixtures: PASS
golden lines: 32 of 41 differ (build/kicad-update/golden.diff): classify them, then re-record (MAINTAINING.md)
```

## Gates

| gate | result |
|---|---|
| synthetic | PASS |
| determinism | PASS |
| fixtures | PASS |
| golden | DIFF |

`golden` is SAME, DIFF (expected after a release; classify below) or FAIL.

## Golden lines

41 lines: 41 identical, 0 better, 0 worse, 0 changed.

| # | request | class | before | after |
|---|---|---|---|---|

Classify every non-identical line (better / equivalent / worse) by reading its geometry, then re-record and bump `SERVICE_VERSION` (MAINTAINING.md).

## Fixture boards (before = the base, after = this release; same machine, same run)

| board | | routed | new copper violations | latency median / p90 (ms) | load_board (ms) |
|---|---|---|---|---|---|
| pic_programmer | before | 23/23 | 0 | 1.72 / 13.31 | 4.0 |
| pic_programmer | after | 23/23 | 0 | 1.73 / 13.56 | 4.0 |
| video | before | 25/45 | 0 | 88.36 / 101.8 | 62.6 |
| video | after | 25/45 | 0 | 88.64 / 101.28 | 62.6 |

