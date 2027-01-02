// Makes the type that a type expression of the program names.
#include "types.h"
#include "goo_assert.h"
#include "src/types/const_fold.h"
#include <stdlib.h>
#include <string.h>
#include "src/types/type_checker_internal.h"
#include "src/types/type_set.h"

// Forward declarations for helper functions
Type* type_from_ast(TypeChecker* checker, ASTNode* type_node);

// Struct-typed map keys (Task 2): is `t` (already known TYPE_STRUCT) usable
// as a map key? Recursively — every field must be a scalar
// (integer/bool/char/pointer), a float, a string, or a nested comparable
// struct. An ARRAY field is Go-legal (arrays are comparable if their element
// type is) but deferred to a later cycle: the synthesized comparator
// (codegen_get_or_emit_struct_key_eq) has no per-element loop yet. A
// slice/map/func/interface field is never comparable in Go. On rejection,
// `*why` is set to "array" or "noncomparable" so map_key_type_is_valid
// can choose the matching diagnostic (deferred vs. permanently rejected).
// Returns 1 iff `t` is a valid map key type.
static int struct_is_comparable_key(Type* t, const char** why) {
    if (!t || t->kind != TYPE_STRUCT) return 0;
    for (size_t i = 0; i < t->data.struct_type.field_count; i++) {
        Type* f = t->data.struct_type.fields[i].type;
        if (!f) return 0;
        switch (f->kind) {
            case TYPE_STRING: case TYPE_BOOL: case TYPE_CHAR:
            case TYPE_FLOAT32: case TYPE_FLOAT64: case TYPE_POINTER:
                break;
            case TYPE_STRUCT:
                if (!struct_is_comparable_key(f, why)) return 0;
                break;
            case TYPE_ARRAY:
                *why = "array";   // Go-legal, deferred (v1 has no element loop)
                return 0;
            default:
                if (type_is_integer(f)) break;
                *why = "noncomparable";  // slice/map/func/interface/...
                return 0;
        }
    }
    return 1;
}

// The methods of an interface type in the order of their names, which are all
// different. The order in the source has no meaning in Go. One order for each
// method set makes `interface{ A(); B() }` and `interface{ B(); A() }` the same
// type, with the same slots in the vtable.
static InterfaceMethod* sort_interface_methods(InterfaceMethod* methods) {
    InterfaceMethod* sorted = NULL;
    while (methods) {
        InterfaceMethod* const method = methods;
        methods = method->next;
        InterfaceMethod** at = &sorted;
        while (*at && (strcmp((*at)->name, method->name) < 0)) {
            at = &(*at)->next;
        }
        method->next = *at;
        *at = method;
    }
    return sorted;
}

// A type identifier (for make_chan, etc.).
static Type* named_type_from_ast(TypeChecker* checker, const ASTNode* type_node) {
    const IdentifierNode* ident = (const IdentifierNode*)type_node;

    // P4.2/B1 audit: a qualified `pkg.Type` name can never arrive
    // here. IdentifierNode wraps exactly ONE `identifier` token;
    // every producer of an AST_IDENTIFIER type-position node builds
    // it from a single bare `identifier`, never `identifier DOT
    // identifier` — that two-token shape is reachable only through
    // parser.y's type_name rule, which mints a BasicTypeNode
    // (basic_type_from_ast), not an IdentifierNode. No
    // basic->package-style handling is needed or possible here.

    // Map basic type names to TypeKind
    Type* predeclared = predeclared_type(checker, ident->name);
    if (predeclared) {
        return predeclared;
    }
    // F8: Go's `error` interface. v1 represents it as a nullable
    // pointer — nameable in signatures, accepts nil, and `== nil`
    // works. Method dispatch (`.Error()`) is deferred to Phase 6.
    if (strcmp(ident->name, "error") == 0) {
        return type_checker_error_type(checker);
    }
    // Go 1.18+ predeclared `any` = the empty interface — see
    // type_checker_any_type above. Interface-typed map keys (Task 2)
    // is the first feature that needs `any` to resolve as a type.
    if (strcmp(ident->name, "any") == 0) {
        return type_checker_any_type();
    }

    // Function generics Task 3: a bare `T` in a generic function's
    // signature/body may parse as AST_IDENTIFIER (this function) or
    // AST_BASIC_TYPE (basic_type_from_ast) depending on context. Check the
    // active-type-param stack BEFORE the user-named-type lookup
    // below: a type parameter must shadow a package-level type of
    // the same name (Go semantics — `func Id[T any](x T) T` binds
    // `T` to the type parameter even if `type T struct{...}` exists
    // at package scope). `active_type_params` is empty outside a
    // generic declaration, so this is a no-op for ordinary
    // (non-generic) type resolution.
    Type* tp_ident = type_checker_lookup_type_param(checker, ident->name);
    if (tp_ident) {
        return tp_ident;
    }

    // User-defined named type (e.g. `new(Point)`): `type Foo ...` is
    // registered as a Variable whose `type` field is the named Type
    // (see basic_type_from_ast). Exclude package/function
    // names, which are not user types.
    return type_of_name(checker, ident->name, type_node->pos);
}

