// Goo Compiler Driver
// This is the main entry point for the Goo compiler

#include <libgen.h>
#include <stdbool.h>
#include <stdint.h>   // SIZE_MAX, for the driver_read_file growth bound
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "ast.h"
#include "codegen.h"
#include "diagnostic.h"
#include "freestanding.h"
#include "json_writer.h"
#include "lexer.h"
#include "parser.h"
#include "program_dump.h"
#include "qir_ownership.h"
// #include "errors/error.h"  // TODO: Update to use new error API
#include "src/ast/directives.h"
#include "src/codegen/backend.h"
#include "src/codegen/generator.h"
#include "src/codegen/interfaces.h"
#include "src/codegen/no_heap.h"
#include "src/codegen/package_values.h"
#include "test_discovery.h"
#include "token.h"
#include "types.h"
#include "src/compiler/goo_internal.h"

static bool compile_file(const char* filename, CompilerOptions* options);

int main(int argc, char* argv[]) {
    // P5.3: subcommand dispatch BEFORE getopt — GNU getopt permutes argv, so
    // a bare-word argv[1] must be claimed here or `goo run prog.goo -v`
    // would steal -v from the program. Legacy flag-form invocations
    // (argv[1] starts with '-' or is a filename) fall through untouched.
    GooMode mode = GOO_MODE_LEGACY;
    if (argc >= 2) {
        if (strcmp(argv[1], "help") == 0) {
            print_usage(stdout, argv[0]);
            return 0;
        }
        if (strcmp(argv[1], "version") == 0) {
            print_version();
            return 0;
        }
        if (strcmp(argv[1], "build") == 0 || strcmp(argv[1], "run") == 0 ||
            strcmp(argv[1], "test") == 0) {
            mode = (argv[1][0] == 'b') ? GOO_MODE_BUILD
                 : (argv[1][0] == 'r') ? GOO_MODE_RUN
                                        : GOO_MODE_TEST;
            // Shift the subcommand out so getopt sees a conventional argv.
            argv[1] = argv[0];
            argv++;
            argc--;
        }
    }

    // Parse command line arguments
    CompilerOptions* options = parse_arguments(argc, argv, mode);
    if (!options) {
        return 1;
    }
    
    // Initialize error handling system
    // error_init(); // TODO: Update to use new error API
    
    // Compile the input file
    bool success = compile_file(options->input_file, options);

    // P5.1: -r (and `goo run`) runs the compiled program and goo's exit code
    // becomes the program's (compile errors keep exiting 1, before any run
    // is attempted).
    int exit_code = success ? 0 : 1;
    if (success && options->run_after_compile && !options->emit_llvm_ir) {
        exit_code = (options->sim && (options->mode == GOO_MODE_TEST))
            ? run_sim_tests(options)
            : options->sim
            ? run_sim_program(options)
            : run_program(options->output_file, options->run_args,
                          options->run_arg_count, options->verbose);
    }

    // A refused or failed --emit-qasm3 run must not leave the -o file of an
    // earlier run: it would pass for this run's circuit.
    if (!success && options->emit_qasm3 && !options->delete_output_after_run &&
        options->output_file != NULL) {
        unlink(options->output_file);
    }

    // P5.3: `goo run` compiles to a mkstemp temp binary; remove it even on
    // compile failure (mkstemp already created the empty file).
    if (options->delete_output_after_run) {
        unlink(options->output_file);
    }

    // Cleanup
    free(options->output_file);
    if (options->link_libs) {
        for (int i = 0; i < options->link_lib_count; i++) {
            free(options->link_libs[i]);
        }
        free(options->link_libs);
    }
    free(options->linker);
    free(options->target_cpu);
    free(options->sim_faults);
    free(options->sim_trace_dir);
    test_list_free(&options->tests);
    if (options->link_flags) {
        for (int i = 0; i < options->link_flag_count; i++) {
            free(options->link_flags[i]);
        }
        free(options->link_flags);
    }
    free(options);

    diag_free_sources();
    // error_cleanup(); // TODO: Update to use new error API

    return exit_code;
}

