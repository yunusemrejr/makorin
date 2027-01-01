# Refactoring

Priority: Characterize behavior first. Make reversible changes and verify callers, saved formats and error paths.

Characterize existing behavior first. Separate structural moves from behavior changes. Work in small reversible steps, update callers and check public contracts, saved formats and error behavior. Extract only the concepts that change together. Rerun the original workflow and compare outputs before removing the old path.
