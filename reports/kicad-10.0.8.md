# KiCad 10.0.8: patch release, prepared on `update/kicad-10.0.8`

The release watch prepared this tag on 2026-10-30 against an older main. It was redone on main at `bc2b297` (service 0.5.0) by hand, as MAINTAINING.md, "Updating to a new KiCad release", says: `tools/update_kicad.sh 10.0.8` on macOS arm64 (Apple clang, Release), fixtures checked by KiCad 10.0.8's own kicad-cli. Below is `tools/watch_report.py`'s report of that run, with the golden lines classified by hand.

## Update

`update_kicad.sh` exit **0**: done, gates green.

```
tag 10.0.8 = commit e432beac2668303194ba2040274f9e5efe773fc0 (2026-10-29)
patch 1 applies: 0001-shove-search-arc-obstacles.patch
patch 2 applies: 0002-archull-margin-covers-polyline-error.patch
patch 3 applies: 0003-obstacle-order-by-item-serial.patch
patch 4 applies: 0004-virtual-vias-in-a-stable-order.patch
patch 5 applies: 0005-dp-continuation-gateways.patch
patch 6 applies: 0006-dp-meander-placer-state-protected.patch
vendor/kicad: 10.0.7 (69cafb907ebc) -> 10.0.8 (e432beac2668): 8 changed, 0 added, 0 removed
vendor/kicad is now 10.0.8 (e432beac2668303194ba2040274f9e5efe773fc0); review with: git status vendor/ && git diff --stat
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

Two counts, two questions. `update_kicad.sh` compares the raw text: 32 of 41 lines differ. `tools/golden_diff.py` sets the engine identity aside and compares the answers: 41 identical, 0 better, 0 worse, 0 changed. The 32 are the lines that carry an `engine` object, and each differs in `engine.pns` alone (`KiCad 10.0.7 pcbnew/router @ 69cafb907ebc` → `KiCad 10.0.8 pcbnew/router @ e432beac2668`); with that string normalised the two files are byte-identical: every proposal, track id, coordinate, width, via, error code and revision is the same.

**Classification: 41 of 41 equivalent; none better, worse or changed in geometry.**

| lines | answers | class | difference from 0.5.0 (after the bump to 0.5.1) |
|---|---|---|---|
| 31 | every route, route_pair, drag and tune answer | equivalent | `engine.version`, `engine.pns` |
| 1 | line 19, `ping` | equivalent | the same, and `ping`'s top-level `version` (so `golden_diff.py` calls it `changed`: it sets aside only `engine`) |
| 9 | 7 errors and 2 `apply` answers, which carry no `engine` | identical | none |

The lines were re-recorded after `SERVICE_VERSION` moved to 0.5.1 (`tests/run_tests.py --update-golden`); `golden_diff.py` against 0.5.0's lines then reads 40 identical, 1 changed (line 19, as above).

The linux/amd64 docker gate (MAINTAINING.md step 4) was not run on this Mac (no docker); the pull request's `image` CI job builds `docker/Dockerfile` with `GOLDEN=1`, which runs the determinism suite against these committed lines on linux/amd64, and its macOS and Ubuntu clang jobs compare the same file.

## Upstream 10.0.7 → 10.0.8 in the vendored files

- `libs/kimath/include/geometry/shape_index.h`: `shapeFunctor`, `boundingBox` and `collide` return early (`wxCHECK`) on a null item or shape where they dereferenced it. With the shim's `wxCHECK` the early return is real, so such an item would collide with nothing; none reaches the index from the service's world (SOURCE.md, "Known, unreachable").
- `libs/kimath/include/math/vector2d.h`: `EuclideanNorm` gains an `else` before each second return; the same code.
- `pcbnew/router/pns_router.h`: `ROUTER_IFACE::RemoveBoardConnected`, a virtual with an empty default; `pns_topology.{h,cpp}`: `TOPOLOGY` takes an optional interface and calls it in `NearestUnconnectedItem`; `pns_router.cpp`, `pns_line_placer.cpp`, `pns_diff_pair_placer.cpp`: pass the interface (`updateLeadingRatLine`, which both placers run on every move, and `GetNearestRatnestAnchor`). KiCad's own board interface (not vendored) uses it to drop zone-joined items; `src/world.hpp`'s `IFACE` keeps the default because the protocol models no zones; the search's only output is a ratline for `DisplayRatline`, a no-op here, and `src/tune.cpp`'s `TOPOLOGY` users (pair assembly) never reach it.
- Outside the closure, 10.0.8 also changed `pcbnew/zone.h` (a private helper; the stand-in `shim/include/zone.h` names none of it) and `pns_kicad_iface.{h,cpp}` (the override above), and some board-model and settings sources (`board.cpp`, `pad.cpp`, `pcb_track.cpp`, `zone.cpp`, `common_settings.h`) that no stand-in replaces. No header a stand-in replaces changed but `zone.h`.
- The meander placers (`pns_meander_placer*.cpp`, `pns_dp_meander_placer.cpp`) are unchanged, so `src/tune.cpp`'s `SHOVING` still repeats their `CheckFit`.
- Every patch applies with `patch --fuzz=0` and no offset.

## Fixture boards (before = the base, after = this release; same machine, same run)

The routed boards (`*-routed.kicad_pcb`) are byte-identical before and after; latency differs within noise. kicad-cli lists a different but equally sized set of unconnected pairs for the video board between two runs on the same, byte-identical stripped board, so that list is kicad-cli's, not a change of ours.

| board | | routed | new copper violations | latency median / p90 (ms) | load_board (ms) |
|---|---|---|---|---|---|
| pic_programmer | before | 23/23 | 0 | 0.72 / 5.78 | 3.0 |
| pic_programmer | after | 23/23 | 0 | 0.72 / 5.93 | 2.5 |
| video | before | 25/45 | 0 | 24.86 / 29.62 | 24.1 |
| video | after | 25/45 | 0 | 24.27 / 31.75 | 23.5 |