char* driver_read_file(const char* filename) {
    FILE* file = fopen(filename, "r");
    if (!file) {
        diag_emit(DIAG_ERROR, kNoPos, NULL, NULL, "Cannot open file: %s", filename);
        return NULL;
    }
    
    // A pipe or a FIFO has no size, so ftell returns -1 and cannot size the
    // buffer. Read to EOF instead, and grow the buffer as the data arrives.
    size_t cap = 4096;
    size_t len = 0;
    char* buffer = malloc(cap + 1u);
    if (!buffer) {
        fclose(file);
        diag_emit(DIAG_ERROR, kNoPos, NULL, NULL, "Out of memory reading file: %s", filename);
        return NULL;
    }

    for (;;) {
        if (len == cap) {
            if (cap > SIZE_MAX / 2 - 1) {
                free(buffer);
                fclose(file);
                fprintf(stderr, "Error: Out of memory reading file: %s\n", filename);
                return NULL;
            }
            size_t new_cap = cap * 2u;
            char* grown = realloc(buffer, new_cap + 1u);
            if (!grown) {
                free(buffer);
                fclose(file);
                fprintf(stderr, "Error: Out of memory reading file: %s\n", filename);
                return NULL;
            }
            buffer = grown;
            cap = new_cap;
        }
        // fread returns a short count only at EOF or on error, so a zero
        // count ends the loop. ferror below tells the two apart.
        size_t want = cap - len;
        size_t n = fread(buffer + len, 1, want, file);
        len += n;
        if (n < want) { break; }
    }

    if (ferror(file)) {
        free(buffer);
        fclose(file);
        fprintf(stderr, "Error: Cannot read file: %s\n", filename);
        return NULL;
    }

    GOO_ASSERT(len <= cap); // the loop only grows len up to cap
    buffer[len] = '\0';
    fclose(file);
    return buffer;
}

char* get_output_filename(const char* input_file, const char* output_file,
                          const char* ext) {
    if (output_file) {
        return xstrdup(output_file);
    }

    // Generate default output name
    char* base = xstrdup(input_file);
    char* dot = strrchr(base, '.');
    // Accept both Goo's own `.goo` and real Go's `.go` so the compiler can be
    // pointed at actual Go source files (Go-compatibility). Strip either so
    // `foo.go`/`foo.goo` default to `foo<ext>` (".out" executable, ".ll" IR).
    if (dot && (strcmp(dot, ".goo") == 0 || strcmp(dot, ".go") == 0)) {
        *dot = '\0';
    }

    char* result = xmalloc(strlen(base) + strlen(ext) + 1);
    sprintf(result, "%s%s", base, ext);

    free(base);
    return result;
}

// A local strdup — house idiom (see import_resolver.c, ast/*.c)
// rather than POSIX strdup, to avoid -std=c23 feature-macro friction.
char* driver_str_dup(const char* str) {
    if (!str) return NULL;
    size_t len = strlen(str);
    char* dup = malloc(len + 1);
    if (dup) memcpy(dup, str, len + 1);
    return dup;
}

