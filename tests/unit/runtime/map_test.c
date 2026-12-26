// The map runtime against a plain model.
//
// A map finds an entry through a hash index, and its linked list fixes the
// iteration order. The model here is an array of (key number, value) pairs in
// order of insertion, searched from end to end. The test does the same random
// operations on both and compares each result, the length and the whole order.
//
// It runs one time for each kind of key. The maps grow past the size where the
// index starts, shrink, and are cleared, also while a range loop holds a cursor.
// The sanitizer builds see each read of an entry that the index or a cursor kept
// too long.

#include "runtime.h"
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include "../goo_check.h"

#define KEYS 600
#define STEPS 60000

typedef struct {
    int32_t x;
    int32_t y;
} Point;

typedef struct {
    const char* name;
    int32_t kind;
    GooKeyEqFn eq;
    GooKeyHashFn hash;
} KeyKind;

typedef struct {
    int id[KEYS];
    int64_t value[KEYS];
    int count;
} Model;

static int point_eq(int64_t a, int64_t b) {
    const Point* p = (const Point*)(intptr_t)a;
    const Point* q = (const Point*)(intptr_t)b;
    return (p->x == q->x) && (p->y == q->y);
}

static uint64_t point_hash(int64_t k) {
    const Point* p = (const Point*)(intptr_t)k;
    return goo_hash_word(goo_hash_word(GOO_HASH_SEED, (uint64_t)(int64_t)p->x), (uint64_t)(int64_t)p->y);
}

// Each key goes to one of three buckets, so the chains are long.
static uint64_t bad_hash(int64_t k) {
    return point_hash(k) % 3U;
}

static uint32_t rng_state;
static int rng(int n) {
    rng_state = rng_state * 1664525U + 1013904223U;
    return (int)((rng_state >> 8U) % (uint32_t)n);
}

// The key slot of key number `id`. `point` and `text` hold the storage that the
// caller keeps for a lookup. With `owned` a struct key is a new object.
typedef struct {
    Point point;
    GooStrKey header;
    char text[24];
} KeyRoom;

static int64_t key_slot(const KeyKind* kind, int id, KeyRoom* room, bool owned) {
    if (kind->kind == GOO_MAPKEY_INLINE) {
        return (int64_t)id * 4096 - 700000;
    }
    if (kind->kind == GOO_MAPKEY_STRING) {
        // Some keys differ only in the number of NUL bytes at the end. The bytes
        // after a key are different each time, as in a part of a longer string.
        static char after = 'a';
        after = (after == 'z') ? 'a' : (char)(after + 1);
        memset(room->text, after, sizeof(room->text));
        const int digits = snprintf(room->text, 8, "%d", id / 8);
        memset(room->text + digits, 0, (size_t)(id % 8));
        const int len = digits + (id % 8);
        room->text[len] = after;
        room->header = (GooStrKey){ .ptr = room->text, .len = len };
        return (int64_t)(intptr_t)&room->header;
    }
    Point* p = owned ? goo_alloc(sizeof(*p)) : &room->point;
    *p = (Point){ .x = id % 23, .y = -(id / 23) };
    return (int64_t)(intptr_t)p;
}

static int model_find(const Model* model, int id) {
    for (int i = 0; i < model->count; i++) {
        if (model->id[i] == id) { return i; }
    }
    return -1;
}

static void model_set(Model* model, int id, int64_t value) {
    int at = model_find(model, id);
    if (at < 0) { at = model->count++; }
    model->id[at] = id;
    model->value[at] = value;
}

static void model_delete(Model* model, int id) {
    const int at = model_find(model, id);
    if (at < 0) { return; }
    model->count--;
    for (int i = at; i < model->count; i++) {
        model->id[i] = model->id[i + 1];
        model->value[i] = model->value[i + 1];
    }
}

static bool key_is(const KeyKind* kind, int64_t stored, int id) {
    KeyRoom room;
    const int64_t want = key_slot(kind, id, &room, false);
    if (kind->kind == GOO_MAPKEY_INLINE) { return stored == want; }
    if (kind->kind == GOO_MAPKEY_STRING) {
        const GooStrKey* a = (const GooStrKey*)(intptr_t)stored;
        return (a->len == room.header.len) && (memcmp(a->ptr, room.text, (size_t)a->len) == 0);
    }
    return point_eq(stored, want) != 0;
}

static void map_set(GooMapSV* m, const KeyKind* kind, int id, int64_t value) {
    KeyRoom room;
    if (kind->kind == GOO_MAPKEY_STRUCT) {
        goo_map_set_sv_owning(m, key_slot(kind, id, &room, true), value);
    } else {
        goo_map_set_sv(m, key_slot(kind, id, &room, false), value);
    }
}

static void map_delete(GooMapSV* m, const KeyKind* kind, int id) {
    KeyRoom room;
    goo_map_delete_sv(m, key_slot(kind, id, &room, false));
}

// The number of differences in length and order, newest entry first.
static int compare_all(GooMapSV* m, const KeyKind* kind, const Model* model) {
    int bad = (goo_map_len_sv(m) == model->count) ? 0 : 1;
    int at = model->count;
    int64_t key = 0;
    int64_t value = 0;
    struct GooMapEntrySV* cursor = goo_map_iter_init_sv(m);
    while (goo_map_iter_next_sv(&cursor, &key, &value) != 0) {
        at--;
        if ((at < 0) || !key_is(kind, key, model->id[at]) || (value != model->value[at])) {
            bad++;
            break;
        }
    }
    goo_map_iter_end_sv(m);
    return bad + ((at == 0) ? 0 : 1);
}