// P4.2/B1: qualified type name `pkg.Type` (basic->package set by
// parser.y's type_name: identifier DOT identifier arm). Resolve
// the package marker, then look up `name` in ITS exports scope
// — mirrors the value-selector resolution in
// type_check_selector_expr (expression_checker.c), but for a
// TYPE position instead of an expression position.
static Type* qualified_type_from_ast(TypeChecker* checker, BasicTypeNode* basic, Position pos) {
    Package* package = type_checker_named_package(checker, basic->package, &basic->package_path);
    if (!package) {
        type_error(checker, pos, "Unknown package '%s'", basic->package);
        return NULL;
    }
    // A hardcoded stdlib-shim package (fmt, os, math, errors) is
    // seeded with a real Package* but an EMPTY exports scope (no
    // source was ever type-checked into it — see
    // imported_package) — so the lookup below cleanly misses for every shim
    // symbol and falls through to the same "no exported type"
    // diagnostic, rather than crashing. A source package's
    // exports scope only ever holds CAPITALISED top-level names
    // (package_export_filter), so a lowercase `basic->name`
    // (`shapes.point`) also misses here and gets the identical
    // diagnostic — no separate "unexported" message is needed.
    const Variable* exp = scope_lookup_variable(package->exports, basic->name);
    // Guard against a VALUE export (an exported package-level
    // var/const, or a function) silently resolving as a type —
    // e.g. `var x shapes.Version` where Version is `var Version
    // int`. type_check_type_decl is the ONLY registration path
    // that marks its Variable is_builtin=1 while giving it a
    // named struct/enum/interface/alias Type (see its "not a
    // real variable for use-tracking purposes" comment);
    // ordinary var/const/func declarations (bind_var_decl_name,
    // declare_function_signature) never set is_builtin. This is
    // the same TYPE_PACKAGE/TYPE_FUNCTION exclusion the
    // unqualified lookup (type_of_name) already applies, PLUS is_builtin
    // — required here because an exported plain-typed value
    // (e.g. a float64/int/string var) would otherwise pass the
    // kind-only check and silently typecheck as that scalar
    // type. Known residual imprecision (not exercised by this
    // task's scope): an exported enum VARIANT CONSTRUCTOR is
    // also is_builtin=1 with kind==TYPE_ENUM (the enum's own
    // Type, not a function type — see type_check_type_decl), so
    // it is indistinguishable from the enum type's own name by
    // this check alone; no discriminator field exists on
    // Variable for this narrower case.
    if (!exp || !exp->type || !exp->is_builtin ||
        exp->type->kind == TYPE_PACKAGE || exp->type->kind == TYPE_FUNCTION) {
        type_error(checker, pos,
                   "Package '%s' has no exported type '%s'",
                   basic->package, basic->name);
        return NULL;
    }
    // Return the SHARED Type* as-is — NEVER clone. Codegen's
    // struct-cache is keyed on Type* pointer identity
    // (type_mapping.c); sharing this exact pointer across every
    // `shapes.Point` use (and with shapes' OWN internal uses) is
    // what makes cross-package struct layouts agree on one LLVM
    // struct type instead of silently diverging (P4 sub-B design
    // doc recon).
    return exp->type;
}

static Type* basic_type_from_ast(TypeChecker* checker, ASTNode* type_node) {
    BasicTypeNode* basic = (BasicTypeNode*)type_node;

    if (basic->package) {
        return qualified_type_from_ast(checker, basic, type_node->pos);
    }

    // Map basic type names to TypeKind
    Type* predeclared = predeclared_type(checker, basic->name);
    if (predeclared) {
        return predeclared;
    }
    // F8: Go's `error` interface — see named_type_from_ast.
    if (strcmp(basic->name, "error") == 0) {
        return type_checker_error_type(checker);
    }
    // Go 1.18+ predeclared `any` — see named_type_from_ast.
    if (strcmp(basic->name, "any") == 0) {
        return type_checker_any_type();
    }

    // Function generics Task 3: see the analogous check in
    // named_type_from_ast — a bare `T` can arrive as either
    // node kind. Must run BEFORE the user-named-type lookup below
    // so a type parameter shadows a package-level type of the same
    // name (Go semantics); `active_type_params` is empty outside a
    // generic declaration, so ordinary type resolution is unaffected.
    Type* tp_basic = type_checker_lookup_type_param(checker, basic->name);
    if (tp_basic) {
        return tp_basic;
    }

    // User-defined named type? type_check_type_decl registers
    // `type Foo = ...` aliases by piggybacking on the variable
    // scope (Variable whose `type` field IS the named Type).
    // Exclude TYPE_PACKAGE / TYPE_FUNCTION — those names came
    // from stdlib-package vars or function decls, not from
    // user `type` declarations.
    return type_of_name(checker, basic->name, type_node->pos);
}

static Type* array_type_from_ast(TypeChecker* checker, ASTNode* type_node) {
    ArrayTypeNode* array = (ArrayTypeNode*)type_node;
    Type* element_type = type_from_ast(checker, array->element_type);
    if (!element_type) {
        return NULL;
    }

    // Bare fixed-array type annotations (`var arr [3]int`, `owned
    // [1024]char`, `var arr [N]int`, `var arr [N+1]int`) carry the
    // length as an AST expression, not a resolved size_t. This used
    // to only evaluate a plain integer literal and silently fall
    // back to a fixed placeholder (10) for anything else — every
    // const-identifier or const-expression length silently got the
    // SAME wrong capacity, which also made per-element bounds checks
    // meaningless (an OOB index against the real N could still be
    // < 10 and never trip). goo_fold_const_int_ctx resolves both a
    // literal and a const-identifier/const-expression (recursively,
    // via each const's cached folded value — see
    // type_check_const_decl); a length that isn't a compile-time
    // integer constant at all is now a clean type error instead of
    // a silent wrong length (mirrors the array-literal length check
    // in expression_checker.c).
    uint64_t length64 = 0;
    if (!array->length || !goo_fold_const_int_ctx(checker, array->length, &length64)) {
        type_error(checker, type_node->pos,
                   "array length must be a constant expression");
        return NULL;
    }
    // Fix round 3 (minor 3): a folded NEGATIVE length previously
    // wrapped to a huge size_t and hung the compiler downstream
    // (LLVM array/zero-init of ~2^64 elements). Both routes land
    // here: the pre-existing `const N = -1; var buf [N]int`, and —
    // one token away since comptime value params — a comptime
    // instance re-derivation with `fill(-1, ...)` and `[n]int` in
    // the body (the instance-bound mirror Variable folds to -1).
    // A negative comptime value NOT used as an array length stays
    // legal — this check is length-position-only.
    if ((int64_t)length64 < 0) {
        type_error(checker, type_node->pos,
                   "array length must be non-negative");
        return NULL;
    }
    size_t length = (size_t)length64;
    Type* arr_t = type_array(element_type, length);
    // Fix round 4: a length expression referencing a comptime
    // parameter folded through that param's binding — the TEMPLATE
    // placeholder during body check, the REAL value during instance
    // re-derivation. Stamp the type either way so const-index and
    // literal-count validation know this length is per-instance:
    // the checker defers its upper-bound checks
    // (type_check_index_expr), and codegen's index paths enforce
    // against the instance's re-derived length instead
    // (codegen_generate_index_expr / codegen_emit_lvalue_address).
    if (arr_t && goo_expr_references_comptime_param(checker, array->length)) {
        // M-r5c: flag + diagnostic-name rewrite in one place.
        type_array_mark_comptime(arr_t, array->length);
    }
    return arr_t;
}

