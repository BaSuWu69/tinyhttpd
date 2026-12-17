CC      ?= cc
CFLAGS  ?= -O2 -Wall -Wextra -std=c11 -pthread
TARGET  := tinyhttpd

$(TARGET): src/server.c
	$(CC) $(CFLAGS) -o $@ $< -pthread

run: $(TARGET)
	./$(TARGET) -p 8080 -t 4 -r ./public

test: $(TARGET)
	./tests/smoke.sh

clean:
	rm -f $(TARGET)

.PHONY: run test clean
