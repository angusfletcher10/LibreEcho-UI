CC ?= cc
CFLAGS ?= -O3 -g0
WARN = -std=c11 -Wall -Wextra -Werror
DIR ?= build
TRACK = ../../src/adapter/tracking
WARN += -I$(TRACK)
EARS = $(addprefix $(TRACK)/,array.c beam.c ears.c spatial.c)
HEADERS = $(addprefix $(TRACK)/,array.h beam.h fft.h ears.h spatial.h listener.h)
SRC = main.c $(TRACK)/tracking.c $(EARS) $(TRACK)/capture.c $(TRACK)/stream.c report.c
BIN = $(DIR)/micd

all: $(BIN) ringd

ringd: $(DIR)/ringd

$(DIR)/ringd: $(TRACK)/ring/main.c $(TRACK)/ring.h $(TRACK)/listener.h
	mkdir -p $(DIR)
	$(CC) $(CFLAGS) $(WARN) $(TRACK)/ring/main.c $(LDFLAGS) -o $@

$(BIN): $(SRC) $(HEADERS) session.h $(TRACK)/capture.h $(TRACK)/stream.h $(DIR)/viewer.h
	$(CC) $(CFLAGS) $(WARN) -I$(DIR) $(SRC) $(LDFLAGS) -lm -o $@

$(DIR)/viewer.h: viewer.html
	mkdir -p $(DIR)
	python3 -c 'import pathlib,sys; b=pathlib.Path(sys.argv[1]).read_bytes(); print("static const unsigned char viewer[] = {", ",".join(map(str,b)), "};")' $< > $@

ORT_INCLUDE ?= build/ort/include
WAKE = $(addprefix $(TRACK)/,wake/model.c wake/detect.c wake/hybrid.c)
WAKE_HEADERS = $(addprefix $(TRACK)/,wake/model.h wake/detect.h wake/hybrid.h listener.h) $(ORT_INCLUDE)/onnxruntime_c_api.h
waked: $(DIR)/waked
wake-replay: $(DIR)/wake-replay

$(DIR)/waked: $(TRACK)/wake/main.c $(addprefix $(TRACK)/,ring.h wake/stock.c wake/stock.h capture.c capture.h) $(WAKE) $(WAKE_HEADERS)
	mkdir -p $(DIR)
	$(CC) $(CFLAGS) $(WARN) -I$(ORT_INCLUDE) $(TRACK)/wake/main.c $(TRACK)/wake/stock.c $(TRACK)/capture.c $(WAKE) $(LDFLAGS) -pthread -ldl -lm -o $@

$(DIR)/wake-replay: eval/replay.c $(WAKE) $(EARS) $(WAKE_HEADERS) $(HEADERS)
	mkdir -p $(DIR)
	$(CC) $(CFLAGS) $(WARN) -I$(ORT_INCLUDE) eval/replay.c $(WAKE) $(EARS) $(LDFLAGS) -pthread -ldl -lm -o $@

test:
	cd ../.. && python3 -B -m unittest tools.test_micd tools.micd.monitor.test_monitor -v

ORT_LIB ?= build/ort/lib/libonnxruntime.dylib
evaluate: wake-replay
	python3 -B -m eval.paired --runtime "$(abspath $(ORT_LIB))"

scorecard:
	python3 -B -m eval.paired --report eval/paired-results.csv

test-waked: waked wake-replay
	cd ../.. && ORT_LIB="$(abspath $(ORT_LIB))" python3 -B -m unittest tools.test_micd.Micd.check_single_live tools.test_micd.Micd.check_hybrid_live tools.test_micd.Micd.check_stock_live tools.micd.eval.check_listener -v

.PHONY: all test test-waked waked wake-replay evaluate scorecard ringd