static Type* slice_type_from_ast(TypeChecker* checker, ASTNode* type_node) {
    SliceTypeNode* slice = (SliceTypeNode*)type_node;
    Type* element_type = type_from_ast(checker, slice->element_type);
    if (!element_type) {
        return NULL;
    }
    return type_slice(element_type);
}

// Grouped fields `X, Y T` are one VarDeclNode with name_count>1 but yield one
// struct field per name, so count names, not VarDeclNodes.
static size_t count_struct_field_names(const ASTNode* fields) {
    size_t count = 0;
    for (const ASTNode* f = fields; f; f = f->next) {
        if (f->type == AST_VAR_DECL) {
            count += ((const VarDeclNode*)f)->name_count;
        }
    }
    return count;
}

// Named-result ABI (P3-5): a parser-synthesized result tuple with a
// SINGLE field is `func f() (r int)` — the common Go named-result
// form (`(err error)`, `(n int)`). Collapse it to the field's scalar
// type so callers see a plain scalar (not a 1-field aggregate) and an
// explicit `return n+1` type-checks against the scalar. The name is
// still bound as an in-scope local by the AST_STRUCT_TYPE walks in
// type_check_function_decl / function_codegen (they key off the AST
// node, which stays a struct). A >=2-field tuple keeps its struct ABI.
static bool check_single_result_tuple(TypeChecker* checker, StructTypeNode* st,
                                      size_t count, Type** result) {
    if (!st->is_result_tuple || count != 1) {
        return false;
    }
    for (ASTNode* f = st->fields; f; f = f->next) {
        if (f->type != AST_VAR_DECL) {
            continue;
        }
        VarDeclNode* fd = (VarDeclNode*)f;
        *result = fd->type ? type_from_ast(checker, fd->type) : NULL;
        return true;
    }
    return false;
}

// Embedded member: must be a named type or a pointer to
// one. A named INTERFACE counts (Go's `struct { io.Reader }`
// — the method set is promoted and dispatches dynamically
// through the field), but its declared name lives in
// data.interface.name rather than the generic Type.name
// that the fallback below reads, so it needs its own arm.
static bool embedded_field_is_valid(TypeChecker* checker, const VarDeclNode* fd,
                                    const Type* ft, Position pos) {
    const Type* base_t = ft;
    int embed_via_ptr = 0;
    if (base_t->kind == TYPE_POINTER) {
        base_t = base_t->data.pointer.pointee_type;
        embed_via_ptr = 1;
    }
    // Go rejects `struct { *I }` outright: a pointer to an
    // interface has no method set to promote, since methods
    // belong to the interface and not to a pointer to it.
    // Caught in review — unwrapping the pointer BEFORE the
    // interface arm below would otherwise accept it silently,
    // and the promotion walk would then dereference a pointer
    // to a fat pointer as though it were the fat pointer.
    // Wording is Go's own.
    if (embed_via_ptr && base_t && base_t->kind == TYPE_INTERFACE) {
        type_error(checker, pos,
                   "embedded field type cannot be a pointer to an interface");
        return false;
    }
    // The grammar gives an embedded field a type NAME, so a struct here
    // is always a declared one. Its own name is absent until its
    // declaration is complete: the struct comes later in the source, or
    // it is the struct that is being declared (`type T struct { *T }`).
    // A struct that holds itself by value is refused at the end of the
    // declaration (holds_by_value).
    int named = base_t &&
        (base_t->kind == TYPE_STRUCT ||
         (base_t->kind == TYPE_INTERFACE && base_t->data.interface.name) ||
         base_t->name);
    if (!named) {
        type_error(checker, pos,
                   "embedded field '%s' must be a named type or pointer to a named type",
                   fd->names[0]);
        return false;
    }
    return true;
}

// The type of one field declaration of a struct, or NULL after a message.
static Type* struct_field_decl_type(TypeChecker* checker, VarDeclNode* fd, Position pos) {
    if (fd->name_count == 0) {
        type_error(checker, pos,
                   "internal: struct field with no name survived parsing");
        return NULL;
    }
    Type* ft = fd->type ? type_from_ast(checker, fd->type) : NULL;
    if (!ft) {
        return NULL;
    }
    if (fd->is_embedded && !embedded_field_is_valid(checker, fd, ft, pos)) {
        return NULL;
    }
    return ft;
}

// Fills the fields of `result`, which has room for one field for each name,
// and sets its size and alignment. Returns false after a message.
static bool lay_out_struct_fields(TypeChecker* checker, Type* result, ASTNode* fields) {
    size_t idx = 0;
    size_t total_size = 0;
    size_t max_align = 1;
    for (ASTNode* f = fields; f; f = f->next) {
        if (f->type != AST_VAR_DECL) {
            continue;
        }
        VarDeclNode* fd = (VarDeclNode*)f;
        Type* ft = struct_field_decl_type(checker, fd, f->pos);
        if (!ft) {
            return false;
        }
        // One StructField per name. Grouped fields `X, Y T` share the
        // single `ft` type here — the same way two separate `int`
        // fields already share type_from_ast's result. Each name still
        // gets its own offset so the layout is identical to writing the
        // fields out one per line.
        for (size_t k = 0; k < fd->name_count; k++) {
            result->data.struct_type.fields[idx].name = xstrdup(fd->names[k]);
            result->data.struct_type.fields[idx].type = ft;
            result->data.struct_type.fields[idx].offset = total_size;
            result->data.struct_type.fields[idx].is_embedded = fd->is_embedded;
            result->data.struct_type.fields[idx].package =
                name_is_exported(fd->names[k]) ? NULL : checker->current_package;
            total_size += ft->size ? ft->size : 8;
            idx++;
        }
        if (ft->align > max_align) {
            max_align = ft->align;
        }
    }
    result->size = total_size;
    result->align = max_align;
    return true;
}

