// Goo Compiler Driver
// This is the main entry point for the Goo compiler

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdbool.h>
#include <stdint.h>   // SIZE_MAX, for the read_file growth bound
#include <unistd.h>
#include <getopt.h>
#include <libgen.h>
#include <errno.h>
#include <limits.h>   // PATH_MAX, for realpath on a directory entry package
#include <sys/stat.h>
#include <sys/wait.h>

#include "lexer.h"
#include "parser.h"
#include "ast.h"
#include "types.h"
#include "program_dump.h"
#include "json_writer.h"
#include "diagnostic.h"

// Name the synthesized `goo test` entry file carries through every phase
// (parse diagnostics, --emit-ast, the program dump).
static const char kTestMainName[] = "_testmain.goo";

// Driver-level messages (a missing file, a bad flag, out of memory) have no
// source position, so diag_emit prints them in the `goo: error:` form.
static const Position kNoPos = {0};
#include "codegen.h"
#include "freestanding.h"
#include "src/ast/directives.h"
#include "src/codegen/backend.h"
#include "src/codegen/generator.h"
#include "src/codegen/interfaces.h"
#include "src/codegen/no_heap.h"
#include "src/codegen/package_values.h"
// #include "errors/error.h"  // TODO: Update to use new error API
#include "runtime.h"
#include "import_resolver.h"
#include "test_discovery.h"
#include "sim_driver.h"
#include "sim_faults.h"
#include "sim_seed_run.h"
#include "qir_ownership.h"

// Compiler version. Every build passes -DGOO_VERSION="x.y.z", and the value
// has ONE source: src/compiler/version.bzl, which both the Makefile and Bazel
// read. There is no fallback literal on purpose. A fallback is a second copy
// of the version that can drift, and a build that forgot the define would
// print it without complaint.
#ifndef GOO_VERSION
#error "GOO_VERSION is not defined: build through make or bazel (src/compiler/version.bzl)"
#endif

// P5.3: invocation surface. LEGACY is the original `goo [options] <file>`
// flag form and must stay byte-compatible; BUILD/RUN are the Go-parity
// subcommands (`goo build`, `goo run`) dispatched on argv[1] before getopt
// ever sees the arguments.
typedef enum {
    GOO_MODE_LEGACY,
    GOO_MODE_BUILD,
    GOO_MODE_RUN,
    GOO_MODE_TEST,
} GooMode;

// Compiler options
typedef struct CompilerOptions {
    // Fields run from the widest to the narrowest, so the struct has no
    // padding worth the name (clang-tidy's Padding check).
    // The argument as written: a source file, or a DIRECTORY (`goo build .`,
    // `goo build ./cmd/tool`). Borrowed from argv.
    char* input_file;
    // The entry package's source files. For a file argument this is that one
    // file, so the single-file form runs through exactly the same machinery with
    // n == 1 rather than down a second code path — 473 goldens and the 13-row
    // cli_test all depend on the file form, and a parallel path is how the two
    // would drift. Owned when input_is_dir, else it points at &input_file.
    char** input_files;
    size_t input_file_count;
    char* output_file;
    char** link_libs;
    char* linker;         // --linker: overrides codegen's platform default
    char** link_flags;    // --link-flag: extra flags for that linker
    char* target_cpu;     // --target-cpu: CPU for the backend; NULL is generic
    ArcReleaseRange arc_releases;  // --arc-releases
    const FreestandingTarget* freestanding;  // --target: write one object; NULL is the host
    uint64_t sim_seed;        // --seed (default 1)
    uint64_t sim_seeds;       // --seeds, `goo test` only (default 1)
    uint64_t sim_first_seed;  // --first-seed, `goo test` only (default 1)
    char* sim_trace_dir;      // --trace-dir; NULL is ./goo-sim-traces
    char** run_args;      // P5.3: program args after `--` (borrowed from main's argv)
    // Which subcommand is running. The phases of compile_file branch on this for the
    // test-only paths (test-file inclusion, the no-tests exit, _testmain
    // synthesis); it used to be a parse_arguments parameter only.
    GooMode mode;
    int opt_level;
    int link_lib_count;
    int link_flag_count;
    int sim_workers;          // --sim-workers (default 8)
    int run_arg_count;
    bool input_is_dir;
    bool emit_llvm_ir;
    bool emit_qir;
    bool emit_qasm3;
    bool emit_mlir;
    bool emit_sv;
    bool check_fpga;
    bool emit_ast;
    bool emit_tokens;
    bool emit_ast_json;   // program dump, parse stage
    bool emit_program;    // program dump, typed stage (+ release plan)
    bool optimize;
    bool debug_info;
    bool verbose;
    bool run_after_compile;
    bool dump_packages;   // hidden debug flag: print import-graph in topo order
    // Hidden debug flag: print the synthesized _testmain.goo and exit 0. The
    // generated source is never written to disk, so without this a failure
    // inside it is a diagnostic pointing at a file nobody can open.
    bool emit_testmain;
    // --sim: link the deterministic simulator and run under one seed. The
    // *_set flags tell a flag the user wrote from its default.
    bool sim;
    bool sim_seed_set;
    bool sim_seeds_set;
    bool sim_first_seed_set;
    bool sim_workers_set;
    char* sim_faults;           // --fault: a list that sim_faults_parse accepts, or NULL
    uint64_t sim_stop_at;       // --power-cut-at: an operation of the disk, or 0
    TestList tests;             // `goo test`: the names of the tests
    bool sim_expect_deadlock;   // --expect=deadlock: the only value there is
    bool sim_allow_extern;      // --sim-allow-extern: accept calls of C functions
    bool delete_output_after_run;  // P5.3: `goo run` temp binary cleanup
} CompilerOptions;

// Forward declarations
static void print_usage(FILE* out, const char* program_name);
static void print_version(void);
static CompilerOptions* parse_arguments(int argc, char* argv[], GooMode mode);
static bool compile_file(const char* filename, CompilerOptions* options);
static char* read_file(const char* filename);
static char* get_output_filename(const char* input_file, const char* output_file,
                                 const char* ext);
static int run_program(const char* path, char** args, int arg_count, bool verbose);
static int run_sim_program(const CompilerOptions* options);
static int run_sim_tests(const CompilerOptions* options);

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

// P5.4: usage goes to stdout when explicitly requested (help subcommand,
// -h) and to stderr on error paths — stdout carries only requested output.
static void print_usage(FILE* out, const char* program_name) {
    fprintf(out, "Usage: %s [options] <input-file>\n", program_name);
    fprintf(out, "       %s build [options] <input-file>\n", program_name);
    fprintf(out, "       %s run [options] <input-file> [-- <program args...>]\n", program_name);
    fprintf(out, "       %s help | version\n", program_name);
    fputs("Subcommands:\n", out);
    fputs("  build                    Compile; executable named <stem> in the current directory\n", out);
    fputs("  run                      Compile to a temporary binary, run it (forwarding args\n", out);
    fputs("                           after --), exit with the program's exit code\n", out);
    fputs("Options:\n", out);
    fputs("  -o, --output <file>      Output file name (default: <input>.out, or <input>.ll with --emit-llvm)\n", out);
    fputs("  -O, --optimize <level>   Optimization level (0-3, default: 0)\n", out);
    fputs("  -g, --debug              Generate debug information\n", out);
    fputs("  -v, --verbose            Verbose output\n", out);
    fputs("  -r, --run                Run the program after compilation (exit code = program's)\n", out);
    fputs("  -l, --link <lib>         Link with library\n", out);
    fputs("  --linker <prog>          Program that links the executable (default: gcc)\n", out);
    fputs("  --link-flag <flag>       Extra flag for that linker (repeatable)\n", out);
    fprintf(out, "  --target <triple>        Write one object for a C kernel: no runtime, no main.\n"
                 "                           Known: %s\n", freestanding_target_names());
    fputs("  --target-cpu <cpu>       CPU to generate code for: an LLVM name such as haswell,\n"
          "                           or native for this machine (default: generic x86-64)\n", out);
    fputs("  --sim                    Link the deterministic simulator: one seed controls the run\n", out);
    fputs("  --seed <n>               With --sim: the seed (default 1)\n", out);
    fputs("  --seeds <n>              With --sim, goo test: run n seeds (1..1000000, default 1)\n", out);
    fputs("  --first-seed <n>         With --sim, goo test: the first of those seeds (default 1)\n", out);
    fputs("  --trace-dir <dir>        With --sim: where traces go (default ./goo-sim-traces)\n", out);
    fputs("  --sim-workers <n>        With --sim: simulated workers, 1..16 (default 8)\n", out);
    fputs("  --fault <list>           With --sim: faults that the seed selects, a list of\n"
          "                           " SIM_FAULT_NAMES "\n"
          "                           (kill and power-cut: goo test only)\n", out);
    fputs("  --power-cut-at <n>       With --fault=power-cut or kill: stop before disk operation n\n", out);
    fputs("  --expect deadlock        With --sim: a run succeeds when it ends in a deadlock\n", out);
    fputs("  --sim-allow-extern       With --sim: accept calls of C functions, which one seed\n"
          "                           does not control\n", out);
    fputs("  --emit-llvm              Emit LLVM IR instead of executable\n", out);
    fputs("  --emit-qir               Emit QIR 1.0 Adaptive Profile LLVM IR\n", out);
    fputs("  --emit-qasm3             Emit OpenQASM 3.0 circuit\n", out);
    fputs("  --emit-ast               Emit AST (for debugging)\n", out);
    fputs("  --emit-tokens            Emit tokens (for debugging)\n", out);
    fputs("  --emit-ast-json          Emit the parsed program as JSON (program dump, parse stage)\n", out);
    fputs("  --emit-program           Emit the typed program + release plan as JSON (program dump)\n", out);
    fputs("  --arc-releases <range>   Emit only the releases A..B of heap objects, or none; list\n"
          "                           prints them (to find a defect of the compiler)\n", out);
    fputs("  -h, --help               Show this help message\n", out);
    fputs("  --version                Show version information\n", out);
}

