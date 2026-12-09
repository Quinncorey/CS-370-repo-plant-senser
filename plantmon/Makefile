# Makefile: top-level build: builds everything, `make install`
#
# Targets (the analyzer is being built in steps A1-A6, handoff-for-larry.md):
#   make            build/bin/plant-store, build/bin/plant-sampler
#   make test       unit tests + crashsim (200 kills)
#   make asan       same tests under clang ASan+UBSan (gcc's libasan is not
#                   installed on the CS lab machines)
#   make memcheck   unit tests under valgrind
#   make bench      fsync-interval sweep for the mechanism D write-up
#   make soakcheck  1 h soak against the running plantmon.service (Pi, root)
#   make soak       48 h soak, detached (soak/soak.sh status | note | stop)

BUILD    ?= build
CC       ?= cc
SAN      ?=
CFLAGS   ?= -O2 -g
CFLAGS   += -std=c17 -Wall -Wextra -Werror -Wvla -Iinclude -Istore -Isampler -Ianalyzer $(SAN)
LDFLAGS  += $(SAN)
LDLIBS   += -lpthread -lrt
SQLITE   := -lsqlite3

PLOG_OBJS := $(BUILD)/store/plog.o $(BUILD)/include/crc32.o
DB_OBJS   := $(BUILD)/store/plantdb.o
HB_OBJS   := $(BUILD)/include/heartbeat.o
SAMPLER_OBJS := $(BUILD)/sampler/i2c.o $(BUILD)/sampler/ads1115.o $(BUILD)/sampler/bme280.o $(BUILD)/sampler/button.o \
                $(BUILD)/sampler/agg.o $(BUILD)/sampler/ring_prod.o $(BUILD)/sampler/synth.o $(BUILD)/sampler/replay.o \
                $(BUILD)/sampler/pico.o
TESTS     := $(BUILD)/bin/test_crc32 $(BUILD)/bin/test_plog $(BUILD)/bin/test_plantdb $(BUILD)/bin/crashsim $(BUILD)/bin/test_heartbeat \
             $(BUILD)/bin/test_store_hb $(BUILD)/bin/test_store_mq $(BUILD)/bin/test_store_clock $(BUILD)/bin/test_store_boot \
             $(BUILD)/bin/plant-store-fault $(BUILD)/bin/test_store_fault $(BUILD)/bin/test_store_stop \
             $(BUILD)/bin/test_ads1115 $(BUILD)/bin/test_bme280 $(BUILD)/bin/test_button $(BUILD)/bin/test_sampler \
             $(BUILD)/bin/test_agg $(BUILD)/bin/test_ring_prod $(BUILD)/bin/test_synth \
             $(BUILD)/bin/test_pipeline $(BUILD)/bin/test_replay $(BUILD)/bin/fake_child $(BUILD)/bin/test_supervisor \
             $(BUILD)/bin/fake_analyzer $(BUILD)/bin/test_plantctl $(BUILD)/bin/test_led_pattern \
             $(BUILD)/bin/test_ui $(BUILD)/bin/test_http $(BUILD)/bin/plog_count $(BUILD)/bin/test_logline \
             $(BUILD)/bin/test_window $(BUILD)/bin/test_model $(BUILD)/bin/test_analyzer \
             $(BUILD)/bin/test_pico $(BUILD)/bin/plog_dump $(BUILD)/bin/test_plog_dump \
             $(BUILD)/bin/test_d1 $(BUILD)/bin/test_oled_text
FAULT_WRAP := -Wl,--wrap=pwrite,--wrap=fdatasync

.PHONY: all test asan memcheck bench clean soak soakcheck
all: $(BUILD)/bin/plant-store $(BUILD)/bin/plant-sampler $(BUILD)/bin/plant-supervisor \
     $(BUILD)/bin/plantctl $(BUILD)/bin/plant-ui $(BUILD)/bin/plant-analyzer

$(BUILD)/bin/plant-analyzer: $(BUILD)/analyzer/plant-analyzer.o $(BUILD)/analyzer/model.o $(BUILD)/analyzer/window.o \
                             $(PLOG_OBJS) $(DB_OBJS) $(HB_OBJS)
	@mkdir -p $(dir $@)
	$(CC) $(LDFLAGS) $^ $(LDLIBS) $(SQLITE) -lm -o $@

