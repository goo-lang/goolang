// The wait of a call on a file, for each body of goo_file.h. During the call, another
// goroutine has the run token.
#ifndef FILE_WAIT_H
#define FILE_WAIT_H

#include <stdbool.h>

// `on_disk` calls have a limit, GOO_FILE_CALLS_MAX. The next one waits for a place.
void goo_file_wait_begin(bool on_disk);
// The goroutine can continue on another thread, so its caller reads errno first.
void goo_file_wait_end(bool on_disk);

// The free places. Below 0, it is the number of goroutines that wait for one.
int goo_file_places_free(void);

#endif // FILE_WAIT_H