// stdlib Phase 0 (Task 4): type-check and codegen every resolved package (in
// topological, leaves-first order) INTO THE SHARED module. Each package's
// top-level (non-method) functions land under a mangled symbol
// goo_pkg__<path>__<name> (see function_codegen.c) and its A-Z top-level symbols
// are published into pkg->exports. The type checker binds the name of the package in
// each file that imports it. Returns true on success. With zero resolved packages the
// caller never invokes this, keeping the no-import path identical.
static bool compile_resolved_packages(PkgGraph* g, TypeChecker* checker,
                                      CodeGenerator* codegen) {
    for (size_t i = 0; i < g->ordered_count; i++) {
        PkgEntry* e = g->ordered[i];
        Package* p = type_checker_add_package(checker, e->import_path, e->name);
        if (!p) {
            diag_emit(DIAG_ERROR, kNoPos, NULL, NULL, "out of memory registering package \"%s\"",
                    e->import_path);
            return false;
        }

        // Codegen finds the signature of each function in the scope of the package, so
        // the package stays current until its last file is compiled.
        const PackageOuter outer = codegen_enter_package(codegen, checker, p);
        bool ok = type_check_package(checker, p, e->asts, e->ast_count);

        // Forward-reference pre-pass ACROSS THE WHOLE PACKAGE, before any file's
        // bodies are emitted.
        //
        // codegen_generate_unit runs this same pre-pass over the decls of each
        // file before the bodies of that file, which is what lets a call resolve a function
        // defined later in the SAME file (call sites bind via
        // LLVMGetNamedFunction). Across files that is not enough: emitting a.go
        // fully before b.go means a.go's bodies look up a prototype that b.go
        // has not created yet, and a genuine cross-file call fails codegen with
        // "Undefined identifier" even though it type-checked cleanly. Hoisting
        // the pre-pass over every file first is the codegen-level counterpart of
        // type_check_package running each pass over all files.
        //
        // Idempotent, so the per-file call inside codegen_generate_unit is
        // harmless: codegen_predeclare_function guards on LLVMGetNamedFunction
        // and skips a symbol that already exists. Runs while current_package is
        // still set, which is what package-prefixes each symbol.
        for (size_t fi = 0; ok && fi < e->ast_count; fi++) {
            ProgramNode* fprog = (ProgramNode*)e->asts[fi];
            ok = codegen_predeclare_functions(codegen, checker, fprog->decls);
        }
        ok = ok && codegen_collect_init_functions(codegen, checker, e->asts, e->ast_count);

        // The same hoist for package-level const and var declarations: a
        // function in a.go may use a const that b.go declares, and the name
        // exists in codegen only once its declaration is generated. They are
        // generated in the type checker's dependency order, across the
        // files, so a const may also name a const that a later file
        // declares. Each file is recorded, so codegen_generate_unit below
        // skips what this call emitted.
        if (ok) {
            ok = codegen_generate_unit_value_decls(codegen, checker, e->asts, e->ast_count);
        }

        // Then emit the functions.
        ok = ok && codegen_generate_unit(codegen, checker, e->asts, e->ast_count);
        ok = ok && codegen_finish_package_start(codegen, checker, &e->start);
        codegen_leave_package(codegen, checker, outer);
        if (!ok) {
            diag_emit(DIAG_ERROR, kNoPos, NULL, NULL, "failed to compile package \"%s\"",
                    e->import_path);
            return false;
        }
        // P6 M1 (comptime-wall lift): transfer this package's AST ownership from
        // the graph to its Package. pkg_graph_free (package_graph.c) runs right after this
        // function, BEFORE main is type-checked/codegen'd — but a comptime-param
        // package function's template FuncDecl (reachable via an export copy's
        // func_decl_node) must survive until main's monomorphizer emits its
        // instances. The Package outlives codegen (freed at type_checker_free),
        // so parking the AST there keeps that template alive; nulling e->ast
        // makes pkg_graph_free skip it (no double free). Non-comptime imports
        // are unaffected — they simply keep their (now Package-owned) AST alive
        // a little longer, freed once at the same final teardown.
        // The file-name array moves WITH the ASTs, never separately: the
        // Positions inside those ASTs hold these exact pointers.
        p->owned_asts = e->asts;
        p->owned_ast_count = e->ast_count;
        p->owned_file_names = e->file_names;
        p->owned_file_name_count = e->ast_count;
        e->asts = NULL;
        e->file_names = NULL;
        e->ast_count = 0;
    }
    return true;
}

// P4.5: extract the directory component of the main .goo file's path, into a
// caller-owned fixed buffer (no heap allocation, so no free() is necessary).
// "foo.goo" (no slash) yields "." (the compiler's invocation directory);
// "dir/sub/foo.goo" yields
// "dir/sub"; a path starting with '/' preserves a leading "/" root.
static void compute_source_dir(const char* filename, char* out_buf, size_t out_size) {
    if (!filename || out_size == 0) return;
    const char* slash = strrchr(filename, '/');
    if (!slash) { snprintf(out_buf, out_size, "."); return; }
    size_t len = (size_t)(slash - filename);
    if (len == 0) { snprintf(out_buf, out_size, "/"); return; }
    if (len >= out_size) len = out_size - 1;
    memcpy(out_buf, filename, len);
    out_buf[len] = '\0';
}

// Is this one of a package's test files? The suffix set is Go's, extended with
// the .goo spelling — the same pair is_buildable_source gates on when
// `include_tests` is set (src/package/import_resolver.c), so the file set the
// resolver COLLECTS and the file set discovery SCANS cannot drift apart.
bool is_test_source_name(const char* fname) {
    if (!fname) return false;
    size_t fl = strlen(fname);
    return (fl >= 8 && memcmp(fname + fl - 8, "_test.go", 8) == 0) ||
           (fl >= 9 && memcmp(fname + fl - 9, "_test.goo", 9) == 0);
}

