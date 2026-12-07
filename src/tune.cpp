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

// The lines in a branch of `node` once SHOVE has pushed other copper aside for
// them (the heads not added), or null when it cannot (an obstacle it may not move,
// a push that runs into one, or its iteration limit). The heads themselves are
// never changed: a shove that would reshape the meander is no shove of other
// copper. SHOVE works in a branch of its own here, so a failed try leaves no node
// behind: the branch and whatever SHOVE hung under it are freed at once.
PNS::NODE* shove_for(PNS::NODE* node, PNS::ROUTER* router, const std::vector<PNS::LINE>& lines)
{
    PNS::NODE* trial = node->Branch();
    PNS::NODE* out = nullptr;
    {
        PNS::SHOVE sh(trial, router);
        for (const PNS::LINE& l : lines)
            sh.AddHeads(l, PNS::SHOVE::SHP_SHOVE);
        if (sh.Run() == PNS::SHOVE::SH_OK && !sh.HeadsModified())
            out = sh.CurrentNode();
    }
    for (const PNS::LINE& l : lines)
        if (out && out->CheckColliding(&l))
            out = nullptr;
    if (!out) {
        trial->KillChildren();
        delete trial;
    }
    return out;
}

// How many shoves one tune may try while it plans (each a full SHOVE run): past
// it, a bump that meets other copper is refused as walkaround refuses it. It
// bounds a request's time and memory on a board where every push fails (a bus
// fenced by locked copper), which grow with each try.
constexpr int SHOVE_TRIES_MAX = 64;

// A meander placer that shoves. Planning: a bump that meets only tracks and vias
// of other nets that are not locked is kept when SHOVE can push them aside, in a
// node that carries every push made for the bumps kept so far and every bump kept
// so far, locked, so a later push keeps off them and never moves them; a bump that
// meets anything else is refused, as the walkaround placer refuses it, and what it
// met is kept in `stops`. Committing: the final line (both members' lines for a
// pair) is shoved once, afresh, into the placer's own node, so other copper moves
// only as far as the final meander needs; that shove failing leaves `shove_failed`
// set and commits nothing.
template <class BASE>
class SHOVING : public BASE {
public:
    explicit SHOVING(PNS::ROUTER* r) : BASE(r) {}

    Stops stops;
    bool shove_failed = false;
    bool pushed = false; // the committed meander pushed other copper aside
    int tries = 0;       // shoves tried while planning

    // One Move per request: the planning node hangs under the node the base's
    // Move makes, and is freed with it (tune_shoving kills the world's children).
    bool Move(const VECTOR2I& aP, PNS::ITEM* aEndItem) override
    {
        m_running = nullptr;
        return BASE::Move(aP, aEndItem);
    }

    bool CheckFit(PNS::MEANDER_SHAPE* aShape) override
    {
        PNS::NODE* node = m_running ? m_running : this->m_currentNode;
        std::vector<PNS::LINE> lines = bump_lines(aShape);
        if (!self_clear(aShape))
            return false;
        std::vector<const PNS::ITEM*> hit = colliding(node, lines);
        if (hit.empty()) {
            keep(node, lines);
            return true;
        }
        bool movable = tries < SHOVE_TRIES_MAX;
        for (const PNS::ITEM* it : hit)
            if (!shoveable(it))
                movable = false;
        PNS::NODE* next = nullptr;
        if (movable) {
            tries++;
            next = shove_for(node, this->Router(), lines);
        }
        if (!next) {
            stop(hit, movable);
            return false;
        }
        keep(next, lines);
        return true;
    }

    bool FixRoute(const VECTOR2I& aP, PNS::ITEM* aEndItem, bool aForceFinish) override
    {
        if (!this->m_currentNode)
            return false;
        std::vector<PNS::LINE> lines = final_lines();
        if (colliding(this->m_currentNode, lines).empty())
            return BASE::FixRoute(aP, aEndItem, aForceFinish);
        std::vector<const PNS::ITEM*> hit = colliding(this->m_currentNode, lines);
        PNS::NODE* shoved = shove_for(this->m_currentNode, this->Router(), lines);
        if (!shoved) {
            shove_failed = true;
            stop(hit, true); // what the final line met and could not push
            return false;
        }
        pushed = true;
        for (PNS::LINE& l : lines)
            shoved->Add(l);
        this->m_currentNode = shoved;
        this->CommitPlacement();
        return true;
    }

private:
    static constexpr bool PAIR = std::is_base_of_v<PNS::DP_MEANDER_PLACER, BASE>;

    PNS::NODE* m_running = nullptr; // the planning node: m_currentNode's branch with the pushes so far