$(BUILD)/bin/plant-ui: $(BUILD)/ui/plant-ui.o $(BUILD)/ui/status_text.o $(BUILD)/ui/led.o $(BUILD)/ui/http.o \
                       $(BUILD)/ui/oled.o $(BUILD)/ui/oled_text.o $(HB_OBJS)
	@mkdir -p $(dir $@)
	$(CC) $(LDFLAGS) $^ $(LDLIBS) -o $@

$(BUILD)/bin/plantctl: $(BUILD)/ui/plantctl.o $(BUILD)/ui/status_text.o $(DB_OBJS)
	@mkdir -p $(dir $@)
	$(CC) $(LDFLAGS) $^ $(LDLIBS) $(SQLITE) -o $@

$(BUILD)/bin/plant-supervisor: $(BUILD)/supervisor/plant-supervisor.o
	@mkdir -p $(dir $@)
	$(CC) $(LDFLAGS) $^ $(LDLIBS) -o $@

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

$(BUILD)/bin/plant-sampler: $(BUILD)/sampler/plant-sampler.o $(SAMPLER_OBJS) $(DB_OBJS) $(HB_OBJS)
	@mkdir -p $(dir $@)
	$(CC) $(LDFLAGS) $^ $(SQLITE) $(LDLIBS) -o $@

# Sampler driver tests link tests/fake_i2c.o in place of sampler/i2c.o.
$(BUILD)/bin/test_ads1115: $(BUILD)/tests/test_ads1115.o $(BUILD)/sampler/ads1115.o $(BUILD)/tests/fake_i2c.o
	@mkdir -p $(dir $@)
	$(CC) $(LDFLAGS) $^ $(LDLIBS) -o $@

$(BUILD)/bin/test_bme280: $(BUILD)/tests/test_bme280.o $(BUILD)/sampler/bme280.o $(BUILD)/tests/fake_i2c.o
	@mkdir -p $(dir $@)
	$(CC) $(LDFLAGS) $^ $(LDLIBS) -o $@

$(BUILD)/bin/test_button: $(BUILD)/tests/test_button.o $(BUILD)/sampler/button.o
	@mkdir -p $(dir $@)
	$(CC) $(LDFLAGS) $^ $(LDLIBS) -o $@

$(BUILD)/bin/test_sampler: $(BUILD)/tests/test_sampler.o $(DB_OBJS)
	@mkdir -p $(dir $@)
	$(CC) $(LDFLAGS) $^ $(SQLITE) $(LDLIBS) -o $@

$(BUILD)/bin/test_window: $(BUILD)/tests/test_window.o $(BUILD)/analyzer/window.o
	@mkdir -p $(dir $@)
	$(CC) $(LDFLAGS) $^ $(LDLIBS) -o $@

$(BUILD)/bin/test_analyzer: $(BUILD)/tests/test_analyzer.o $(PLOG_OBJS) $(DB_OBJS)
	@mkdir -p $(dir $@)
	$(CC) $(LDFLAGS) $^ $(LDLIBS) $(SQLITE) -o $@

$(BUILD)/bin/test_model: $(BUILD)/tests/test_model.o $(BUILD)/analyzer/model.o $(BUILD)/analyzer/window.o
	@mkdir -p $(dir $@)
	$(CC) $(LDFLAGS) $^ $(LDLIBS) -lm -o $@

$(BUILD)/bin/test_agg: $(BUILD)/tests/test_agg.o $(BUILD)/sampler/agg.o $(DB_OBJS)
	@mkdir -p $(dir $@)
	$(CC) $(LDFLAGS) $^ $(SQLITE) $(LDLIBS) -o $@

$(BUILD)/bin/test_pipeline: $(BUILD)/tests/test_pipeline.o $(PLOG_OBJS) $(DB_OBJS)
	@mkdir -p $(dir $@)
	$(CC) $(LDFLAGS) $^ $(SQLITE) $(LDLIBS) -o $@

