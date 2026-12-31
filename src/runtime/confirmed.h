/* src/runtime/confirmed.h: the values of crash.Confirm (goostd/testing/crash). testing.c
 * forgets them between two tests, and the simulator carries them over a stop of the test. */
#ifndef GOO_RUNTIME_CONFIRMED_H
#define GOO_RUNTIME_CONFIRMED_H

#include "runtime.h"

#include <stddef.h>
#include <stdint.h>

/* The functions of this header take no lock: no goroutine of a test runs. */

void   goo_crash_forget(void);
/* goo_crash_confirm for a start of the test after a stop. */
void   goo_crash_restore(const char* name, int64_t size, int64_t value);
size_t goo_crash_count(void);
/* The value with the number `at`, which is below the count. The name stays with this file,
 * until the next call of goo_crash_forget. */
goo_string_t goo_crash_at(size_t at, int64_t* value);

#endif
