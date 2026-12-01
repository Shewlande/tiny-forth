CC = clang
CFLAGS = -Wall -Wextra -O2 -std=c11
TARGET = tiny-forth

all: $(TARGET)

$(TARGET): tiny_forth.c
	$(CC) $(CFLAGS) tiny_forth.c -o $(TARGET)

test: $(TARGET)
	./$(TARGET) --self-test

clean:
	rm -f $(TARGET)