static void compilation_free(Compilation* c) {
#if LLVM_AVAILABLE
    if (c->codegen) {
        codegen_free(c->codegen);
    }
#endif
    if (c->checker) {
        type_checker_free(c->checker);
    }
    for (size_t i = 0; i < c->nfiles; i++) {
        if (c->asts[i]) {
            ast_node_free(c->asts[i]);
        }
        if (c->lexers[i]) {
            lexer_free(c->lexers[i]);
        }
        free(c->sources[i]);
    }
    free(c->asts);
    free(c->lexers);
    free(c->sources);
}

// --emit-tokens consumes the lexer, so the parse gets a new one.
static bool print_tokens(Compilation* c, size_t fi, const char* fname) {
    printf("=== TOKENS (%s) ===\n", fname);
    Token* token;
    while ((token = lexer_next_token(c->lexers[fi])) && token->type != TOKEN_EOF) {
        printf("%-15s %s\n", token_type_string(token->type),
               token->literal ? token->literal : "");
        token_free(token);
    }
    if (token) {
        token_free(token);
    }
    lexer_free(c->lexers[fi]);
    c->lexers[fi] = lexer_new(c->sources[fi], fname);
    return c->lexers[fi] != NULL;
}

// Reads, scans and parses one file of the entry package into slot `fi`.
static bool parse_entry_file(Compilation* c, size_t fi) {
    const CompilerOptions* options = c->options;
    const char* fname = options->input_files[fi];

    c->sources[fi] = driver_read_file(fname);
    if (!c->sources[fi]) {
        return false;
    }

    // Keyed by the same pointer string the lexer stamps into Positions,
    // so a type error in ANY file of the package finds its own text.
    // The bridge (lexer_bridge.c) does not register, because probes compile
    // that file by name, and the in-memory _testmain has no source to show.
    diag_register_source(fname, c->sources[fi], strlen(c->sources[fi]));

    if (options->verbose) {
        printf("Phase 1: Lexical analysis (%s)...\n", fname);
    }

    c->lexers[fi] = lexer_new(c->sources[fi], fname);
    if (!c->lexers[fi]) {
        return false;
    }

    if (options->emit_tokens && !print_tokens(c, fi, fname)) {
        return false;
    }

    if (options->verbose) {
        printf("Phase 2: Parsing (%s)...\n", fname);
    }

    current_lexer = c->lexers[fi];

    // ast_root is a bison global: snapshot into this file's slot and null
    // it, so the next file's parse cannot clobber a pointer we own.
    ast_root = NULL;
    if (parse_input(c->sources[fi], fname) != 0) {
        return false;
    }
    if (!ast_root) {
        diag_emit(DIAG_ERROR, kNoPos, NULL, NULL, "No AST generated");
        return false;
    }
    c->asts[fi] = ast_root;
    ast_root = NULL;
    if (!directives_apply(c->sources[fi], fname, c->asts[fi])) {
        return false;
    }

    if (options->emit_ast) {
        printf("=== AST (%s) ===\n", fname);
        ast_print(c->asts[fi], 0);
        printf("\n");
    }
    return true;
}

// Parse every file of the entry package. One file for `goo build x.goo`,
// N for `goo build .` — the SAME path either way, so the long-standing
// single-file form cannot drift away from the directory form.
static bool read_entry_files(Compilation* c) {
    const size_t nfiles = c->options->input_file_count;
    c->sources = calloc(nfiles, sizeof(char*));
    c->lexers  = calloc(nfiles, sizeof(Lexer*));
    c->asts    = calloc(nfiles, sizeof(ASTNode*));
    if (!c->sources || !c->lexers || !c->asts) {
        diag_emit(DIAG_ERROR, kNoPos, NULL, NULL, "out of memory reading input files");
        return false;
    }
    c->nfiles = nfiles;

    for (size_t fi = 0; fi < nfiles; fi++) {
        if (!parse_entry_file(c, fi)) {
            return false;
        }
    }
    return true;
}