$(BUILD)/bin/test_logline: $(BUILD)/tests/test_logline.o $(DB_OBJS)
	@mkdir -p $(dir $@)
	$(CC) $(LDFLAGS) $^ $(SQLITE) $(LDLIBS) -o $@

$(BUILD)/bin/test_replay: $(BUILD)/tests/test_replay.o $(BUILD)/sampler/replay.o $(PLOG_OBJS)
	@mkdir -p $(dir $@)
	$(CC) $(LDFLAGS) $^ $(LDLIBS) -o $@

$(BUILD)/bin/test_synth: $(BUILD)/tests/test_synth.o $(BUILD)/sampler/synth.o $(BUILD)/sampler/agg.o $(DB_OBJS)
	@mkdir -p $(dir $@)
	$(CC) $(LDFLAGS) $^ $(SQLITE) $(LDLIBS) -o $@

# Pico serial protocol: parser + a pty standing in for /dev/ttyACM0.
$(BUILD)/bin/test_pico: $(BUILD)/tests/test_pico.o $(BUILD)/sampler/pico.o
	@mkdir -p $(dir $@)
	$(CC) $(LDFLAGS) $^ $(LDLIBS) -o $@

$(BUILD)/bin/test_ring_prod: $(BUILD)/tests/test_ring_prod.o $(BUILD)/sampler/ring_prod.o
	@mkdir -p $(dir $@)
	$(CC) $(LDFLAGS) $^ $(LDLIBS) -o $@

$(BUILD)/bin/test_crc32: $(BUILD)/tests/test_crc32.o $(BUILD)/include/crc32.o
	@mkdir -p $(dir $@)
	$(CC) $(LDFLAGS) $^ $(LDLIBS) -o $@

$(BUILD)/bin/test_plog: $(BUILD)/tests/test_plog.o $(PLOG_OBJS)
	@mkdir -p $(dir $@)
	$(CC) $(LDFLAGS) $^ $(LDLIBS) -o $@

# Eval #2 log census (read-only); built with the tests, not run by them.
$(BUILD)/bin/plog_count: $(BUILD)/tests/plog_count.o $(PLOG_OBJS)
	@mkdir -p $(dir $@)
	$(CC) $(LDFLAGS) $^ $(LDLIBS) -o $@

# Soak recording (soak/soak.sh): plog -> CSV with wall time. Read-only, like plog_count.
$(BUILD)/bin/plog_dump: $(BUILD)/soak/plog_dump.o $(PLOG_OBJS)
	@mkdir -p $(dir $@)
	$(CC) $(LDFLAGS) $^ $(LDLIBS) -o $@

$(BUILD)/soak/test_plog_dump.o: CFLAGS += -Itests
$(BUILD)/bin/test_plog_dump: $(BUILD)/soak/test_plog_dump.o $(PLOG_OBJS)
	@mkdir -p $(dir $@)
	$(CC) $(LDFLAGS) $^ $(LDLIBS) -o $@

# Pico OLED (pico/d1.[ch]): the D1 screen-text parser is pure C, so it is tested here
# even though the firmware itself is built only on the Pi with the Pico SDK.
$(BUILD)/pico/test_d1.o: CFLAGS += -Itests -Ipico
$(BUILD)/bin/test_d1: $(BUILD)/pico/test_d1.o $(BUILD)/pico/d1.o
	@mkdir -p $(dir $@)
	$(CC) $(LDFLAGS) $^ $(LDLIBS) -o $@

# plant-ui's side of the OLED: pm_status -> D1 line, limits from pico/d1.h. The test
# parses every frame with the Pico's own parser (pico/d1.o).
$(BUILD)/ui/oled_text.o: CFLAGS += -Ipico
$(BUILD)/tests/test_oled_text.o: CFLAGS += -Iui -Ipico
$(BUILD)/bin/test_oled_text: $(BUILD)/tests/test_oled_text.o $(BUILD)/ui/oled_text.o $(BUILD)/pico/d1.o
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

$(BUILD)/bin/fake_child: $(BUILD)/tests/fake_child.o $(HB_OBJS)
	@mkdir -p $(dir $@)
	$(CC) $(LDFLAGS) $^ $(LDLIBS) -o $@

