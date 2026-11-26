CXX      := g++
CXXFLAGS := -std=c++17 -O2 -Wall -Wextra -pthread -Iinclude
LDFLAGS  := -pthread -lncurses

TSAN_FLAGS := -std=c++17 -O1 -g -Wall -Wextra -fsanitize=thread -pthread -Iinclude
DBG_FLAGS  := -std=c++17 -O1 -g -Wall -Wextra -pthread -Iinclude

LOGPULSE_SRCS := src/main.cpp src/parser.cpp src/metrics.cpp src/reader.cpp src/worker.cpp src/ipc.cpp src/coordinator.cpp src/live_watcher.cpp src/signals.cpp src/tui.cpp src/instance_lock.cpp
LOGPULSE_OBJS := $(patsubst src/%.cpp,build/%.o,$(LOGPULSE_SRCS))

.PHONY: all clean gen run compare bench tsan valgrind

all: logpulse loggen

build:
	mkdir -p build

build/%.o: src/%.cpp include/types.hpp | build
	$(CXX) $(CXXFLAGS) -c $< -o $@

logpulse: $(LOGPULSE_OBJS)
	$(CXX) $(CXXFLAGS) $(LOGPULSE_OBJS) -o $@ $(LDFLAGS)

loggen: src/loggen.cpp | build
	$(CXX) $(CXXFLAGS) src/loggen.cpp -o $@ -pthread

gen: loggen
	mkdir -p data
	./loggen -o data/access_1m.log -n 1000000

run: all
	@if [ ! -f data/access_1m.log ]; then $(MAKE) gen; fi
	./logpulse -m lote -t 4 data/access_1m.log

compare: all
	@if [ ! -f data/access_1m.log ]; then $(MAKE) gen; fi
	mkdir -p output
	./logpulse -m lote -t 4 --io compare --csv output/metrics_1m.csv data/access_1m.log

bench: all
	./scripts/run_benchmarks.sh

tsan:
	$(CXX) $(TSAN_FLAGS) $(LOGPULSE_SRCS) -o logpulse_tsan -fsanitize=thread $(LDFLAGS)

valgrind:
	$(CXX) $(DBG_FLAGS) $(LOGPULSE_SRCS) -o logpulse_dbg $(LDFLAGS)
	$(CXX) $(DBG_FLAGS) src/loggen.cpp -o loggen_dbg -pthread

clean:
	rm -rf build logpulse loggen logpulse_tsan logpulse_dbg loggen_dbg
