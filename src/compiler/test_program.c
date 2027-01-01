// Makes the program that `goo test` runs.

#include <limits.h>   // PATH_MAX, for realpath on a directory entry package
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "ast.h"
#include "diagnostic.h"
#include "lexer.h"
#include "parser.h"
#include "test_discovery.h"
#include "src/compiler/goo_internal.h"

// Is this one of a package's test files? The suffix set is Go's, extended with
// the .goo spelling — the same pair is_buildable_source gates on when
// `include_tests` is set (src/package/import_resolver.c), so the file set the
// resolver COLLECTS and the file set discovery SCANS cannot drift apart.
static bool is_test_source_name(const char* fname) {
    if (!fname) return false;
    size_t fl = strlen(fname);
    return (fl >= 8 && memcmp(fname + fl - 8, "_test.go", 8) == 0) ||
           (fl >= 9 && memcmp(fname + fl - 9, "_test.goo", 9) == 0);
}

// `goo test` on a package with no _test files: Go reports it and exits 0
// rather than treating it as an error, so a whole-tree run is not derailed
// by a package that simply has no tests yet.
static bool has_test_file(const CompilerOptions* options) {
    for (size_t fi = 0; fi < options->input_file_count; fi++) {
        if (is_test_source_name(options->input_files[fi])) {
            return true;
        }
    }
    return false;
}

// Named after the entry directory, the same string the output stem
// uses; for a single-file argument, that file's own name.
static void report_no_test_files(const CompilerOptions* options) {
    char stem[PATH_MAX];
    const char* src = options->input_file;
    char resolved[PATH_MAX];
    if (options->input_is_dir && realpath(options->input_file, resolved)) {
        src = resolved;
    }
    const char* slash = strrchr(src, '/');
    snprintf(stem, sizeof(stem), "%s", (slash && slash[1]) ? slash + 1 : src);
    printf("?   %s  [no test files]\n", stem);
}

// Collect the TestXxx functions, and reject a Test-named function of
// the wrong shape. Runs BEFORE type_checker_new() because Task 6's
// synthesized _testmain.goo has to join `asts` before a later phase
// reads the imports of each file.
//
// Only the _test files are scanned, which is both Go's rule and a
// consistency requirement: scanning an ordinary package file would
// reject a `func TestHelper(x int)` that `goo build` accepts, so the
// same source would compile or fail depending on the subcommand.
static bool collect_tests(Compilation* c, TestList* tests) {
    CompilerOptions* options = c->options;
    ASTNode** test_asts = calloc(c->nfiles, sizeof(ASTNode*));
    const char** test_names = calloc(c->nfiles, sizeof(char*));
    if (!test_asts || !test_names) {
        free(test_asts);
        free(test_names);
        diag_emit(DIAG_ERROR, kNoPos, NULL, NULL, "out of memory preparing test discovery");
        return false;
    }
    size_t test_file_count = 0;
    for (size_t fi = 0; fi < c->nfiles; fi++) {
        if (!is_test_source_name(options->input_files[fi])) {
            continue;
        }
        test_asts[test_file_count] = c->asts[fi];
        test_names[test_file_count] = options->input_files[fi];
        test_file_count++;
    }

    int discovered = test_discovery_collect(test_asts, test_file_count,
                                            test_names, tests);
    free(test_asts);
    free(test_names);
    if (!discovered) {
        // The diagnostic is already on stderr. Leave no binary behind and
        // exit non-zero, the same discipline every other reject path keeps.
        options->run_after_compile = false;
        return false;
    }
    return true;
}

// A `package main` PROGRAM under test already declares `main`, and the
// synthesized file is about to declare another one in the same package
// — "Function 'main' already declared". Every CLI tool is package main,
// so without this no CLI tool could have tests at all.
//
// Rename the program's own main so the synthesized entry point is the
// only one. This matches what `go test` DOES for package main: the test
// binary's entry is the generated main, and the program's main is
// compiled but never called. Go achieves that by compiling the package
// as a library and putting its testmain in a separate package; renaming
// reaches the same observable behaviour without the package-architecture
// change, which is the trade recorded here deliberately.
//
// The chosen name is not a legal Goo identifier, so it can never
// collide with a user declaration.
//
// A test calling `main()` by name resolves to the SYNTHESIZED entry
// rather than the program's own, which Go would not do. That costs
// nothing observable, because calling `main()` is already broken in
// Goo everywhere: it fails module verification with "Incorrect number
// of arguments passed to called function" in an ORDINARY build too,
// since codegen gives the entry an i32 return that no call site
// expects. Verified against a plain `goo build` with no test mode
// involved — a pre-existing defect this rename neither causes nor
// worsens. Ledgered separately.
static bool rename_program_main(ASTNode* const* asts, size_t nfiles) {
    for (size_t fi = 0; fi < nfiles; fi++) {
        if (!asts[fi] || asts[fi]->type != AST_PROGRAM) {
            continue;
        }
        for (ASTNode* d = ((ProgramNode*)asts[fi])->decls; d; d = d->next) {
            if (d->type != AST_FUNC_DECL) {
                continue;
            }
            FuncDeclNode* f = (FuncDeclNode*)d;
            if (!f->name || f->receiver || strcmp(f->name, "main") != 0) {
                continue;
            }
            char* renamed = driver_str_dup("main.program");
            if (!renamed) {
                diag_emit(DIAG_ERROR, kNoPos, NULL, NULL, "out of memory preparing the test entry point");
                return false;
            }
            free(f->name);
            f->name = renamed;
        }
    }
    return true;
}

