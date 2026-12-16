CC      = gcc
CFLAGS  = -O2 -std=c11 -Wall -Wextra -pthread -Isrc -Isdl_wrapper \
          $(shell pkg-config --cflags sdl2 SDL2_image)
LDFLAGS = $(shell pkg-config --libs sdl2 SDL2_image) -lz -lm \
          $(if $(filter Linux,$(shell uname -s)),-ldl) -pthread

TARGET  = idleRunner
SRCS    = src/main.c src/game.c src/tiles.c \
          sdl_wrapper/sdl_wrapper.c sdl_wrapper/sdl_wrapper_sw.c
OBJS    = $(SRCS:.c=.o)

all: $(TARGET)

$(TARGET): $(OBJS)
	$(CC) -o $@ $^ $(LDFLAGS)

%.o: %.c
	$(CC) $(CFLAGS) -c $< -o $@

# ThreadSanitizer-Build (Race-Check der Tile-Pipeline): make tsan && ./idleRunner-tsan --software
tsan:
	$(CC) -O1 -g -std=c11 -Wall -Wextra -pthread -fsanitize=thread \
	    -Isrc -Isdl_wrapper $(shell pkg-config --cflags sdl2 SDL2_image) \
	    $(SRCS) $(LDFLAGS) -fsanitize=thread -o idleRunner-tsan

run: $(TARGET)
	./$(TARGET) --software

clean:
	rm -f $(OBJS) $(TARGET) idleRunner-tsan

.PHONY: all clean run tsan