// A range loop that deletes, inserts and clears while it runs, and sometimes ends
// early. The cursor must give the keys that the list had at the start, without the
// ones that the loop deleted before it came to them.
static int range_and_change(GooMapSV* m, const KeyKind* kind, Model* model, int step) {
    const Model start = *model;
    int bad = 0;
    int at = start.count;
    int64_t key = 0;
    int64_t value = 0;
    struct GooMapEntrySV* cursor = goo_map_iter_init_sv(m);
    bool alive[KEYS];
    for (int i = 0; i < start.count; i++) { alive[i] = true; }
    while (goo_map_iter_next_sv(&cursor, &key, &value) != 0) {
        do { at--; } while ((at >= 0) && !alive[at]);
        if ((at < 0) || !key_is(kind, key, start.id[at])) {
            bad++;
            break;
        }
        const int what = rng(100);
        const int other = rng(start.count);
        if (what < 40) {
            map_delete(m, kind, start.id[at]);
            model_delete(model, start.id[at]);
            alive[at] = false;
        } else if (what < 60) {
            map_delete(m, kind, start.id[other]);
            model_delete(model, start.id[other]);
            alive[other] = false;
        } else if (what < 75) {
            // A key that the loop deleted gets a NEW entry, which it does not visit.
            // The new keys make the index start or grow while the cursor is in use.
            for (int i = 0; i < 4; i++) {
                const int id = (i == 0) ? start.id[other] : rng(KEYS);
                map_set(m, kind, id, step);
                model_set(model, id, step);
            }
        } else if (what == 75) {
            goo_map_clear_sv(m);
            model->count = 0;
            for (int i = 0; i < start.count; i++) { alive[i] = false; }
        } else if (what == 76) {
            break;
        }
        if (goo_map_len_sv(m) != model->count) { bad++; }
    }
    goo_map_iter_end_sv(m);
    return bad;
}

static void run(int row, const KeyKind* kind) {
    static Model model;
    model.count = 0;
    rng_state = 7;
    int bad = 0;
    int most = 0;
    GooMapSV* m = goo_map_new_sv(kind->kind, kind->eq, kind->hash);
    for (int step = 0; step < STEPS; step++) {
        const int id = rng(KEYS);
        // Up to 600 keys, then a few, so that the map grows and shrinks.
        const int inserts = ((step / 4000) % 2 == 0) ? 60 : 15;
        const int op = rng(100);
        KeyRoom room;
        if (op < inserts) {
            map_set(m, kind, id, step);
            model_set(&model, id, step);
        } else if (op < 75) {
            map_delete(m, kind, id);
            model_delete(&model, id);
        } else if (op < 98) {
            const int at = model_find(&model, id);
            const int64_t want = (at >= 0) ? model.value[at] : 0;
            const int64_t slot = key_slot(kind, id, &room, false);
            int64_t value = -1;
            int found = -1;
            goo_map_get_sv_ok(m, slot, &value, &found);
            if ((found != (at >= 0)) || (value != want) || (goo_map_get_sv(m, slot) != want)) { bad++; }
        } else if (rng(10) == 0) {
            if (model.count > 0) { bad += range_and_change(m, kind, &model, step); }
        } else if (rng(40) == 0) {
            goo_map_clear_sv(m);
            model.count = 0;
        }
        if (model.count > most) { most = model.count; }
        if (step % 97 == 0) { bad += compare_all(m, kind, &model); }
    }
    bad += compare_all(m, kind, &model);
    goo_map_dtor(m);
    goo_free(m);

    char label[96];
    snprintf(label, sizeof(label), "%s keys: map and model agree", kind->name);
    goo_check_row(row, kind->name);
    goo_check(bad == 0, label);
    snprintf(label, sizeof(label), "%s keys: the map grew past 200 entries", kind->name);
    goo_check(most > 200, label);
}

// An entry that a range loop deletes stays in the list for the cursor. The end of
// the last loop must take it out.
static void dead_entries_go(int row, bool with_clear) {
    enum { ENTRIES = 40 };
    goo_check_row(row, with_clear ? "clear in a range loop frees at its end" : "delete in a range loop frees at its end");
    GooMapSV* m = goo_map_new_sv(GOO_MAPKEY_INLINE, NULL, NULL);
    for (int i = 0; i < ENTRIES; i++) { goo_map_set_sv(m, i, i); }
    (void)goo_map_iter_init_sv(m);
    (void)goo_map_iter_init_sv(m);
    if (with_clear) {
        goo_map_clear_sv(m);
    } else {
        for (int i = 0; i < ENTRIES; i++) { goo_map_delete_sv(m, i); }
    }
    goo_map_iter_end_sv(m);
    goo_check((m->head != NULL) && (goo_map_len_sv(m) == 0), "the entries stay while the outer loop runs");
    goo_map_iter_end_sv(m);
    goo_check(m->head == NULL, "the end of the last loop takes out each entry");
    goo_map_dtor(m);
    goo_free(m);
}

int main(void) {
    static const KeyKind kinds[] = {
        { "inline", GOO_MAPKEY_INLINE, NULL, NULL },
        { "string", GOO_MAPKEY_STRING, NULL, NULL },
        { "struct", GOO_MAPKEY_STRUCT, point_eq, point_hash },
        { "struct with a bad hash", GOO_MAPKEY_STRUCT, point_eq, bad_hash },
        // An interface map has no hash function and stays on the list.
        { "no hash", GOO_MAPKEY_STRUCT, point_eq, NULL },
    };
    const int count = (int)(sizeof(kinds) / sizeof(kinds[0]));
    goo_check_expect(count + 2);
    for (int i = 0; i < count; i++) { run(i + 1, &kinds[i]); }
    dead_entries_go(count + 1, false);
    dead_entries_go(count + 2, true);
    return goo_check_done("map_test");
}
