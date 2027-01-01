// Finds the imported packages, and their order.

#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "ast.h"
#include "diagnostic.h"
#include "import_resolver.h"
#include "parser.h"
#include "src/ast/directives.h"
#include "types.h"
#include "src/compiler/goo_internal.h"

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
    e->import_path = driver_str_dup(import_path);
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

void pkg_graph_free(PkgGraph* g) {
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
int walk_program_imports(PkgGraph* g, ASTNode* imports) {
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
    e->name = driver_str_dup(ps.name);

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
        e->file_names[fi] = driver_str_dup(ps.files[fi]);
        if (!e->file_names[fi]) {
            package_source_free(&ps);
            diag_emit(DIAG_ERROR, kNoPos, NULL, NULL, "out of memory resolving imports");
            return -1;
        }

        char* buf = driver_read_file(ps.files[fi]);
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
PkgEntry** pkg_graph_start_order(PkgGraph* g) {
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
// resolve the same way here as they do in compile_imported_packages (goo.c).
bool dump_package_graph(ProgramNode* main_prog, const char* source_dir) {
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