static bool struct_field_names_are_unique(TypeChecker* checker, const Type* result,
                                          Position pos) {
    size_t count = result->data.struct_type.field_count;
    for (size_t a = 0; a < count; a++) {
        for (size_t b = a + 1; b < count; b++) {
            if (strcmp(result->data.struct_type.fields[a].name,
                       result->data.struct_type.fields[b].name) == 0) {
                type_error(checker, pos,
                           "duplicate field name '%s' in struct",
                           result->data.struct_type.fields[a].name);
                return false;
            }
        }
    }
    return true;
}

// Build a TYPE_STRUCT directly. The struct's fields chain
// is a list of VarDeclNode entries (one per field), since
// the parser reuses VarDeclNode for struct fields (same
// shape as a func parameter — name + type, no value).
static Type* struct_type_from_ast(TypeChecker* checker, ASTNode* type_node) {
    StructTypeNode* st = (StructTypeNode*)type_node;
    size_t count = count_struct_field_names(st->fields);
    Type* single = NULL;
    if (check_single_result_tuple(checker, st, count, &single)) {
        return single;
    }
    Type* result = type_new(TYPE_STRUCT);
    if (!result) {
        return NULL;
    }
    result->data.struct_type.field_count = count;
    result->data.struct_type.is_result_list = st->is_result_tuple != 0;
    result->data.struct_type.fields = count ? calloc(count, sizeof(StructField)) : NULL;
    if (!lay_out_struct_fields(checker, result, st->fields) ||
        !struct_field_names_are_unique(checker, result, type_node->pos)) {
        free(result->data.struct_type.fields);
        free(result);
        return NULL;
    }
    return result;
}

// Fills the fields of `payload`, which has room for one field for each
// declaration, and sets its size and alignment. Returns false after a message
// or after a field type that does not resolve.
static bool lay_out_variant_fields(TypeChecker* checker, Type* payload, ASTNode* fields) {
    size_t off = 0, palign = 1, fidx = 0;
    for (ASTNode* f = fields; f; f = f->next) {
        if (f->type != AST_VAR_DECL) {
            continue;
        }
        VarDeclNode* fd = (VarDeclNode*)f;
        if (fd->name_count == 0) {
            continue;
        }
        if (fd->is_embedded) {
            type_error(checker, f->pos,
                       "embedded fields are not supported in enum variants");
            return false;
        }
        Type* ft = fd->type ? type_from_ast(checker, fd->type) : NULL;
        if (!ft) {
            return false;
        }
        // Grouped fields `a, b int` are one node with two names, as in a struct (#766).
        // The second condition is always true here. clang-analyzer needs it.
        for (size_t k = 0; k < fd->name_count && fidx < payload->data.struct_type.field_count; k++) {
            payload->data.struct_type.fields[fidx].name = xstrdup(fd->names[k]);
            payload->data.struct_type.fields[fidx].type = ft;
            payload->data.struct_type.fields[fidx].offset = off;
            off += ft->size ? ft->size : 8;
            fidx++;
        }
        if (ft->align > palign) {
            palign = ft->align;
        }
    }
    payload->size = off;
    payload->align = palign;
    return true;
}

// The payload TYPE_STRUCT of one variant, built from its fields (same walk
// as struct_type_from_ast). NULL on failure, with nothing left allocated
// for the payload itself.
static Type* variant_payload_type(TypeChecker* checker, EnumVariantNode* vn) {
    size_t fcount = count_struct_field_names(vn->fields);
    Type* payload = type_new(TYPE_STRUCT);
    if (!payload) {
        return NULL;
    }
    payload->data.struct_type.field_count = fcount;
    payload->data.struct_type.fields =
        fcount ? calloc(fcount, sizeof(StructField)) : NULL;
    payload->data.struct_type.name = xstrdup(vn->name);
    if (!lay_out_variant_fields(checker, payload, vn->fields)) {
        free(payload->data.struct_type.name);
        free(payload->data.struct_type.fields);
        free(payload);
        return NULL;
    }
    return payload;
}

// Fills the variants of `result`, which has room for all of them, and sets
// its size and alignment. Returns false on failure.
static bool lay_out_enum_variants(TypeChecker* checker, Type* result, ASTNode* variants) {
    size_t max_payload = 0, max_align = 4;
    size_t idx = 0;
    // The second condition ends the loop only after the last variant. clang-analyzer needs it.
    for (ASTNode* v = variants; v && idx < result->data.enum_type.variant_count; v = v->next) {
        if (v->type != AST_ENUM_VARIANT) {
            continue;
        }
        EnumVariantNode* vn = (EnumVariantNode*)v;

        Type* payload = variant_payload_type(checker, vn);
        if (!payload) {
            return false;
        }

        result->data.enum_type.variants[idx].name = xstrdup(vn->name);
        result->data.enum_type.variants[idx].payload = payload;
        result->data.enum_type.variants[idx].tag = (int)idx;
        if (payload->size > max_payload) {
            max_payload = payload->size;
        }
        if (payload->align > max_align) {
            max_align = payload->align;
        }
        idx++;
    }
    // A size for the checker only: the plain sums above have no padding, and a
    // string counts as 8. codegen_get_enum_type computes the real layout.
    size_t tag_slot = (max_align > 4) ? max_align : 4;
    result->size = tag_slot + max_payload;
    result->align = max_align;
    return true;
}

static Type* enum_type_from_ast(TypeChecker* checker, ASTNode* type_node) {
    EnumTypeNode* en = (EnumTypeNode*)type_node;
    size_t vcount = 0;
    for (const ASTNode* v = en->variants; v; v = v->next) {
        if (v->type == AST_ENUM_VARIANT) {
            vcount++;
        }
    }

    Type* result = type_new(TYPE_ENUM);
    if (!result) {
        return NULL;
    }
    result->data.enum_type.variant_count = vcount;
    result->data.enum_type.variants =
        vcount ? calloc(vcount, sizeof(EnumVariant)) : NULL;

    if (!lay_out_enum_variants(checker, result, en->variants)) {
        free(result->data.enum_type.variants);
        free(result);
        return NULL;
    }
    return result;
}

// The method list of an interface type that is being built, in source order.
typedef struct {
    InterfaceMethod* head;
    InterfaceMethod* tail;
    size_t count;
} InterfaceMethodList;