$(BUILD)/bin/fake_analyzer: $(BUILD)/tests/fake_analyzer.o
	@mkdir -p $(dir $@)
	$(CC) $(LDFLAGS) $^ $(LDLIBS) -o $@

$(BUILD)/tests/test_plantctl.o: CFLAGS += -Iui
$(BUILD)/tests/test_led_pattern.o: CFLAGS += -Iui
$(BUILD)/tests/test_http.o: CFLAGS += -Iui

$(BUILD)/bin/test_http: $(BUILD)/tests/test_http.o $(BUILD)/ui/http.o $(BUILD)/ui/status_text.o
	@mkdir -p $(dir $@)
	$(CC) $(LDFLAGS) $^ $(LDLIBS) -o $@

$(BUILD)/bin/test_led_pattern: $(BUILD)/tests/test_led_pattern.o $(BUILD)/ui/led.o
	@mkdir -p $(dir $@)
	$(CC) $(LDFLAGS) $^ $(LDLIBS) -o $@

$(BUILD)/bin/test_ui: $(BUILD)/tests/test_ui.o
	@mkdir -p $(dir $@)
	$(CC) $(LDFLAGS) $^ $(LDLIBS) -o $@

$(BUILD)/bin/test_plantctl: $(BUILD)/tests/test_plantctl.o $(BUILD)/ui/status_text.o $(DB_OBJS)
	@mkdir -p $(dir $@)
	$(CC) $(LDFLAGS) $^ $(LDLIBS) $(SQLITE) -o $@

$(BUILD)/bin/test_store_stop: $(BUILD)/tests/test_store_stop.o $(BUILD)/sampler/ring_prod.o $(PLOG_OBJS)
	@mkdir -p $(dir $@)
	$(CC) $(LDFLAGS) $^ $(LDLIBS) -o $@

