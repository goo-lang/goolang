# The crash model of the simulated disk, and how to check it on a real kernel

`src/runtime/sim/disk_data.c` and `disk_names.c` decide what a power cut leaves of the
simulated disk under `--fault=power-cut`. `//tests/sim:disk_crash_test` counts through all choices and compares the
list of states with a table. That proves that the code follows the model. It does not prove
that the model is right about a real kernel. This page is the plan for that measurement.

**The rule to prove: a real kernel never shows a state that the model does not permit.**
A model that forbids a real state is dangerous, because a program passes the simulator and
then loses data. A model that permits a state that no kernel shows only makes tests
stricter.

## Status

| File system | Kernel | Result |
|---|---|---|
| ext4, `data=ordered` | | not measured yet |
| XFS | | not measured yet |

## The model

| Part | Rule |
|---|---|
| Size | A prefix of the changes of the size survives. A write that makes the file longer does so block by block (4 KiB). |
| Data | For each sector of 512 bytes, a prefix of its writes survives. The sectors are independent. |
| Both | What a surviving truncate removed does not come back: later data or zeros are there. |
| Truncate | It also writes zeros over the rest of its last block. They can survive when the new size does not. |
| Names | For each directory, a prefix of its changes survives. A rename between two directories survives in both or in none. |
| `Sync` of a file | It confirms the writes that ended before it began. It does not confirm the name. |
| `Sync` of a directory | It confirms the names in it, and each change of two directories with all that came before it. |

## What the program does

`disk_crash_test` has the steps of 13 cases. The simulator, the test and the measurement use
the same table.

- `disk_crash_test model` prints a line for each step: `replace 6: a=AA, a=AA b=BB, a=BB`.
  These are the states that a cut after step 6 can leave.
- `disk_crash_test run CASE DIR` does the steps with system calls. It prints `replace 6`
  when step 6 is done, and waits for a line of input. With `</dev/null` it does not wait.
- `disk_crash_test look CASE DIR` prints the state of the directory in the same form.

One letter is 256 bytes, half a sector. `.` is zeros and `?` is a mix. The directory needs a
directory `d` in it, for the case `move`.

## The measurement

It needs KVM, so CI cannot run it. It needs no root rights: each file system is in an image,
and only the guest mounts it.

1. Make an ext4 image and an XFS image, each with a directory `d` for each case. Keep a copy
   of each image.
2. Start a guest with the image behind the QEMU driver `blklogwrites`. The log has each
   write and each flush in its order.
3. For each case, run `disk_crash_test run`. The guest writes the number of each step that is
   done to a second disk with its own log entry, so the log shows between which steps a
   write came.
4. For each flush in the log, take all writes up to it. Add a subset of the writes after it,
   sector by sector: none, all, each one alone, all but one, and random ones. Each result is
   an image of a disk after a power cut.
5. Start a second guest that mounts each image, so the kernel repairs its journal, and run
   `disk_crash_test look`.
6. Compare each state with the lines of the model for the last step that was done and for
   the step in progress.

## What the run must prove

- [ ] Each state that a guest shows is in the list of the model, for ext4 and for XFS.
- [ ] The instrument can fail: with one state removed from the list of the model, the same
      images give a failure that names the case.
- [ ] The cuts are real: for `overwrite 4`, `append 4`, `hasty 5` and `replace 6`, the guest
      shows at least two different states.
- [ ] A `Sync` works: no image with the flush of the last step shows an older state.
- [ ] `blocks 4` shows a size at a block border, or the page says that no image showed it.
- [ ] `shorter 5` and `tail 4` show zeros with the old size, or the page says the same.
- [ ] The page lists each state of the model that no image showed. Those states make the
      model stricter than this kernel, and they stay.
- [ ] The versions of the kernel, QEMU, and the options of `mkfs` and `mount` are in the
      table above.

## What this cannot show

- A disk that ignores a flush, or that writes a part of a sector.
- Data that changes on the disk later. Only a checksum in the program finds that.
- Another file system, or ext4 with `data=writeback`.
