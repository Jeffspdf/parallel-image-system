CXX = g++
CXXFLAGS = -std=c++17 -O2 -pthread
FS = backend/fs/device.cpp backend/fs/simfs.cpp
SERVER = backend/main.cpp $(FS) backend/img/bmp.cpp backend/worker/worker.cpp \
         backend/server/json.cpp backend/server/jobs.cpp backend/server/scheduler.cpp backend/server/http.cpp
HEADERS = $(wildcard backend/*.hpp backend/*/*.hpp)

.PHONY: all
all: build/server build/fs_bench

build:
	mkdir -p $@

build/server: $(SERVER) $(HEADERS) | build
	$(CXX) $(CXXFLAGS) $(SERVER) -o $@

build/fs_bench: backend/fs/bench.cpp backend/fs/device.cpp backend/fs/device.hpp | build
	$(CXX) $(CXXFLAGS) backend/fs/bench.cpp backend/fs/device.cpp -o $@
