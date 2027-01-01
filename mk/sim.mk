# This file holds the build of the deterministic simulator.

# The sim archive (task 5 of the 2026-09-03 deterministic-simulation plan):
# the production runtime objects with src/runtime/sim/sim_os.o in place of
# goo_os_posix.o, plus the scheduler. A separate build product: the
# production archive ($(RUNTIME_LIB)) and its object list do not change.
# sim_far.o, a model of the network, takes the place of far_transport.o, which
# needs NNG. sim_disk.o, a simulated disk, takes the place of file_posix.o.
SIM_OBJS = \
	$(BUILDDIR)/sim/disk_data.o \
	$(BUILDDIR)/sim/disk_names.o \
	$(BUILDDIR)/sim/disk_stop.o \
	$(BUILDDIR)/sim/sim_disk.o \
	$(BUILDDIR)/sim/sim_far.o \
	$(BUILDDIR)/sim/sim_main.o \
	$(BUILDDIR)/sim/sim_os.o \
	$(BUILDDIR)/sim/sim_sched.o \

# qir_sim.o is the GOO_SIM_BUILD variant, so measurement draws use the seam's seeded stream.
SIM_RUNTIME_OBJS = $(filter-out $(BUILDDIR)/runtime/goo_os_posix.o $(BUILDDIR)/runtime/far_transport.o $(BUILDDIR)/runtime/file_posix.o $(BUILDDIR)/runtime/qir_sim.o,$(RUNTIME_OBJS)) $(BUILDDIR)/sim/sim_sched.o $(BUILDDIR)/sim/sim_os.o $(BUILDDIR)/sim/sim_far.o $(BUILDDIR)/sim/disk_data.o $(BUILDDIR)/sim/disk_names.o $(BUILDDIR)/sim/disk_stop.o $(BUILDDIR)/sim/sim_disk.o $(BUILDDIR)/sim/qir_sim.o
SIM_RUNTIME_LIB = $(BUILDDIR)/libgoo_runtime_sim.a
$(BUILDDIR)/sim/%.o: src/runtime/sim/%.c | $(BUILDDIR)
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) $(DEPFLAGS) -Isrc/runtime/sim -c $< -o $@
$(BUILDDIR)/sim/qir_sim.o: src/runtime/qir_sim.c | $(BUILDDIR)
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) $(DEPFLAGS) -DGOO_SIM_BUILD -c $< -o $@
-include $(SIM_OBJS:.o=.d)
-include $(BUILDDIR)/sim/qir_sim.d
$(SIM_RUNTIME_LIB): $(SIM_RUNTIME_OBJS) | $(BUILDDIR)
	rm -f $@ && ar -Drcs $@ $^
.PHONY: sim-runtime-lib
sim-runtime-lib: $(SIM_RUNTIME_LIB)

# A program under test: its own main renamed, so sim_main.o's main runs it
# as coroutine 0. GOO_SIM_BUILD lets a concurrency program drop a check that
# only the production build needs (false_deadlock_test's hook refusal). The concurrency programs build with the flags
# scripts/false_deadlock_probe.sh builds them with; a program in tests/sim
# includes sim.h and asserts, so it takes the runtime's CFLAGS.
build/sim/%: tests/concurrency/%.c $(SIM_RUNTIME_LIB) $(BUILDDIR)/sim/sim_main.o
	@mkdir -p build/sim
	$(CC) -std=c23 -D_GNU_SOURCE -DGOO_SIM_BUILD -Iinclude -I. -Dmain=goo_sim_program_main $< $(BUILDDIR)/sim/sim_main.o $(SIM_RUNTIME_LIB) -lm -o $@
build/sim/%: tests/sim/%.c $(SIM_RUNTIME_LIB) $(BUILDDIR)/sim/sim_main.o
	@mkdir -p build/sim
	$(CC) $(CFLAGS) -Isrc/runtime/sim -Dmain=goo_sim_program_main $< $(BUILDDIR)/sim/sim_main.o $(SIM_RUNTIME_LIB) -lm -o $@
