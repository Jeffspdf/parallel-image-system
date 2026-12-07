CXX = g++
CXXFLAGS = -std=c++17 -O2 -pthread
FS = backend/fs/device.cpp backend/fs/simfs.cpp backend/server/checkpoint.cpp backend/server/json.cpp
SERVER = backend/main.cpp $(FS) backend/img/bmp.cpp backend/worker/worker.cpp \
         backend/server/jobs.cpp backend/server/scheduler.cpp backend/server/http.cpp
HEADERS = $(wildcard backend/*.hpp backend/*/*.hpp)

.PHONY: all test clean
all: build/server build/fs_bench build/fs_test build/verify_serial build/bench_schedule build/e2e_test

test: all
	./build/fs_test
	./build/e2e_test
	./build/fs_bench
	./build/bench_schedule --workers 4
	./build/bench_schedule --live --workers 4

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

build/fs_test: backend/tools/fs_test.cpp $(FS) $(HEADERS) | build
	$(CXX) $(CXXFLAGS) backend/tools/fs_test.cpp $(FS) -o $@

build/bench_schedule: backend/tools/bench_schedule.cpp backend/tools/test_service.hpp backend/server/json.cpp backend/server/json.hpp | build
	$(CXX) $(CXXFLAGS) backend/tools/bench_schedule.cpp backend/server/json.cpp -o $@

build/e2e_test: backend/tools/e2e_test.cpp backend/tools/test_service.hpp backend/server/json.cpp backend/server/json.hpp | build
	$(CXX) $(CXXFLAGS) backend/tools/e2e_test.cpp backend/server/json.cpp -o $@