static void append_interface_method(InterfaceMethodList* list, InterfaceMethod* im) {
    if (list->tail) {
        list->tail->next = im;
    } else {
        list->head = im;
    }
    list->tail = im;
    list->count++;
}

// Frees the list nodes and their names. A method's function Type is
// shared/checker-owned and is never freed here.
static void free_interface_methods(InterfaceMethod* head) {
    while (head) {
        InterfaceMethod* next_im = head->next;
        free(head->name);
        free(head);
        head = next_im;
    }
}

// The type of an embedded `Reader` or `io.Reader`, or NULL after a message.
// Resolution uses the same named-type lookup as a normal
// type reference, so the embedded interface can be
// declared after this one.
static const Type* embedded_type(TypeChecker* checker, ASTNode* m) {
    if (m->type == AST_BASIC_TYPE) {
        return type_from_ast(checker, m);
    }
    const char* name = ((const IdentifierNode*)m)->name;
    bool failed = false;
    const Type* declared = find_declared_type(checker, name, &failed);
    if (!declared && !failed) {
        type_error(checker, m->pos, "undeclared embedded interface '%s'", name);
    }
    return declared;
}

// Unions the methods of the embedded interface into this set. Duplicate method names
// are caught by method_names_are_unique; the shared function
// Type is reused, as add_interface_method also does.
static bool add_embedded_interface(TypeChecker* checker, ASTNode* m,
                                   InterfaceMethodList* list) {
    const Type* et = embedded_type(checker, m);
    if (!et) {
        return false;
    }
    if (et->kind != TYPE_INTERFACE) {
        const char* name = (m->type == AST_BASIC_TYPE) ? ((const BasicTypeNode*)m)->name
                                                       : ((const IdentifierNode*)m)->name;
        type_error(checker, m->pos, "embedded type '%s' is not an interface", name);
        return false;
    }
    if (type_is_type_set(et)) {
        type_error(checker, m->pos, "cannot embed the constraint %s (not supported yet)",
                   type_to_string(et));
        return false;
    }
    for (const InterfaceMethod* sm = et->data.interface.methods; sm; sm = sm->next) {
        InterfaceMethod* im = xcalloc(1, sizeof(InterfaceMethod));
        im->name = xstrdup(sm->name);
        im->type = sm->type;
        im->package = sm->package;
        im->next = NULL;
        append_interface_method(list, im);
    }
    return true;
}

// Comptime-value params gap-fix: an interface method's
// per-argument comptime check is never reached at a call
// site — type_check_call_expr's is_comptime_param lookup
// walks a concrete callee Variable's func_decl_node, which
// an InterfaceMethod (no Variable) never has, so a comptime
// parameter here would silently behave as an ordinary
// runtime int for every implementer's call. Reject it here,
// at interface-type build time, instead.
static bool interface_params_are_runtime(TypeChecker* checker, const ASTNode* params) {
    for (const ASTNode* p = params; p; p = p->next) {
        if (p->type != AST_VAR_DECL) {
            continue;
        }
        if (((const VarDeclNode*)p)->is_comptime_param) {
            type_error(checker, p->pos,
                "comptime parameters are not supported on interface methods");
            return false;
        }
    }
    return true;
}

// A variadic parameter must be the LAST one (Go: "can only use
// ... with final parameter in list"). Checked BEFORE the
// signature is built, mirroring declare_function_signature's
// identical guard: an earlier variadic param would otherwise be
// wrapped into a slice at a non-final position while
// is_variadic claims the LAST slot is the packed one, so every
// arity computation downstream (which reads
// param_types[param_count-1]) would silently read the wrong
// slot. Expressed as "is any AST_VAR_DECL still to come?"
// rather than index arithmetic because the parameter count of
// interface_method_type counts NAMES, not nodes, after the
// `i, j int` fan-out.
static bool interface_variadic_is_final(TypeChecker* checker, const ASTNode* params) {
    for (const ASTNode* p = params; p; p = p->next) {
        if (p->type != AST_VAR_DECL) {
            continue;
        }
        if (!((const VarDeclNode*)p)->is_variadic_param) {
            continue;
        }
        for (const ASTNode* q = p->next; q; q = q->next) {
            if (q->type == AST_VAR_DECL) {
                type_error(checker, p->pos,
                           "variadic parameter must be the final parameter");
                return false;
            }
        }
    }
    return true;
}

// Fills `ptypes`, which has room for `pcount` types, one for each parameter
// name. Returns false when a type does not resolve.
static bool fill_interface_param_types(TypeChecker* checker, ASTNode* params,
                                       Type** ptypes, size_t pcount, int* is_variadic) {
    size_t pidx = 0;
    for (ASTNode* p = params; p; p = p->next) {
        if (p->type != AST_VAR_DECL) {
            continue;
        }
        VarDeclNode* pd = (VarDeclNode*)p;
        Type* pt = pd->type ? type_from_ast(checker, pd->type) : NULL;
        if (!pt) {
            return false;
        }
        // #105 variadic model: the declared `...T` stores the
        // ELEMENT type T, and the signature's slot must be []T with
        // is_variadic on the function Type — the exact same wrap the
        // three OTHER AST-param-walks in the checker apply
        // (declare_function_signature, function_type_from_ast
        // below, and type_check_func_lit in
        // expression_checker.c). This walk was the only one missing
        // it, so an interface method's variadic param stayed a bare
        // T while every correct impl carried []T — no impl could
        // satisfy the interface ("signature mismatch"), and any
        // call that got past that was arity-checked as if the
        // variadic slot took exactly one argument. Kept in lockstep
        // by cross-reference rather than shared code, following
        // type_check_func_lit's own precedent: the four walks
        // diverge in their unresolvable-type fallback, their
        // comptime-param rejection, and (here only) the name_count
        // fan-out. Wrapping before that fan-out is safe — the
        // grammar's `identifier ELLIPSIS type` arm binds exactly
        // one name, so a variadic node never fans out.
        if (pd->is_variadic_param) {
            pt = type_slice(pt);
            *is_variadic = 1;
        }
        // One declared type may cover several names (`i, j int`).
        size_t n = pd->name_count ? pd->name_count : 1;
        for (size_t k = 0; k < n && pidx < pcount; k++) {
            ptypes[pidx++] = pt;
        }
    }
    return true;
}

