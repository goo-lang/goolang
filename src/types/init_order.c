// The order of package variable initialisation (Go specification, "Package
// initialization"): again and again, take the variable that is first in
// declaration order and that depends on no variable without a value. A
// reference to a function depends on all that the function refers to.
#include "init_order.h"

#include <stdint.h>
#include <stdlib.h>

#define NONE SIZE_MAX

typedef struct {
    size_t to;
    size_t next;   // next edge of the same node, or NONE
} Edge;

typedef struct {
    Edge* items;
    size_t count;
    size_t cap;
} EdgeList;

typedef struct {
    const ASTNode* decl;   // an AST_VAR_DECL or an AST_FUNC_DECL
    size_t uses;           // first edge in InitOrder.uses
    size_t users;          // first edge in InitOrder.users
    size_t waiting;        // variables that must have a value first
    size_t seen;           // stamp of the last walk that came here
    bool done;
} Node;

typedef struct {
    const ASTNode* decl;
    size_t node;
} Key;

struct InitOrder {
    Node* nodes;       // declaration order
    Key* keys;         // the same nodes, sorted by the address of the decl
    size_t* stack;     // work list of a walk; a node is on it at most once
    size_t count;
    size_t stamp;
    EdgeList uses;     // declaration -> the declarations that it names
    EdgeList users;    // variable -> the variables that wait for it
    const ASTNode* current;
    bool out_of_memory;
};

static bool is_node_decl(const ASTNode* decl) {
    return (decl->type == AST_VAR_DECL) || (decl->type == AST_FUNC_DECL);
}

static int compare_keys(const void* a, const void* b) {
    uintptr_t left = (uintptr_t)((const Key*)a)->decl;
    uintptr_t right = (uintptr_t)((const Key*)b)->decl;
    return (left > right) - (left < right);
}

static size_t node_of(const InitOrder* order, const ASTNode* decl) {
    if (decl == NULL) {
        return NONE;
    }
    const Key wanted = {decl, 0U};
    const Key* found = bsearch(&wanted, order->keys, order->count, sizeof(Key), compare_keys);
    return (found != NULL) ? found->node : NONE;
}

static bool add_edge(EdgeList* list, size_t* head, size_t to) {
    if (list->count == list->cap) {
        size_t cap = (list->cap * 2U) + 64U;
        Edge* grown = realloc(list->items, cap * sizeof(Edge));
        if (grown == NULL) {
            return false;
        }
        list->items = grown;
        list->cap = cap;
    }
    list->items[list->count].to = to;
    list->items[list->count].next = *head;
    *head = list->count;
    list->count++;
    return true;
}

static void free_order(InitOrder* order) {
    if (order != NULL) {
        free(order->nodes);
        free(order->keys);
        free(order->stack);
        free(order->uses.items);
        free(order->users.items);
        free(order);
    }
}

void init_order_discard(TypeChecker* checker) {
    free_order(checker->init_order);
    checker->init_order = NULL;
}

int init_order_begin(TypeChecker* checker, ASTNode** programs, size_t program_count) {
    init_order_discard(checker);
    InitOrder* order = calloc(1U, sizeof(*order));
    size_t count = 0U;
    for (size_t i = 0U; i < program_count; i++) {
        for (const ASTNode* d = ((const ProgramNode*)programs[i])->decls; d != NULL; d = d->next) {
            if (is_node_decl(d)) {
                count++;
            }
        }
    }
    if (order != NULL) {
        order->nodes = calloc(count + 1U, sizeof(Node));
        order->keys = calloc(count + 1U, sizeof(Key));
        order->stack = calloc(count + 1U, sizeof(size_t));
    }
    if ((order == NULL) || (order->nodes == NULL) || (order->keys == NULL) ||
        (order->stack == NULL)) {
        free_order(order);
        type_error(checker, programs[0]->pos, "out of memory ordering declarations");
        return 0;
    }
    for (size_t i = 0U; i < program_count; i++) {
        for (const ASTNode* d = ((const ProgramNode*)programs[i])->decls; d != NULL; d = d->next) {
            if (is_node_decl(d)) {
                order->nodes[order->count] = (Node){.decl = d, .uses = NONE, .users = NONE};
                order->keys[order->count] = (Key){d, order->count};
                order->count++;
            }
        }
    }
    GOO_ASSERT(order->count == count);
    qsort(order->keys, order->count, sizeof(Key), compare_keys);
    checker->init_order = order;
    return 1;
}

const ASTNode* init_order_enter(TypeChecker* checker, const ASTNode* decl) {
    InitOrder* order = checker->init_order;
    if (order == NULL) {
        return NULL;
    }
    const ASTNode* previous = order->current;
    order->current = decl;
    return previous;
}

