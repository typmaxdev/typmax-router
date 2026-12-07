// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 The typmax-router authors
// The routing engine: a PNS world built from a Board snapshot per request, a
// ROUTER_IFACE that turns PNS's commit into a proposal, and the route/drag ops.
#pragma once

#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "board.hpp"
#include "json.hpp"

namespace tr {

enum class Mode { Walkaround, Shove, MarkObstacles };

struct Proposal {
    std::vector<std::string> remove; // ids of existing tracks/vias, sorted
    std::vector<Track> add_tracks;   // sorted (see engine.cpp: proposal_order)
    std::vector<Via> add_vias;
};

struct Anchor {
    bool is_pad = false;
    std::string pad_id;
    Pt point;
};

struct Waypoint {
    Pt point;
    bool via = false;
    int layer_after = -1; // layer to continue on after a via
};

struct RouteRequest {
    std::string net;
    int layer = 0;
    Anchor start;
    std::optional<Anchor> end;
    std::vector<Waypoint> waypoints;
    std::optional<int64_t> width;
    std::optional<int64_t> via_diameter, via_drill;
    Mode mode = Mode::Walkaround;
    bool via_allowed = false;
    bool remove_loops = true;
    // Cursor emulation: the placer is moved toward each target in steps of at
    // most this length, the way a mouse drag feeds KiCad's interactive router
    // (its walkaround commits progress into the tail as it goes). 0 = one jump.
    int64_t step = 0;
};

struct DragRequest {
    std::string item;
    std::optional<Pt> from; // grab point, default: segment midpoint / via centre
    Pt to;
    Mode mode = Mode::Shove;
};

// A pair's two route ends, one per member.
struct PairEnd {
    Anchor p, n;
};

struct PairRequest {
    std::string p, n; // the members' nets
    int layer = 0;
    PairEnd start;
    std::optional<PairEnd> end;
    std::vector<Waypoint> waypoints; // the pair's centreline points
    int64_t gap = 0;                 // edge to edge
    std::optional<int64_t> via_gap;  // twin vias' copper, edge to edge
    Mode mode = Mode::Walkaround;
    bool via_allowed = false;
};

enum class Aim { Length, PairLength, Skew };
enum class Corners { Square, Chamfer };

struct TuneRequest {
    Aim aim = Aim::Length;
    std::string net;  // Aim::Length
    std::string p, n; // the pair aims
    int64_t target = 0, tolerance = 0;
    std::string track; // the span: a track and two points on it
    Pt from, to;
    std::optional<int64_t> spacing;
    std::optional<int64_t> amp_min, amp_max;
    Corners corners = Corners::Chamfer;
    bool single_sided = false;
    Mode mode = Mode::Walkaround; // or Shove: other nets' tracks and vias pushed aside for the meanders
};

enum class TuneStatus { Tuned, TooShort, TooLong };
// Mode::Shove: whether the answer pushed other copper aside, pushed none
// (walkaround's meander reached the window, or nothing in the way could be
// pushed), or is walkaround's because the final push failed
enum class Shove { None, Pushed, Failed };

struct TuneResult {
    Proposal proposal;
    int64_t length = 0; // the tuned member's length as the engine counts it, track length only
    int64_t skew = 0;   // Aim::Skew: the tuned member's length less its partner's
    TuneStatus status = TuneStatus::TooShort;
    // Mode::Shove only: the ids of what kept a bump out or made it smaller and
    // could not be pushed aside (pads, locked tracks and vias, keepouts, fixed
    // copper, holes, the board edge's "outline"; a track or via shove could
    // not move far enough), sorted, each once
    std::vector<std::string> stopped_by;
    bool stopped_edge = false; // the board edge stopped a bump
    Shove shove = Shove::None;
};

// Wall time of the last PNS world build (SyncWorld), for `timing` responses.
extern double g_last_world_ms;

// All throw RequestError for a request the router refuses (with a code).
Proposal run_route(const Board& b, const RouteRequest& r);
Proposal run_drag(const Board& b, const DragRequest& r);
Proposal run_route_pair(const Board& b, const PairRequest& r); // pair.cpp
TuneResult run_tune(const Board& b, const TuneRequest& r);    // tune.cpp

// Apply a proposal to a board snapshot; returns the new snapshot.
std::shared_ptr<Board> apply_proposal(const Board& b, const Proposal& p);

tj::Value proposal_json(const Proposal& p, const Board& b);
Proposal parse_proposal(const tj::Value& v, const Board& b);

} // namespace tr
