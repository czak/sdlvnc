CFLAGS ?= -O2 -Wall -Wextra
PKGS = sdl3 glesv2 zlib libturbojpeg
# libvncclient from the libvncserver submodule (our fork), built static: the released
# 0.9.15 mishandles ExtendedDesktopSize (wayvnc's screen id 0, refused resizes)
LIBVNC = build/libvnc
LIBVNC_A = $(LIBVNC)/libvncclient.a
LIBVNC_CMAKE = -DCMAKE_BUILD_TYPE=Release -DBUILD_SHARED_LIBS=OFF -DLIBVNCSERVER_INSTALL=OFF \
	-DWITH_LIBVNCSERVER=OFF -DWITH_EXAMPLES=OFF -DWITH_TESTS=OFF -DWITH_QT=OFF -DWITH_GTK=OFF \
	-DWITH_SDL=OFF -DWITH_FFMPEG=OFF -DWITH_XCB=OFF -DWITH_SYSTEMD=OFF -DWITH_LIBSSHTUNNEL=OFF \
	-DWITH_WEBSOCKETS=OFF -DWITH_SASL=OFF -DWITH_GNUTLS=OFF -DWITH_OPENSSL=OFF -DWITH_GCRYPT=OFF \
	-DWITH_PNG=OFF -DWITH_LZO=OFF

sdlvnc: sdlvnc.c render.c render.h $(LIBVNC_A)
	$(CC) $(CFLAGS) -Ilibvncserver/include -I$(LIBVNC)/include -o $@ sdlvnc.c render.c \
		$(LIBVNC_A) $(shell pkg-config --cflags --libs $(PKGS)) -lpthread

$(LIBVNC_A): libvncserver/src/libvncclient/*.c libvncserver/include/rfb/*.h
	cmake -S libvncserver -B $(LIBVNC) $(LIBVNC_CMAKE)
	cmake --build $(LIBVNC) --target vncclient

clean:
	rm -rf sdlvnc build

.PHONY: clean