void init_order_use(TypeChecker* checker, const Variable* used) {
    InitOrder* order = checker->init_order;
    if ((order == NULL) || (used == NULL)) {
        return;
    }
    const ASTNode* target = (used->func_decl_node != NULL) ? used->func_decl_node : used->decl_node;
    size_t from = node_of(order, order->current);
    size_t to = node_of(order, target);
    if ((from == NONE) || (to == NONE)) {
        return;   // a constant, a local, a name of another package
    }
    if (!add_edge(&order->uses, &order->nodes[from].uses, to)) {
        order->out_of_memory = true;
    }
}

// Records each variable that `start` waits for: the first variables on each
// path from it. A walk goes through functions and stops at a variable.
static bool link_dependencies(InitOrder* order, size_t start) {
    order->stamp++;
    size_t depth = 0U;
    order->stack[depth++] = start;
    while (depth > 0U) {
        const Node* node = &order->nodes[order->stack[--depth]];
        for (size_t e = node->uses; e != NONE; e = order->uses.items[e].next) {
            size_t to = order->uses.items[e].to;
            Node* used = &order->nodes[to];
            if (used->seen == order->stamp) {
                continue;
            }
            used->seen = order->stamp;
            if (used->decl->type == AST_VAR_DECL) {
                if (!add_edge(&order->users, &used->users, start)) {
                    return false;
                }
                order->nodes[start].waiting++;
            } else {
                GOO_ASSERT(depth < order->count);
                order->stack[depth++] = to;
            }
        }
    }
    return true;
}

static bool depends_on_itself(InitOrder* order, size_t start) {
    order->stamp++;
    size_t depth = 0U;
    order->stack[depth++] = start;
    while (depth > 0U) {
        const Node* node = &order->nodes[order->stack[--depth]];
        for (size_t e = node->users; e != NONE; e = order->users.items[e].next) {
            size_t to = order->users.items[e].to;
            if (to == start) {
                return true;
            }
            if (order->nodes[to].seen != order->stamp) {
                order->nodes[to].seen = order->stamp;
                GOO_ASSERT(depth < order->count);
                order->stack[depth++] = to;
            }
        }
    }
    return false;
}

static size_t first_ready(const InitOrder* order) {
    for (size_t i = 0U; i < order->count; i++) {
        const Node* node = &order->nodes[i];
        if ((node->decl->type == AST_VAR_DECL) && !node->done && (node->waiting == 0U)) {
            return i;
        }
    }
    return NONE;
}

static void report_cycle(TypeChecker* checker, InitOrder* order) {
    for (size_t i = 0U; i < order->count; i++) {
        const Node* node = &order->nodes[i];
        if ((node->decl->type == AST_VAR_DECL) && !node->done && depends_on_itself(order, i)) {
            const VarDeclNode* var = (const VarDeclNode*)node->decl;
            type_error(checker, var->base.pos,
                       "initialization cycle: '%s' depends on itself", var->names[0]);
            return;
        }
    }
    GOO_ASSERT(false);   // a variable waits for ever only when there is a cycle
}

// Writes the variables into `out` in Go's order. Returns how many it wrote,
// which is less than the number of variables when there is a cycle.
static size_t sort_variables(InitOrder* order, ASTNode** out) {
    size_t written = 0U;
    for (size_t i = first_ready(order); i != NONE; i = first_ready(order)) {
        Node* node = &order->nodes[i];
        node->done = true;
        out[written++] = (ASTNode*)node->decl;
        for (size_t e = node->users; e != NONE; e = order->users.items[e].next) {
            Node* user = &order->nodes[order->users.items[e].to];
            GOO_ASSERT(user->waiting > 0U);
            user->waiting--;
        }
    }
    return written;
}

int init_order_finish(TypeChecker* checker) {
    InitOrder* order = checker->init_order;
    if (order == NULL) {
        return 1;
    }
    size_t variables = 0U;
    for (size_t i = 0U; (i < order->count) && !order->out_of_memory; i++) {
        if (order->nodes[i].decl->type == AST_VAR_DECL) {
            variables++;
            if (!link_dependencies(order, i)) {
                order->out_of_memory = true;
            }
        }
    }
    if (order->out_of_memory) {
        type_error(checker, (Position){0}, "out of memory ordering declarations");
        init_order_discard(checker);
        return 0;
    }

    // Constants have no order that a program can see. They keep their places
    // relative to each other and come before the variables.
    size_t constants = 0U;
    for (size_t i = 0U; i < checker->value_decl_order_count; i++) {
        ASTNode* decl = checker->value_decl_order[i];
        if (decl->type == AST_CONST_DECL) {
            checker->value_decl_order[constants++] = decl;
        }
    }
    GOO_ASSERT((constants + variables) == checker->value_decl_order_count);

    int ok = 1;
    // With no variable the list can be NULL, so take no address in it.
    if ((variables > 0U) &&
        (sort_variables(order, &checker->value_decl_order[constants]) != variables)) {
        report_cycle(checker, order);
        ok = 0;
    }
    init_order_discard(checker);
    return ok;
}
