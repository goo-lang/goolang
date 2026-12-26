// type_identity() must give one string for identical types and two strings for
// different ones. Vtables, type descriptors and generic instances use it as a
// key, so a wrong answer reads memory with the layout of another type.
//
// The programs in examples/type_identity*.goo cover what a user can write. This
// table has what they cannot reach: ROW 1 binds a type parameter to a type that
// holds a parameter with the same index. The checker now replaces it earlier,
// but the compiler once called itself there until its stack was full.

#include "types.h"
#include "goo_check.h"
#include <stdlib.h>
#include <string.h>

static Type* named_struct(const char* name) {
    Type* t = type_new(TYPE_STRUCT);
    t->data.struct_type.name = strdup(name);
    return t;
}

static Type* in_package(Type* t, Package* package) {
    t->owner_package = package;
    return t;
}

static Type* one_field(const char* field, Type* type) {
    Type* t = type_new(TYPE_STRUCT);
    t->data.struct_type.fields = calloc(1U, sizeof(StructField));
    t->data.struct_type.fields[0].name = strdup(field);
    t->data.struct_type.fields[0].type = type;
    t->data.struct_type.field_count = 1U;
    return t;
}

static Type* one_method(const char* name, Type* signature) {
    Type* t = type_new(TYPE_INTERFACE);
    t->data.interface.methods = calloc(1U, sizeof(InterfaceMethod));
    t->data.interface.methods->name = strdup(name);
    t->data.interface.methods->type = signature;
    return t;
}

static void check_pair(int row, const char* label, const Type* a, const Type* b, bool same) {
    goo_check_row(row, label);
    char* id_a = type_identity(a, NULL, 0U);
    char* id_b = type_identity(b, NULL, 0U);
    goo_check((strcmp(id_a, id_b) == 0) == same, label);
    free(id_a);
    free(id_b);
}

int main(void) {
    goo_check_expect(16);

    Type* integer = type_new(TYPE_INT64);
    Type* string = type_new(TYPE_STRING);
    Type* outer = type_param("T", 0, NULL);
    Type* inner = type_param("U", 0, NULL);

    goo_check_row(1, "a bound type is not resolved again");
    Type* bindings[] = {type_map(string, outer)};
    char* bound = type_identity(inner, bindings, 1U);
    char* direct = type_identity(bindings[0], NULL, 0U);
    goo_check(strcmp(bound, direct) == 0, "U gives the identity of its binding");
    free(bound);
    free(direct);

    goo_check_row(2, "a parameter inside a literal is resolved");
    Type* to_int[] = {integer};
    char* instance = type_identity(type_slice(outer), to_int, 1U);
    char* plain = type_identity(type_slice(integer), NULL, 0U);
    goo_check(strcmp(instance, plain) == 0, "[]T with T = int64 is []int64");
    free(instance);
    free(plain);

    Type* p = named_struct("P");
    Type* q = named_struct("Q");
    check_pair(3, "arrays of two structs", type_array(p, 2U), type_array(q, 2U), false);
    check_pair(4, "arrays of two lengths", type_array(p, 2U), type_array(p, 3U), false);
    check_pair(5, "two objects for one literal", type_map(string, type_slice(integer)),
               type_map(string, type_slice(integer)), true);

    // The display name of a map is cut at 128 characters.
    char name_a[200];
    char name_b[200];
    memset(name_a, 'n', sizeof(name_a));
    memset(name_b, 'n', sizeof(name_b));
    name_a[198] = 'a';
    name_b[198] = 'b';
    name_a[199] = '\0';
    name_b[199] = '\0';
    Type* long_a = named_struct(name_a);
    Type* long_b = named_struct(name_b);
    check_pair(6, "a difference after 128 characters", type_map(string, long_a),
               type_map(string, long_b), false);

    Type* list = type_slice(integer);
    free(list->name);
    list->name = strdup("list");
    check_pair(7, "a declared slice and its literal", list, type_slice(integer), false);
    check_pair(8, "a pointer and its type", type_pointer(p), p, false);

    check_pair(9, "struct literals, another field type", one_field("X", integer),
               one_field("X", string), false);
    check_pair(10, "struct literals, another field name", one_field("X", integer),
               one_field("Y", integer), false);
    Type* get = type_function(NULL, 0U, integer);
    check_pair(11, "interface literals, another method name", one_method("A", get),
               one_method("B", get), false);
    check_pair(12, "interface literals, another signature", one_method("A", get),
               one_method("A", type_function(NULL, 0U, string)), false);
    check_pair(13, "two objects for one interface literal", one_method("A", get),
               one_method("A", get), true);

    // The name of a package is not unique in a program, but its import path is (#654).
    Package a = {.name = "util", .import_path = "a/util"};
    Package b = {.name = "util", .import_path = "b/util"};
    check_pair(14, "one type name in two packages with one name", in_package(named_struct("T"), &a),
               in_package(named_struct("T"), &b), false);
    check_pair(15, "two objects for one type of a package", in_package(named_struct("T"), &a),
               in_package(named_struct("T"), &a), true);

    // Two packages can each have an unexported method `get`, and no type has both.
    Type* get_of_a = one_method("get", get);
    Type* get_of_b = one_method("get", get);
    get_of_a->data.interface.methods->package = &a;
    get_of_b->data.interface.methods->package = &b;
    check_pair(16, "an unexported method in two packages with one name", get_of_a, get_of_b, false);

    return goo_check_done("type_identity");
}