static void print_version(void) {
    printf("Goo Compiler v%s\n", GOO_VERSION);
    printf("Copyright (c) 2024 Goo Contributors\n");
#if LLVM_AVAILABLE
    printf("LLVM backend: enabled\n");
#else
    printf("LLVM backend: disabled (using interpreter mode)\n");
#endif
    // Which of the three builds is this? GOO_ASSERT, GOO_NEVER and GOO_ALWAYS
    // expand differently in each (include/goo_assert.h), and NOTHING ELSE
    // distinguishes the binaries from the outside: the assert format string
    // sits in .rodata of all three, because goo_assert_fail survives as an
    // unreferenced static at -O0. scripts/assert_corpus.sh reads this line to
    // refuse to report a clean sweep from a build whose asserts are compiled
    // out — a sweep that would otherwise check nothing and look identical to
    // one that checked everything.
#if defined(GOO_DEBUG)
    printf("asserts: on (GOO_DEBUG)\n");
#elif defined(GOO_COVERAGE)
    printf("asserts: off, GOO_NEVER/GOO_ALWAYS folded (GOO_COVERAGE)\n");
#else
    printf("asserts: off\n");
#endif
}

// --sim limits. They repeat the ones in src/runtime/sim/sim_main.c, which
// refuses a value outside them at run time; goo refuses it first, naming the
// flag.
#define SIM_DEFAULT_WORKERS 8
#define SIM_MAX_WORKERS 16U
#define SIM_MAX_SEEDS 1000000U
#define SIM_TRACE_DIR_MAX 256U
#define SIM_DEFAULT_TRACE_DIR "./goo-sim-traces"

// Parse an unsigned decimal flag value in [lo, hi]. Anything else, an empty
// string, a sign, trailing text or overflow, is one error that names the flag.
static bool parse_sim_number(const char* flag, const char* text, uint64_t lo, uint64_t hi,
                             uint64_t* out) {
    char* end = NULL;
    errno = 0;
    // strtoull accepts a leading '-' and wraps it, so refuse a non-digit first.
    bool digits = (text[0] >= '0') && (text[0] <= '9');
    uint64_t value = digits ? (uint64_t)strtoull(text, &end, 10) : 0U;
    if (!digits || (errno != 0) || (*end != '\0') || (value < lo) || (value > hi)) {
        diag_emit(DIAG_ERROR, kNoPos, NULL, NULL, "%s needs a number from %llu to %llu, got '%s'",
                  flag, (unsigned long long)lo, (unsigned long long)hi, text);
        return false;
    }
    *out = value;
    return true;
}

// Free an options block that parse_arguments gives up on.
static void goo_options_abort(CompilerOptions* options) {
    free(options->output_file);
    free(options->sim_trace_dir);
    free(options->sim_faults);
    free(options);
}

// A --sim flag without --sim, or a `goo test` flag on another command, is
// refused: the flag would otherwise do nothing and look as if it worked.
static bool check_sim_flags(const CompilerOptions* options, GooMode mode) {
    const char* orphan = options->sim_seed_set ? "--seed"
                       : options->sim_seeds_set ? "--seeds"
                       : options->sim_first_seed_set ? "--first-seed"
                       : options->sim_trace_dir ? "--trace-dir"
                       : options->sim_workers_set ? "--sim-workers"
                       : options->sim_faults ? "--fault"
                       : (options->sim_stop_at != 0U) ? "--power-cut-at"
                       : options->sim_expect_deadlock ? "--expect"
                       : options->sim_allow_extern ? "--sim-allow-extern" : NULL;
    if (!options->sim && (orphan != NULL)) {
        diag_emit(DIAG_ERROR, kNoPos, NULL, NULL, "%s needs --sim", orphan);
        return false;
    }
    const char* test_only = options->sim_seeds_set ? "--seeds"
                          : options->sim_first_seed_set ? "--first-seed" : NULL;
    if ((test_only != NULL) && (mode != GOO_MODE_TEST)) {
        diag_emit(DIAG_ERROR, kNoPos, NULL, NULL, "%s is for 'goo test' only", test_only);
        return false;
    }
    const bool stops = sim_faults_stop(options->sim_faults);
    if (stops && (mode != GOO_MODE_TEST)) {
        diag_emit(DIAG_ERROR, kNoPos, NULL, NULL,
                  "--fault: kill and power-cut are for 'goo test' only, because a test starts again after them");
        return false;
    }
    uint32_t faults = 0;
    const bool any = (options->sim_faults != NULL) && sim_faults_parse(options->sim_faults, &faults);
    if (any && (((faults >> (uint32_t)SIM_FAULT_TORN_BLOCK) & 1U) != 0U) &&
        (((faults >> (uint32_t)SIM_FAULT_POWER_CUT) & 1U) == 0U)) {
        diag_emit(DIAG_ERROR, kNoPos, NULL, NULL, "--fault: torn-block needs power-cut");
        return false;
    }
    if (!stops && (options->sim_stop_at != 0U)) {
        diag_emit(DIAG_ERROR, kNoPos, NULL, NULL, "--power-cut-at needs --fault=power-cut or --fault=kill");
        return false;
    }
    // `goo build --sim` runs nothing. The binary reads GOO_SIM_SEED,
    // GOO_SIM_TRACE_DIR and GOO_SIM_WORKERS when it runs, so these flags do
    // nothing here.
    const char* run_only = options->sim_seed_set ? "--seed"
                         : options->sim_trace_dir ? "--trace-dir"
                         : options->sim_workers_set ? "--sim-workers"
                         : options->sim_faults ? "--fault"
                         : options->sim_expect_deadlock ? "--expect" : NULL;
    if ((run_only != NULL) && (mode == GOO_MODE_BUILD)) {
        diag_emit(DIAG_ERROR, kNoPos, NULL, NULL,
                  "%s is for 'goo run' and 'goo test' only (a --sim binary reads its seed from the environment)",
                  run_only);
        return false;
    }
    return true;
}

