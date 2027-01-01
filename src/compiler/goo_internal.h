// What the files of the compiler driver share. It is private to them.
#ifndef GOO_GOO_INTERNAL_H
#define GOO_GOO_INTERNAL_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

#include "ast.h"
#include "codegen.h"
#include "freestanding.h"
#include "lexer.h"
#include "test_discovery.h"
#include "types.h"

// Name the synthesized `goo test` entry file carries through every phase
// (parse diagnostics, --emit-ast, the program dump).
static const char kTestMainName[] = "_testmain.goo";

// Driver-level messages (a missing file, a bad flag, out of memory) have no
// source position, so diag_emit prints them in the `goo: error:` form.
static const Position kNoPos = {0};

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
    // synthesis); it used to be a driver_parse_arguments parameter only.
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

// The limit of --trace-dir, which src/runtime/sim/sim_main.c also has.
#define SIM_TRACE_DIR_MAX 256U

// The tree of the last parse_input. The parser owns no copy: take it and set NULL.
extern ASTNode* ast_root;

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
    // resolve_import() call in this walk (walk_import, package_graph.c) so "./name"
    // and bare-name-fallback imports can resolve relative to it. NOT owned
    // by PkgGraph — points into a buffer that outlives the walk (a stack
    // buffer in Compilation); NULL when no source-dir context applies.
    const char* source_dir;
} PkgGraph;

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

// goo.c

// Returns all of a file or a pipe as a string that the caller frees. NULL: it gave
// the message.
char* driver_read_file(const char* filename);

// Returns a copy that the caller frees. NULL, with no message, when `str` is NULL
// or there is no memory.
char* driver_str_dup(const char* str);

// options.c

// Writes the help text. Use stdout only when the user asked for the text.
void driver_print_usage(FILE* out, const char* program_name);

// Writes the version, the LLVM state and the assert state to stdout.
void driver_print_version(void);

// Returns the options, or NULL after a message. `argv` holds no subcommand: `mode`
// does. -h and --version stop the process here. The caller frees the struct,
// output_file, linker, target_cpu, sim_faults, sim_trace_dir, `tests` (test_list_free), and
// link_libs and link_flags with each string. input_files and its strings are on the heap
// only when input_is_dir (main does not free them). input_file and run_args borrow.
CompilerOptions* driver_parse_arguments(int argc, char* argv[], GooMode mode);

// package_graph.c

// Frees all that the graph owns, and sets it to zero. An entry that gave its trees
// to a Package must have NULL arrays and ast_count 0.
void pkg_graph_free(PkgGraph* g);

// Before the first call, set `g` to zero and then its source_dir. More calls add to the
// same graph. Adds each package that `imports` reaches, and sets package_path in each
// spec that is not a shim import. -1: it gave the message, and `g` must still be freed.
int walk_program_imports(PkgGraph* g, ASTNode* imports);

// Returns the ordered_count entries in the order of their start code; the caller frees
// the array. Call it one time for a graph, while the graph still owns the trees.
PkgEntry** pkg_graph_start_order(PkgGraph* g);

// Prints the packages that the imports of `main_prog` reach, leaves first, then "main".
// False: it gave the message.
bool dump_package_graph(ProgramNode* main_prog, const char* source_dir);

// test_program.c

// Call it after the entry files are parsed. It adds _testmain.goo to `c` and renames
// the main of the program. False: a message is on stderr. c->finished: stop with success.
bool make_test_program(Compilation* c);

// run_program.c

// Runs `path` and returns its exit code, or 128 plus the signal. 127 with a message
// when it cannot run.
int driver_run_program(const char* path, char** args, int arg_count, bool verbose);

// Runs the --sim binary one time and returns the exit code of goo: the verdict code.
// With --expect=deadlock a deadlock gives 0, and a pass gives 1.
int run_sim_program(const CompilerOptions* options);

// Runs the --sim test binary one time for each seed and returns the exit code of goo.
int run_sim_tests(const CompilerOptions* options);

#endif