// Program dump, parse stage: every file as parsed, no types, no plan.
// The compilation stops here, as for --dump-packages; the differential gates
// compare this output between front ends (scripts/frontend_diff.sh).
static bool write_parse_dump(Compilation* c) {
    const CompilerOptions* options = c->options;
    const char** dump_names = calloc(c->nfiles, sizeof(char*));
    if (!dump_names) {
        return false;
    }
    for (size_t fi = 0; fi < c->nfiles; fi++) {
        dump_names[fi] = fi < options->input_file_count ? options->input_files[fi] : kTestMainName;
    }
    int dump_rc = program_dump_write(stdout, c->asts, dump_names, c->nfiles, NULL, PROGRAM_DUMP_PARSE);
    free(dump_names);
    if (dump_rc != 0) {
        diag_emit(DIAG_ERROR, kNoPos, NULL, NULL, "%s", jw_error_message(dump_rc));
        return false;
    }
    return true;
}
#if LLVM_AVAILABLE

// Creates c->codegen and gives it the options that lowering and linking read.
static bool make_code_generator(Compilation* c) {
    const CompilerOptions* options = c->options;
    c->codegen = codegen_new(basename(options->output_file));
    CodeGenerator* codegen = c->codegen;
    if (!codegen) {
        return false;
    }

    // P3.10: opt_level travels on the codegen object itself (needed by both
    // codegen_optimize and the target-machine mapping inside
    // codegen_emit_executable) rather than being threaded through call sites.
    codegen->opt_level = options->opt_level;
    codegen->arc_releases = options->arc_releases;
    codegen->emit_qir = options->emit_qir ? 1 : 0;
    codegen->sim_link = options->sim ? 1 : 0;
    codegen->qir_sim_linked = (options->emit_llvm_ir || options->emit_qasm3 ||
                               options->emit_mlir || options->emit_sv) ? 0 : 1;

    // P3.11: link_libs/link_lib_count travel on the codegen object so
    // codegen_emit_executable's fork/execvp argv construction can append
    // them without changing that function's signature.
    codegen->link_libs = (const char**)options->link_libs;
    codegen->link_lib_count = (size_t)options->link_lib_count;
    codegen->linker = options->linker;
    codegen->link_flags = options->link_flags;
    codegen->link_flag_count = (size_t)options->link_flag_count;
    if ((options->target_cpu != NULL) &&
        !codegen_set_target_cpu(codegen, options->target_cpu)) {
        return false;
    }
    if (options->freestanding != NULL) {
        freestanding_select(codegen, options->freestanding);
    }
    // Before the first declaration, because lowering asks for the size of types.
    return codegen_initialize_target(codegen);
}

// stdlib Phase 0 (Task 4): if main imports non-shim packages, resolve+parse
// them (topological, leaves-first) and compile each INTO THIS module before
// main, so their exported functions exist under their mangled symbols. With
// no such imports the graph is empty, compile_resolved_packages' loop never
// runs, and main's codegen is byte-identical to the no-import path.
// (The entry ASTs are already in c->asts, so the walk clobbering global
// ast_root while parsing sub-packages is harmless.)
static bool compile_imported_packages(const Compilation* c) {
    PkgGraph pkg_graph;
    memset(&pkg_graph, 0, sizeof(pkg_graph));
    pkg_graph.source_dir = c->source_dir;
    bool pkgs_ok = true;
    for (size_t fi = 0; pkgs_ok && fi < c->nfiles; fi++) {
        pkgs_ok = (walk_program_imports(&pkg_graph,
                                        ((ProgramNode*)c->asts[fi])->imports) == 0);
    }
    if (pkgs_ok) {
        PkgEntry** start_order = pkg_graph_start_order(&pkg_graph);
        pkgs_ok = compile_resolved_packages(&pkg_graph, c->checker, c->codegen);
        for (size_t i = 0; pkgs_ok && i < pkg_graph.ordered_count; i++) {
            if (start_order[i]->start) {
                codegen_run_at_start(c->codegen, start_order[i]->start);
            }
        }
        free(start_order);
    }
    pkg_graph_free(&pkg_graph);
    return pkgs_ok;
}
#endif

// Phase 3, first part: the type checker, the output module and the packages
// that the entry package imports.
static bool make_checker(Compilation* c) {
    if (c->options->verbose) {
        printf("Phase 3: Type checking...\n");
    }

    c->checker = type_checker_new();
    if (!c->checker) {
        return false;
    }
    c->checker->refuse_extern_calls = c->options->sim && !c->options->sim_allow_extern;

#if LLVM_AVAILABLE
    // stdlib Phase 0 (Task 5): create the output module and compile the packages
    // main imports BEFORE main is type-checked, so main can resolve cross-package
    // selectors (e.g. mypkg.Double) against the real exported signatures that
    // package compilation publishes into pkg->exports.
    return make_code_generator(c) && compile_imported_packages(c);
#else
    return true;
#endif
}

