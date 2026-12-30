"""The planted defects of the file calls and of the table of open files.

Each one is a mistake that the tests of these files must find.
"""

load("//tools:goo_defect.bzl", "defect")

# src/runtime/file_posix.c against file_test.c.
FILE_CALL_DEFECTS = {
    "a_call_keeps_the_token": defect(
        "Row 2",
        ("    goo_sched_enter_blocking();\n", ""),
        ("    goo_sched_exit_blocking();\n", ""),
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
    "a_place_is_given_two_times": defect(
        "a read more than 256 waits",
        ("    g_places.given--;\n", ""),
    ),
    "a_signal_is_a_failure": defect(
        "os.WriteFile gives no error",
        ("code == -(int64_t)EINTR", "code == INT64_MIN"),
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
    "the_kind_is_never_asked": defect(
        "each reader waits in open",
        ("(GOO_FILE_CALLS_MAX / 2)", "INT32_MIN"),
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

# src/runtime/io.c against file_test.c.
SHORT_WRITE_DEFECTS = {
    "a_short_write_ends": defect(
        "os.WriteFile gives no error",
        ("        written += (size_t)n;\n", "        written += (size_t)n;\n        break;\n"),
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
