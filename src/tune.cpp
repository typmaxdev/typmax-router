// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 The typmax-router authors
// tune: KiCad's meander placers over the PNS host (world.hpp): the single-track
// tuner (MEANDER_PLACER), the pair-length tuner (DP_MEANDER_PLACER) and the
// pair-skew tuner (MEANDER_SKEW_PLACER). A span of one track is meandered toward
// a target; the answer is a proposal and the length as the engine counts it.
// With `mode: shove` (service 0.5.0) each placer is wrapped (SHOVING below) so
// that a bump meeting other nets' tracks or vias pushes them aside with PNS's
// own SHOVE, and the shoved copper is committed with the meander.
#include "engine.hpp"

#include <algorithm>
#include <map>
#include <set>
#include <stdexcept>
#include <tuple>
#include <type_traits>
#include <vector>

#include <pns_diff_pair.h>
#include <pns_dp_meander_placer.h>
#include <pns_meander.h>
#include <pns_meander_placer.h>
#include <pns_meander_placer_base.h>
#include <pns_meander_skew_placer.h>
#include <pns_shove.h>
#include <pns_topology.h>

#include "world.hpp"

namespace tr {

using namespace host;

namespace {

struct StopGuard {
    PNS::ROUTER& r;
    ~StopGuard()
    {
        if (r.RoutingInProgress())
            r.StopRouting();
    }
};

PNS::NET_HANDLE known_net(Session& s, const std::string& name)
{
    PNS::NET_HANDLE h = name.empty() ? nullptr : s.iface.net(name);
    if (!h)
        throw RequestError("unknown_net", "net \"" + name + "\" is on no item of the loaded board");
    return h;
}

// The track to tune, checked against the request's net or pair.
const Track& tuned_track(Session& s, const Board& b, const TuneRequest& rq)
{
    const Track* t = b.find_track(rq.track);
    if (!t)
        throw RequestError("unknown_item", "no track \"" + rq.track + "\"");
    if (t->locked)
        throw RequestError("locked", "track \"" + rq.track + "\" is locked");
    if (rq.aim == Aim::Length) {
        known_net(s, rq.net);
        if (t->net != rq.net)
            throw RequestError("net_mismatch", "track \"" + rq.track + "\" is on net \"" + t->net + "\", not \""
                                                       + rq.net + "\"");
        return *t;
    }
    PNS::NET_HANDLE p = known_net(s, rq.p), n = known_net(s, rq.n);
    if (t->net != rq.p && t->net != rq.n)
        throw RequestError("pair_mismatch", "track \"" + rq.track + "\" is on net \"" + t->net
                                                    + "\", a member of neither \"" + rq.p + "\" nor \"" + rq.n + "\"");
    s.iface.resolver().set_pair(p, n);
    return *t;
}

void check_on_track(PNS::ITEM* it, int layer, const Pt& p, const char* which, const std::string& id)
{
    const SHAPE* sh = it->Shape(layer);
    if (!sh || !sh->Collide(vi(p), 0))
        throw RequestError("invalid_params", std::string(which) + " is not on track \"" + id + "\"");
}

// The corner radius percentage for `square`: the sharpest corner the engine
// draws. MEANDER_SHAPE::Fit refuses a corner under half the track width (KiCad
// issue #8629), and the radius is spacing x percent / 200, rounded down.
int square_percent(int64_t width, int64_t spacing)
{
    const int64_t p = (100 * width + spacing - 1) / spacing + 1;
    return static_cast<int>(std::min<int64_t>(p, 100));
}

PNS::MEANDER_SETTINGS meander_settings(const TuneRequest& rq, int64_t width)
{
    PNS::MEANDER_SETTINGS ms; // the engine's defaults, then the request's
    if (rq.spacing)
        ms.m_spacing = static_cast<int>(*rq.spacing);
    if (rq.amp_min) {
        ms.m_minAmplitude = static_cast<int>(*rq.amp_min);
        ms.m_maxAmplitude = static_cast<int>(*rq.amp_max);
    }
    // chamfer: KiCad's default radius (80 % of half the spacing); square: the sharpest
    ms.m_cornerStyle = PNS::MEANDER_STYLE_CHAMFER;
    ms.m_cornerRadiusPercentage = rq.corners == Corners::Square ? square_percent(width, ms.m_spacing) : 80;
    ms.m_singleSided = rq.single_sided;
    if (rq.aim == Aim::Skew) {
        ms.m_targetSkew.SetMin(static_cast<int>(rq.target - rq.tolerance));
        ms.m_targetSkew.SetOpt(static_cast<int>(rq.target));
        ms.m_targetSkew.SetMax(static_cast<int>(rq.target + rq.tolerance));
    }
    else {
        ms.m_targetLength.SetMin(rq.target - rq.tolerance);
        ms.m_targetLength.SetOpt(rq.target);
        ms.m_targetLength.SetMax(rq.target + rq.tolerance);
    }
    return ms;
}

PNS::ROUTER_MODE tune_mode(Aim a)
{
    switch (a) {
    case Aim::Length: return PNS::PNS_MODE_TUNE_SINGLE;
    case Aim::PairLength: return PNS::PNS_MODE_TUNE_DIFF_PAIR;
    case Aim::Skew: return PNS::PNS_MODE_TUNE_DIFF_PAIR_SKEW;
    }
    return PNS::PNS_MODE_TUNE_SINGLE;
}

// The pair as the pair tuners assemble it (TOPOLOGY::AssembleDiffPair, as
// DP_MEANDER_PLACER::Start and MEANDER_SKEW_PLACER::Start do): a partner
// track of the other member alongside, at one width, on the same layer.
PNS::DIFF_PAIR coupled_pair(Session& s, PNS::ITEM* it, const std::string& id)
{
    PNS::TOPOLOGY topo(s.router.GetWorld());
    PNS::DIFF_PAIR dp;
    if (!topo.AssembleDiffPair(it, dp) || !dp.PLine().SegmentCount() || !dp.NLine().SegmentCount())
        throw RequestError("pair_not_coupled", "the engine finds no partner track coupled with \"" + id
                                                       + "\" (the other member, parallel, at the same width and layer)");
    return dp;
}

// The partner's length for a skew answer: the path the skew placer measures
// it by, assembled the same way.
long long partner_length(Session& s, PNS::ITEM* it, PNS::DIFF_PAIR& dp)
{
    PNS::TOPOLOGY topo(s.router.GetWorld());
    PNS::LINE& other = it->Net() == dp.NetP() ? dp.NLine() : dp.PLine();
    PNS::ITEM_SET path = topo.AssembleTuningPath(&s.iface, other.GetLink(0));
    return s.iface.CalculateRoutedPathLength(path, nullptr, nullptr, nullptr);
}

TuneStatus status_of(PNS::MEANDER_PLACER_BASE::TUNING_STATUS st)
{
    switch (st) {
    case PNS::MEANDER_PLACER_BASE::TUNED: return TuneStatus::Tuned;
    case PNS::MEANDER_PLACER_BASE::TOO_LONG: return TuneStatus::TooLong;
    default: return TuneStatus::TooShort;
    }
}

using TrackKey = std::tuple<std::string, int, int64_t, int64_t, int64_t, int64_t, int64_t, bool, int64_t, int64_t>;

TrackKey key_of(const Track& t)
{
    // a track's geometry without its direction
    Pt a = t.start, z = t.end;
    if (std::make_pair(z.x, z.y) < std::make_pair(a.x, a.y))
        std::swap(a, z);
    return {t.net, t.layer, a.x, a.y, z.x, z.y, t.width, t.has_mid, t.mid.x, t.mid.y};
}

// The engine rewrites the whole line it tunes; a part it gave back unchanged
// is neither removed nor added.
Proposal without_unchanged(const Proposal& p, const Board& b)
{
    std::map<TrackKey, int> removed;
    for (const auto& id : p.remove)
        if (const Track* t = b.find_track(id))
            removed[key_of(*t)]++;
    std::map<TrackKey, int> same;
    Proposal out;
    for (const auto& t : p.add_tracks) {
        auto it = removed.find(key_of(t));
        if (it != removed.end() && it->second > 0) {
            it->second--;
            same[key_of(t)]++;
            continue;
        }
        out.add_tracks.push_back(t);
    }
    for (const auto& id : p.remove) {
        const Track* t = b.find_track(id);
        if (t) {
            auto it = same.find(key_of(*t));
            if (it != same.end() && it->second > 0) {
                it->second--;
                continue;
            }
        }
        out.remove.push_back(id);
    }
    out.add_vias = p.add_vias;
    return out;
}

// Only the named track is checked before the engine runs; the engine may still hand back
// other copper it rewrote: a pair tune meanders the partner's line, and a line's other
// tracks may come back merged (review PR #11 r1 m-3). A locked item is never changed.
void refuse_locked(const Board& b, const Proposal& p)
{
    for (const auto& id : p.remove) {
        const Track* t = b.find_track(id);
        const Via* v = t ? nullptr : b.find_via(id);
        if ((t && t->locked) || (v && v->locked))
            throw RequestError("locked", "the tune would change \"" + id + "\", which is locked (the partner's line, or "
                                         "another track of the tuned line)");
    }
}

// ---- shove while tuning (service 0.5.0) ----------------------------------------

// What a shoving placer found in the way: the board items that kept a bump out
// or made it smaller and that it could not push aside, by parent.
struct Stops {
    std::set<const BOARD_ITEM*> items;
};

// A track or via of another net that is not locked: what SHOVE may move. Every
// other obstacle (a pad, a keepout, fixed copper, the board edge, a hole, a
// locked track or via) stops a bump.
bool shoveable(const PNS::ITEM* it)
{
    return it->OfKind(PNS::ITEM::SEGMENT_T | PNS::ITEM::ARC_T | PNS::ITEM::VIA_T) && !it->IsLocked();
}

// Every item of `node` the lines collide with (other nets only, as the placers judge).
std::vector<const PNS::ITEM*> colliding(PNS::NODE* node, const std::vector<PNS::LINE>& lines)
{
    std::vector<const PNS::ITEM*> out;
    for (const PNS::LINE& l : lines) {
        const SHAPE_LINE_CHAIN& c = l.CLine();
        for (int i = 0; i < c.SegmentCount(); i++) {
            const PNS::SEGMENT seg(l, c.CSegment(i));
            PNS::NODE::OBSTACLES obs;
            node->QueryColliding(&seg, obs);
            for (const PNS::OBSTACLE& o : obs)
                out.push_back(o.m_item);
        }
    }
    return out;
}

// The lines in `node` once SHOVE has pushed other copper aside for them, or null
// when it cannot (an obstacle it may not move, a push that runs into one, or its
// iteration limit). The heads themselves are never changed: a shove that would
// reshape the meander is no shove of other copper.
PNS::NODE* shove_for(PNS::NODE* node, PNS::ROUTER* router, const std::vector<PNS::LINE>& lines)
{
    PNS::SHOVE sh(node, router);
    for (const PNS::LINE& l : lines)
        sh.AddHeads(l, PNS::SHOVE::SHP_SHOVE);
    if (sh.Run() != PNS::SHOVE::SH_OK || sh.HeadsModified())
        return nullptr;
    PNS::NODE* out = sh.CurrentNode();
    for (const PNS::LINE& l : lines)
        if (out->CheckColliding(&l))
            return nullptr;
    return out;
}

// A meander placer that shoves. Planning: a bump that meets only tracks and vias
// of other nets that are not locked is kept when SHOVE can push them aside, in a
// node that carries every push made for the bumps kept so far (and the bumps
// themselves, so a later push keeps off them); a bump that meets anything else
// is refused, as the walkaround placer refuses it, and what it met is kept in
// `stops`. Committing: the final line (both members' lines for a pair) is shoved
// once, afresh, into the placer's own node, so other copper moves only as far as
// the final meander needs; that shove failing leaves `shove_failed` set and
// commits nothing.
template <class BASE>
class SHOVING : public BASE {
public:
    explicit SHOVING(PNS::ROUTER* r) : BASE(r) {}

