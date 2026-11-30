CFLAGS ?= -O2 -Wall -Wextra
sdlvnc: sdlvnc.c
	$(CC) $(CFLAGS) -o $@ $< $(shell pkg-config --cflags --libs sdl2 libvncclient)
clean:
	rm -f sdlvnc
