# Noise Next
VERSION  = 0.2-beta
APP      = noisenext
CC      ?= gcc
CFLAGS  ?= -O2 -Wall -Wextra
SRC      = $(APP).c
HDR      = platform.h

# ---- Linux ----------------------------------------------------------
XFT_CFLAGS := $(shell pkg-config --cflags xft 2>/dev/null || echo -I/usr/include/freetype2)
LIBS     = -lX11 -lXft -lm
# Hamlib:  make HAMLIB=1   (sudo apt install libhamlib-dev)
ifeq ($(HAMLIB),1)
CFLAGS  += -DUSE_HAMLIB
LIBS    += -lhamlib
endif

$(APP): $(SRC) plat_x11.c $(HDR)
	$(CC) $(CFLAGS) $(XFT_CFLAGS) -o $@ $(SRC) plat_x11.c $(LIBS)

# ---- Windows (cross-compiled on Ubuntu: sudo apt install mingw-w64) ----
WINCC    = x86_64-w64-mingw32-gcc
WINDRES  = x86_64-w64-mingw32-windres
WINFLAGS = -O2 -Wall -Wextra -static -mwindows
WINLIBS  = -lgdi32 -luser32 -lsetupapi -ladvapi32

windows: $(APP).exe

$(APP)_res.o: $(APP).rc $(APP).ico
	$(WINDRES) $(APP).rc -O coff -o $@

$(APP).exe: $(SRC) plat_win32.c $(HDR) $(APP)_res.o
	$(WINCC) $(WINFLAGS) -o $@ $(SRC) plat_win32.c $(APP)_res.o $(WINLIBS)

# ---- release packages ----------------------------------------------
DOCS = README.md CHANGELOG.md LICENSE
DIST = dist

dist-linux: $(APP)
	rm -rf $(DIST)/$(APP)-$(VERSION)-linux-x86_64
	mkdir -p $(DIST)/$(APP)-$(VERSION)-linux-x86_64
	cp $(APP) $(APP).desktop $(APP).png $(DOCS) $(DIST)/$(APP)-$(VERSION)-linux-x86_64/
	cd $(DIST) && tar czf $(APP)-$(VERSION)-linux-x86_64.tar.gz $(APP)-$(VERSION)-linux-x86_64

dist-windows: $(APP).exe
	rm -rf $(DIST)/$(APP)-$(VERSION)-windows-x64
	mkdir -p $(DIST)/$(APP)-$(VERSION)-windows-x64
	cp $(APP).exe $(DOCS) $(DIST)/$(APP)-$(VERSION)-windows-x64/
	cd $(DIST) && zip -qr $(APP)-$(VERSION)-windows-x64.zip $(APP)-$(VERSION)-windows-x64

dist-src:
	mkdir -p $(DIST)
	tar czf $(DIST)/$(APP)-$(VERSION)-src.tar.gz --transform 's,^,$(APP)-$(VERSION)/,' \
	    $(SRC) $(HDR) plat_x11.c plat_win32.c $(APP).rc $(APP).ico $(APP).png $(APP).desktop \
	    Makefile $(DOCS) docs/screenshot-timeline.png docs/screenshot-heatmap.png docs/screenshot-profile.png docs/screenshot-settings.png .gitignore

dist: dist-linux dist-windows dist-src
	cd $(DIST) && sha256sum *.tar.gz *.zip > SHA256SUMS.txt

demo: $(APP)
	./$(APP) --demo

clean:
	rm -rf $(APP) $(APP).exe $(APP)_res.o $(DIST)

.PHONY: windows dist dist-linux dist-windows dist-src demo clean
