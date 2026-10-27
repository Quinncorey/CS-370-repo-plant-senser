# Makefile: top-level build: builds everything, `make install`
#
# Storage targets only so far (other daemons are still stubs):
#   make            build/bin/plant-store
#   make test       unit tests + crashsim (200 kills)
#   make asan       same tests under clang ASan+UBSan (gcc's libasan is not
#                   installed on the CS lab machines)
#   make memcheck   unit tests under valgrind
#   make bench      fsync-interval sweep for the mechanism D write-up

BUILD    ?= build
CC       ?= cc
SAN      ?=
CFLAGS   ?= -O2 -g
CFLAGS   += -std=c17 -Wall -Wextra -Werror -Wvla -Iinclude -Istore $(SAN)
LDFLAGS  += $(SAN)
LDLIBS   += -lpthread -lrt
SQLITE   := -lsqlite3

PLOG_OBJS := $(BUILD)/store/plog.o $(BUILD)/include/crc32.o
DB_OBJS   := $(BUILD)/store/plantdb.o
HB_OBJS   := $(BUILD)/include/heartbeat.o
TESTS     := $(BUILD)/bin/test_crc32 $(BUILD)/bin/test_plog $(BUILD)/bin/test_plantdb $(BUILD)/bin/crashsim $(BUILD)/bin/test_heartbeat \
             $(BUILD)/bin/test_store_hb $(BUILD)/bin/test_store_mq $(BUILD)/bin/test_store_clock $(BUILD)/bin/test_store_boot \
             $(BUILD)/bin/plant-store-fault $(BUILD)/bin/test_store_fault
FAULT_WRAP := -Wl,--wrap=pwrite,--wrap=fdatasync

.PHONY: all test asan memcheck bench clean
all: $(BUILD)/bin/plant-store

$(BUILD)/%.o: %.c
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) -MMD -MP -c $< -o $@

$(BUILD)/bin/plant-store: $(BUILD)/store/plant-store.o $(PLOG_OBJS) $(HB_OBJS)
	@mkdir -p $(dir $@)
	$(CC) $(LDFLAGS) $^ $(LDLIBS) -o $@

# Test-only: plant-store with fault_shim.o wrapped in; the production binary never links it.
$(BUILD)/bin/plant-store-fault: $(BUILD)/store/plant-store.o $(PLOG_OBJS) $(HB_OBJS) $(BUILD)/tests/fault_shim.o
	@mkdir -p $(dir $@)
	$(CC) $(LDFLAGS) $(FAULT_WRAP) $^ $(LDLIBS) -o $@

$(BUILD)/bin/test_crc32: $(BUILD)/tests/test_crc32.o $(BUILD)/include/crc32.o
	@mkdir -p $(dir $@)
	$(CC) $(LDFLAGS) $^ $(LDLIBS) -o $@

$(BUILD)/bin/test_plog: $(BUILD)/tests/test_plog.o $(PLOG_OBJS)
	@mkdir -p $(dir $@)
	$(CC) $(LDFLAGS) $^ $(LDLIBS) -o $@

$(BUILD)/bin/crashsim: $(BUILD)/tests/crashsim.o $(PLOG_OBJS)
	@mkdir -p $(dir $@)
	$(CC) $(LDFLAGS) $^ $(LDLIBS) -o $@

$(BUILD)/bin/bench_plog: $(BUILD)/tests/bench_plog.o $(PLOG_OBJS)
	@mkdir -p $(dir $@)
	$(CC) $(LDFLAGS) $^ $(LDLIBS) -o $@

$(BUILD)/bin/test_plantdb: $(BUILD)/tests/test_plantdb.o $(DB_OBJS)
	@mkdir -p $(dir $@)
	$(CC) $(LDFLAGS) $^ $(SQLITE) $(LDLIBS) -o $@

$(BUILD)/bin/test_heartbeat: $(BUILD)/tests/test_heartbeat.o $(HB_OBJS)
	@mkdir -p $(dir $@)
	$(CC) $(LDFLAGS) $^ $(LDLIBS) -o $@

$(BUILD)/bin/test_store_hb: $(BUILD)/tests/test_store_hb.o
	@mkdir -p $(dir $@)
	$(CC) $(LDFLAGS) $^ $(LDLIBS) -o $@

$(BUILD)/bin/test_store_mq: $(BUILD)/tests/test_store_mq.o
	@mkdir -p $(dir $@)
	$(CC) $(LDFLAGS) $^ $(LDLIBS) -o $@

$(BUILD)/bin/test_store_clock: $(BUILD)/tests/test_store_clock.o $(PLOG_OBJS)
	@mkdir -p $(dir $@)
	$(CC) $(LDFLAGS) $^ $(LDLIBS) -o $@

$(BUILD)/bin/test_store_boot: $(BUILD)/tests/test_store_boot.o $(PLOG_OBJS)
	@mkdir -p $(dir $@)
	$(CC) $(LDFLAGS) $^ $(LDLIBS) -o $@

$(BUILD)/bin/test_store_fault: $(BUILD)/tests/test_store_fault.o $(PLOG_OBJS)
	@mkdir -p $(dir $@)
	$(CC) $(LDFLAGS) $^ $(LDLIBS) -o $@

test: all $(TESTS)
	$(BUILD)/bin/test_crc32
	$(BUILD)/bin/test_plog
	$(BUILD)/bin/test_plantdb data
	$(BUILD)/bin/crashsim 200
	$(BUILD)/bin/test_heartbeat
	$(BUILD)/bin/test_store_hb $(BUILD)/bin/plant-store
	$(BUILD)/bin/test_store_mq $(BUILD)/bin/plant-store
	$(BUILD)/bin/test_store_clock $(BUILD)/bin/plant-store
	$(BUILD)/bin/test_store_boot $(BUILD)/bin/plant-store
	$(BUILD)/bin/test_store_fault $(BUILD)/bin/plant-store-fault

asan:
	$(MAKE) BUILD=build/asan CC=clang SAN="-fsanitize=address,undefined -fno-omit-frame-pointer -fno-sanitize-recover=all" test

memcheck: all $(TESTS)
	valgrind -q --error-exitcode=1 --leak-check=full $(BUILD)/bin/test_crc32
	valgrind -q --error-exitcode=1 --leak-check=full $(BUILD)/bin/test_plog
	valgrind -q --error-exitcode=1 --leak-check=full $(BUILD)/bin/test_plantdb data
	valgrind -q --error-exitcode=1 --leak-check=full $(BUILD)/bin/test_heartbeat
	valgrind -q --error-exitcode=1 --leak-check=full --trace-children=yes \
		$(BUILD)/bin/test_store_hb $(BUILD)/bin/plant-store
	valgrind -q --error-exitcode=1 --leak-check=full --trace-children=yes \
		$(BUILD)/bin/test_store_mq $(BUILD)/bin/plant-store
	valgrind -q --error-exitcode=1 --leak-check=full --trace-children=yes \
		$(BUILD)/bin/test_store_clock $(BUILD)/bin/plant-store
	valgrind -q --error-exitcode=1 --leak-check=full --trace-children=yes \
		$(BUILD)/bin/test_store_boot $(BUILD)/bin/plant-store
	valgrind -q --error-exitcode=1 --leak-check=full --trace-children=yes \
		$(BUILD)/bin/test_store_fault $(BUILD)/bin/plant-store-fault

bench: $(BUILD)/bin/bench_plog
	$(BUILD)/bin/bench_plog

clean:
	rm -rf build

-include $(shell find $(BUILD) -name '*.d' 2>/dev/null)
