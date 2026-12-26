// The types `chan T`, `chan<- T` and `<-chan T`: which ones are equal, which ones
// convert, and what a message calls them. The programs in
// examples/chan_directions.goo and tests/golden/reject/chan_* cover the rules that a
// user can see. This table has each pair of directions.

#include "types.h"
#include "goo_check.h"
#include <stdlib.h>
#include <string.h>

enum { DIRECTIONS = 3 };

static const char* const kName[DIRECTIONS] = {"both", "send-only", "receive-only"};

int main(void) {
    goo_check_expect(6);

    Type* integer = type_int(64, 1);
    Type* string = type_string_type();
    Type* channel[DIRECTIONS];
    Type* again[DIRECTIONS];
    Type* of_string[DIRECTIONS];
    for (int d = 0; d < DIRECTIONS; d++) {
        channel[d] = type_directed_channel(integer, (ChannelDirection)d);
        again[d] = type_directed_channel(integer, (ChannelDirection)d);
        of_string[d] = type_directed_channel(string, (ChannelDirection)d);
    }

    goo_check_row(1, "a type equals only its own direction");
    for (int a = 0; a < DIRECTIONS; a++) {
        for (int b = 0; b < DIRECTIONS; b++) {
            goo_check(type_equals(channel[a], again[b]) == (a == b), kName[a]);
        }
    }
    goo_check(type_equals(channel[CHANNEL_BOTH], type_channel(integer, CHAN_PATTERN_BASIC)),
              "CHANNEL_BOTH gives the type of type_channel");

    goo_check_row(2, "only a channel with both directions converts");
    for (int from = 0; from < DIRECTIONS; from++) {
        for (int to = 0; to < DIRECTIONS; to++) {
            const bool converts = (from == to) || (from == CHANNEL_BOTH);
            goo_check((type_compatible(channel[from], again[to]) != 0) == converts, kName[from]);
            goo_check(!type_compatible(channel[from], of_string[to]), "the element type must be equal");
        }
    }

    goo_check_row(3, "vtables and generic instances see three types");
    for (int a = 0; a < DIRECTIONS; a++) {
        for (int b = 0; b < DIRECTIONS; b++) {
            char* id_a = type_identity(channel[a], NULL, 0U);
            char* id_b = type_identity(again[b], NULL, 0U);
            goo_check((strcmp(id_a, id_b) == 0) == (a == b), kName[a]);
            free(id_a);
            free(id_b);
        }
    }

    goo_check_row(4, "a bound type parameter keeps the direction");
    Type* bindings[] = {integer};
    Type* parameter = type_param("T", 0, NULL);
    for (int d = 0; d < DIRECTIONS; d++) {
        const Type* bound = type_substitute(type_directed_channel(parameter, (ChannelDirection)d), bindings, 1U);
        goo_check(type_equals(bound, channel[d]), kName[d]);
    }

    goo_check_row(5, "a message shows the type as Go writes it");
    goo_check(strcmp(type_to_string(of_string[CHANNEL_BOTH]), "chan string") == 0, "chan string");
    goo_check(strcmp(type_to_string(of_string[CHANNEL_SEND_ONLY]), "chan<- string") == 0, "chan<- string");
    goo_check(strcmp(type_to_string(of_string[CHANNEL_RECEIVE_ONLY]), "<-chan string") == 0, "<-chan string");

    goo_check_row(6, "an element with one direction");
    Type* reader = of_string[CHANNEL_RECEIVE_ONLY];
    goo_check(strcmp(type_to_string(type_channel(reader, CHAN_PATTERN_BASIC)), "chan (<-chan string)") == 0,
              "parentheses, because `chan <-chan string` is a different type");
    goo_check(strcmp(type_to_string(type_directed_channel(reader, CHANNEL_RECEIVE_ONLY)), "<-chan <-chan string") == 0,
              "no parentheses after an arrow");
    return goo_check_done("channel_direction");
}