// Grow the three parallel arrays by one. On a realloc failure the
// ORIGINAL pointer is still live, so assign through a temporary —
// writing straight into sources/lexers/asts would lose every file
// already parsed and leak all of it.
static bool grow_entry_arrays(Compilation* c) {
    char** grown_sources = realloc(c->sources, (c->nfiles + 1) * sizeof(char*));
    if (grown_sources) {
        c->sources = grown_sources;
    }
    Lexer** grown_lexers = grown_sources ? realloc(c->lexers, (c->nfiles + 1) * sizeof(Lexer*)) : NULL;
    if (grown_lexers) {
        c->lexers = grown_lexers;
    }
    ASTNode** grown_asts = grown_lexers ? realloc(c->asts, (c->nfiles + 1) * sizeof(ASTNode*)) : NULL;
    if (grown_asts) {
        c->asts = grown_asts;
    }
    return grown_asts != NULL;
}

// Parses `testmain_src` as one more file of the entry package. Takes ownership
// of the buffer on each path.
static bool append_test_main(Compilation* c, char* testmain_src) {
    if (!grow_entry_arrays(c)) {
        free(testmain_src);
        diag_emit(DIAG_ERROR, kNoPos, NULL, NULL, "out of memory generating _testmain.goo");
        return false;
    }

    // The source buffer joins `sources` so compilation_free frees it. No
    // lexer: parse_input builds its own, which is why the package path
    // (parse of an imported package's files) sets none either.
    c->sources[c->nfiles] = testmain_src;
    c->lexers[c->nfiles]  = NULL;
    c->asts[c->nfiles]    = NULL;

    // A string literal has static storage duration, so it outlives every
    // Position that parse_input stamps this pointer into. The real files
    // must strdup their names because those are built at runtime.
    ast_root = NULL;
    if (parse_input(testmain_src, kTestMainName) != 0 || !ast_root) {
        // Generated source that will not parse is a compiler bug, not a
        // user error, so point at the flag that shows the text.
        diag_emit(DIAG_ERROR, kNoPos, NULL, NULL, "failed to parse the synthesized _testmain.goo "
                        "(re-run with --emit-testmain to see it)");
        c->nfiles++;   // the slot is owned now; let compilation_free free it
        return false;
    }
    c->asts[c->nfiles] = ast_root;
    ast_root = NULL;
    c->nfiles++;

    if (c->options->emit_ast) {
        printf("=== AST (%s) ===\n", kTestMainName);
        ast_print(c->asts[c->nfiles - 1], 0);
        printf("\n");
    }
    return true;
}

// Adds the synthesized test entry point to the entry package. Sets
// c->finished when `goo test` has no more to do.
bool make_test_program(Compilation* c) {
    CompilerOptions* options = c->options;
    if (!has_test_file(options)) {
        report_no_test_files(options);
        // No binary was emitted, so there is nothing to exec. Without
        // this, main() sees success && run_after_compile and tries to run
        // the empty file mkstemp created for the temp output path
        // ("Permission denied", exit 127).
        options->run_after_compile = false;
        c->finished = true;
        return true;
    }

    TestList tests = {0};
    if (!collect_tests(c, &tests) || !rename_program_main(c->asts, c->nfiles)) {
        return false;
    }

    // Synthesize _testmain.goo and parse it as ONE MORE FILE of the entry
    // package — the operation PR #226 made ordinary. It is never written to
    // disk; --emit-testmain prints it.
    //
    // This must happen before type_checker_new(), because the
    // marker-seeding loop walks every asts[] entry for its imports and the
    // generated file is what imports "testing".
    const char* pkg_name = ((ProgramNode*)c->asts[0])->package_name;
    char* testmain_src = test_discovery_build_main(pkg_name ? pkg_name : "main",
                                                   &tests);
    test_list_free(&options->tests);
    options->tests = tests;
    if (!testmain_src) {
        diag_emit(DIAG_ERROR, kNoPos, NULL, NULL, "out of memory generating _testmain.goo");
        return false;
    }

    if (options->emit_testmain) {
        fputs(testmain_src, stdout);
        free(testmain_src);
        options->run_after_compile = false;
        c->finished = true;
        return true;
    }
    return append_test_main(c, testmain_src);
}
