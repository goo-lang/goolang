"""The planted defects of the crash model. disk_crash_test.c must find each one."""

load("//tools:goo_defect.bzl", "defect")

# src/runtime/sim/disk_data.c
DISK_DATA_DEFECTS = {
    "a_block_is_one_write": defect(
        "the states of overwrite 4",
        ("sector += DISK_SECTOR_BYTES", "sector += DISK_BLOCK_BYTES"),
    ),
    "a_later_write_survives_alone": defect(
        "the states of twice 5",
        ("        if (written) survive--;\n", ""),
    ),
    "a_removed_sector_comes_back": defect(
        "the states of again 5",
        ("(written || c->number <= last_size)", "written"),
    ),
    "a_sync_confirms_nothing": defect(
        "the states of overwrite 5",
        ("history->oldest->number <= number", "history->oldest->number < number"),
    ),
    "a_long_write_changes_the_size_at_once": defect(
        "the states of blocks 4",
        ("return border < end ? border : end;", "return border < end ? end : end;"),
    ),
    "a_sync_confirms_later_writes": defect(
        "the states of during 6",
        ("history->oldest->number <= number", "history->oldest->number <= number + 1"),
    ),
    "each_size_change_survives": defect(
        "the states of append 5",
        ("sizes == 0 ? 0 : choose(context, sizes + 1)", "sizes"),
    ),
    "a_loaded_truncate_is_a_write": defect(
        "the states of shorter 5",
        ("        change->truncates = saved.truncates;\n", ""),
    ),
    "growth_is_no_size_change": defect(
        "the states of append 4",
        ("return end > size ? end : size;", "return size;"),
    ),
    "no_write_survives": defect(
        "the states of overwrite 4",
        ("choose(context, writes + 1)", "0"),
        ("return kind == ALL_DATA_KEPT ? writes : ", "return "),
    ),
    "the_last_size_never_survives": defect(
        "the states of shorter 5",
        ("choose(context, sizes + 1)", "choose(context, sizes)"),
    ),
    "zeros_need_the_new_size": defect(
        "the states of shorter 5",
        ("return truncate->offset % DISK_BLOCK_BYTES != 0\n", "return false && truncate->offset % DISK_BLOCK_BYTES != 0\n"),
    ),
    "zeros_reach_the_next_block": defect(
        "the states of again 4",
        ("truncate->offset % DISK_BLOCK_BYTES != 0", "true"),
    ),
}

# src/runtime/sim/disk_data.c against disk_fault_test.c
DISK_FAULT_DEFECTS = {
    "a_failed_sync_loses_later_writes": defect(
        "the later writes are there",
        ("    while (disk_history_waits(history, number)) {\n        failed.newest", "    while (history->oldest != nullptr) {\n        failed.newest"),
    ),
    "a_failed_sync_loses_nothing": defect(
        "the disk can have the old bytes",
        ("disk_history_cut(&failed, choose, context)", "disk_history_cut(&failed, disk_keep_all, context)"),
    ),
    "a_truncate_damages_a_block": defect(
        "a truncate writes no data",
        ("writes += c->truncates ? 0 : 1;", "writes++;"),
        ("while (c->truncates || skip > 0) {\n        skip -= c->truncates ? 0 : 1;", "while (skip > 0) {\n        skip--;"),
    ),
    "only_the_first_block_is_damaged": defect(
        "each block of each write",
        ("(first + choose(context, (uint32_t)(last - first) + 1))", "(first + 0 * last)"),
    ),
}

# src/runtime/sim/disk_names.c
DISK_NAME_DEFECTS = {
    "a_file_keeps_its_old_name": defect(
        "the states of replace 6",
        ("if (names[i].name != nullptr && names[i].dir == change->to.dir", "if (i == change->file && names[i].name != nullptr && names[i].dir == change->to.dir"),
    ),
    "a_lost_change_loses_nothing_more": defect(
        "the states of move 5",
        ("            lost_dirs[c->from_dir] = true;\n", ""),
    ),
    "a_loaded_move_has_one_directory": defect(
        "the states of move 5",
        (".dir = saved.from_dir }", ".dir = to.dir }"),
    ),
    "a_move_is_safe_in_one_directory": defect(
        "the states of move 7",
        ("(safe_dirs[c->from_dir] || safe_dirs[c->to.dir])", "safe_dirs[c->from_dir]"),
    ),
    "a_name_is_safe_at_once": defect(
        "the states of new 1",
        ("choose(context, left + 1) != 0", "choose(context, left + 1) < left + 2"),
    ),
    "a_sync_of_a_directory_does_nothing": defect(
        "the states of replace 7",
        ("c->number <= number &&", "c->number < number &&"),
    ),
}
