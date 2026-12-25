// The order of package variable initialisation (Go specification, "Package
// initialization"): again and again, take the variable that is first in
// declaration order and that depends on no variable without a value. A
// reference to a function depends on all that the function refers to. A
// constant has a place in the order too, because `const c = a[0]` must come
// after `a` for code generation to refuse it.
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
    ASTNode* decl;         // a var, const or function declaration
    size_t uses;           // first edge in InitOrder.uses
    size_t users;          // first edge in InitOrder.users
    size_t waiting;        // variables and constants that must come first
    size_t seen;           // stamp of the last walk that came here
    bool done;
} Node;

struct InitOrder {
    Node* nodes;       // declaration order
    size_t* slots;     // hash of a decl address -> node index + 1, or 0
    size_t slot_mask;  // the number of slots is a power of two
    size_t* stack;     // work list of a walk; a node is on it at most once
    size_t count;
    size_t stamp;
    EdgeList uses;     // declaration -> the declarations that it names
    EdgeList users;    // value -> the values that wait for it
    const ASTNode* current;
    bool out_of_memory;
};

// A declaration that has a place in the order. A function has none.
static bool is_value(const ASTNode* decl) {
    return (decl->type == AST_VAR_DECL) || (decl->type == AST_CONST_DECL);
}

static bool is_node_decl(const ASTNode* decl) {
    return is_value(decl) || (decl->type == AST_FUNC_DECL);
}

// The slot that holds `decl`, or the empty slot where it goes. The table is
// never full, so the search ends.
static size_t slot_of(const InitOrder* order, const ASTNode* decl) {
    // A multiplier spreads addresses, which differ mostly in their middle bits.
    uint64_t hash = (uint64_t)(uintptr_t)decl * (uint64_t)0x9E3779B97F4A7C15U;
    size_t slot = (size_t)(hash >> 32) & order->slot_mask;
    while ((order->slots[slot] != 0U) && (order->nodes[order->slots[slot] - 1U].decl != decl)) {
        slot = (slot + 1U) & order->slot_mask;
    }
    return slot;
}

static size_t node_of(const InitOrder* order, const ASTNode* decl) {
    if (decl == NULL) {
        return NONE;
    }
    size_t held = order->slots[slot_of(order, decl)];
    return (held != 0U) ? (held - 1U) : NONE;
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
        free(order->slots);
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
    size_t slots = 2U;
    while (slots < ((count + 1U) * 2U)) {
        slots *= 2U;
    }
    if (order != NULL) {
        order->nodes = calloc(count + 1U, sizeof(Node));
        order->slots = calloc(slots, sizeof(size_t));
        order->slot_mask = slots - 1U;
        order->stack = calloc(count + 1U, sizeof(size_t));
    }
    if ((order == NULL) || (order->nodes == NULL) || (order->slots == NULL) ||
        (order->stack == NULL)) {
        free_order(order);
        type_error(checker, programs[0]->pos, "out of memory ordering declarations");
        return 0;
    }
    for (size_t i = 0U; i < program_count; i++) {
        for (ASTNode* d = ((const ProgramNode*)programs[i])->decls; d != NULL; d = d->next) {
            if (is_node_decl(d)) {
                order->nodes[order->count] = (Node){.decl = d, .uses = NONE, .users = NONE};
                order->slots[slot_of(order, d)] = order->count + 1U;
                order->count++;
            }
        }
    }
    GOO_ASSERT(order->count == count);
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
        return;   // a local, a builtin, a name of another package
    }
    if (!add_edge(&order->uses, &order->nodes[from].uses, to)) {
        order->out_of_memory = true;
    }
}

// Records each value that `start` waits for: the first values on each path
// from it. A walk goes through functions and stops at a value.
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
            if (is_value(used->decl)) {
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

// The first constant that waits for nothing, or else the first such variable.
// Go gives constants priority: a constant that is declared late does not delay
// a variable that names it.
static size_t first_ready(const InitOrder* order) {
    size_t variable = NONE;
    for (size_t i = 0U; i < order->count; i++) {
        const Node* node = &order->nodes[i];
        if (is_value(node->decl) && !node->done && (node->waiting == 0U)) {
            if (node->decl->type == AST_CONST_DECL) {
                return i;
            }
            if (variable == NONE) {
                variable = i;
            }
        }
    }
    return variable;
}

static const char* first_name(const ASTNode* decl) {
    return (decl->type == AST_CONST_DECL) ? ((const ConstDeclNode*)decl)->names[0]
                                          : ((const VarDeclNode*)decl)->names[0];
}

static void report_cycle(TypeChecker* checker, InitOrder* order) {
    for (size_t i = 0U; i < order->count; i++) {
        const Node* node = &order->nodes[i];
        if (is_value(node->decl) && !node->done && depends_on_itself(order, i)) {
            type_error(checker, node->decl->pos,
                       "initialization cycle: '%s' depends on itself", first_name(node->decl));
            return;
        }
    }
    GOO_ASSERT(false);   // a value waits for ever only when there is a cycle
}

// Writes the values into `out` in order. Returns how many it wrote, which is
// less than the number of values when there is a cycle.
static size_t sort_values(InitOrder* order, ASTNode** out) {
    size_t written = 0U;
    for (size_t i = first_ready(order); i != NONE; i = first_ready(order)) {
        Node* node = &order->nodes[i];
        node->done = true;
        out[written++] = node->decl;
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
    size_t values = 0U;
    for (size_t i = 0U; (i < order->count) && !order->out_of_memory; i++) {
        if (is_value(order->nodes[i].decl)) {
            values++;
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

    // The list holds each value of the unit, so the sort writes all of it anew.
    GOO_ASSERT(values == checker->value_decl_order_count);
    int ok = 1;
    if (sort_values(order, checker->value_decl_order) != values) {
        report_cycle(checker, order);
        ok = 0;
    }
    init_order_discard(checker);
    return ok;
}