// Phase 3: Type Checking (main). Runs AFTER package compilation so that a
// cross-package selector like `mypkg.Double(21)` resolves against the real
// exported signature published into pkg->exports. With no non-shim
// imports the package compilation is a no-op and this stays byte-identical.
static bool check_program(Compilation* c) {
    if (!type_check_program_files(c->checker, c->asts, c->nfiles)) {
        return false;
    }

    bool fpga_ok = true;
    if (c->options->check_fpga) {
        for (size_t fi = 0; fi < c->nfiles; fi++) {
            if (!fpga_check_program(c->checker, c->asts[fi], 1)) {
                fpga_ok = false;
            }
        }
    }
    return fpga_ok;
}

// Program dump, typed stage: every file as checked, type ids + the
// release plan of its functions. The compilation stops here -- the dump needs
// no LLVM and no output file.
static bool write_typed_dump(Compilation* c) {
    const CompilerOptions* options = c->options;
    const char** dump_names = calloc(c->nfiles, sizeof(char*));
    if (!dump_names) {
        return false;
    }
    for (size_t fi = 0; fi < c->nfiles; fi++) {
        dump_names[fi] = fi < options->input_file_count ? options->input_files[fi] : kTestMainName;
    }
    // Same plan codegen would build (codegen_generate_unit), built here so
    // the dump needs no output file. GOO_ARC_RELEASE=0
    // yields no plan, emitted as null -- the kill switch is visible
    // in the dump.
    codegen_analyze_unit(c->codegen, c->asts, c->nfiles);
    int dump_rc = program_dump_write(stdout, c->asts, dump_names, c->nfiles,
                                     c->codegen->release_plan, PROGRAM_DUMP_TYPED);
    free(dump_names);
    if (dump_rc != 0) {
        diag_emit(DIAG_ERROR, kNoPos, NULL, NULL, "%s", jw_error_message(dump_rc));
        return false;
    }
    return true;
}

// Phase 4: generates the code of the entry package into c->codegen.
static bool generate_code(const Compilation* c) {
    if (c->options->verbose) {
        printf("Phase 4: Code generation...\n");
    }

#if LLVM_AVAILABLE
    CodeGenerator* codegen = c->codegen;
    TypeChecker* type_checker = c->checker;
    bool main_cg_ok = true;
    for (size_t fi = 0; main_cg_ok && fi < c->nfiles; fi++) {
        main_cg_ok = codegen_predeclare_functions(codegen, type_checker,
                                                  ((ProgramNode*)c->asts[fi])->decls);
    }
    main_cg_ok = main_cg_ok && codegen_collect_init_functions(codegen, type_checker, c->asts, c->nfiles);
    // Const and var declarations of every file before any function body, in
    // dependency order, for the reason that compile_resolved_packages gives.
    if (main_cg_ok) {
        main_cg_ok = codegen_generate_unit_value_decls(codegen, type_checker, c->asts, c->nfiles);
    }
    main_cg_ok = main_cg_ok && codegen_generate_unit(codegen, type_checker, c->asts, c->nfiles);
    main_cg_ok = main_cg_ok && codegen_fill_interface_rows(codegen, type_checker);
    main_cg_ok = main_cg_ok && no_heap_check(codegen);
    if (c->options->freestanding != NULL) {
        main_cg_ok = main_cg_ok && freestanding_prepare(codegen, type_checker, c->asts, c->nfiles);
    }
    return main_cg_ok;
#else
    return true;
#endif
}
#if LLVM_AVAILABLE

static bool write_executable(const Compilation* c) {
    const CompilerOptions* options = c->options;
    if (!codegen_emit_executable(c->codegen, options->output_file)) {
        return false;
    }

    // Make executable
    chmod(options->output_file, 0755);

    if (options->verbose) {
        printf("Executable written to: %s\n", options->output_file);
    }
    return true;
}
#endif

