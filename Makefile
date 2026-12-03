CXX = g++
CXXFLAGS = -std=c++17 -O2 -pthread
FS = backend/fs/device.cpp backend/fs/simfs.cpp
SERVER = backend/main.cpp $(FS) backend/img/bmp.cpp backend/worker/worker.cpp \
         backend/server/json.cpp backend/server/jobs.cpp backend/server/scheduler.cpp backend/server/http.cpp
HEADERS = $(wildcard backend/*.hpp backend/*/*.hpp)

.PHONY: all test clean
all: build/server build/fs_bench build/verify_serial build/bench_schedule build/e2e_test

test: all
	./build/e2e_test
	./build/fs_bench
	./build/bench_schedule --workers 4

clean:
	rm -rf build

build:
	mkdir -p $@

build/server: $(SERVER) $(HEADERS) | build
	$(CXX) $(CXXFLAGS) $(SERVER) -o $@

build/fs_bench: backend/fs/bench.cpp backend/fs/device.cpp backend/fs/device.hpp | build
	$(CXX) $(CXXFLAGS) backend/fs/bench.cpp backend/fs/device.cpp -o $@

build/verify_serial: backend/tools/verify_serial.cpp | build
	$(CXX) $(CXXFLAGS) $< -o $@

build/bench_schedule: backend/tools/bench_schedule.cpp | build
	$(CXX) $(CXXFLAGS) $< -o $@

build/e2e_test: backend/tools/e2e_test.cpp backend/server/json.cpp backend/server/json.hpp | build
	$(CXX) $(CXXFLAGS) backend/tools/e2e_test.cpp backend/server/json.cpp -o $@
