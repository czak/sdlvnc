CFLAGS ?= -O2 -Wall -Wextra
PKGS = sdl2 libvncclient glesv2
sdlvnc: sdlvnc.c render.c render.h
	$(CC) $(CFLAGS) -o $@ sdlvnc.c render.c $(shell pkg-config --cflags --libs $(PKGS))
clean:
	rm -f sdlvnc