// The optimiser, then the one output that the options select.
static bool write_output(const Compilation* c) {
#if LLVM_AVAILABLE
    const CompilerOptions* options = c->options;
    CodeGenerator* codegen = c->codegen;
    TypeChecker* type_checker = c->checker;

    codegen_drop_empty_accesses(codegen);

    // P3.10: run the new-PM optimization pipeline (no-op at opt_level 0 —
    // byte-identical contract) BEFORE either emit path, so --emit-llvm shows
    // the optimized IR too — that's how the differential (-O0 vs -O2 IR)
    // gate observes optimization actually happening.
    if (!codegen_optimize(codegen, options->opt_level)) {
        return false;
    }

    // P5.2: --emit-llvm writes the textual IR to the output path itself and
    // produces NO executable (pre-fix, an always-true conditional wrote the
    // ELF to the -o path and the IR to <path>.ll).
    if (options->emit_qasm3) {
        if (!codegen_emit_qasm3(codegen, type_checker, c->asts[0], options->output_file)) {
            return false;
        }
        if (options->verbose) {
            printf("OpenQASM 3.0 written to: %s\n", options->output_file);
        }
    } else if (options->emit_mlir) {
        if (!codegen_emit_mlir(codegen, type_checker, c->asts[0], options->output_file)) {
            return false;
        }
        if (options->verbose) {
            printf("CIRCT MLIR written to: %s\n", options->output_file);
        }
    } else if (options->emit_sv) {
        if (!codegen_emit_sv(codegen, type_checker, c->asts[0], options->output_file)) {
            return false;
        }
        if (options->verbose) {
            printf("SystemVerilog written to: %s\n", options->output_file);
        }
    } else if (options->emit_llvm_ir) {
        if (!codegen_emit_llvm_ir(codegen, options->output_file)) {
            return false;
        }
        if (options->verbose) {
            printf("LLVM IR written to: %s\n", options->output_file);
        }
    } else if (options->freestanding != NULL) {
        if (!codegen_emit_object_file(codegen, options->output_file)) {
            return false;
        }
        if (options->verbose) {
            printf("Object written to: %s\n", options->output_file);
        }
    } else {
        return write_executable(c);
    }
#else
    // Fallback: interpreter mode
    diag_emit(DIAG_WARNING, kNoPos, NULL, "Install LLVM to enable code generation",
              "LLVM not available, cannot generate native code");

    // For now, just validate the program
    if (c->options->verbose) {
        printf("Program validated successfully (interpreter mode)\n");
    }
#endif
    return true;
}

// The phases of one compilation, in order. A phase that returns false gave its
// message.
static bool run_phases(Compilation* c) {
    const CompilerOptions* options = c->options;
    if (!read_entry_files(c)) {
        return false;
    }
    if (options->mode == GOO_MODE_TEST) {
        const bool made = make_test_program(c);
        if (!made || c->finished) {
            return made;
        }
    }
    if (options->emit_ast_json) {
        return write_parse_dump(c);
    }
    // Hidden debug flag: walk the import graph from main and print the
    // resolved packages in topological order (leaves first), then "main".
    // It stops before type-checking/codegen — packages are not yet
    // fed into later phases (Tasks 4/5). The entry ASTs are already in
    // c->asts, so the walk clobbering global ast_root is harmless.
    if (options->dump_packages) {
        return dump_package_graph((ProgramNode*)c->asts[0], c->source_dir);
    }
    if (!make_checker(c) || !check_program(c)) {
        return false;
    }
    if (options->emit_program) {
        return write_typed_dump(c);
    }
    if (!generate_code(c)) {
        return false;
    }
    if (options->arc_releases.list) {
        c->options->run_after_compile = false;   // `goo --run`: codegen printed the list
        return true;
    }
    return write_output(c);
}

static bool compile_file(const char* filename, CompilerOptions* options) {
    if (options->verbose) {
        printf("Compiling %s...\n", filename);
    }

    // P4.5: computed once, used by both the --dump-packages walk and the
    // real package-compilation walk below.
    // For a DIRECTORY argument the directory itself is the source dir, so a
    // sibling `import "./p"` inside it resolves relative to the package, not to
    // the cwd. For a file argument this is the file's directory, unchanged.
    Compilation c = { .options = options };
    if (options->input_is_dir) {
        snprintf(c.source_dir, sizeof(c.source_dir), "%s", options->input_file);
    } else {
        compute_source_dir(filename, c.source_dir, sizeof(c.source_dir));
    }

    const bool ok = run_phases(&c);
    compilation_free(&c);
    return ok;
}
