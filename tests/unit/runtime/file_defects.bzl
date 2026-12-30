"""The planted defects of the file calls and of the table of open files.

Each one is a mistake that the tests of these files must find.
"""

load("//tools:goo_defect.bzl", "defect")

# src/runtime/file_posix.c against file_test.c.
FILE_CALL_DEFECTS = {
    "a_full_pipe_is_an_error": defect(
        "the write gives its four bytes and not EAGAIN",
        ("while (is_not_ready(n)) {", "while (n == INT64_MIN) {"),
    ),
    "a_child_inherits_a_file": defect(
        "each file closes in a child",
        ("flags | O_CLOEXEC", "flags"),
    ),
    "a_child_inherits_a_moved_file": defect(
        "the moved file closes in a child",
        ("F_DUPFD_CLOEXEC", "F_DUPFD"),
    ),
    "a_directory_replaces_itself": defect(
        "a directory over its own name",
        (" && (strcmp(from, to) != 0)", ""),
    ),
    "a_file_gets_the_number_of_the_input": defect(
        "the number 0 was free, and the file has another one",
        ("(fd > STDERR_FILENO)", "(fd >= STDIN_FILENO)"),
    ),
    "a_first_try_ends_the_file": defect(
        "each byte after a first try with no data",
        ("((n < 0) || ((n == 0) && !zero_is_the_end()))", "((n == 0) && !zero_is_the_end())"),
        ("    goo_sched_kept_token();\n    return n;", "    goo_sched_kept_token();\n    return (n < 0) ? 0 : n;"),
    ),
    "each_kernel_is_old": defect(
        "only an old kernel needs a normal read for the end",
        ("(major == 5) && (minor >= 11)", "(major == 5) && (minor >= 12)"),
    ),
    "a_missing_file_is_the_second_reason": defect(
        "a missing file is the first reason",
        ("        return -(int64_t)errno;\n", "        return -(int64_t)EEXIST;\n"),
    ),
    "a_moved_file_keeps_its_first_number": defect(
        "the number 0 is free again",
        ("    (void)close((int)fd);\n", ""),
    ),
    "a_rename_replaces_a_directory": defect(
        "a directory is not replaced",
        ("|| !S_ISDIR(new.st_mode)", "|| S_ISDIR(new.st_mode)"),
    ),
    "a_sync_keeps_the_token": defect(
        "Row 9",
        (
            "    goo_file_wait_begin(is_on_disk(file));\n    UNTIL_NOT_INTERRUPTED(code, fsync(descriptor(file)));\n    return wait_end(is_on_disk(file), code);",
            "    UNTIL_NOT_INTERRUPTED(code, fsync(descriptor(file)));\n    return code;",
        ),
    ),
    "a_sync_stops_after_a_signal": defect(
        "one sync after the signal",
        ("UNTIL_NOT_INTERRUPTED(code, fsync(descriptor(file)));", "code = code_of(fsync(descriptor(file)));"),
    ),
    "a_write_at_an_offset_keeps_the_token": defect(
        "Row 9",
        (
            "    goo_file_wait_begin(is_on_disk(file));\n    UNTIL_NOT_INTERRUPTED(n, pwrite(descriptor(file), data, size, (off_t)offset));\n    return wait_end(is_on_disk(file), n);",
            "    UNTIL_NOT_INTERRUPTED(n, pwrite(descriptor(file), data, size, (off_t)offset));\n    return n;",
        ),
    ),
    "two_names_of_a_directory_are_refused": defect(
        "the system answers for another name of it",
        ("(is_same && ", "(!is_same && "),
    ),
    "a_large_read_keeps_the_token": defect(
        "no first try",
        (" || (size > (size_t)k_first_try_max)", ""),
    ),
    "a_negative_offset_is_the_current_position": defect(
        "the offset -1 is an error",
        ("(offset >= 0) ? read_from_memory(file, data, size, (off_t)offset) : -1", "read_from_memory(file, data, size, (off_t)offset)"),
    ),
    "a_fifo_keeps_its_place": defect(
        "each reader waits in open",
        ("!is_disk_kind(&st)", "S_ISDIR(st.st_mode)"),
    ),
    "a_signal_is_a_failure": defect(
        "os.WriteFile gives no error",
        ("code == -(int64_t)EINTR", "code == INT64_MIN"),
    ),
    "the_kind_is_never_asked": defect(
        "each reader waits in open",
        ("(GOO_FILE_CALLS_MAX / 2)", "INT32_MIN"),
    ),
}

