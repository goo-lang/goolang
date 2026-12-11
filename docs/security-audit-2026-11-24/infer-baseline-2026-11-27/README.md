Infer v1.3.0 baseline, 2026-11-27, over src/ of main 0e1ac6f2 (69 files captured, 0 capture failures).
109 issues in 24 files: MEMORY_LEAK_C 70, NULLPTR_DEREFERENCE 35, DEAD_STORE 2, USE_AFTER_FREE 1 (comptime_intrinsics.c:512), PULSE_UNINITIALIZED_VALUE 1 (type_checker.c:2231).
Setup facts: build/compile_commands.json has "directory": "." (Infer needs absolute) and each command starts with "/usr/bin/ccache gcc" (Infer passes "gcc" to its clang as an input). cc-abs.json fixes both.
Command: infer run --keep-going --compilation-database cc-abs.json --results-dir <dir> -j 8 (run from the repo root).
Positive control: a 4-line file with a known null deref and a known leak gave exactly those 2 issues.

Triage 2026-11-27 (controller, code read on origin/main):
- USE_AFTER_FREE comptime_intrinsics.c:512 (trace to :191/:193): FALSE POSITIVE. :191 is realloc(generated, ...), :193 is free(generated) on the realloc-FAILED branch, where C keeps the old block valid. Infer models realloc as a free on both paths.
- PULSE_UNINITIALIZED_VALUE type_checker.c:2231: FALSE POSITIVE. saved_tcfctx is a struct copy of checker->tc_fctx; the only constructor, type_checker_new (type_checker.c:24), memsets tc_fctx at :58, and no other code creates a TypeChecker.
- Not triaged yet: 70 MEMORY_LEAK_C, 35 NULLPTR_DEREFERENCE, 2 DEAD_STORE (coord task goolang:V-infer-baseline).
