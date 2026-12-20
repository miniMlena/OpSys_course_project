CC = gcc
CPPFLAGS = -D_POSIX_C_SOURCE=200809L
CFLAGS = -std=c11 -O2 -Wall -Wextra -Wpedantic -Wformat=2 -Wshadow
LDLIBS = -pthread
TARGET = dag_scheduler
OBJECTS = main.o config.o graph.o scheduler.o

.PHONY: all clean test benchmark

all: $(TARGET)

$(TARGET): $(OBJECTS)
	$(CC) $(LDFLAGS) $(OBJECTS) $(LDLIBS) -o $@

%.o: %.c scheduler.h
	$(CC) $(CPPFLAGS) $(CFLAGS) -pthread -c $< -o $@

test: $(TARGET)
	bash tests/test.sh

benchmark: $(TARGET)
	bash tests/benchmark.sh

clean:
	rm -f $(TARGET) $(OBJECTS)
