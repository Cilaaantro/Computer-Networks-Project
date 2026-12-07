# CS 4390 P2P file sharing - build file
#   make          builds ./tracker and ./peer, and copies peer into peer1/, peer2/, peer3/
#   make clean    removes everything the build created
# Works on Linux (gcc/g++) and macOS (Xcode command line tools).

CC       = gcc
CXX      = g++
CFLAGS   = -Wall -Wextra -O2 -pthread
CXXFLAGS = -std=c++17 -Wall -Wextra -O2 -pthread
LDFLAGS  = -pthread

PEER_OBJS = peer.o peer_server.o peer_client.o tracker_client.o net.o md5.o
PEER_DIRS = peer1 peer2 peer3

all: tracker peer $(PEER_DIRS)

tracker: tracker.c messages.h
	$(CC) $(CFLAGS) -o $@ tracker.c

peer: $(PEER_OBJS)
	$(CXX) $(LDFLAGS) -o $@ $(PEER_OBJS)

%.o: %.cpp peer.h net.h md5.h messages.h
	$(CXX) $(CXXFLAGS) -c $<

# Spec: one executable per peer folder, each with its own config files.
# Ports 6001-6003; tracker assumed on this machine (edit clientThreadConfig.cfg otherwise).
$(PEER_DIRS): peer
	@mkdir -p $@/shared
	@cp peer $@/peer
	@n=$$(echo $@ | tr -dc 0-9); \
	 [ -f $@/serverThreadConfig.cfg ] || printf '%s\nshared\n' "$$((6000 + n))" > $@/serverThreadConfig.cfg; \
	 [ -f $@/clientThreadConfig.cfg ] || printf '9000\n127.0.0.1\nname Peer%s\n900\n' "$$n" > $@/clientThreadConfig.cfg
	@echo "built $@/peer"

clean:
	rm -f tracker peer *.o
	rm -rf $(PEER_DIRS) demo_run

.PHONY: all clean $(PEER_DIRS)
