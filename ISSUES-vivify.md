# Vivification: open issues

- [ ] **todo**: `Vivifier` is a friend of `Solver` and touches `learnts_`, `constraints_`, `assign_`,
  `watches_`, `numProps_`, and changes `strategy_.saveProgress` during a round. Make it a `Solver`
  operation (like `simplify()`/`reduceLearnts()`) or give it a small public interface.

- [ ] **todo**: `propagateClauses()` copies the clause part of `Solver::unitPropagate()` and depends on
  the `WatchList` layout. Factor it into one `Solver` function used by both.

- [ ] **wip**: `tried_` is a `std::unordered_set` of clause pointers: no hashed containers elsewhere in
  clasp, one allocation per entry, and reused addresses make the search depend on allocation
  (e.g. text vs. JSON output give different conflict counts with vivification on).

- [ ] **wip**: `std::vector` members instead of clasp's `Vector_t`/`LitVec`/`VarVec`.

- [ ] **wip**: `dynamic_cast<Clause*>` to skip contracted clauses.

- [ ] **wip**: own round schedule (`interval·n·log10(n+9)`, double math) instead of `ScheduleStrategy`,
  parsed like the other schedules.

- [ ] **todo**: `Solver::modelSeen_`, set from `Enumerator`, exists only for the vivifier. Derive it from
  existing enumeration state or keep it inside the vivifier.

- [ ] **todo**: pack `Candidate`/`Pending` with bitfields (e.g. `size : 30, tried : 1, problem : 1`).

- [ ] **todo**: use `POTASSCO_ASSERT`/`POTASSCO_CHECK_PRE` for preconditions where clasp does.

- [ ] **todo**: two call sites in `BasicSolve::State::solve`; prefer one, e.g. at the restart point in
  `Solver::search()`.

- [ ] **todo**: small things: `uint64_t` loop counter in `run()`, a few long `//` comments.

- [ ] **todo**: fuzz coverage: about 75% of fuzz runs with vivification never reach a round, mostly
  because instances are solved before the first interval/restart; only about 7% strengthen anything.

- [x] **fixed**: names follow clasp (strengthen, integrate, problem clauses, `resolveToDecisions()`,
  `propagateClauses()`, `destroyLearnt()`); stats keys `vivify_strengthened`, `vivify_problem`.