    Stops stops;
    bool shove_failed = false;

    bool Move(const VECTOR2I& aP, PNS::ITEM* aEndItem) override
    {
        m_running = nullptr;
        return BASE::Move(aP, aEndItem);
    }

    bool CheckFit(PNS::MEANDER_SHAPE* aShape) override
    {
        PNS::NODE* node = m_running ? m_running : this->m_currentNode;
        std::vector<PNS::LINE> lines = bump_lines(aShape);
        std::vector<const PNS::ITEM*> hit = colliding(node, lines);
        if (!self_clear(aShape))
            return false;
        if (hit.empty())
            return true;
        bool movable = true;
        for (const PNS::ITEM* it : hit)
            if (!shoveable(it)) {
                movable = false;
                if (it->Parent())
                    stops.items.insert(it->Parent());
            }
        if (!movable)
            return false;
        PNS::NODE* next = shove_for(node, this->Router(), lines);
        if (!next) {
            for (const PNS::ITEM* it : hit)
                if (it->Parent())
                    stops.items.insert(it->Parent());
            return false;
        }
        for (PNS::LINE& l : lines)
            next->Add(l);
        m_running = next;
        return true;
    }

    bool FixRoute(const VECTOR2I& aP, PNS::ITEM* aEndItem, bool aForceFinish) override
    {
        if (!this->m_currentNode)
            return false;
        std::vector<PNS::LINE> lines = final_lines();
        if (colliding(this->m_currentNode, lines).empty())
            return BASE::FixRoute(aP, aEndItem, aForceFinish);
        PNS::NODE* shoved = shove_for(this->m_currentNode, this->Router(), lines);
        if (!shoved) {
            shove_failed = true;
            return false;
        }
        for (PNS::LINE& l : lines)
            shoved->Add(l);
        this->m_currentNode = shoved;
        this->CommitPlacement();
        return true;
    }

private:
    static constexpr bool PAIR = std::is_base_of_v<PNS::DP_MEANDER_PLACER, BASE>;