// --target writes an object for a machine that is not this one. Nothing links it or
// runs it here, so an option about the host, the linker or a run is a mistake.
static bool check_target_flags(const CompilerOptions* options, GooMode mode) {
    if (options->freestanding == NULL) {
        return true;
    }
    const char* conflict = (mode == GOO_MODE_RUN) ? "'goo run'"
                         : (mode == GOO_MODE_TEST) ? "'goo test'"
                         : options->run_after_compile ? "--run"
                         : options->sim ? "--sim"
                         : options->emit_qir ? "--emit-qir"
                         : options->emit_qasm3 ? "--emit-qasm3"
                         : options->emit_mlir ? "--emit-mlir"
                         : options->emit_sv ? "--emit-sv"
                         : options->check_fpga ? "--check-fpga"
                         : (options->target_cpu != NULL) ? "--target-cpu"
                         : (options->link_lib_count > 0) ? "-l"
                         : (options->linker != NULL) ? "--linker"
                         : (options->link_flag_count > 0) ? "--link-flag" : NULL;
    if (conflict != NULL) {
        diag_emit(DIAG_ERROR, kNoPos, NULL, NULL, "--target cannot be used with %s", conflict);
        return false;
    }
    return true;
}

// --arc-releases=list stops before the output, so no program exists.
static bool check_arc_flags(const CompilerOptions* options, GooMode mode) {
    if (options->arc_releases.list && ((mode == GOO_MODE_RUN) || (mode == GOO_MODE_TEST))) {
        diag_emit(DIAG_ERROR, kNoPos, NULL, NULL,
                  "--arc-releases=list writes no program, so 'goo %s' cannot run it",
                  (mode == GOO_MODE_RUN) ? "run" : "test");
        return false;
    }
    return true;
}

static const struct option kLongOptions[] = {
    {"output", required_argument, 0, 'o'},
    {"optimize", required_argument, 0, 'O'},
    {"debug", no_argument, 0, 'g'},
    {"verbose", no_argument, 0, 'v'},
    {"run", no_argument, 0, 'r'},
    {"link", required_argument, 0, 'l'},
    {"linker", required_argument, 0, 0},
    {"link-flag", required_argument, 0, 0},
    {"target", required_argument, 0, 0},
    {"target-cpu", required_argument, 0, 0},
    {"arc-releases", required_argument, 0, 0},
    {"sim", no_argument, 0, 0},
    {"seed", required_argument, 0, 0},
    {"seeds", required_argument, 0, 0},
    {"first-seed", required_argument, 0, 0},
    {"trace-dir", required_argument, 0, 0},
    {"sim-workers", required_argument, 0, 0},
    {"fault", required_argument, 0, 0},
    {"power-cut-at", required_argument, 0, 0},
    {"expect", required_argument, 0, 0},
    {"sim-allow-extern", no_argument, 0, 0},
    {"emit-llvm", no_argument, 0, 0},
    {"emit-qir", no_argument, 0, 0},
    {"emit-qasm3", no_argument, 0, 0},
    {"emit-mlir", no_argument, 0, 0},
    {"emit-sv", no_argument, 0, 0},
    {"check-fpga", no_argument, 0, 0},
    {"emit-ast", no_argument, 0, 0},
    {"emit-tokens", no_argument, 0, 0},
    {"emit-ast-json", no_argument, 0, 0},
    {"emit-program", no_argument, 0, 0},
    {"dump-packages", no_argument, 0, 0},
    {"emit-testmain", no_argument, 0, 0},
    {"help", no_argument, 0, 'h'},
    {"version", no_argument, 0, 0},
    {0, 0, 0, 0}
};

// Each take_*_option function handles one group of long options. It returns
// true when `name` is in its group. Then *ok is false when it refused the
// value and gave a message.

// The options that select what the compiler writes.
static bool take_output_option(CompilerOptions* options, const char* name) {
    if (strcmp(name, "emit-llvm") == 0) {
        options->emit_llvm_ir = true;
    } else if (strcmp(name, "emit-qir") == 0) {
        options->emit_llvm_ir = true;
        options->emit_qir = true;
    } else if (strcmp(name, "emit-qasm3") == 0) {
        options->emit_qasm3 = true;
    } else if (strcmp(name, "emit-mlir") == 0) {
        options->emit_mlir = true;
    } else if (strcmp(name, "emit-sv") == 0) {
        options->emit_sv = true;
    } else if (strcmp(name, "check-fpga") == 0) {
        options->check_fpga = true;
    } else if (strcmp(name, "emit-ast") == 0) {
        options->emit_ast = true;
    } else if (strcmp(name, "emit-tokens") == 0) {
        options->emit_tokens = true;
    } else if (strcmp(name, "emit-ast-json") == 0) {
        options->emit_ast_json = true;
    } else if (strcmp(name, "emit-program") == 0) {
        options->emit_program = true;
    } else if (strcmp(name, "dump-packages") == 0) {
        options->dump_packages = true;
    } else if (strcmp(name, "emit-testmain") == 0) {
        options->emit_testmain = true;
    } else {
        return false;
    }
    return true;
}

static bool take_link_option(CompilerOptions* options, const char* name, const char* arg, bool* ok) {
    if (strcmp(name, "linker") == 0) {
        // An empty value would become an empty argv[0] and fail
        // inside execvp. Refuse it here, where the message can
        // name the option.
        if (arg[0] == '\0') {
            diag_emit(DIAG_ERROR, kNoPos, NULL, NULL, "--linker needs a value");
            *ok = false;
            return true;
        }
        free(options->linker);   // a repeated --linker: last wins
        options->linker = xstrdup(arg);
    } else if (strcmp(name, "link-flag") == 0) {
        // An empty value survives all the way to execvp as an
        // empty argv element, which the linker reports as an
        // unreadable file — and which the echoed link command
        // cannot show, because joining on spaces hides it.
        if (arg[0] == '\0') {
            diag_emit(DIAG_ERROR, kNoPos, NULL, NULL, "--link-flag needs a value");
            *ok = false;
            return true;
        }
        size_t flag_slots = (size_t)options->link_flag_count + 1U;
        options->link_flags = xrealloc(options->link_flags, flag_slots * sizeof(char*));
        options->link_flags[options->link_flag_count++] = xstrdup(arg);
    } else {
        return false;
    }
    return true;
}

static bool take_target_option(CompilerOptions* options, const char* name, const char* arg, bool* ok) {
    if (strcmp(name, "target") == 0) {
        options->freestanding = freestanding_target_find(arg);
        if (!options->freestanding) {
            diag_emit(DIAG_ERROR, kNoPos, NULL, NULL, "--target=%s: not a known target (known: %s)",
                      arg, freestanding_target_names());
            *ok = false;
        }
    } else if (strcmp(name, "target-cpu") == 0) {
        // An empty value would quietly mean the generic CPU, so a
        // script whose variable came out empty would get a
        // baseline build it never asked for.
        if (arg[0] == '\0') {
            diag_emit(DIAG_ERROR, kNoPos, NULL, NULL, "--target-cpu needs a value");
            *ok = false;
            return true;
        }
        free(options->target_cpu);   // a repeated --target-cpu: last wins
        options->target_cpu = xstrdup(arg);
    } else {
        return false;
    }
    return true;
}

static bool take_arc_option(CompilerOptions* options, const char* name, const char* arg, bool* ok) {
    if (strcmp(name, "arc-releases") != 0) {
        return false;
    }
    *ok = arc_release_range_parse(arg, &options->arc_releases);
    if (!*ok) {
        diag_emit(DIAG_ERROR, kNoPos, NULL, NULL,
                  "--arc-releases needs 'list', 'none' or a range A..B from 1, got '%s'", arg);
    }
    return true;
}

// The --sim flags whose value is a number.
static bool take_sim_number_option(CompilerOptions* options, const char* name, const char* arg, bool* ok) {
    if (strcmp(name, "seed") == 0) {
        *ok = parse_sim_number("--seed", arg, 0, UINT64_MAX, &options->sim_seed);
        options->sim_seed_set = *ok;
    } else if (strcmp(name, "seeds") == 0) {
        *ok = parse_sim_number("--seeds", arg, 1, SIM_MAX_SEEDS, &options->sim_seeds);
        options->sim_seeds_set = *ok;
    } else if (strcmp(name, "first-seed") == 0) {
        *ok = parse_sim_number("--first-seed", arg, 0, UINT64_MAX, &options->sim_first_seed);
        options->sim_first_seed_set = *ok;
    } else if (strcmp(name, "power-cut-at") == 0) {
        *ok = parse_sim_number("--power-cut-at", arg, 1, UINT64_MAX, &options->sim_stop_at);
    } else if (strcmp(name, "sim-workers") == 0) {
        uint64_t workers = 0;
        *ok = parse_sim_number("--sim-workers", arg, 1, SIM_MAX_WORKERS, &workers);
        if (*ok) {
            options->sim_workers = (int)workers;
            options->sim_workers_set = true;
        }
    } else {
        return false;
    }
    return true;
}