// Puts the function Type of one method signature in `*method_type`. Returns
// false when a parameter type or the return type does not resolve.
static bool interface_method_type(TypeChecker* checker, FuncDeclNode* fn,
                                  Type** method_type) {
    size_t pcount = 0;
    for (const ASTNode* p = fn->params; p; p = p->next) {
        if (p->type == AST_VAR_DECL) {
            pcount += ((const VarDeclNode*)p)->name_count
                          ? ((const VarDeclNode*)p)->name_count : 1;
        }
    }
    Type** ptypes = pcount ? calloc(pcount, sizeof(Type*)) : NULL;
    int is_variadic = 0;
    if (!fill_interface_param_types(checker, fn->params, ptypes, pcount, &is_variadic)) {
        free(ptypes);
        return false;
    }

    Type* ret = fn->return_type
                    ? type_from_ast(checker, fn->return_type)
                    : type_checker_get_builtin(checker, TYPE_VOID);
    if (!ret) {
        free(ptypes);
        return false;
    }

    Type* method_fn = type_function(ptypes, pcount, ret);
    if (method_fn) {
        method_fn->data.function.is_variadic = is_variadic;
    }
    free(ptypes);  // type_function copies what it needs
    *method_type = method_fn;
    return true;
}

// Adds one declared method of the interface to `list`. Returns false on
// failure. After a refused parameter, the list is freed and left empty.
static bool add_interface_method(TypeChecker* checker, FuncDeclNode* fn,
                                 InterfaceMethodList* list) {
    if (!interface_params_are_runtime(checker, fn->params) ||
        !interface_variadic_is_final(checker, fn->params)) {
        // The list of the EARLIER members is freed here, and left empty
        // for the caller, which frees it after each failure.
        free_interface_methods(list->head);
        list->head = NULL;
        list->tail = NULL;
        return false;
    }

    Type* method_fn = NULL;
    if (!interface_method_type(checker, fn, &method_fn)) {
        return false;
    }

    // Build the InterfaceMethod inline (mirrors the struct/enum
    // cases building their types via type_new rather than pulling in
    // the concept/protocol subsystem helpers).
    InterfaceMethod* im = xcalloc(1, sizeof(InterfaceMethod));
    im->name = xstrdup(fn->name);
    im->type = method_fn;
    im->package = name_is_exported(fn->name) ? NULL : checker->current_package;
    im->next = NULL;
    append_interface_method(list, im);
    return true;
}

// Reject duplicate method names, whether directly declared or
// pulled in by embedding. Go 1.14+ permits identical duplicates
// from separate embeds; v1 rejects any name clash — a deliberate
// simplification (see design), loosenable later.
static bool method_names_are_unique(TypeChecker* checker, const InterfaceMethod* head,
                                    Position pos) {
    for (const InterfaceMethod* a = head; a; a = a->next) {
        for (const InterfaceMethod* b = a->next; b; b = b->next) {
            if (strcmp(a->name, b->name) == 0) {
                type_error(checker, pos,
                           "duplicate method '%s' in interface", a->name);
                return false;
            }
        }
    }
    return true;
}

// Adds the term `name` or `~name` of a constraint to `set`. False after a message.
static bool add_type_term(TypeChecker* checker, const ASTNode* term, TypeSet* set) {
    const bool tilde = term->type == AST_UNARY_EXPR;
    const ASTNode* operand = tilde ? ((const UnaryExprNode*)term)->operand : term;
    GOO_ASSERT(operand->type == AST_IDENTIFIER);
    const char* name = ((const IdentifierNode*)operand)->name;
    const Type* type = predeclared_type(checker, name);
    if (type && type_set_add(set, type, tilde)) {
        return true;
    }
    // Goo has no uintptr, so no type argument can be one: the set without this term permits
    // the same types. Go's library names it in cmp.Ordered.
    if (strcmp(name, "uintptr") == 0 && !type_checker_lookup_variable(checker, name)) {
        return true;
    }
    type_error(checker, term->pos,
               "'%s' cannot be in a type set (bool, string, integer and float types only)", name);
    return false;
}

// Adds each term of `a | b | c`. False after a message.
static bool add_type_union(TypeChecker* checker, const ASTNode* terms, TypeSet* set) {
    for (; terms->type == AST_BINARY_EXPR; terms = ((const BinaryExprNode*)terms)->left) {
        if (!add_type_term(checker, ((const BinaryExprNode*)terms)->right, set)) {
            return false;
        }
    }
    return add_type_term(checker, terms, set);
}

// `interface { ~int | ~string }`. Go intersects several unions and permits methods beside
// them. Here the union is the only member.
static Type* type_set_from_ast(TypeChecker* checker, const InterfaceTypeNode* it) {
    const ASTNode* terms = it->methods;
    if (terms->next) {
        type_error(checker, it->base.pos,
                   "an interface with a type set cannot have another member (not supported yet)");
        return NULL;
    }
    TypeSet set = {.is_restricted = true};
    if (!add_type_union(checker, terms, &set)) {
        return NULL;
    }
    Type* result = type_new(TYPE_INTERFACE);
    result->data.interface.type_set = set;
    return result;
}

static bool has_type_union(const InterfaceTypeNode* it) {
    const ASTNode* m = it->methods;
    while (m && (m->type != AST_UNARY_EXPR) && (m->type != AST_BINARY_EXPR)) {
        m = m->next;
    }
    return m != NULL;
}

