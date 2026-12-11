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
#pragma once

#include <clasp/solver.h>

#include <unordered_set>

namespace Clasp {

//! Clause vivification.
/*!
 * Simplified version of "Revisiting Clause Vivification" (Pollitt et al., POS'25) as
 * implemented in CaDiCaL. Candidates are split into tiers, learnt clauses by LBD and problem
 * clauses, and each tier gets a share of a propagation budget. The literals of a candidate
 * are assumed false one by one (reusing decisions of the previous candidate) and propagated over
 * all other clauses, but no other constraints. A decision-only analysis of the resulting
 * conflict, implied literal, or falsified clause then decides whether the clause is shrunk
 * or removed.
 *
 * Learnt clauses of type conflict or loop are shrunk or removed. Problem clauses are only
 * shrunk, and only if their derivation cannot depend on nogoods that do not follow from the
 * problem (single-threaded, root level 0, no minimize statement, no model found yet).
 */
class Vivifier {
public:
    //! Budget per round: effort per mille of the propagations since the last round, capped at maxTicks if non-zero.
    Vivifier(uint32_t effort, uint32_t interval, uint32_t maxTicks = 0, bool irred = true);

    //! Returns true if enough conflicts happened since the last round (always if interval is 0).
    [[nodiscard]] bool due(const Solver& s) const;

    //! Runs one vivification round if s is on its root level, which is also its backtrack level.
    /*!
     * \post s.decisionLevel() == s.rootLevel() unless s.hasConflict()
     */
    void run(Solver& s);

private:
    struct Candidate {
        Constraint* con;
        uint32_t    idx;   // position in the solver's learnt or problem db
        uint32_t    first; // position of first literal in lits_
        uint32_t    size;
        bool        tried;
        bool        irred;
    };
    struct Pending { // shrunk clause, replaces the original on the root level after the round
        Constraint* con;
        uint32_t    idx;
        uint32_t    first; // position of first literal in pendingLits_
        uint32_t    size;
        uint32_t    removed; // number of literals removed
        bool        irred;
    };

    static constexpr uint32_t num_tiers  = 4;
    static constexpr uint32_t tier_irred = num_tiers - 1;

    [[nodiscard]] bool irredOk(const Solver& s) const;
    void               collect(Solver& s);
    void               addCandidate(Solver& s, Constraint* con, uint32_t idx, bool irred,
                                    std::unordered_set<const Constraint*>& tried);
    void               sortSchedule(std::vector<Candidate>& tier);
    auto               vivifyTier(Solver& s, std::vector<Candidate>& tier, uint64_t budget) -> uint64_t;
    void               vivifyClause(Solver& s, const Candidate& c);
    bool               analyze(Solver& s, bool conflict, Literal implied, bool& subsumed);
    bool               propagate(Solver& s, const ClauseHead* ignore);
    void               record(const Solver& s, const Candidate& c);
    void               remove(Solver& s, const Candidate& c);
    bool               applyPending(Solver& s);
    [[nodiscard]] bool moreOcc(Literal a, Literal b) const;
    // propagations plus one per checked candidate in the current tier
    [[nodiscard]] auto ticks(const Solver& s) const -> uint64_t {
        return s.numPropagations() - tierStart_ + tierChecked_;
    }
    [[nodiscard]] bool exhausted(const Solver& s) const { return ticks(s) >= tierBudget_; }
    [[nodiscard]] bool inClause(Literal p) const { return p.id() < inClause_.size() && inClause_[p.id()] != 0; }

    std::unordered_set<const Constraint*> tried_;            // candidates tried in previous rounds
    std::vector<Candidate>                tiers_[num_tiers]; // learnt clauses by LBD, then problem clauses
    std::vector<Pending>                  pending_;
    LitVec                                pendingLits_;
    LitVec                                lits_;     // literals of all candidates sorted by occurrences
    LitVec                                sorted_;   // non-fixed literals of the current candidate
    LitVec                                learnt_;   // result of analysis
    LitVec                                reason_;   // temporary
    VarVec                                marked_;   // vars marked as seen during analysis
    std::vector<uint32_t>                 occ_;      // number of occurrences of each literal in candidates
    std::vector<uint8_t>                  inClause_; // literals of the current candidate
    uint32_t                              effort_;
    uint32_t                              interval_;
    uint32_t                              maxTicks_;
    uint64_t                              tierStart_{0};
    uint64_t                              tierBudget_{0};
    uint64_t                              tierChecked_{0};
    uint32_t                              rounds_{0};
    bool                                  irred_;
    uint64_t                              lastConflicts_{0};
    uint64_t                              lastProps_{0};
};

} // namespace Clasp