static bool take_sim_option(CompilerOptions* options, const char* name, const char* arg, bool* ok) {
    if (strcmp(name, "sim") == 0) {
        options->sim = true;
    } else if (strcmp(name, "sim-allow-extern") == 0) {
        options->sim_allow_extern = true;
    } else if (strcmp(name, "fault") == 0) {
        uint32_t set = 0;
        if (!sim_faults_parse(arg, &set)) {
            diag_emit(DIAG_ERROR, kNoPos, NULL, NULL,
                      "--fault takes a list of " SIM_FAULT_NAMES ", got '%s'", arg);
            *ok = false;
            return true;
        }
        free(options->sim_faults);   // a repeated --fault: last wins
        options->sim_faults = xstrdup(arg);
    } else if (strcmp(name, "expect") == 0) {
        if (strcmp(arg, "deadlock") != 0) {
            diag_emit(DIAG_ERROR, kNoPos, NULL, NULL,
                      "--expect takes one value, 'deadlock', got '%s'", arg);
            *ok = false;
            return true;
        }
        options->sim_expect_deadlock = true;
    } else if (strcmp(name, "trace-dir") == 0) {
        // sim_main.c refuses a directory of 256 bytes or more, and
        // the trace file name adds to it. Refuse here, where the
        // message can name the flag.
        if (arg[0] == '\0' || strlen(arg) >= SIM_TRACE_DIR_MAX) {
            diag_emit(DIAG_ERROR, kNoPos, NULL, NULL,
                      "--trace-dir needs a value shorter than %u bytes", SIM_TRACE_DIR_MAX);
            *ok = false;
            return true;
        }
        free(options->sim_trace_dir);   // a repeated --trace-dir: last wins
        options->sim_trace_dir = xstrdup(arg);
    } else {
        return false;
    }
    return true;
}

static bool apply_long_option(CompilerOptions* options, const char* name, const char* arg) {
    bool ok = true;
    if (take_output_option(options, name)
        || take_link_option(options, name, arg, &ok)
        || take_target_option(options, name, arg, &ok)
        || take_arc_option(options, name, arg, &ok)
        || take_sim_number_option(options, name, arg, &ok)
        || take_sim_option(options, name, arg, &ok)) {
        return ok;
    }
    if (strcmp(name, "version") == 0) {
        print_version();
        free(options);
        exit(0);
    }
    return true;
}

static bool apply_opt_level(CompilerOptions* options, const char* arg) {
    // Exactly one digit. atoi reads "=2" and "abc" as 0, and "2x" as 2, with no error.
    if ((arg[0] < '0') || (arg[0] > '3') || (arg[1] != '\0')) {
        diag_emit(DIAG_ERROR, kNoPos, NULL, NULL, "Invalid optimization level: %s", arg);
        return false;
    }
    options->opt_level = arg[0] - '0';
    options->optimize = (options->opt_level > 0);
    return true;
}

// Reads all the options. getopt leaves optind at the first other argument.
static bool read_options(CompilerOptions* options, int argc, char* argv[]) {
    int opt;
    int option_index = 0;

    while ((opt = getopt_long(argc, argv, "o:O:gvrl:h", kLongOptions, &option_index)) != -1) {
        // Read the getopt globals once, into locals. cppcheck cannot resolve
        // `struct option::name` or `optarg` (they come from a system header it
        // does not parse) and reports misra-config for every use, so each use
        // below would add a finding. Here it adds one per global.
        const char* arg = optarg;
        const char* long_name = (opt == 0) ? kLongOptions[option_index].name : NULL;
        bool ok = true;
        switch (opt) {
            case 0:
                ok = apply_long_option(options, long_name, arg);
                break;

            case 'o':
                options->output_file = xstrdup(arg);
                break;

            case 'O':
                ok = apply_opt_level(options, arg);
                break;

            case 'g':
                options->debug_info = true;
                break;

            case 'v':
                options->verbose = true;
                break;

            case 'r':
                options->run_after_compile = true;
                break;

            case 'l':
                options->link_libs = xrealloc(options->link_libs,
                                           (options->link_lib_count + 1) * sizeof(char*));
                options->link_libs[options->link_lib_count++] = xstrdup(arg);
                break;

            case 'h':
                print_usage(stdout, argv[0]);
                free(options);
                exit(0);

            default:
                print_usage(stderr, argv[0]);
                ok = false;
                break;
        }
        if (!ok) {
            return false;
        }
    }
    return true;
}

// Check for input file. `goo test` with no argument means the current
// directory, matching `go test`; every other mode still requires one.
static bool set_input_file(CompilerOptions* options, int argc, char* argv[]) {
    if (optind < argc) {
        options->input_file = argv[optind];
        return true;
    }
    if (options->mode != GOO_MODE_TEST) {
        diag_emit(DIAG_ERROR, kNoPos, NULL, NULL, "No input file specified");
        print_usage(stderr, argv[0]);
        return false;
    }
    options->input_file = ".";
    return true;
}

// A DIRECTORY argument makes the entry package multi-file (`goo build .`,
// `goo build ./cmd/tool`) — Go's unit of compilation. Expanded through the
// very same resolve_package_dir that `import "./p"` uses, so the entry
// package and an imported package can never disagree about which files
// belong to a package (see is_buildable_source, import_resolver.c).
static bool set_input_files(CompilerOptions* options) {
    struct stat st;
    if (stat(options->input_file, &st) == 0 && S_ISDIR(st.st_mode)) {
        PackageSource ps;
        if (resolve_package_dir_path(options->input_file,
                                     options->mode == GOO_MODE_TEST, &ps) != 0) {
            diag_emit(DIAG_ERROR, kNoPos, NULL, NULL, "no buildable source files in directory '%s'",
                    options->input_file);
            return false;
        }
        options->input_files = ps.files;      // ownership moves to options
        options->input_file_count = ps.file_count;
        options->input_is_dir = true;
        free(ps.name);
        free(ps.import_path);
    } else {
        // File form: n == 1 through the path that N files take.
        options->input_files = &options->input_file;
        options->input_file_count = 1;
        options->input_is_dir = false;
    }
    return true;
}

// P5.3: mode-specific argument handling.
static bool apply_mode_arguments(CompilerOptions* options, int argc, char* argv[]) {
    switch (options->mode) {
        case GOO_MODE_TEST:
            if (options->emit_llvm_ir || options->emit_qasm3) {
                diag_emit(DIAG_ERROR, kNoPos, NULL, NULL, "--emit-llvm/--emit-qasm3 cannot be combined with 'goo test'");
                return false;
            }
            // The test binary takes no arguments of its own in this cut (no
            // -run, no -v), so run_args stays empty. Deliberately NOT
            // `&argv[optind + 1]` like the run case: `goo test` with no
            // argument leaves optind == argc, and that expression would then
            // index one past the end of argv.
            options->run_args = NULL;
            options->run_arg_count = 0;
            options->run_after_compile = true;
            break;
        case GOO_MODE_RUN:
            if (options->emit_llvm_ir || options->emit_qasm3) {
                diag_emit(DIAG_ERROR, kNoPos, NULL, NULL, "--emit-llvm/--emit-qasm3 cannot be combined with 'goo run'");
                return false;
            }
            // Everything after the input file is the program's argv (the
            // `--` that getopt consumed guards program flags). Borrowed
            // pointers into main's argv — no copies to free.
            options->run_args = &argv[optind + 1];
            options->run_arg_count = argc - optind - 1;
            options->run_after_compile = true;
            break;
        case GOO_MODE_BUILD:
            if (optind + 1 < argc) {
                diag_emit(DIAG_ERROR, kNoPos, NULL, NULL, "unexpected argument '%s' after input file",
                        argv[optind + 1]);
                return false;
            }
            break;
        case GOO_MODE_LEGACY:
            break;
    }
    return true;
}