    PNS::NODE* m_running = nullptr; // the planning node: m_currentNode's branch with the pushes so far

    std::vector<PNS::LINE> bump_lines(PNS::MEANDER_SHAPE* aShape)
    {
        if constexpr (PAIR)
            return {PNS::LINE(this->m_originPair.PLine(), aShape->CLine(0)),
                    PNS::LINE(this->m_originPair.NLine(), aShape->CLine(1))};
        else
            return {PNS::LINE(this->m_originLine, aShape->CLine(0))};
    }

    std::vector<PNS::LINE> final_lines()
    {
        if constexpr (PAIR)
            return {PNS::LINE(this->m_originPair.PLine(), this->m_finalShapeP),
                    PNS::LINE(this->m_originPair.NLine(), this->m_finalShapeN)};
        else
            return {PNS::LINE(this->m_originLine, this->m_finalShape)};
    }

    // the placers' own check of a bump against the meander so far (their CheckFit's second half)
    bool self_clear(PNS::MEANDER_SHAPE* aShape)
    {
        const int w = aShape->Width();
        if constexpr (PAIR)
            return this->m_result.CheckSelfIntersections(aShape, w + w * 3);
        else
            return this->m_result.CheckSelfIntersections(aShape, w + this->m_settings.m_spacing);
    }
};

// The placer's answer once it has started on the span.
TuneResult tune_span(Session& s, const Board& b, const TuneRequest& rq, const Track& t, long long partner)
{
    auto* placer = dynamic_cast<PNS::MEANDER_PLACER_BASE*>(s.router.Placer());
    if (!placer)
        throw std::runtime_error("the router started no meander placer");
    placer->UpdateSettings(meander_settings(rq, t.width));
    if (!s.router.Move(vi(rq.to), nullptr)) {
        if (rq.aim == Aim::Length)
            throw refusal(s.router, "tune_refused", "PNS could not tune this span");
        throw RequestError("pair_not_coupled", "the span holds no section the engine sees as coupled");
    }
    TuneResult r;
    r.status = status_of(placer->TuningStatus());
    const long long result = placer->TuningLengthResult();
    r.length = rq.aim == Aim::Skew ? partner + result : result;
    r.skew = rq.aim == Aim::Skew ? result : 0;
    if (r.status != TuneStatus::TooLong) { // too long: the engine adds no meander
        s.router.FixRoute(vi(rq.to), nullptr, false, false);
        s.router.CommitRouting();
        r.proposal = without_unchanged(make_proposal(s.iface, b), b);
        refuse_locked(b, r.proposal);
    }
    return r;
}

// The ids of what stopped bumps, sorted, each once; the board edge (no id) as "edge".
void say_stops(Session& s, const Stops& st, TuneResult& r)
{
    std::set<std::string> ids;
    for (const BOARD_ITEM* p : st.items)
        if (const Tag* t = s.iface.tag(p); t && t->kind != Kind::VIRTUAL)
            ids.insert(t->kind == Kind::OUTLINE ? std::string() : t->id);
    r.stopped_edge = ids.erase(std::string()) > 0;
    r.stopped_by.assign(ids.begin(), ids.end());
}

// `mode: shove`: the stock placer is started first, so the start is judged as
// the walkaround tune judges it (ROUTER::StartRouting), then put away; the
// shoving placer then tunes the span from the same start.
template <class BASE>
TuneResult tune_shoving(Session& s, const Board& b, const TuneRequest& rq, const Track& t, PNS::ITEM* it, long long partner)
{
    {
        StopGuard guard{s.router};
        if (!s.router.StartRouting(vi(rq.from), it, t.layer))
            throw refusal(s.router, "tune_refused", "PNS refused to tune this track here");
    }
    if (rq.aim == Aim::Skew) {
        // A skew tune's partner is never pushed: moving it would change the length
        // the skew is measured against and uncouple the pair. It is held as locked
        // copper is, in this request's world only (the session is the request's).
        std::set<PNS::ITEM*> partner_items;
        s.router.GetWorld()->AllItemsInNet(s.iface.net(t.net == rq.p ? rq.n : rq.p), partner_items);
        for (PNS::ITEM* x : partner_items)
            x->Mark(x->Marker() | PNS::MK_LOCKED);
    }
    SHOVING<BASE> placer(&s.router);
    s.router.GetRuleResolver()->ClearCaches();
    placer.UpdateSizes(s.router.Sizes());
    placer.SetLayer(t.layer);
    if (!placer.Start(vi(rq.from), it))
        throw refusal(s.router, "tune_refused", "PNS refused to tune this track here");
    placer.UpdateSettings(meander_settings(rq, t.width));
    if (!placer.Move(vi(rq.to), nullptr)) {
        if (rq.aim == Aim::Length)
            throw refusal(s.router, "tune_refused", "PNS could not tune this span");
        throw RequestError("pair_not_coupled", "the span holds no section the engine sees as coupled");
    }
    TuneResult r;
    r.status = status_of(placer.TuningStatus());
    const long long result = placer.TuningLengthResult();
    r.length = rq.aim == Aim::Skew ? partner + result : result;
    r.skew = rq.aim == Aim::Skew ? result : 0;
    say_stops(s, placer.stops, r);
    if (r.status != TuneStatus::TooLong) {
        if (!placer.FixRoute(vi(rq.to), nullptr, false))
            throw RequestError("tune_refused", placer.shove_failed
                                                   ? "the engine could not push the other copper aside for this meander"
                                                   : "PNS could not fix this meander");
        r.proposal = without_unchanged(make_proposal(s.iface, b), b);
        refuse_locked(b, r.proposal);
        check_same_net_holes(b, r.proposal);
    }
    return r;
}

} // namespace

TuneResult run_tune(const Board& b, const TuneRequest& rq)
{
    Session s(b, rq.mode, true);
    const Track& t = tuned_track(s, b, rq);
    PNS::ITEM* it = s.item_of(t.id);
    if (!it)
        throw std::runtime_error("a track is missing from the router world");
    check_on_track(it, t.layer, rq.from, "from", t.id);
    check_on_track(it, t.layer, rq.to, "to", t.id);
    long long partner = 0;
    if (rq.aim != Aim::Length) {
        PNS::DIFF_PAIR dp = coupled_pair(s, it, t.id);
        if (rq.aim == Aim::Skew)
            partner = partner_length(s, it, dp);
    }
    s.router.SetMode(tune_mode(rq.aim));
    if (rq.mode == Mode::Shove) {
        switch (rq.aim) {
        case Aim::Length: return tune_shoving<PNS::MEANDER_PLACER>(s, b, rq, t, it, partner);
        case Aim::PairLength: return tune_shoving<PNS::DP_MEANDER_PLACER>(s, b, rq, t, it, partner);
        case Aim::Skew: return tune_shoving<PNS::MEANDER_SKEW_PLACER>(s, b, rq, t, it, partner);
        }
    }
    StopGuard guard{s.router};
    if (!s.router.StartRouting(vi(rq.from), it, t.layer))
        throw refusal(s.router, "tune_refused", "PNS refused to tune this track here");
    return tune_span(s, b, rq, t, partner);
}

} // namespace tr
