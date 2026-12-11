//
// Copyright (c) 2026-present Potassco Team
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
#include <span>

namespace Clasp {

namespace {
constexpr uint64_t tier_effort[] = {4, 2, 1, 3}; // relative to each other, as in CaDiCaL

// order-independent, so that a clause is recognized whatever the order of its literals
uint64_t litKey(Literal p) {
    uint64_t x = p.id() + 0x9e3779b97f4a7c15ull;
    x          = (x ^ (x >> 30)) * 0xbf58476d1ce4e5b9ull;
    x          = (x ^ (x >> 27)) * 0x94d049bb133111ebull;
    return x ^ (x >> 31);
}
} // namespace

Vivifier::Vivifier(uint32_t effort, const ScheduleStrategy& sched, uint32_t maxTicks, bool problem)
    : effort_(effort)
    , sched_(sched)
    , maxTicks_(maxTicks)
    , problem_(problem) {}

bool Vivifier::due(const Solver& s) const {
    return s.stats.conflicts < lastConflicts_ || s.stats.conflicts - lastConflicts_ >= sched_.current();
}

// A problem clause may only be strengthened with learnt nogoods that follow from the problem alone.
bool Vivifier::problemOk(const Solver& s) const {
    const SharedContext& ctx = *s.sharedContext();
    return problem_ &&                               // enabled by option
           s.rootLevel() == 0 &&                     // static clauses can only be created on level 0
           ctx.concurrency() == 1 && s.isMaster() && // other threads share problem clauses and send learnts
           not ctx.hasMinimize() &&                  // learnts may depend on the optimization bound
           not s.modelSeen();                        // learnts may depend on enumerated models
}

bool Vivifier::cmpOcc(Literal a, Literal b) const {
    return occ_[a.id()] > occ_[b.id()] || (occ_[a.id()] == occ_[b.id()] && a.id() < b.id());
}

void Vivifier::run(Solver& s) {
    const uint64_t props  = s.numPropagations();
    uint64_t       budget = (props >= lastProps_ ? props - lastProps_ : props) * effort_ / 1000;
    if (maxTicks_) {
        budget = std::min(budget, static_cast<uint64_t>(maxTicks_));
    }
    run(s, budget);
}

void Vivifier::run(Solver& s, uint64_t budget) {
    const uint32_t root = s.rootLevel();
    if (s.decisionLevel() != root || s.backtrackLevel() != root || s.hasConflict() ||
        s.searchMode() == SolverStrategies::no_learning) {
        return;
    }
    // e.g. after a model, the enumerator leaves root assignments for search to propagate
    if (not s.propagate()) {
        return;
    }
    lastConflicts_ = s.stats.conflicts;
    sched_.next();
    if (root == 0 && not s.simplify()) {
        return;
    }
    if (s.stats.extra) {
        ++s.stats.extra->vivRounds;
    }
    // vivify assignments must not overwrite saved phases
    const auto saveProgress  = s.strategy_.saveProgress;
    s.strategy_.saveProgress = 0;
    collect(s);
    uint64_t total = 0;
    for (uint32_t t = 0; t != num_tiers; ++t) { total += tiers_[t].empty() ? 0 : tier_effort[t]; }
    for (uint64_t t = 0, left = 0; t != num_tiers; ++t) {
        if (not tiers_[t].empty()) { // a tier passes unused budget on to the next one
            left = vivifyTier(s, tiers_[t], left + (budget * tier_effort[t]) / total);
        }
    }
    for (auto& tier : tiers_) { tier.clear(); }
    s.undoUntil(root);
    if (not pending_.empty()) {
        integratePending(s);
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
    std::ranges::sort(tried_);
    truncateVec(tried_, std::ranges::unique(tried_).begin());
    Vector_t<uint64_t> tried; // keys of tried candidates that are still candidates
    for (uint32_t idx = 0; idx != size32(s.learnts_); ++idx) {
        if (auto* c = s.learnts_[idx]->clause();
            c && (c->type() == ConstraintType::conflict || c->type() == ConstraintType::loop)) {
            addCandidate(s, s.learnts_[idx], idx, false, tried);
        }
    }
    if (problemOk(s)) {
        for (uint32_t idx = 0; idx != size32(s.constraints_); ++idx) {
            if (auto* c = s.constraints_[idx]->clause(); c && not c->learnt() && c->type() == ConstraintType::static_) {
                addCandidate(s, s.constraints_[idx], idx, true, tried);
            }
        }
    }
    tried_.swap(tried);
    auto cmp = [this](Literal a, Literal b) { return cmpOcc(a, b); };
    for (auto& tier : tiers_) {
        for (const auto& c : tier) { std::ranges::sort(std::span(lits_).subspan(c.first, c.size), cmp); }
    }
}

void Vivifier::addCandidate(Solver& s, Constraint* con, uint32_t idx, bool problem, Vector_t<uint64_t>& tried) {
    ClauseHead* c = con->clause();
    if (c->tagged()) {
        return;
    }
    auto     first = size32(lits_);
    uint64_t key   = 0;
    for (Literal x : c->toLits()) {
        key += litKey(x);
        if (s.value(x.var()) == value_free) {
            lits_.push_back(x);
        }
        else if (s.level(x.var()) != 0 || s.isTrue(x)) {
            // assigned on root level: analysis could not justify a subset of this clause;
            // this also skips contracted clauses, whose false tail is assigned above level 0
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
    bool wasTried = std::ranges::binary_search(tried_, key);
    if (wasTried) {
        tried.push_back(key);
    }
    uint32_t lbd  = c->lbd();
    uint32_t tier = problem ? tier_problem : (lbd <= 2 ? 0 : (lbd <= 6 ? 1 : 2));
    tiers_[tier].push_back({con, key, idx, first, size, wasTried, problem});
}

// Untried candidates first, then lexicographic w.r.t. literal occurrences so that
// candidates sharing a prefix are adjacent and can reuse decisions.
void Vivifier::sortSchedule(Vector_t<Candidate>& tier) {
    std::ranges::sort(tier, [this](const Candidate& a, const Candidate& b) {
        if (a.tried != b.tried) {
            return not a.tried;
        }
        for (uint32_t i = 0, end = std::min(a.size, b.size); i != end; ++i) {
            Literal x = lits_[a.first + i], y = lits_[b.first + i];
            if (x != y) {
                return cmpOcc(x, y);
            }
        }
        return a.size != b.size ? a.size < b.size : a.idx < b.idx;
    });
}

auto Vivifier::vivifyTier(Solver& s, Vector_t<Candidate>& tier, uint64_t budget) -> uint64_t {
    sortSchedule(tier);
    tierStart_   = s.numPropagations();
    tierBudget_  = budget;
    tierChecked_ = 0;
    for (const auto& c : tier) {
        if (exhausted(s)) {
            return 0;
        }
        ++tierChecked_;
        vivifyClause(s, c);
    }
    return budget - std::min(ticks(s), budget);
}

void Vivifier::vivifyClause(Solver& s, const Candidate& cand) {
    assert((cand.problem ? s.constraints_ : s.learnts_)[cand.idx] == cand.con);
    Constraint*    con  = cand.con;
    const uint32_t root = s.rootLevel();
    sorted_.clear();
    for (Literal x : std::span(lits_).subspan(cand.first, cand.size)) {
        if (s.value(x.var()) != value_free && s.level(x.var()) == 0) {
            if (s.isTrue(x)) {
                if (cand.problem) {
                    return; // removed by the next simplify
                }
                destroyLearnt(s, cand);
                return;
            }
            continue;
        }
        sorted_.push_back(x);
    }
    if (sorted_.size() < 3) {
        return;
    }
    auto* stx = s.stats.extra;
    if (stx) {
        ++stx->vivChecked;
    }
    tried_.push_back(cand.key);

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

    bool    conflict = false;
    Literal implied  = lit_false;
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
        s.freezeLevel(s.decisionLevel()); // do not split off vivification decisions
        if (not propagateClauses(s, con->clause())) {
            s.assign_.qReset();
            --s.stats.conflicts;
            conflict = true;
            break;
        }
        if (exhausted(s)) {
            // out of budget in the middle of the candidate: leave it as is
            if (stx) {
                ++stx->vivCutoffs;
            }
            return;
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
    bool ok       = resolveToDecisions(s, conflict, implied, subsumed);
    if (conflict) {
        s.undoUntil(s.decisionLevel() - 1);
    }
    if (not ok) {
        return;
    }
    if (cand.problem) { // only strengthened, see problemOk()
        if (learnt_.size() < sorted_.size()) {
            addPending(s, cand);
        }
        return;
    }
    if (subsumed) {
        destroyLearnt(s, cand);
        if (stx) {
            ++stx->vivSubsumed;
        }
        return;
    }
    if (learnt_.size() < sorted_.size()) {
        addPending(s, cand);
        return;
    }
    if (implied != lit_false) {
        destroyLearnt(s, cand);
        if (stx) {
            ++stx->vivImplied;
        }
    }
}

// Decision-only analysis ("analyze final"): learnt_ is set to the literals of the candidate whose
// negation was decided and that are needed to derive the conflict, the implied literal, or the
// falsified candidate. Returns false if the derivation depends on root level assignments.
bool Vivifier::resolveToDecisions(Solver& s, bool conflict, Literal implied, bool& subsumed) {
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

// Unit propagation over clauses only, ignoring the candidate. Other constraints and post propagators,
// e.g. unfounded set checks, lookahead and theory propagators, never see the assignments, which is
// fine since they are all undone again: assignments on the root level only happen in integratePending().
bool Vivifier::propagateClauses(Solver& s, const ClauseHead* ignore) {
    assert(s.decisionLevel() > s.rootLevel());
    const auto& btig   = s.sharedContext()->shortImplications();
    const auto  maxIdx = btig.size();
    uint32_t    data   = 0;
    while (not s.assign_.qEmpty()) {
        Literal p  = s.assign_.qPop();
        auto&   wl = s.watches_[p.id()];
        ++s.numProps_;
        if (p.id() < maxIdx && not btig.propagate(s, p)) {
            return false;
        }
        auto j = wl.dataBegin();
        for (auto it = j, end = j + wl.sizeLeft(); it != end;) {
            auto* h = *it++;
            if (h == ignore) {
                *j++ = h;
                continue;
            }
            auto res = h->ClauseHead::propagate(s, p, data);
            if (res.keepWatch) {
                *j++ = h;
            }
            if (not res.ok) {
                wl.truncateLeft(std::copy_n(it, static_cast<uint32_t>(end - it), j));
                return false;
            }
        }
        wl.truncateLeft(j);
    }
    return true;
}

void Vivifier::addPending(const Solver& s, const Candidate& cand) {
    if (learnt_.size() == 1 && s.rootLevel() != 0) {
        return; // a unit could only be asserted on level 0
    }
    pending_.push_back(
        {cand.con, cand.idx, size32(pendingLits_), size32(learnt_), size32(sorted_) - size32(learnt_), cand.problem});
    pendingLits_.append(learnt_.begin(), learnt_.end());
}

void Vivifier::destroyLearnt(Solver& s, const Candidate& cand) {
    assert(not cand.problem && s.learnts_[cand.idx] == cand.con);
    cand.con->destroy(&s, true);
    s.learnts_[cand.idx] = nullptr;
}

// Each strengthened clause replaces the original in place, so that positions in the dbs stay valid.
// A strengthened problem clause that is unit or satisfied leaves the original for the next simplify.
bool Vivifier::integratePending(Solver& s) {
    assert(s.decisionLevel() == s.rootLevel());
    auto*  stx = s.stats.extra;
    LitVec lits;
    for (const auto& p : pending_) {
        auto& db = p.problem ? s.constraints_ : s.learnts_;
        // the full propagation of an earlier unit runs e.g. lookahead, which may change the learnt db
        if (p.idx >= db.size() || db[p.idx] != p.con || p.con->locked(s)) {
            if (stx) {
                ++stx->vivSkipped;
            }
            continue;
        }
        const ClauseHead* c    = p.con->clause();
        ConstraintInfo    info = p.problem ? ConstraintInfo(ConstraintType::static_) : ConstraintInfo(c->type());
        if (not p.problem) {
            info.setActivity(c->activity().activity()).setLbd(std::min(c->lbd(), p.size)).setAux(c->aux());
        }
        auto flags = ClauseCreator::clause_no_add | ClauseCreator::clause_no_heuristic;
        if (p.problem) { // static clauses must stay explicit, since the short implication graph is shared
            flags |= ClauseCreator::clause_explicit | ClauseCreator::clause_force_simplify;
        }
        auto src = std::span(pendingLits_).subspan(p.first, p.size);
        lits.assign(src.begin(), src.end());
        auto res = ClauseCreator::create(s, lits, flags, info);
        if (not res.ok()) {
            return false;
        }
        if (stx) {
            ++(p.problem ? stx->vivProblem : stx->vivStrengthened);
            stx->vivLits += p.removed;
        }
        if (res.local || not p.problem) {
            p.con->destroy(&s, true);
            db[p.idx] = res.local;
        }
        if (res.unit() && not s.propagate()) {
            return false;
        }
    }
    return true;
}

} // namespace Clasp