// The default output of `goo build`.
static bool set_build_output(CompilerOptions* options) {
    // Go's rule for `go build .`: a DIRECTORY build is named after
    // the directory, not after any file inside it. ".", "./" and a
    // trailing slash all have to become the real directory name,
    // which realpath resolves (resolve_package_dir_path,
    // import_resolver.c) — the resolved package's short name is
    // exactly that, so reuse it instead of re-deriving it here.
    const char* stem;
    char dir_stem[PATH_MAX];
    if (options->input_is_dir) {
        char resolved[PATH_MAX];
        const char* src = realpath(options->input_file, resolved)
                              ? resolved : options->input_file;
        const char* s = strrchr(src, '/');
        snprintf(dir_stem, sizeof(dir_stem), "%s",
                 (s && s[1]) ? s + 1 : src);
        stem = dir_stem;
    } else {
        const char* slash = strrchr(options->input_file, '/');
        stem = slash ? slash + 1 : options->input_file;
    }
    options->output_file = get_output_filename(stem, NULL, options->freestanding ? ".o" : "");
    // `goo build ./myapp` from the parent directory would name the
    // output "myapp" in the cwd — which is the package directory
    // itself. Go hits the identical collision and refuses with a
    // clear message; without this the linker leaks "cannot open
    // output file myapp: Is a directory" instead. Go's wording:
    //   go: build output "myapp" already exists and is a directory
    struct stat ost;
    if (options->output_file &&
        stat(options->output_file, &ost) == 0 && S_ISDIR(ost.st_mode)) {
        diag_emit(DIAG_ERROR, kNoPos, NULL, NULL,
                "build output \"%s\" already exists and is a directory",
                options->output_file);
        if (options->input_is_dir) {
            for (size_t i = 0; i < options->input_file_count; i++) {
                free(options->input_files[i]);
            }
            free(options->input_files);
        }
        return false;
    }
    return true;
}

// Generate default output filename if not specified. --emit-llvm writes
// IR only (P5.2), so its default is <stem>.ll, not the executable name.
// `goo build` is Go parity: bare <stem>, in the cwd (P5.3); `goo run`
// compiles to a temp binary that main() deletes after the run.
static bool set_default_output(CompilerOptions* options) {
    if (options->output_file) {
        return true;
    }
    switch (options->mode) {
        case GOO_MODE_BUILD:
            return set_build_output(options);
        case GOO_MODE_TEST:
            // Same shape as `goo run`: compile to a temp binary, execute
            // it, propagate its exit status, then remove it. The test
            // binary is never an artifact the user asked for.
        case GOO_MODE_RUN:
            // P5.3: `goo run` compiles to a temporary binary, deleted after the run. The
            // file has mode 0600: the linker truncates it in place, and
            // write_executable makes it 0755 before it is executed.
            options->output_file = backend_make_temp_file("goo-run-XXXXXX", 0);
            if (!options->output_file) {
                return false;
            }
            options->delete_output_after_run = true;
            break;
        case GOO_MODE_LEGACY:
            options->output_file = get_output_filename(options->input_file, NULL,
                                                       options->emit_qasm3 ? ".qasm"
                                                       : options->emit_mlir ? ".mlir"
                                                       : options->emit_sv ? ".sv"
                                                       : (options->emit_llvm_ir ? ".ll"
                                                          : options->freestanding ? ".o" : ".out"));
            break;
    }
    return true;
}

static CompilerOptions* parse_arguments(int argc, char* argv[], GooMode mode) {
    CompilerOptions* options = xcalloc(1, sizeof(CompilerOptions));
    if (!options) {
        diag_emit(DIAG_ERROR, kNoPos, NULL, NULL, "Out of memory");
        return NULL;
    }

    // Default values
    options->opt_level = 0;
    options->sim_seed = 1;
    options->sim_seeds = 1;
    options->sim_first_seed = 1;
    options->sim_workers = SIM_DEFAULT_WORKERS;
    options->mode = mode;

    if (!read_options(options, argc, argv)
        || !set_input_file(options, argc, argv)
        || !set_input_files(options)
        || !check_sim_flags(options, mode)
        || !check_target_flags(options, mode)
        || !check_arc_flags(options, mode)
        || !apply_mode_arguments(options, argc, argv)
        || !set_default_output(options)) {
        goo_options_abort(options);
        return NULL;
    }
    return options;
}

