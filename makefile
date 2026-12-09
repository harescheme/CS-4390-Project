# Builds the tracker server (./tracker) and the peer program (copied into peer1, peer2 and peer3).
#   make -f makefile         build everything
#   make -f makefile clean   remove everything that was built
CXX      := g++
CXXFLAGS := -std=c++17 -Wall -Wextra -Wpedantic -Wno-deprecated-declarations -pthread
LDLIBS   := -lcrypto

COMMON_SOURCES  := src/socket_helper.cpp src/utils.cpp src/trackerfile.cpp
TRACKER_SOURCES := src/tracker.cpp $(COMMON_SOURCES)
PEER_SOURCES    := src/peer.cpp $(COMMON_SOURCES)
HEADERS         := $(wildcard src/*.hpp)
PEER_DIRS       := peer1 peer2 peer3

.PHONY: all clean

all: tracker $(addsuffix /peer,$(PEER_DIRS))

tracker: $(TRACKER_SOURCES) $(HEADERS)
	$(CXX) $(CXXFLAGS) $(TRACKER_SOURCES) $(LDLIBS) -o $@

build/peer: $(PEER_SOURCES) $(HEADERS)
	@mkdir -p build
	$(CXX) $(CXXFLAGS) $(PEER_SOURCES) $(LDLIBS) -o $@

# Each peer folder gets its own copy of the program and, if missing, the example config files
%/peer: build/peer
	@mkdir -p $*
	cp build/peer $@
	@for cfg in clientThreadConfig.cfg downloadConfig.cfg; do \
		[ -f $*/$$cfg ] || cp config/$$cfg.example $*/$$cfg; \
	done
	@# peerN listens on port 6000 + N so the peers on one machine do not clash
	@[ -f $*/serverThreadConfig.cfg ] || printf '%s\nshared\n' $$((6000 + $$(echo $* | tr -dc 0-9))) > $*/serverThreadConfig.cfg

clean:
	rm -rf build tracker peer*/peer
