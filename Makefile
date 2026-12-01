CC ?= gcc
CFLAGS ?= -O2 -std=c11 -Wall -Wextra -Wno-unused-parameter
SRC = src/main.c src/sim.c src/graph.c src/route.c src/heap.c src/spatial.c src/hungarian.c src/ws.c src/util.c

ifeq ($(OS),Windows_NT)
  EXE = dispatch_sim.exe
  LIBS = -lws2_32 -lm
else
  EXE = dispatch_sim
  LIBS = -lm
endif

$(EXE): $(SRC) src/*.h
	$(CC) $(CFLAGS) -o $@ $(SRC) $(LIBS)

clean:
	rm -f $(EXE)