# src/runtime/file_wait.c against file_test.c.
FILE_WAIT_DEFECTS = {
    "a_call_keeps_the_token": defect(
        "Row 2",
        ("    goo_sched_enter_blocking();\n", ""),
        ("    goo_sched_exit_blocking();\n", ""),
    ),
    "a_place_is_given_two_times": defect(
        "a read more than 256 waits",
        ("    g_places.given--;\n", ""),
    ),
    "no_limit_of_the_calls": defect(
        "a read more than 256 waits",
        ("(atomic_fetch_sub(&g_places.free, 1) > 0)", "(atomic_fetch_sub(&g_places.free, 1) > INT32_MIN)"),
    ),
    "no_waiter_wakes": defect(
        "Row 3",
        ("    (void)goo_sched_wake_one(&g_places.waiters);\n", ""),
    ),
    "one_place_too_few": defect(
        "256 reads are in progress",
        ("(atomic_fetch_sub(&g_places.free, 1) > 0)", "(atomic_fetch_sub(&g_places.free, 1) > 1)"),
    ),
    "the_place_is_not_given": defect(
        "256 reads are in progress",
        ("    g_places.given++;\n", ""),
    ),
    "the_place_stays_taken": defect(
        "256 reads are in progress",
        ("(atomic_fetch_add(&g_places.free, 1) >= 0)", "(atomic_load(&g_places.free) >= 0)"),
    ),
}

# src/runtime/file_posix.c against file_test.c on Linux 5.10.
OLD_KERNEL_DEFECTS = {
    "the_file_is_cut_short": defect(
        "a first try with 0 bytes is the end, but not on an old kernel",
        ("(minor >= 11)", "(minor >= 10)"),
    ),
}

# src/runtime/file_posix.c against io_test.c.
FILE_ERROR_DEFECTS = {
    "an_error_loses_its_number": defect(
        "read_byte(missing file) = -5",
        ("    return code;\n", "    return (code < 0) ? -(int64_t)EIO : code;\n"),
    ),
}

# src/runtime/os_file.c against os_file_test.c.
OS_FILE_DEFECTS = {
    "a_bad_open_is_no_error": defect(
        "the file closes again",
        ("            (void)goo_file_close(file);\n", ""),
    ),
    "a_bad_read_is_the_end": defect(
        "the text of a read",
        ("is_stuck ? -(int64_t)EIO : last", "is_stuck ? -(int64_t)EIO : 0"),
    ),
    "a_negative_offset_reaches_the_system": defect(
        "the text of ReadAt",
        ("(handle != 0) && (offset < 0)", "(handle != 0) && (offset == INT64_MIN)"),
    ),
    "a_read_at_an_offset_never_ends_its_call": defect(
        "a close that failed",
        ("offset, &moved);\n    goo_file_table_release(handle);\n", "offset, &moved);\n"),
    ),
    "a_second_name_is_cut_at_its_nul_byte": defect(
        "a second name with a NUL byte is refused",
        (" && (new != NULL)) ?", ") ?"),
    ),
    "a_short_read_at_an_offset_ends": defect(
        "three calls fill the buffer",
        ("while ((*moved < size) && (n > 0))", "while ((*moved == 0) && (n > 0))"),
    ),
    "a_stuck_write_at_an_offset_is_no_error": defect(
        "WriteAt with no progress is an error",
        ("kind->is_write && (last == 0)", "kind->is_write && (last == INT64_MIN)"),
    ),
    "a_sync_never_ends_its_call": defect(
        "a close that failed",
        ("goo_file_sync(file);\n        goo_file_table_release(handle);\n", "goo_file_sync(file);\n"),
    ),
    "a_truncate_never_ends_its_call": defect(
        "a close that failed",
        ("goo_file_truncate(file, size);\n        goo_file_table_release(handle);\n", "goo_file_truncate(file, size);\n"),
    ),
    "an_empty_name_has_no_address": defect(
        "the system answers for an empty name",
        ("(text != NULL) ? text : \"\"", "text"),
    ),
    "an_empty_read_of_a_closed_file_is_an_error": defect(
        "an empty ReadAt after the close has no error",
        ("(handle != 0) && (data->length == 0U)", "false"),
    ),
    "each_part_goes_to_the_first_offset": defect(
        "the bytes before the offset stay",
        ("goo_file_pwrite(file, &bytes[*moved], (size_t)left, offset + *moved)", "goo_file_pwrite(file, &bytes[*moved], (size_t)left, offset)"),
    ),
    "each_part_comes_from_the_first_offset": defect(
        "each byte has its place",
        ("goo_file_pread(file, &bytes[*moved], (size_t)left, offset + *moved)", "goo_file_pread(file, &bytes[*moved], (size_t)left, offset)"),
    ),
    "the_end_of_the_file_is_an_error": defect(
        "fewer bytes with no error are the end of the file",
        ("kind->is_write && (last == 0)", "(last == 0)"),
    ),
    "a_short_write_ends": defect(
        "the count is that of all bytes",
        ("while (*written < size)", "while (false)"),
    ),
    "a_write_loses_its_error": defect(
        "the text is that of Go",
        ('        *error = goo_os_error("write", path, err);\n', ""),
    ),
    "a_write_never_ends_its_call": defect(
        "so no Write holds it",
        ("    goo_gmutex_unlock(lock);\n    goo_file_table_release(handle);\n", "    goo_gmutex_unlock(lock);\n"),
    ),
    "no_bytes_are_no_call": defect(
        "the call gives its error",
        ("    *written = 0;\n    do {", "    *written = 0;\n    if (size == 0) { return 0; }\n    do {"),
    ),
    "no_progress_is_no_error": defect(
        "a write with no progress is an error",
        ("return EIO;", "return 0;"),
    ),
    "the_count_is_lost": defect(
        "four bytes arrived",
        ("            return (int)-n;\n", "            *written = 0;\n            return (int)-n;\n"),
    ),
    "the_file_stays_open_after_an_error": defect(
        "the file closes after an error too",
        ("closed = goo_file_close(file);", "closed = (err == 0) ? goo_file_close(file) : 0;"),
    ),
    "the_zero_file_is_a_closed_file": defect(
        "the zero File gives os.ErrInvalid",
        ("(handle == 0) ? &goo_os_err_invalid.error : ", ""),
    ),
    "two_writes_mix": defect(
        "no byte of the other goroutine is between them",
        ("    goo_gmutex_lock(lock);\n", ""),
        ("    goo_gmutex_unlock(lock);\n", "    (void)lock;\n"),
    ),
}