$(BUILD)/bin/test_supervisor: $(BUILD)/tests/test_supervisor.o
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
	$(BUILD)/bin/test_store_stop $(BUILD)/bin/plant-store
	$(BUILD)/bin/test_ads1115
	$(BUILD)/bin/test_bme280
	$(BUILD)/bin/test_button
	$(BUILD)/bin/test_sampler $(BUILD)/bin/plant-sampler data
	$(BUILD)/bin/test_agg
	$(BUILD)/bin/test_window
	$(BUILD)/bin/test_model
	$(BUILD)/bin/test_analyzer $(BUILD)/bin/plant-analyzer data
	$(BUILD)/bin/test_ring_prod
	$(BUILD)/bin/test_synth
	$(BUILD)/bin/test_pico
	$(BUILD)/bin/test_pipeline $(BUILD)/bin/plant-store $(BUILD)/bin/plant-sampler data $(BUILD)/bin/plant-supervisor
	$(BUILD)/bin/test_supervisor $(BUILD)/bin/plant-supervisor $(BUILD)/bin/fake_child
	$(BUILD)/bin/test_plantctl $(BUILD)/bin/plantctl $(BUILD)/bin/fake_analyzer data
	$(BUILD)/bin/test_led_pattern
	$(BUILD)/bin/test_ui $(BUILD)/bin/plant-ui $(BUILD)/bin/fake_analyzer ui/web
	$(BUILD)/bin/test_http
	$(BUILD)/bin/test_replay $(BUILD)/bin/plant-store $(BUILD)/bin/plant-sampler
	$(BUILD)/bin/test_logline $(BUILD)/bin/plant-supervisor $(BUILD)/bin/plant-store $(BUILD)/bin/plant-sampler $(BUILD)/bin/plant-ui data ui/web
	$(BUILD)/bin/test_plog_dump $(BUILD)/bin/plog_dump
	$(BUILD)/bin/test_d1
	$(BUILD)/bin/test_oled_text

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
	valgrind -q --error-exitcode=1 --leak-check=full --trace-children=yes \
		$(BUILD)/bin/test_store_stop $(BUILD)/bin/plant-store
	valgrind -q --error-exitcode=1 --leak-check=full $(BUILD)/bin/test_ads1115
	valgrind -q --error-exitcode=1 --leak-check=full $(BUILD)/bin/test_bme280
	valgrind -q --error-exitcode=1 --leak-check=full --track-fds=yes $(BUILD)/bin/test_button
	valgrind -q --error-exitcode=1 --leak-check=full --trace-children=yes \
		$(BUILD)/bin/test_sampler $(BUILD)/bin/plant-sampler data
	valgrind -q --error-exitcode=1 --leak-check=full $(BUILD)/bin/test_agg
	valgrind -q --error-exitcode=1 --leak-check=full --track-fds=yes $(BUILD)/bin/test_pico
	valgrind -q --error-exitcode=1 --leak-check=full $(BUILD)/bin/test_window
	valgrind -q --error-exitcode=1 --leak-check=full $(BUILD)/bin/test_model
	valgrind -q --error-exitcode=1 --leak-check=full --trace-children=yes \
		$(BUILD)/bin/test_analyzer $(BUILD)/bin/plant-analyzer data
	valgrind -q --error-exitcode=1 --leak-check=full $(BUILD)/bin/test_ring_prod
	valgrind -q --error-exitcode=1 --leak-check=full $(BUILD)/bin/test_synth
	valgrind -q --error-exitcode=1 --leak-check=full --trace-children=yes \
		$(BUILD)/bin/test_pipeline $(BUILD)/bin/plant-store $(BUILD)/bin/plant-sampler data $(BUILD)/bin/plant-supervisor
	valgrind -q --error-exitcode=1 --leak-check=full --trace-children=yes \
		$(BUILD)/bin/test_replay $(BUILD)/bin/plant-store $(BUILD)/bin/plant-sampler
	valgrind -q --error-exitcode=1 --leak-check=full --trace-children=yes \
		--trace-children-skip='*/fake_child' \
		$(BUILD)/bin/test_supervisor $(BUILD)/bin/plant-supervisor $(BUILD)/bin/fake_child
	valgrind -q --error-exitcode=1 --leak-check=full --trace-children=yes \
		--trace-children-skip='*/fake_analyzer' \
		$(BUILD)/bin/test_plantctl $(BUILD)/bin/plantctl $(BUILD)/bin/fake_analyzer data
	valgrind -q --error-exitcode=1 --leak-check=full $(BUILD)/bin/test_led_pattern
	valgrind -q --error-exitcode=1 --leak-check=full --trace-children=yes \
		--trace-children-skip='*/fake_analyzer' \
		$(BUILD)/bin/test_ui $(BUILD)/bin/plant-ui $(BUILD)/bin/fake_analyzer ui/web
	valgrind -q --error-exitcode=1 --leak-check=full $(BUILD)/bin/test_http
	valgrind -q --error-exitcode=1 --leak-check=full --trace-children=yes \
		$(BUILD)/bin/test_plog_dump $(BUILD)/bin/plog_dump
	valgrind -q --error-exitcode=1 --leak-check=full $(BUILD)/bin/test_d1
	valgrind -q --error-exitcode=1 --leak-check=full $(BUILD)/bin/test_oled_text

# 48 h soak against the installed plantmon.service (run on the Pi, as root).
# It detaches: check it with `soak/soak.sh status`, end it early with `soak/soak.sh stop`.
# Options go in SOAK_ARGS, e.g. make soak SOAK_ARGS="-b /mnt/soakusb".
soak: $(BUILD)/bin/plog_count $(BUILD)/bin/plog_dump
	soak/soak.sh start $(SOAK_ARGS)

# 1 h miniature of the soak, in the foreground. Fails on a seq jump, a gap or
# bad record, a RESTART line, or fewer than 99 % of the expected aggregates.
soakcheck: $(BUILD)/bin/plog_count $(BUILD)/bin/plog_dump
	soak/soak.sh run -d 3600 $(SOAK_ARGS)

bench: $(BUILD)/bin/bench_plog
	$(BUILD)/bin/bench_plog

clean:
	rm -rf build

-include $(shell find $(BUILD) -name '*.d' 2>/dev/null)
