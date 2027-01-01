// Reads the options of the command line.

#include <errno.h>
#include <getopt.h>
#include <limits.h>   // PATH_MAX, for realpath on a directory entry package
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#include "codegen.h"
#include "diagnostic.h"
#include "freestanding.h"
#include "import_resolver.h"
#include "sim_faults.h"
#include "sim_seed_run.h"
#include "src/codegen/backend.h"
#include "src/compiler/goo_internal.h"

// Compiler version. Every build passes -DGOO_VERSION="x.y.z", and the value
// has ONE source: src/compiler/version.bzl, which both the Makefile and Bazel
// read. There is no fallback literal on purpose. A fallback is a second copy
// of the version that can drift, and a build that forgot the define would
// print it without complaint.
#ifndef GOO_VERSION
#error "GOO_VERSION is not defined: build through make or bazel (src/compiler/version.bzl)"
#endif

// Returns a new string: a copy of `output_file`. When that is NULL, it is `input_file`
// without a .go or .goo suffix, and then `ext`.
static char* get_output_filename(const char* input_file, const char* output_file,
                                 const char* ext);

// P5.4: usage goes to stdout when explicitly requested (help subcommand,
// -h) and to stderr on error paths — stdout carries only requested output.
void driver_print_usage(FILE* out, const char* program_name) {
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

void driver_print_version(void) {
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

// --sim limits. With SIM_TRACE_DIR_MAX (goo_internal.h) they repeat the ones in src/runtime/sim/sim_main.c, which
// refuses a value outside them at run time; goo refuses it first, naming the
// flag.
#define SIM_DEFAULT_WORKERS 8
#define SIM_MAX_WORKERS 16U
#define SIM_MAX_SEEDS 1000000U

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

// Free an options block that driver_parse_arguments gives up on.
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
        driver_print_version();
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
                driver_print_usage(stdout, argv[0]);
                free(options);
                exit(0);

            default:
                driver_print_usage(stderr, argv[0]);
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
        driver_print_usage(stderr, argv[0]);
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

CompilerOptions* driver_parse_arguments(int argc, char* argv[], GooMode mode) {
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