# src/runtime/os_error.c against os_file_test.c.
OS_ERROR_DEFECTS = {
    "a_closed_file_has_no_value": defect(
        "errors.Is finds os.ErrClosed",
        ("reason[0], &reason[1], &goo_os_err_closed.error)", "reason[0], &reason[1], NULL)"),
    ),
    "a_missing_file_has_no_value": defect(
        "the value behind the text",
        ("        case ENOENT:\n            return &goo_os_err_not_exist.error;\n", ""),
    ),
    "the_text_begins_with_a_capital": defect(
        "the text is that of Go",
        ("(char)tolower((unsigned char)reason[0])", "reason[0]"),
    ),
}

# src/runtime/concurrency.c against file_test.c.
SCHEDULER_DEFECTS = {
    "a_loop_of_reads_never_gives_way": defect(
        "the other goroutine runs after read 64",
        ("(self->kept_token_calls >= KEPT_TOKEN_CALLS_MAX)", "(self->kept_token_calls == UINT32_MAX)"),
    ),
    "each_read_after_64_gives_way": defect(
        "it runs 3 times in 200 reads",
        ("        self->kept_token_calls = 0;\n", ""),
    ),
    "the_calls_have_no_threads": defect(
        "Row 3",
        ("(GOO_MAX_OS_THREADS + 128 + GOO_FILE_CALLS_MAX)", "144"),
    ),
}

# src/runtime/file_table.c against file_table_test.c.
FILE_TABLE_DEFECTS = {
    "a_close_leaves_the_slot_open": defect(
        "no new call and no second close",
        ("state & ~OPEN,", "state,"),
    ),
    "a_release_never_retires": defect(
        "the last call closed the file",
        ("(CALLS(before) == 1U)", "(CALLS(before) == 0U)"),
    ),
    "acquire_ignores_the_generation": defect(
        "the old handles stay closed",
        ("(GENERATION(state) == ((uint64_t)handle >> 32)) && ", ""),
    ),
    "close_does_not_wait_for_the_calls": defect(
        "nobody gets the slot",
        ("(CALLS(state) == 0U) ? slot_retire", "(CALLS(state) != UINT32_MAX) ? slot_retire"),
    ),
    "each_release_retires": defect(
        "one call is in progress, so the file is open",
        (" && (CALLS(before) == 1U)", ""),
    ),
    "the_generation_stays": defect(
        "with other handles",
        ("(generation + 1U) << 33,", "generation << 33,"),
    ),
    "the_slot_is_lost": defect(
        "the slots serve again",
        ("        g_free = index;\n", ""),
    ),
}

# src/runtime/file_table.c, with 4 generations, against file_generation_test.c.
LAST_GENERATION_DEFECTS = {
    "the_last_generation_comes_back": defect(
        "the next file gets another slot",
        ("(generation < GENERATION_MAX)", "(generation <= GENERATION_MAX)"),
    ),
}

# src/runtime/concurrency.c against ready_order_test.c.
READY_ORDER_DEFECTS = {
    "a_call_that_ended_goes_to_the_end": defect(
        "the order is XYabcZ",
        ("(tls->requeue_returned != 0)", "(tls->requeue_returned > 1)"),
    ),
    "the_last_call_goes_first": defect(
        "the order is cbaXYZ",
        ("(g_scheduler->returned_tail != NULL) ? &g_scheduler->returned_tail->next : ", ""),
    ),
    "calls_have_no_limit": defect(
        "the order is abcdefghijXkY",
        ("#define RETURNED_IN_ROW_MAX 8", "#define RETURNED_IN_ROW_MAX 100"),
    ),
    "the_count_never_starts_again": defect(
        "the order is abXYcdefghijk",
        ("g_scheduler->returned_in_row = 0;", "g_scheduler->returned_in_row += 0;"),
    ),
}
