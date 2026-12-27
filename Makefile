WLR_PC = $(shell pkg-config --exists wlroots-0.20 && echo wlroots-0.20 || echo wlroots-0.19)
PKGS = $(WLR_PC) wayland-server xkbcommon pixman-1 cairo pangocairo gtk+-3.0 libdrm
CFLAGS = -g -O2 -Wall -Wextra -DWLR_USE_UNSTABLE \
         $(shell pkg-config --cflags $(PKGS)) -I.
LIBS = $(shell pkg-config --libs $(PKGS)) -lm
PROTOCOLS = $(shell pkg-config --variable=pkgdatadir wayland-protocols)

all: myipadde

xdg-shell-protocol.h:
	wayland-scanner server-header \
		$(PROTOCOLS)/stable/xdg-shell/xdg-shell.xml $@

myipadde: myipadde.c xdg-shell-protocol.h
	$(CC) $(CFLAGS) -o $@ myipadde.c $(LIBS)

clean:
	rm -f myipadde xdg-shell-protocol.h