// P4-2: build a TYPE_INTERFACE from the method-signature list. Each
// method is a bodyless FuncDeclNode (name + params + return_type);
// turn it into an InterfaceMethod carrying a function Type so P4-3/4-4
// can check satisfaction and dispatch.
static Type* interface_type_from_ast(TypeChecker* checker, ASTNode* type_node) {
    InterfaceTypeNode* it = (InterfaceTypeNode*)type_node;
    if (has_type_union(it)) {
        return type_set_from_ast(checker, it);
    }
    InterfaceMethodList list = {0};

    for (ASTNode* m = it->methods; m; m = m->next) {
        if ((m->type == AST_IDENTIFIER) || (m->type == AST_BASIC_TYPE)) {
            if (!add_embedded_interface(checker, m, &list)) {
                free_interface_methods(list.head);
                return NULL;
            }
            continue;
        }
        if (m->type != AST_FUNC_DECL) {
            continue;
        }
        if (!add_interface_method(checker, (FuncDeclNode*)m, &list)) {
            free_interface_methods(list.head);
            return NULL;
        }
    }

    if (!method_names_are_unique(checker, list.head, type_node->pos)) {
        free_interface_methods(list.head);
        return NULL;
    }

    // Empty interface (`interface {}`) is valid — every type satisfies it.
    Type* result = type_new(TYPE_INTERFACE);
    if (!result) {
        free_interface_methods(list.head);
        return NULL;
    }
    result->data.interface.methods = sort_interface_methods(list.head);
    result->data.interface.method_count = list.count;
    result->data.interface.name = NULL;  // stamped by type_decl if named
    result->data.interface.is_synthesized = 0;
    result->data.interface.source_concept = NULL;
    return result;
}

// Comparability gate of a map key type, not a string-only gate: the runtime keys
// on an 8-byte int64 slot (string keys use strcmp, everything
// else uses ==; see key_kind at codegen), so any type that fits
// that slot and has well-defined equality is admitted. This
// mirrors codegen_map_value_is_inline's kind set (int-family /
// bool / char / pointer), plus TYPE_STRING which the runtime
// has always supported. Returns false after a message.
static bool map_key_type_is_valid(TypeChecker* checker, Type* key_type, Position pos) {
    int key_ok = key_type->kind == TYPE_STRING || type_is_integer(key_type) ||
                 key_type->kind == TYPE_BOOL || key_type->kind == TYPE_CHAR ||
                 key_type->kind == TYPE_POINTER ||
                 key_type->kind == TYPE_INTERFACE;
    // Interface-typed key (interface-map-keys Task 2): interface
    // TYPES are always statically comparable in Go — admit
    // unconditionally, unlike struct keys below (whose comparability
    // depends on their field types). The uncomparable case here is a
    // DYNAMIC one (a `[]int`/func/map value stored in an `any` used
    // as a key) and is handled at runtime (goo_iface_equal),
    // Go-faithfully — NOT a compile error, so TYPE_INTERFACE must
    // NOT appear in the deferred-reject list below.
    //
    // Struct-typed key (Task 2, struct map keys): admit iff every
    // field is recursively comparable — struct_is_comparable_key
    // also tells us WHY a rejected struct was rejected (a deferred
    // array field vs. a permanently non-comparable slice/map/func
    // field), so the two-reason diagnostic below stays accurate for
    // structs too instead of collapsing both into "not yet
    // supported in v1".
    const char* struct_reject_why = NULL;
    if (!key_ok && key_type->kind == TYPE_STRUCT &&
        struct_is_comparable_key(key_type, &struct_reject_why)) {
        key_ok = 1;
    }
    if (key_ok) {
        return true;
    }
    if (key_type->kind == TYPE_STRUCT && struct_reject_why &&
        strcmp(struct_reject_why, "noncomparable") == 0) {
        type_error(checker, pos,
                   "invalid map key type: struct has a non-comparable field "
                   "(slice/map/func/interface fields are never comparable)");
        return false;
    }
    // Two-reason diagnostic: some rejected kinds are comparable
    // in Go and just not wired into the v1 slot runtime yet
    // (deferred); others are permanently non-comparable as map
    // keys in Go itself (slice/map/func). TYPE_INTERFACE is
    // deliberately absent here — it's unconditionally admitted
    // above (key_ok), never reaches this point.
    if (key_type->kind == TYPE_STRUCT || key_type->kind == TYPE_FLOAT32 ||
        key_type->kind == TYPE_FLOAT64 ||
        key_type->kind == TYPE_ARRAY) {
        type_error(checker, pos,
                   "map key type %s is not yet supported in v1 (comparable key "
                   "types so far: string, integers, bool, rune, byte, pointers)",
                   type_to_string(key_type));
        return false;
    }
    type_error(checker, pos,
               "invalid map key type %s (not comparable)", type_to_string(key_type));
    return false;
}

static Type* map_type_from_ast(TypeChecker* checker, ASTNode* type_node) {
    MapTypeNode* map = (MapTypeNode*)type_node;
    Type* key_type = type_from_ast(checker, map->key_type);
    Type* value_type = type_from_ast(checker, map->value_type);
    if (!key_type || !value_type) {
        return NULL;
    }
    if (!map_key_type_is_valid(checker, key_type, type_node->pos)) {
        return NULL;
    }
    // Any value type is accepted: inline scalars ride the 8-byte
    // runtime slot directly; everything else is heap-boxed by the
    // codegen slot helpers (spec 2026-07-04-func-map-values).
    return type_map(key_type, value_type);
}

static Type* chan_type_from_ast(TypeChecker* checker, ASTNode* type_node) {
    ChanTypeNode* chan = (ChanTypeNode*)type_node;
    Type* element_type = type_from_ast(checker, chan->element_type);
    if (!element_type) {
        return NULL;
    }
    return (chan->direction == CHANNEL_BOTH) ? type_channel(element_type, chan->pattern)
                                             : type_directed_channel(element_type, chan->direction);
}

static Type* pointer_type_from_ast(TypeChecker* checker, ASTNode* type_node) {
    PointerTypeNode* ptr = (PointerTypeNode*)type_node;
    Type* pointee_type = type_from_ast(checker, ptr->element_type);
    if (!pointee_type) {
        return NULL;
    }
    return type_pointer(pointee_type);
}

// Fills `param_types`, which has room for one type for each declaration.
// Returns false when a type does not resolve.
static bool fill_func_param_types(TypeChecker* checker, ASTNode* params,
                                  Type** param_types, int* is_variadic) {
    size_t idx = 0;
    for (ASTNode* p = params; p; p = p->next) {
        if (p->type != AST_VAR_DECL) {
            continue;
        }
        VarDeclNode* pd = (VarDeclNode*)p;
        Type* pt = pd->type ? type_from_ast(checker, pd->type)
                            : type_checker_get_builtin(checker, TYPE_INT32);
        if (!pt) {
            return false;
        }
        if (pd->is_variadic_param) {
            pt = type_slice(pt);
            *is_variadic = 1;
        }
        param_types[idx++] = pt;
    }
    return true;
}

