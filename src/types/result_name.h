// The names of the results of a function. The parser gives `_0`, `_1` and so on to the
// results that have no name in the program.
#ifndef GOO_TYPES_RESULT_NAME_H
#define GOO_TYPES_RESULT_NAME_H

// Is `n` a name that the parser made: `_`, then digits only? False for NULL, "_" and "_x".
int is_synthetic_result_name(const char* n);

#endif // GOO_TYPES_RESULT_NAME_H