static char* read_file(const char* filename) {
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

static char* get_output_filename(const char* input_file, const char* output_file,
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

// ---------------------------------------------------------------------------
// Import-graph walk (Task 3, stdlib Phase 0)
//
// Before type-checking main, resolve every transitively-imported package,
// parse it, detect import cycles, and produce a topological (leaves-first)
// ordering. No type-checking/codegen of packages is wired here yet (Tasks
// 4/5): the walk is exercised via the hidden `--dump-packages` flag.
//
// The parser is global-state (lexer_bridge.c: parse_input is self-contained
// — its own lexer, state reset on entry, sets global `ast_root`). We snapshot
// `ast_root` immediately after each parse and detach it (ast_root = NULL) so a
// later parse can't clobber a package AST we already own. AST constructors
// str_dup every stored string, so each source buffer is independent of its
// AST; we nonetheless keep every buffer alive until the walk is torn down
// (belt-and-suspenders, per the task brief).
// ---------------------------------------------------------------------------

extern ASTNode* ast_root;

// Per-file static strdup — house idiom (see import_resolver.c, ast/*.c)
// rather than POSIX strdup, to avoid -std=c23 feature-macro friction.
static char* str_dup(const char* str) {
    if (!str) return NULL;
    size_t len = strlen(str);
    char* dup = malloc(len + 1);
    if (dup) memcpy(dup, str, len + 1);
    return dup;
}

// Tri-color state for cycle detection: unvisited -> in-progress -> done.
typedef enum { PKG_UNVISITED = 0, PKG_IN_PROGRESS = 1, PKG_DONE = 2 } PkgState;

typedef struct {
    char* import_path;   // registry key: canonical_import_path (owned)
    char* name;          // package short name (owned)
    // One parsed ProgramNode per FILE of the package (owned). A package is the
    // union of its files, and each file is parsed separately under its own real
    // filename — the filename reaches every diagnostic raised while checking
    // that file, so it must be the true path, not the import path.
    //
    // An ARRAY, deliberately not a ->next chain: ast_node_free recurses into
    // ->next (ast.c), so chaining these roots would make the per-element
    // teardown in pkg_graph_free a double free.
    ASTNode** asts;
    size_t ast_count;
    // The source path each of those ASTs was parsed under (owned, same length
    // as asts). Every Position inside asts[i] stores file_names[i] BY POINTER,
    // so these must live exactly as long as the ASTs — they are transferred to
    // the Package together with them (see Package.owned_file_names, types.h).
    char** file_names;
    PkgState state;
    bool started;           // placed in the start order (pkg_graph_start_order)
#if LLVM_AVAILABLE
    LLVMValueRef start;     // its start function, or NULL when it needs none
#endif
} PkgEntry;

typedef struct {
    PkgEntry** entries;     // registry: one per unique import path
    size_t entry_count;
    size_t entry_cap;

    PkgEntry** ordered;     // topological finish order (leaves first)
    size_t ordered_count;

    char** sources;         // every source buffer, freed at teardown
    size_t source_count;
    size_t source_cap;

    // P4.5: the main .goo file's directory, threaded down to every
    // resolve_import() call in this walk (walk_import, below) so "./name"
    // and bare-name-fallback imports can resolve relative to it. NOT owned
    // by PkgGraph — points into a buffer that outlives the walk (a stack
    // buffer in Compilation); NULL when no source-dir context applies.
    const char* source_dir;
} PkgGraph;

static PkgEntry* pkg_graph_find(PkgGraph* g, const char* import_path) {
    for (size_t i = 0; i < g->entry_count; i++) {
        if (strcmp(g->entries[i]->import_path, import_path) == 0) {
            return g->entries[i];
        }
    }
    return NULL;
}

static PkgEntry* pkg_graph_add(PkgGraph* g, const char* import_path) {
    if (g->entry_count == g->entry_cap) {
        size_t new_cap = g->entry_cap ? g->entry_cap * 2 : 4;
        PkgEntry** grown = realloc(g->entries, new_cap * sizeof(PkgEntry*));
        if (!grown) return NULL;
        g->entries = grown;
        g->entry_cap = new_cap;
    }
    PkgEntry* e = xcalloc(1, sizeof(PkgEntry));
    if (!e) return NULL;
    e->import_path = str_dup(import_path);
    if (!e->import_path) { free(e); return NULL; }
    e->state = PKG_UNVISITED;
    g->entries[g->entry_count++] = e;
    return e;
}

// Keep a source buffer alive for the lifetime of the walk.
static int pkg_graph_keep_source(PkgGraph* g, char* buf) {
    if (g->source_count == g->source_cap) {
        size_t new_cap = g->source_cap ? g->source_cap * 2 : 4;
        char** grown = realloc(g->sources, new_cap * sizeof(char*));
        if (!grown) return -1;
        g->sources = grown;
        g->source_cap = new_cap;
    }
    g->sources[g->source_count++] = buf;
    return 0;
}

static int pkg_graph_append_ordered(PkgGraph* g, PkgEntry* e) {
    // ordered never exceeds entry_count; entries[] is already grown, so a
    // parallel array of the same capacity is safe to (re)allocate lazily.
    PkgEntry** grown = realloc(g->ordered, (g->ordered_count + 1) * sizeof(PkgEntry*));
    if (!grown) return -1;
    g->ordered = grown;
    g->ordered[g->ordered_count++] = e;
    return 0;
}

static void pkg_graph_free(PkgGraph* g) {
    for (size_t i = 0; i < g->entry_count; i++) {
        PkgEntry* e = g->entries[i];
        if (!e) continue;
        // Per-file ASTs, each an independent root — see PkgEntry.asts. Slots
        // still owned by the graph are freed here; slots whose ownership moved
        // to the Package (compile_resolved_packages) were nulled there.
        for (size_t a = 0; a < e->ast_count; a++) {
            if (e->asts[a]) ast_node_free(e->asts[a]);
            if (e->file_names) free(e->file_names[a]);
        }
        free(e->asts);
        free(e->file_names);
        free(e->import_path);
        free(e->name);
        free(e);
    }
    free(g->entries);
    free(g->ordered);
    for (size_t i = 0; i < g->source_count; i++) free(g->sources[i]);
    free(g->sources);
    memset(g, 0, sizeof(*g));
}

// concat_package_sources lived here. It joined a package's files into one
// buffer so a single parse could cover them all. It was never able to work:
// parser.y's `program` rule admits exactly one package_clause, so any package
// of more than one file failed on the second file's clause. It also destroyed
// diagnostic positions, which is why it is deleted rather than repaired —
// walk_import now parses each file under its own real filename.

// `path` without the parts that do not change the directory: "." and an empty part.
// "./a//b/" gives "./a/b", because "./" at the start says that the path is local. The
// caller frees the result.
static char* clean_import_path(const char* path) {
    char* clean = xcalloc(strlen(path) + 1U, sizeof(char));
    char* parts = xstrdup(path);
    char* rest = NULL;
    char* out = clean;
    const char* separator = (strncmp(path, "./", 2U) == 0) ? "./" : "";
    const char* part = strtok_r(parts, "/", &rest);
    while (part) {
        if (strcmp(part, ".") != 0) {
            out = stpcpy(stpcpy(out, separator), part);
            separator = "/";
        }
        part = strtok_r(NULL, "/", &rest);
    }
    if (out == clean) {
        // The path has no part that names a directory. The resolver reports it.
        (void)stpcpy(clean, path);
    }
    free(parts);
    return clean;
}

// The path that identifies the package of an import. One directory has one path, in
// every file that imports it: `p` and `./p` are the same package, and so are
// `unicode/utf8` and `utf8`. "./" stays only when the bare path means a standard
// package, so a user directory `strings` is "./strings". The caller frees the result.
static char* canonical_import_path(const char* path) {
    char* clean = clean_import_path(path);
    const char* identity = clean;
    if (strncmp(clean, "./", 2U) != 0) {
        identity = normalize_import_path(clean);
    } else if (clean[2] != '\0') {
        const char* bare = &clean[2];
        PackageSource standard;
        bool is_standard = type_checker_is_shim_import(bare);
        if (!is_standard && (resolve_import(bare, NULL, &standard) == 0)) {
            package_source_free(&standard);
            is_standard = true;
        }
        identity = is_standard ? clean : bare;
    } else {
        // "./" stays, and the resolver reports it.
    }
    char* result = xstrdup(identity);
    free(clean);
    return result;
}

static int walk_import(PkgGraph* g, const ImportSpecNode* spec);

// Walks every import spec of one file, and records in each spec which package it names.
static int walk_program_imports(PkgGraph* g, ASTNode* imports) {
    for (ASTNode* imp = imports; imp; imp = imp->next) {
        if (imp->type != AST_IMPORT_SPEC) continue;
        ImportSpecNode* spec = (ImportSpecNode*)imp;
        // `strings` has a source package, so it is not a shim import, although the
        // compiler still implements a part of its functions.
        if (!spec->path || type_checker_is_shim_import(spec->path)) continue;
        spec->package_path = canonical_import_path(spec->path);
        if (walk_import(g, spec) != 0) return -1;
    }
    return 0;
}

// Resolve, parse, and topologically place the package of `spec`. Returns 0 on success,
// -1 on cycle / resolve / parse failure (message already printed to stderr).
static int walk_import(PkgGraph* g, const ImportSpecNode* spec) {
    const char* import_path = spec->package_path;
    PkgEntry* existing = pkg_graph_find(g, import_path);
    if (existing) {
        if (existing->state == PKG_DONE) return 0;        // diamond: already placed
        if (existing->state == PKG_IN_PROGRESS) {
            diag_emit(DIAG_ERROR, kNoPos, NULL, NULL,
                    "import cycle detected involving package \"%s\"",
                    spec->path);
            return -1;
        }
    }

    PkgEntry* e = pkg_graph_add(g, import_path);
    if (!e) { diag_emit(DIAG_ERROR, kNoPos, NULL, NULL, "out of memory resolving imports"); return -1; }
    e->state = PKG_IN_PROGRESS;

    // P4.5 review fix: a ".." segment is an explicit rejection, not a
    // resolve — pre-fix, "../pkg" fell through the bare-name tiers and
    // opendir'd <gooroot>/../pkg and <source_dir>/../pkg, escaping both
    // roots (verified by the review). Go rejects ".." in import paths
    // outright; so do we. Checked segment-wise so a package legitimately
    // named "a..b" (weird but not traversal) is unaffected.
    {
        const char* seg = import_path;
        while (seg && *seg) {
            const char* slash = strchr(seg, '/');
            size_t len = slash ? (size_t)(slash - seg) : strlen(seg);
            if (len == 2 && seg[0] == '.' && seg[1] == '.') {
                diag_emit(DIAG_ERROR, kNoPos, NULL, NULL,
                        "invalid import path \"%s\" (\"..\" segments are not allowed)",
                        spec->path);
                return -1;
            }
            seg = slash ? slash + 1 : NULL;
        }
    }

    PackageSource ps;
    if (resolve_import(import_path, g->source_dir, &ps) != 0) {
        diag_emit(DIAG_ERROR, kNoPos, NULL, NULL, "cannot resolve import \"%s\"", spec->path);
        return -1;
    }
    e->name = str_dup(ps.name);

    // Parse each file of the package SEPARATELY, under its own real filename.
    //
    // This used to concatenate every file into one buffer and parse that once.
    // Two things were wrong with it. parser.y's `program` rule admits exactly
    // ONE package_clause, so any package of more than one file died on the
    // second file's clause — no multi-file package has ever compiled. And the
    // position in every diagnostic became concat-relative and attributed to the
    // import path, so an error in the second file pointed at a line number that
    // existed in no file and a "filename" that was not a file. PRs #221-#223
    // made diagnostics report true line:column; concatenation would have
    // silently undone that for every package.
    e->asts = calloc(ps.file_count, sizeof(ASTNode*));
    e->file_names = calloc(ps.file_count, sizeof(char*));
    if (!e->asts || !e->file_names) {
        package_source_free(&ps);
        diag_emit(DIAG_ERROR, kNoPos, NULL, NULL, "out of memory resolving imports");
        return -1;
    }

    for (size_t fi = 0; fi < ps.file_count; fi++) {
        // Own the path: parse_input stamps THIS pointer into every Position it
        // creates, and `ps` is freed as soon as this loop ends. Passing
        // ps.files[fi] straight through left every diagnostic in the package
        // rendering a filename from freed memory.
        e->file_names[fi] = str_dup(ps.files[fi]);
        if (!e->file_names[fi]) {
            package_source_free(&ps);
            diag_emit(DIAG_ERROR, kNoPos, NULL, NULL, "out of memory resolving imports");
            return -1;
        }

        char* buf = read_file(ps.files[fi]);
        if (!buf) {
            diag_emit(DIAG_ERROR, kNoPos, NULL, NULL, "cannot read source file \"%s\" of package \"%s\"",
                    ps.files[fi], spec->path);
            package_source_free(&ps);
            return -1;
        }
        diag_register_source(e->file_names[fi], buf, strlen(buf));
        if (pkg_graph_keep_source(g, buf) != 0) {
            free(buf);
            package_source_free(&ps);
            diag_emit(DIAG_ERROR, kNoPos, NULL, NULL, "out of memory resolving imports");
            return -1;
        }

        // ast_root is a bison global: snapshot it into this file's slot and
        // null it immediately, so the NEXT file's parse cannot clobber a
        // pointer we already own (the same snapshot-and-detach discipline the
        // single-file path used).
        ast_root = NULL;
        if (parse_input(buf, e->file_names[fi]) != 0 || !ast_root) {
            diag_emit(DIAG_ERROR, kNoPos, NULL, NULL, "failed to parse package \"%s\"", spec->path);
            package_source_free(&ps);
            return -1;
        }
        e->asts[fi] = ast_root;
        e->ast_count = fi + 1;   // keep in step so a later failure frees exactly
                                  // the slots already filled
        ast_root = NULL;
        if (!directives_apply(buf, e->file_names[fi], e->asts[fi])) {
            package_source_free(&ps);
            return -1;
        }
    }
    package_source_free(&ps);

    // Every file's own import list is walked: a package's dependencies are the
    // union of its files' imports, even though (from the next commit) each
    // file's import SCOPE stays its own.
    for (size_t fi = 0; fi < e->ast_count; fi++) {
        if (e->asts[fi]->type != AST_PROGRAM) continue;
        ProgramNode* prog = (ProgramNode*)e->asts[fi];
        if (walk_program_imports(g, prog->imports) != 0) return -1;
    }

    e->state = PKG_DONE;
    if (pkg_graph_append_ordered(g, e) != 0) {
        diag_emit(DIAG_ERROR, kNoPos, NULL, NULL, "out of memory resolving imports");
        return -1;
    }
    return 0;
}

// True when each package that `e` imports has its place in the start order.
static bool pkg_is_ready(PkgGraph* g, const PkgEntry* e) {
    for (size_t fi = 0; fi < e->ast_count; fi++) {
        for (const ASTNode* imp = ((const ProgramNode*)e->asts[fi])->imports; imp; imp = imp->next) {
            if (imp->type != AST_IMPORT_SPEC) { continue; }
            // A shim package has no path here, and no start code.
            const char* path = ((const ImportSpecNode*)imp)->package_path;
            const PkgEntry* used = path ? pkg_graph_find(g, path) : NULL;
            if (used && !used->started) { return false; }
        }
    }
    return true;
}

// The order in which the start code of the packages runs, as Go gives it: again and
// again, the package with the smallest import path among those whose imports all come
// earlier. `ordered` is also such an order, but its choice among the ready packages
// follows the import lists. The caller frees the result, which has ordered_count
// entries. It must run while the graph still owns the syntax trees.
static PkgEntry** pkg_graph_start_order(PkgGraph* g) {
    PkgEntry** order = xcalloc(g->ordered_count + 1U, sizeof(PkgEntry*));
    for (size_t placed = 0; placed < g->ordered_count; placed++) {
        PkgEntry* next = NULL;
        for (size_t i = 0; i < g->ordered_count; i++) {
            PkgEntry* e = g->ordered[i];
            if (!e->started && (!next || (strcmp(e->import_path, next->import_path) < 0)) &&
                pkg_is_ready(g, e)) {
                next = e;
            }
        }
        GOO_ASSERT(next != NULL);  // the walk refuses an import cycle
        next->started = true;
        order[placed] = next;
    }
    return order;
}

// Drive the import-graph walk from main's import list and, for --dump-packages,
// print the resolved packages in topological order (leaves first) followed by
// "main". Returns true on success. `source_dir` (P4.5) is the main .goo
// file's directory, threaded down so "./name" and bare-name-fallback imports
// resolve the same way here as they do in the real compile path below.
static bool dump_package_graph(ProgramNode* main_prog, const char* source_dir) {
    PkgGraph g;
    memset(&g, 0, sizeof(g));
    g.source_dir = source_dir;

    bool ok = (walk_program_imports(&g, main_prog->imports) == 0);
    if (ok) {
        for (size_t i = 0; i < g.ordered_count; i++) {
            printf("%s\n", g.ordered[i]->import_path);
        }
        printf("main\n");
    }

    pkg_graph_free(&g);
    return ok;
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
        // codegen_generate_program runs this same pre-pass over the decls of the
        // one program it is given, which is what lets a call resolve a function
        // defined later in the SAME file (call sites bind via
        // LLVMGetNamedFunction). Across files that is not enough: emitting a.go
        // fully before b.go means a.go's bodies look up a prototype that b.go
        // has not created yet, and a genuine cross-file call fails codegen with
        // "Undefined identifier" even though it type-checked cleanly. Hoisting
        // the pre-pass over every file first is the codegen-level counterpart of
        // type_check_package running each pass over all files.
        //
        // Idempotent, so the per-file call inside codegen_generate_program is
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
        // declares. Each file is recorded, so the per-file
        // codegen_generate_program below skips what this call emitted.
        if (ok) {
            ok = codegen_generate_unit_value_decls(codegen, checker, e->asts, e->ast_count);
        }

        // Then emit each file.
        for (size_t fi = 0; ok && fi < e->ast_count; fi++) {
            ok = codegen_generate_program(codegen, checker, e->asts[fi]);
        }
        ok = ok && codegen_finish_package_start(codegen, checker, &e->start);
        codegen_leave_package(codegen, checker, outer);
        if (!ok) {
            diag_emit(DIAG_ERROR, kNoPos, NULL, NULL, "failed to compile package \"%s\"",
                    e->import_path);
            return false;
        }
        // P6 M1 (comptime-wall lift): transfer this package's AST ownership from
        // the graph to its Package. pkg_graph_free (goo.c) runs right after this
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
static bool is_test_source_name(const char* fname) {
    if (!fname) return false;
    size_t fl = strlen(fname);
    return (fl >= 8 && memcmp(fname + fl - 8, "_test.go", 8) == 0) ||
           (fl >= 9 && memcmp(fname + fl - 9, "_test.goo", 9) == 0);
}

// What one call of compile_file holds, so that one function frees it. A phase
// that stops the compilation frees nothing itself.
typedef struct {
    CompilerOptions* options;
    char source_dir[4096];  // where a "./name" import of the entry package resolves
    size_t nfiles;          // entries of each of the three arrays
    char** sources;
    Lexer** lexers;
    ASTNode** asts;
    TypeChecker* checker;
    bool finished;          // the test mode wrote all that the command asks for
#if LLVM_AVAILABLE
    CodeGenerator* codegen;
#endif
} Compilation;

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

    c->sources[fi] = read_file(fname);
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
            char* renamed = str_dup("main.program");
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
static bool make_test_program(Compilation* c) {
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

// Program dump, typed stage: every file as checked, type ids + one
// release plan per file. The compilation stops here -- the dump needs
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
    // Same plan codegen would build (codegen_generate_program), built here so
    // the dump needs no output file. GOO_ARC_RELEASE=0
    // yields NULL plans, emitted as null -- the kill switch is visible
    // in the dump.
    ReleasePlan** plans = calloc(c->nfiles, sizeof(ReleasePlan*));
    if (!plans) {
        free(dump_names);
        return false;
    }
    const char* arc_off = getenv("GOO_ARC_RELEASE");
    if (!(arc_off && strcmp(arc_off, "0") == 0)) {
        for (size_t fi = 0; fi < c->nfiles; fi++) {
            plans[fi] = release_plan_analyze_after(c->asts[fi], c->codegen->param_escape);
            ParamEscapeResult* escapes =
                param_escape_analyze_after(c->asts[fi], c->codegen->param_escape);
            if (escapes) { c->codegen->param_escape = escapes; }
        }
    }
    int dump_rc = program_dump_write(stdout, c->asts, dump_names, c->nfiles, plans, PROGRAM_DUMP_TYPED);
    for (size_t fi = 0; fi < c->nfiles; fi++) {
        if (plans[fi]) {
            release_plan_free(plans[fi]);
        }
    }
    free(plans);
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
    for (size_t fi = 0; main_cg_ok && fi < c->nfiles; fi++) {
        main_cg_ok = codegen_generate_program(codegen, type_checker, c->asts[fi]);
    }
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

// P5.1: run the compiled program via fork/execv — no shell, so paths with
// spaces/metacharacters are safe, and execv resolves the path against the
// cwd directly (absolute and relative both work, no "./" prefix needed).
// Returns the child's exit code; 128+signal if it was killed (the shell
// convention, so `goo -r` composes with scripts); 127 if it could not be
// executed at all (reported on stderr — never a silent success).
static int run_program(const char* path, char** args, int arg_count, bool verbose) {
    if (verbose) {
        printf("\nRunning %s...\n", path);
        printf("================\n");
    }

    // argv[0] is the binary path (Go's `go run` does the same with its temp
    // binary); the forwarded args follow.
    char** child_argv = malloc(((size_t)arg_count + 2) * sizeof(char*));
    if (!child_argv) {
        diag_emit(DIAG_ERROR, kNoPos, NULL, NULL, "Out of memory");
        return 127;
    }
    child_argv[0] = (char*)path;
    for (int i = 0; i < arg_count; i++) {
        child_argv[i + 1] = args[i];
    }
    child_argv[arg_count + 1] = NULL;

    pid_t pid = fork();
    if (pid < 0) {
        diag_emit(DIAG_ERROR, kNoPos, NULL, NULL, "cannot fork to run %s: %s", path, strerror(errno));
        free(child_argv);
        return 127;
    }
    if (pid == 0) {
        execv(path, child_argv);
        diag_emit(DIAG_ERROR, kNoPos, NULL, NULL, "cannot execute %s: %s", path, strerror(errno));
        _exit(127);
    }
    free(child_argv);

    int status = 0;
    if (sim_wait_child(pid, &status) < 0) {
        diag_emit(DIAG_ERROR, kNoPos, NULL, NULL, "waitpid failed for %s: %s", path, strerror(errno));
        return 127;
    }

    const int exit_code = sim_status_code(status);

    if (verbose) {
        printf("================\n");
        printf("Exit code: %d\n", exit_code);
    }
    return exit_code;
}

// The replay line of a failed `goo run --sim`. Pasted into a shell it runs the
// same program: it keeps the trace directory the user set and the program
// arguments, and sim_shell_quote protects a path or an argument that a shell
// would split. The default trace directory is left out, as the default is what
// a replay uses.
static void print_sim_replay_line(const CompilerOptions* options, const char* verdict) {
    fprintf(stderr, "goo: sim: seed %llu ended %s%s; replay: goo run --sim --seed=%llu --sim-workers=%d",
            (unsigned long long)options->sim_seed, verdict,
            options->sim_expect_deadlock ? ", want deadlock" : "",
            (unsigned long long)options->sim_seed, options->sim_workers);
    if (options->sim_faults != NULL) {
        fprintf(stderr, " --fault=%s", options->sim_faults);
    }
    if (options->sim_expect_deadlock) {
        fputs(" --expect=deadlock", stderr);
    }
    if (options->sim_allow_extern) {
        fputs(" --sim-allow-extern", stderr);
    }
    if (options->sim_trace_dir != NULL) {
        fputs(" --trace-dir=", stderr);
        sim_shell_quote(stderr, options->sim_trace_dir);
    }
    fputc(' ', stderr);
    sim_shell_quote(stderr, options->input_file);
    if (options->run_arg_count > 0) {
        fputs(" --", stderr);
        for (int i = 0; i < options->run_arg_count; i++) {
            fputc(' ', stderr);
            sim_shell_quote(stderr, options->run_args[i]);
        }
    }
    fputc('\n', stderr);
}

// `goo run --sim`: run the linked binary once with the seed in the CHILD's
// environment only. goo's exit code is the program's, which is the simulator's
// verdict code (0 is a pass). A non-pass adds one stderr line, after the
// program's output, that holds the command which replays the run. With
// --expect=deadlock a deadlock returns 0, and a pass returns 1.
static int run_sim_program(const CompilerOptions* options) {
    const char* trace_dir = options->sim_trace_dir ? options->sim_trace_dir : SIM_DEFAULT_TRACE_DIR;
    const char* mkdir_err = NULL;
    if (!sim_ensure_dir(trace_dir, &mkdir_err)) {
        diag_emit(DIAG_ERROR, kNoPos, NULL, NULL, "--trace-dir: cannot create '%s': %s",
                  trace_dir, mkdir_err);
        return 1;
    }

    // argv[0] is the name `goo build` gives the binary, not the random name of
    // the temporary file, so that a seed means the same run on every machine.
    char* name = sim_argv0(options->input_file, options->input_is_dir);
    char** child_argv = calloc((size_t)options->run_arg_count + 2U, sizeof(char*));
    if (child_argv == NULL) {
        free(name);
        diag_emit(DIAG_ERROR, kNoPos, NULL, NULL, "Out of memory");
        return 127;
    }
    child_argv[0] = name;
    for (int i = 0; i < options->run_arg_count; i++) {
        child_argv[i + 1] = options->run_args[i];
    }

    // The compiler's own buffered output goes first, as in run_program.
    fflush(stdout);
    fflush(stderr);
    pid_t pid = fork();
    if (pid < 0) {
        diag_emit(DIAG_ERROR, kNoPos, NULL, NULL, "cannot fork to run %s: %s",
                  options->output_file, strerror(errno));
        free(child_argv);
        free(name);
        return 127;
    }
    if (pid == 0) {
        sim_child_env(options->sim_seed, trace_dir, options->sim_workers, options->sim_faults);
        execv(options->output_file, child_argv);
        diag_emit(DIAG_ERROR, kNoPos, NULL, NULL, "cannot execute %s: %s",
                  options->output_file, strerror(errno));
        _exit(127);
    }
    free(child_argv);
    free(name);

    int status = 0;
    if (sim_wait_child(pid, &status) < 0) {
        diag_emit(DIAG_ERROR, kNoPos, NULL, NULL, "waitpid failed for %s: %s",
                  options->output_file, strerror(errno));
        return 127;
    }
    const int code = sim_status_code(status);
    if (options->sim_expect_deadlock && (code == SIM_EXIT_DEADLOCK)) {
        fprintf(stderr, "goo: sim: seed %llu ended deadlock, as expected\n",
                (unsigned long long)options->sim_seed);
        return 0;
    }
    if (sim_verdict_is_hang(code) || ((code != 0) && (options->sim_faults != NULL))) {
        char trace[SIM_TRACE_DIR_MAX + 32U];
        sim_trace_path(trace, sizeof(trace), trace_dir, options->sim_seed);
        sim_print_network_report(stderr, "goo: sim: ", trace);
    }
    if ((code != 0) || options->sim_expect_deadlock) {
        char name_buf[32];
        print_sim_replay_line(options, sim_verdict_name(code, name_buf, sizeof(name_buf)));
    }
    return ((code == 0) && options->sim_expect_deadlock) ? 1 : code;
}

// `goo test --sim`: run the linked test binary once for every seed.
static int run_sim_tests(const CompilerOptions* options) {
    const SimDriverOptions driver = {
        .seeds = options->sim_seeds,
        .first_seed = options->sim_first_seed,
        .trace_dir = options->sim_trace_dir ? options->sim_trace_dir : SIM_DEFAULT_TRACE_DIR,
        .workers = options->sim_workers,
        .replay_hint_dir = options->input_file,
        .faults = options->sim_faults,
        .expect_deadlock = options->sim_expect_deadlock,
        .tests = (const char* const*)options->tests.names,
        .test_count = options->tests.count,
        .stop_at = options->sim_stop_at,
        .allow_extern = options->sim_allow_extern,
    };
    return sim_driver_run_seeds(options->output_file, &driver);
}