// `func(T...) R` in a type position (param, var decl, return
// type, field, slice elem, ...). params is a ->next chain of
// VarDeclNode — the same shape as a func_decl's parameter list,
// already run through reinterpret_grouped_names by the parser's
// func_signature rule — so walk it exactly like
// declare_function_signature's signature-building loop,
// including the #105 variadic-parameter model (last param's T
// becomes []T with is_variadic=1 on the resulting function Type).
static Type* function_type_from_ast(TypeChecker* checker, ASTNode* type_node) {
    FuncTypeNode* ft = (FuncTypeNode*)type_node;
    size_t param_count = 0;
    for (const ASTNode* p = ft->params; p; p = p->next) {
        if (p->type == AST_VAR_DECL) {
            param_count++;
        }
    }

    Type** param_types = NULL;
    int is_variadic = 0;
    if (param_count > 0) {
        param_types = calloc(param_count, sizeof(Type*));
        if (!param_types) {
            return NULL;
        }
        if (!fill_func_param_types(checker, ft->params, param_types, &is_variadic)) {
            free(param_types);
            return NULL;
        }
    }

    Type* return_type = ft->return_type
        ? type_from_ast(checker, ft->return_type)
        : type_checker_get_builtin(checker, TYPE_VOID);
    if (ft->return_type && !return_type) {
        free(param_types);
        return NULL;
    }

    Type* func_type = type_function(param_types, param_count, return_type);
    if (func_type) {
        func_type->data.function.is_variadic = is_variadic;
    }
    free(param_types);  // type_function copies what it needs
    return func_type;
}

static Type* reference_type_from_ast(TypeChecker* checker, ASTNode* type_node) {
    ReferenceTypeNode* ref = (ReferenceTypeNode*)type_node;
    Type* referenced_type = type_from_ast(checker, ref->element_type);
    if (!referenced_type) {
        return NULL;
    }
    return type_reference(referenced_type, ref->is_mutable);
}

static Type* error_union_type_from_ast(TypeChecker* checker, ASTNode* type_node) {
    ErrorUnionTypeNode* error_union = (ErrorUnionTypeNode*)type_node;
    Type* value_type = type_from_ast(checker, error_union->value_type);
    if (!value_type) {
        return NULL;
    }

    // P0.3: reject !?T (error union whose payload is nullable) here,
    // at the single chokepoint every !T spelling resolves through
    // (return types, params, var decls, struct fields, ...) —
    // codegen has no valid lowering for the nested tagged-struct
    // shape this produces and previously SIGILLed with zero
    // diagnostics (see the P0.2 verify-gate commit for the audit
    // trail). ?!int (nullable of error union) is unaffected: it
    // resolves through nullable_type_from_ast, wrapping a
    // TYPE_ERROR_UNION value_type, which this check never sees.
    if (value_type->kind == TYPE_NULLABLE) {
        type_error(checker, type_node->pos,
                   "error union of nullable type is not supported in v1");
        return NULL;
    }

    Type* error_type = NULL;
    if (error_union->error_type) {
        error_type = type_from_ast(checker, error_union->error_type);
        if (!error_type) {
            return NULL;
        }
    }

    return type_error_union(value_type, error_type);
}

static Type* nullable_type_from_ast(TypeChecker* checker, ASTNode* type_node) {
    NullableTypeNode* nullable = (NullableTypeNode*)type_node;
    Type* base_type = type_from_ast(checker, nullable->base_type);
    if (!base_type) {
        return NULL;
    }
    return type_nullable(base_type);
}

// Helper function to convert AST type nodes to Type structures
Type* constraint_from_ast(TypeChecker* checker, ASTNode* type_node) {
    if (!checker || !type_node) return NULL;
    
    switch (type_node->type) {
        case AST_IDENTIFIER:
            return named_type_from_ast(checker, type_node);
        case AST_BASIC_TYPE:
            return basic_type_from_ast(checker, type_node);
        case AST_ARRAY_TYPE:
            return array_type_from_ast(checker, type_node);
        case AST_SLICE_TYPE:
            return slice_type_from_ast(checker, type_node);
        case AST_STRUCT_TYPE:
            return struct_type_from_ast(checker, type_node);
        case AST_ENUM_TYPE:
            return enum_type_from_ast(checker, type_node);
        case AST_INTERFACE_TYPE:
            return interface_type_from_ast(checker, type_node);
        case AST_MAP_TYPE:
            return map_type_from_ast(checker, type_node);
        case AST_CHAN_TYPE:
            return chan_type_from_ast(checker, type_node);
        case AST_POINTER_TYPE:
            return pointer_type_from_ast(checker, type_node);
        case AST_FUNC_TYPE:
            return function_type_from_ast(checker, type_node);
        case AST_REFERENCE_TYPE:
            return reference_type_from_ast(checker, type_node);
        case AST_ERROR_UNION_TYPE:
            return error_union_type_from_ast(checker, type_node);
        case AST_NULLABLE_TYPE:
            return nullable_type_from_ast(checker, type_node);
        default:
            type_error(checker, type_node->pos, "Invalid type node");
            return NULL;
    }
}

// No value has a type that is a set of types, so this refuses one. It would be worse than
// useless: an interface without methods takes every value.
Type* type_from_ast(TypeChecker* checker, ASTNode* type_node) {
    Type* type = constraint_from_ast(checker, type_node);
    if (type_is_type_set(type)) {
        type_error(checker, type_node->pos,
                   "cannot use %s as a type: it is a constraint, for type parameters only",
                   type->data.interface.name ? type->data.interface.name : "a type set");
        return NULL;
    }
    return type;
}

Type* type_from_signature(TypeChecker* checker, ASTNode* type_node) {
    Scope* function_scope = checker->current_scope;
    checker->current_scope = function_scope->parent;
    Type* type = type_from_ast(checker, type_node);
    checker->current_scope = function_scope;
    return type;
}
