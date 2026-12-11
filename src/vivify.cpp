//
// Copyright (c) 2026-present Mate Soos
//
// This file is part of Clasp. See https://potassco.org/clasp/
//
// Permission is hereby granted, free of charge, to any person obtaining a copy
// of this software and associated documentation files (the "Software"), to
// deal in the Software without restriction, including without limitation the
// rights to use, copy, modify, merge, publish, distribute, sublicense, and/or
// sell copies of the Software, and to permit persons to whom the Software is
// furnished to do so, subject to the following conditions:
//
// The above copyright notice and this permission notice shall be included in
// all copies or substantial portions of the Software.
//
// THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
// IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
// FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
// AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
// LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING
// FROM, OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS
// IN THE SOFTWARE.
//
#include <clasp/vivify.h>

#include <clasp/clause.h>

#include <algorithm>
#include <cmath>
#include <span>
#include <utility>

namespace Clasp {

Vivifier::Vivifier(uint32_t effort, uint32_t interval, uint32_t maxTicks, bool irred)
    : effort_(effort)
    , interval_(interval)
    , maxTicks_(maxTicks)
    , irred_(irred) {}

bool Vivifier::due(const Solver& s) const {
    if (interval_ == 0) {
        return true;
    }
    auto n    = static_cast<double>(rounds_ + 1);
    auto need = static_cast<uint64_t>(interval_ * n * std::log10(n + 9.0));
    return s.stats.conflicts < lastConflicts_ || s.stats.conflicts - lastConflicts_ >= need;
}

// Learnt nogoods from enumeration or optimization do not follow from the problem, so a problem
// clause derived with their help would wrongly cut models in later solve calls or steps.
bool Vivifier::irredOk(const Solver& s) const {
    const SharedContext& ctx = *s.sharedContext();
    return irred_ && s.rootLevel() == 0 && ctx.concurrency() == 1 && s.isMaster() && not ctx.hasMinimize() &&
           not s.modelSeen();
}

namespace {
constexpr uint64_t tier_effort[] = {4, 2, 1, 3}; // relative to each other, as in CaDiCaL
}

bool Vivifier::moreOcc(Literal a, Literal b) const {
    return occ_[a.id()] > occ_[b.id()] || (occ_[a.id()] == occ_[b.id()] && a.id() < b.id());
}

void Vivifier::run(Solver& s) {
    const uint32_t root = s.rootLevel();
    if (s.decisionLevel() != root || s.backtrackLevel() != root || s.hasConflict() ||
        s.searchMode() == SolverStrategies::no_learning) {
        return;
    }
    // e.g. after a model, the enumerator leaves root assignments for search to propagate
    if (not s.propagate()) {
        return;
    }
    const uint64_t props       = s.numPropagations();
    const uint64_t searchProps = props >= lastProps_ ? props - lastProps_ : props;
    lastConflicts_             = s.stats.conflicts;
    ++rounds_;
    if (root == 0 && not s.simplify()) {
        return;
    }
    if (s.stats.extra) {
        ++s.stats.extra->vivRounds;
    }
    // vivify assignments must not overwrite saved phases
    const auto saveProgress  = s.strategy_.saveProgress;
    s.strategy_.saveProgress = 0;
    stop_                    = false;
    collect(s);
    uint64_t budget = searchProps * effort_ / 1000;
    if (maxTicks_) {
        budget = std::min(budget, static_cast<uint64_t>(maxTicks_));
    }
    uint64_t total = 0;
    for (uint32_t t = 0; t != num_tiers; ++t) { total += tiers_[t].empty() ? 0 : tier_effort[t]; }
    for (uint64_t t = 0, left = 0; t != num_tiers && not stop_; ++t) {
        if (not tiers_[t].empty()) { // a tier passes unused budget on to the next one
            left = vivifyTier(s, tiers_[t], left + (budget * tier_effort[t]) / total);
        }
    }
    for (auto& tier : tiers_) { tier.clear(); }
    s.vivIgnore_ = nullptr;
    if (not s.hasConflict()) {
        s.undoUntil(root);
        if (not stop_ && not pending_.empty()) {
            applyPending(s);
        }
    }
    pending_.clear();
    pendingLits_.clear();
    erase_if(s.learnts_, [](const Constraint* c) { return c == nullptr; });
    s.strategy_.saveProgress = saveProgress;
    lits_.clear();
    lastProps_ = s.numPropagations();
}

void Vivifier::collect(Solver& s) {
    occ_.assign(2 * (s.numVars() + 1), 0u);
    lits_.clear();
    std::unordered_set<const Constraint*> tried;
    for (uint32_t idx = 0; idx != size32(s.learnts_); ++idx) {
        if (auto* c = s.learnts_[idx]->clause();
            c && (c->type() == ConstraintType::conflict || c->type() == ConstraintType::loop)) {
            addCandidate(s, s.learnts_[idx], idx, false, tried);
        }
    }
    if (irredOk(s)) {
        for (uint32_t idx = 0; idx != size32(s.constraints_); ++idx) {
            if (auto* c = s.constraints_[idx]->clause(); c && not c->learnt() && c->type() == ConstraintType::static_) {
                addCandidate(s, s.constraints_[idx], idx, true, tried);
            }
        }
    }
    tried_.swap(tried);
    auto cmp = [this](Literal a, Literal b) { return moreOcc(a, b); };
    for (auto& tier : tiers_) {
        for (const auto& c : tier) { std::ranges::sort(std::span(lits_).subspan(c.first, c.size), cmp); }
    }
}

void Vivifier::addCandidate(Solver& s, Constraint* con, uint32_t idx, bool irred,
                            std::unordered_set<const Constraint*>& tried) {
    ClauseHead* c = con->clause();
    if (c->tagged()) {
        return;
    }
    if (auto* cl = dynamic_cast<Clause*>(c); cl && cl->contracted()) {
        return;
    }
    auto first = size32(lits_);
    for (Literal x : c->toLits()) {
        if (s.value(x.var()) == value_free) {
            lits_.push_back(x);
        }
        else if (s.level(x.var()) != 0 || s.isTrue(x)) {
            // assigned on root level: analysis could not justify a subset of this clause
            lits_.resize(first);
            return;
        }
    }
    auto size = size32(lits_) - first;
    if (size < 3) {
        lits_.resize(first);
        return;
    }
    for (Literal x : std::span(lits_).subspan(first, size)) { ++occ_[x.id()]; }
    bool wasTried = tried_.contains(con);
    if (wasTried) {
        tried.insert(con);
    }
    uint32_t lbd  = c->lbd();
    uint32_t tier = irred ? tier_irred : (lbd <= 2 ? 0 : (lbd <= 6 ? 1 : 2));
    tiers_[tier].push_back({con, idx, first, size, wasTried, irred});
}

// Untried candidates first, then lexicographic w.r.t. literal occurrences so that
// candidates sharing a prefix are adjacent and can reuse decisions.
void Vivifier::sortSchedule(std::vector<Candidate>& tier) {
    std::ranges::sort(tier, [this](const Candidate& a, const Candidate& b) {
        if (a.tried != b.tried) {
            return not a.tried;
        }
        for (uint32_t i = 0, end = std::min(a.size, b.size); i != end; ++i) {
            Literal x = lits_[a.first + i], y = lits_[b.first + i];
            if (x != y) {
                return moreOcc(x, y);
            }
        }
        return a.size != b.size ? a.size < b.size : a.idx < b.idx;
    });
}

auto Vivifier::vivifyTier(Solver& s, std::vector<Candidate>& tier, uint64_t budget) -> uint64_t {
    sortSchedule(tier);
    tierStart_   = s.numPropagations();
    tierBudget_  = budget;
    tierChecked_ = 0;
    for (const auto& c : tier) {
        if (exhausted(s)) {
            return 0;
        }
        ++tierChecked_;
        if (vivifyClause(s, c) == Result::stop) {
            stop_ = true;
            return 0;
        }
    }
    return budget - std::min(ticks(s), budget);
}

auto Vivifier::vivifyClause(Solver& s, const Candidate& cand) -> Result {
    const auto& db = cand.irred ? s.constraints_ : s.learnts_;
    if (cand.idx >= db.size() || db[cand.idx] != cand.con) {
        if (auto* stx = s.stats.extra) { // db was changed behind our back
            ++stx->vivSkipped;
        }
        return Result::keep;
    }
    Constraint*    con  = cand.con;
    const uint32_t root = s.rootLevel();
    sorted_.clear();
    for (Literal x : std::span(lits_).subspan(cand.first, cand.size)) {
        if (s.value(x.var()) != value_free && s.level(x.var()) == 0) {
            if (s.isTrue(x)) {
                if (cand.irred) {
                    return Result::keep; // removed by the next simplify
                }
                remove(s, cand);
                return Result::removed;
            }
            continue;
        }
        sorted_.push_back(x);
    }
    if (sorted_.size() < 3) {
        return Result::keep;
    }
    auto* stx = s.stats.extra;
    if (stx) {
        ++stx->vivChecked;
    }
    tried_.insert(con);

    // The candidate may have propagated while earlier candidates were vivified.
    for (Literal x : sorted_) {
        if (s.isTrue(x) && s.reason(x) == con) {
            s.undoUntil(s.level(x.var()) - 1);
            break;
        }
    }
    // Reuse decisions of the previous candidate as long as they match our literal order.
    uint32_t next = root + 1;
    for (Literal x : sorted_) {
        if (next > s.decisionLevel()) {
            break;
        }
        if (s.value(x.var()) != value_free && s.level(x.var()) < next) {
            continue;
        }
        if (s.decision(next) != ~x) {
            break;
        }
        ++next;
        if (stx) {
            ++stx->vivReused;
        }
    }
    if (next - 1 < s.decisionLevel()) {
        s.undoUntil(next - 1);
    }

    // Failed-literal detection in lookahead runs full conflict analysis, which may add and remove learnts.
    PostPropagator* look = s.getPost(PostPropagator::priority_reserved_look);
    s.vivIgnore_         = con->clause();
    bool    conflict     = false;
    Literal implied      = lit_false;
    for (Literal x : sorted_) {
        if (s.isTrue(x)) {
            implied = x;
            break;
        }
        if (s.isFalse(x)) {
            continue;
        }
        s.assume(~x);
        --s.stats.choices;
        const uint32_t dl = s.decisionLevel();
        s.freezeLevel(dl); // do not split off vivification decisions
        bool ok = look ? s.propagateUntil(look) : s.propagate();
        if (not ok && look) {
            s.cancelPropagation();
        }
        if (s.decisionLevel() != dl || s.hasStopConflict()) {
            // e.g. integrating clauses from other threads backjumped
            s.vivIgnore_ = nullptr;
            if (s.hasConflict()) {
                return Result::stop;
            }
            s.undoUntil(root);
            return Result::keep;
        }
        if (not ok) {
            --s.stats.conflicts;
            conflict = true;
            break;
        }
        if (exhausted(s)) {
            // out of budget in the middle of the candidate: leave it as is
            s.vivIgnore_ = nullptr;
            if (stx) {
                ++stx->vivCutoffs;
            }
            return Result::keep;
        }
    }
    if (not conflict) {
        for (Literal x : sorted_) {
            if (s.isTrue(x) && (implied == lit_false || s.level(x.var()) < s.level(implied.var()))) {
                implied = x;
            }
        }
    }

    bool subsumed = false;
    bool ok       = analyze(s, conflict, implied, subsumed);
    s.vivIgnore_  = nullptr;
    if (conflict) {
        s.undoUntil(s.decisionLevel() - 1);
    }
    if (not ok) {
        return Result::keep;
    }
    if (cand.irred) {
        if (learnt_.size() >= sorted_.size()) {
            return Result::keep;
        }
        pending_.push_back({con, cand.idx, size32(pendingLits_), size32(learnt_)});
        pendingLits_.append(learnt_.begin(), learnt_.end());
        return Result::shrunk;
    }
    if (subsumed) {
        remove(s, cand);
        if (stx) {
            ++stx->vivSubsumed;
        }
        return Result::removed;
    }
    if (learnt_.size() < sorted_.size()) {
        return shrink(s, cand);
    }
    if (implied != lit_false) {
        remove(s, cand);
        if (stx) {
            ++stx->vivImplied;
        }
        return Result::removed;
    }
    return Result::keep;
}

// Decision-only analysis ("analyze final"): learnt_ is set to the literals of the candidate whose
// negation was decided and that are needed to derive the conflict, the implied literal, or the
// falsified candidate. Returns false if the derivation depends on root level assignments.
bool Vivifier::analyze(Solver& s, bool conflict, Literal implied, bool& subsumed) {
    const uint32_t root = s.rootLevel();
    learnt_.clear();
    marked_.clear();
    subsumed = false;
    if (s.decisionLevel() <= root) {
        return false;
    }
    if (inClause_.size() < 2 * (s.numVars() + 1)) {
        inClause_.resize(2 * (s.numVars() + 1), 0);
    }
    for (Literal x : sorted_) { inClause_[x.id()] = 1; }
    uint32_t open = 0;
    bool     ok   = true;
    auto     mark = [&](Literal q) {
        Var_t v = q.var();
        if (auto lv = s.level(v); lv == 0) {
            return;
        }
        else if (lv <= root) {
            ok = false;
            return;
        }
        if (not s.seen(v)) {
            s.markSeen(v);
            marked_.push_back(v);
            ++open;
        }
    };
    auto inC = [&](Literal q) { return inClause(~q) || s.level(q.var()) == 0; };
    if (conflict) {
        subsumed = true;
        for (Literal q : s.conflict()) {
            mark(q);
            subsumed = subsumed && inC(q);
        }
    }
    else if (implied != lit_false) {
        learnt_.push_back(implied);
        if (s.reason(implied).isNull()) {
            ok = false;
        }
        else {
            s.reason(implied, reason_);
            subsumed = true;
            for (Literal q : reason_) {
                mark(q);
                subsumed = subsumed && inC(q);
            }
        }
    }
    else {
        for (Literal x : sorted_) { mark(~x); }
    }
    LitView trail = s.trailView();
    for (uint32_t i = size32(trail), stop = s.levelStart(root + 1); ok && open && i-- > stop;) {
        Literal q = trail[i];
        if (not s.seen(q.var())) {
            continue;
        }
        s.clearSeen(q.var());
        --open;
        if (s.reason(q).isNull()) {
            ok = inClause(~q);
            learnt_.push_back(~q);
        }
        else {
            s.reason(q, reason_);
            for (Literal r : reason_) { mark(r); }
        }
    }
    for (Var_t v : marked_) { s.clearSeen(v); }
    for (Literal x : sorted_) { inClause_[x.id()] = 0; }
    subsumed = subsumed && ok;
    return ok;
}

auto Vivifier::shrink(Solver& s, const Candidate& cand) -> Result {
    const uint32_t root = s.rootLevel();
    ClauseHead*    c    = cand.con->clause();
    ConstraintInfo info(c->type());
    info.setActivity(c->activity().activity()).setLbd(std::min(c->lbd(), size32(learnt_))).setAux(c->aux());
    if (learnt_.size() == 1 && root != 0) {
        return Result::keep;
    }
    if (learnt_.size() == 1) {
        s.undoUntil(0);
    }
    else {
        // backtrack until at least two literals are free so that they can be watched
        uint32_t top[2] = {0, 0};
        for (Literal x : learnt_) {
            uint32_t lv = s.value(x.var()) == value_free ? UINT32_MAX : s.level(x.var());
            if (lv > top[0]) {
                top[1] = std::exchange(top[0], lv);
            }
            else if (lv > top[1]) {
                top[1] = lv;
            }
        }
        if (top[1] != UINT32_MAX) {
            s.undoUntil(top[1] - 1);
        }
    }
    if (auto* stx = s.stats.extra) {
        ++stx->vivShrunk;
        stx->vivLits += sorted_.size() - learnt_.size();
    }
    remove(s, cand);
    ClauseCreator::create(s, learnt_, ClauseCreator::clause_no_heuristic, info);
    if (learnt_.size() == 1 && not s.propagate()) {
        return Result::stop;
    }
    return Result::shrunk;
}

void Vivifier::remove(Solver& s, const Candidate& cand) {
    assert(not cand.irred && s.learnts_[cand.idx] == cand.con);
    cand.con->destroy(&s, true);
    s.learnts_[cand.idx] = nullptr;
}

// Static clauses can only be created on level 0. Each shrunk clause replaces the original in place,
// so that positions in the problem db stay valid. If the new clause is unit or satisfied, the
// original stays and is removed by the next simplify.
bool Vivifier::applyPending(Solver& s) {
    assert(s.decisionLevel() == 0);
    constexpr auto flags = ClauseCreator::clause_explicit | ClauseCreator::clause_no_add |
                           ClauseCreator::clause_no_heuristic | ClauseCreator::clause_force_simplify;
    LitVec         lits;
    for (const auto& p : pending_) {
        if (p.idx >= s.constraints_.size() || s.constraints_[p.idx] != p.con) {
            if (auto* stx = s.stats.extra) {
                ++stx->vivSkipped;
            }
            continue;
        }
        auto src = std::span(pendingLits_).subspan(p.first, p.size);
        lits.assign(src.begin(), src.end());
        auto res = ClauseCreator::create(s, lits, flags, ConstraintInfo(ConstraintType::static_));
        if (not res.ok() || (res.unit() && not s.propagate())) {
            return false;
        }
        if (auto* stx = s.stats.extra) {
            ++stx->vivIrred;
        }
        if (res.local) {
            p.con->destroy(&s, true);
            s.constraints_[p.idx] = res.local;
        }
    }
    return true;
}

} // namespace Clasp