    // A kept bump joins the planning node, locked: later pushes keep off it.
    void keep(PNS::NODE* node, std::vector<PNS::LINE>& lines)
    {
        PNS::NODE* next = node == this->m_currentNode ? node->Branch() : node;
        for (PNS::LINE& l : lines) {
            l.Mark(l.Marker() | PNS::MK_LOCKED);
            next->Add(l);
        }
        m_running = next;
    }

    // What a refused bump met: all of it when a push was tried and failed, else
    // what shove may not move (a capped try names what it met, as walkaround would).
    void stop(const std::vector<const PNS::ITEM*>& hit, bool tried)
    {
        for (const PNS::ITEM* it : hit)
            if (it->Parent() && (tried || !shoveable(it) || tries >= SHOVE_TRIES_MAX))
                stops.items.insert(it->Parent());
    }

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
// A skew tune's partner always stops the bumps on its side and is never pushed,
// so naming it says nothing: its tracks and vias (`quiet`) are left out.
void say_stops(Session& s, const Board& b, const Stops& st, const std::string& quiet, TuneResult& r)
{
    std::set<std::string> ids;
    for (const BOARD_ITEM* p : st.items) {
        const Tag* t = s.iface.tag(p);
        if (!t || t->kind == Kind::VIRTUAL)
            continue;
        const Track* tr = t->kind == Kind::TRACK ? b.find_track(t->id) : nullptr;
        const Via* v = t->kind == Kind::VIA ? b.find_via(t->id) : nullptr;
        if (!quiet.empty() && ((tr && tr->net == quiet) || (v && v->net == quiet)))
            continue;
        ids.insert(t->kind == Kind::OUTLINE ? std::string() : t->id);
    }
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
    // Every node the placer and SHOVE hang under the world (planning branches,
    // tries) is freed when this returns or throws, as ROUTER::StopRouting frees a
    // stock placer's; the proposal is read before that.
    struct Kill {
        PNS::NODE* world;
        ~Kill() { world->KillChildren(); }
    } kill{s.router.GetWorld()};
    const std::string partner_net = rq.aim == Aim::Skew ? (t.net == rq.p ? rq.n : rq.p) : std::string();
    if (rq.aim == Aim::Skew) {
        // A skew tune's partner is never pushed: moving it would change the length
        // the skew is measured against and uncouple the pair. It is held as locked
        // copper is, in this request's world only (the session is the request's).
        std::set<PNS::ITEM*> partner_items;
        s.router.GetWorld()->AllItemsInNet(s.iface.net(partner_net), partner_items);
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
    say_stops(s, b, placer.stops, partner_net, r);
    r.shove = Shove::None;
    if (r.status != TuneStatus::TooLong) {
        if (!placer.FixRoute(vi(rq.to), nullptr, false)) {
            if (!placer.shove_failed)
                throw RequestError("tune_refused", "PNS could not fix this meander");
            say_stops(s, b, placer.stops, partner_net, r);
            r.shove = Shove::Failed; // run_tune answers walkaround's meander instead
            return r;
        }
        say_stops(s, b, placer.stops, partner_net, r);
        r.shove = placer.pushed ? Shove::Pushed : Shove::None;
        r.proposal = without_unchanged(make_proposal(s.iface, b), b);
        refuse_locked(b, r.proposal);
        check_same_net_holes(b, r.proposal);
    }
    return r;
}

// How far a tune's answer is from its target: the shoving answer is taken only
// when it comes closer than walkaround's.
long long miss(const TuneRequest& rq, const TuneResult& r)
{
    const long long got = rq.aim == Aim::Skew ? r.skew : r.length;
    return got > rq.target ? got - rq.target : rq.target - got;
}


} // namespace

TuneResult run_tune_in(const Board& b, const TuneRequest& rq, bool shove);

// `mode: shove` never answers worse than walkaround: walkaround is tried first, in
// its own session, and kept when it reaches the window (nothing is pushed then) or
// when the shoving tune comes no closer; when the shoving tune's final push fails
// its answer is walkaround's, said in `shove`.
TuneResult run_tune(const Board& b, const TuneRequest& rq)
{
    if (rq.mode != Mode::Shove)
        return run_tune_in(b, rq, false);
    TuneResult walk = run_tune_in(b, rq, false);
    walk.shove = Shove::None;
    if (walk.status != TuneStatus::TooShort)
        return walk;
    TuneResult shoved = run_tune_in(b, rq, true);
    if (shoved.shove == Shove::Failed || (shoved.status != TuneStatus::Tuned && miss(rq, shoved) >= miss(rq, walk))) {
        walk.shove = shoved.shove;
        walk.stopped_by = shoved.stopped_by;
        walk.stopped_edge = shoved.stopped_edge;
        return walk;
    }
    return shoved;
}

TuneResult run_tune_in(const Board& b, const TuneRequest& rq, bool shove)
{
    Session s(b, shove ? Mode::Shove : Mode::Walkaround, true);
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
    if (shove) {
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
