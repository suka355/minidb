CC := gcc
CFLAGS := -std=c11 -O2 -Wall -Wextra -Werror -pedantic
LDFLAGS :=

CORE_SRCS := src/storage.c src/tokenizer.c src/parser.c src/index.c src/executor.c src/bench.c
APP_SRCS  := $(CORE_SRCS) src/main.c
TEST_SRCS := $(CORE_SRCS) tests/test_minidb.c

ifeq ($(OS),Windows_NT)
	EXE_EXT := .exe
else
	EXE_EXT :=
endif

TARGET := minidb$(EXE_EXT)
TEST_TARGET := test_minidb$(EXE_EXT)

.PHONY: all test bench clean

all: $(TARGET)

$(TARGET): $(APP_SRCS) src/minidb.h
	$(CC) $(CFLAGS) -o $(TARGET) $(APP_SRCS) $(LDFLAGS)

$(TEST_TARGET): $(TEST_SRCS) src/minidb.h
	$(CC) $(CFLAGS) -o $(TEST_TARGET) $(TEST_SRCS) $(LDFLAGS)

test: $(TEST_TARGET)
	./$(TEST_TARGET)

bench: $(TARGET)
	./$(TARGET) --bench 100000

clean:
ifeq ($(OS),Windows_NT)
	@cmd /C "del /Q $(TARGET) $(TEST_TARGET) *.mdb *.tmp 2>nul & exit /b 0"
else
	rm -f $(TARGET) $(TEST_TARGET) *.mdb *.tmp
endif
