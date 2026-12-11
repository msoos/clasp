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
#include <clasp/shared_context.h>

#include <catch2/catch_test_macros.hpp>

namespace Clasp::Test {

TEST_CASE("Vivifier", "[core]") {
    SharedContext ctx;
    Literal       x = posLit(ctx.addVar(VarType::atom)), y = posLit(ctx.addVar(VarType::atom));
    Literal       z = posLit(ctx.addVar(VarType::atom)), w = posLit(ctx.addVar(VarType::atom));
    Solver&       s   = ctx.startAddConstraints();
    auto          add = [&s](std::initializer_list<Literal> lits, ConstraintType t = ConstraintType::static_) {
        LitVec clause(lits.begin(), lits.end());
        REQUIRE(ClauseCreator::create(s, clause, ClauseCreator::clause_explicit, ConstraintInfo(t)).ok());
    };
    auto stats = [&s]() -> const ExtendedStats& { return *s.stats.extra; };
    REQUIRE(s.stats.enableExtended());

    SECTION("learnt clause is strengthened") {
        add({x, w});
        add({~w, y});
        ctx.endInit();
        add({x, y, z}, ConstraintType::conflict); // x v y follows from the problem
        Vivifier(1000, ScheduleStrategy::fixed(1)).run(s, 1000);
        REQUIRE(stats().vivStrengthened == 1);
        REQUIRE(stats().vivLits == 1);
        REQUIRE(s.numLearntConstraints() == 0); // binary x v y lives in the implication graph
        REQUIRE(s.decisionLevel() == 0);
    }
    SECTION("subsumed learnt clause is removed") {
        add({x, y});
        ctx.endInit();
        add({x, y, z}, ConstraintType::conflict);
        Vivifier(1000, ScheduleStrategy::fixed(1)).run(s, 1000);
        REQUIRE(stats().vivSubsumed == 1);
        REQUIRE(s.numLearntConstraints() == 0);
    }
    SECTION("problem clause is strengthened") {
        add({x, w});
        add({~w, y});
        add({x, y, z});
        ctx.endInit();
        REQUIRE(s.numConstraints() == 3);
        Vivifier(1000, ScheduleStrategy::fixed(1)).run(s, 1000);
        REQUIRE(stats().vivProblem == 1);
        REQUIRE(stats().vivLits == 1);
        REQUIRE(s.numConstraints() == 3); // replaced in place
    }
    SECTION("problem clauses are left alone if disabled") {
        add({x, w});
        add({~w, y});
        add({x, y, z});
        ctx.endInit();
        Vivifier(1000, ScheduleStrategy::fixed(1), 0, false).run(s, 1000);
        REQUIRE(stats().vivChecked == 0);
        REQUIRE(stats().vivProblem == 0);
    }
}

} // namespace Clasp::Test
