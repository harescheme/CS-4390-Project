CXX      := g++
CXXFLAGS := -std=c++17 -Wall -Wextra -Wpedantic -Wno-deprecated-declarations -pthread
LDLIBS   := -lcrypto

COMMON_SOURCES  := src/socket_helper.cpp src/utils.cpp src/trackerfile.cpp
TRACKER_SOURCES := src/tracker.cpp $(COMMON_SOURCES)
PEER_SOURCES    := src/peer.cpp $(COMMON_SOURCES)
HEADERS         := $(wildcard src/*.hpp)

.PHONY: all tracker peer clean

all: tracker peer

tracker: build/tracker/tracker build/tracker/sconfig

peer: build/peer/peer

build/tracker/tracker: $(TRACKER_SOURCES) $(HEADERS)
	@mkdir -p build/tracker
	$(CXX) $(CXXFLAGS) $(TRACKER_SOURCES) $(LDLIBS) -o $@

build/tracker/sconfig: config/sconfig.example
	@mkdir -p build/tracker
	@test -f $@ || cp $< $@

build/peer/peer: $(PEER_SOURCES) $(HEADERS)
	@mkdir -p build/peer
	$(CXX) $(CXXFLAGS) $(PEER_SOURCES) $(LDLIBS) -o $@

clean:
	rm -rf build
