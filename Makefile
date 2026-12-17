# Noise Next
VERSION  = 0.2-beta
APP      = noisenext
CC      ?= gcc
CFLAGS  ?= -O2 -Wall -Wextra
SRC      = $(APP).c rig.c
HDR      = platform.h rig.h

# ---- Linux ----------------------------------------------------------
XFT_CFLAGS := $(shell pkg-config --cflags xft 2>/dev/null || echo -I/usr/include/freetype2)
LIBS     = -lX11 -lXft -lm -lpthread
# Hamlib is not linked: the program runs Hamlib's rigctld (sudo apt install libhamlib-utils)

$(APP): $(SRC) plat_x11.c $(HDR)
	$(CC) $(CFLAGS) $(XFT_CFLAGS) -o $@ $(SRC) plat_x11.c $(LIBS)

# ---- Windows (cross-compiled on Ubuntu: sudo apt install mingw-w64) ----
WINCC    = x86_64-w64-mingw32-gcc
WINDRES  = x86_64-w64-mingw32-windres
WINFLAGS = -O2 -Wall -Wextra -static -mwindows
WINLIBS  = -lgdi32 -luser32 -lsetupapi -ladvapi32 -lws2_32 -lpthread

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

# Hamlib for the Windows package (rigctld.exe, rigctl.exe and their DLLs in hamlib\)
HAMLIB_VER = 4.6.5
HAMLIB_WIN = build/hamlib-w64-$(HAMLIB_VER)

$(HAMLIB_WIN)/bin/rigctld.exe:
	mkdir -p build
	curl -sSLf -o build/hamlib-w64.zip https://github.com/Hamlib/Hamlib/releases/download/$(HAMLIB_VER)/hamlib-w64-$(HAMLIB_VER).zip
	cd build && unzip -q -o hamlib-w64.zip

dist-windows: $(APP).exe $(HAMLIB_WIN)/bin/rigctld.exe
	rm -rf $(DIST)/$(APP)-$(VERSION)-windows-x64
	mkdir -p $(DIST)/$(APP)-$(VERSION)-windows-x64/hamlib
	cp $(APP).exe $(DOCS) $(DIST)/$(APP)-$(VERSION)-windows-x64/
	cp $(HAMLIB_WIN)/bin/rigctld.exe $(HAMLIB_WIN)/bin/rigctl.exe $(HAMLIB_WIN)/bin/*.dll \
	   $(HAMLIB_WIN)/COPYING.txt $(HAMLIB_WIN)/COPYING.LIB.txt $(HAMLIB_WIN)/README.md.txt $(DIST)/$(APP)-$(VERSION)-windows-x64/hamlib/
	cd $(DIST) && zip -qr $(APP)-$(VERSION)-windows-x64.zip $(APP)-$(VERSION)-windows-x64

dist-src:
	mkdir -p $(DIST)
	tar czf $(DIST)/$(APP)-$(VERSION)-src.tar.gz --transform 's,^,$(APP)-$(VERSION)/,' \
	    $(SRC) $(HDR) plat_x11.c plat_win32.c $(APP).rc $(APP).ico $(APP).png $(APP).desktop \
	    Makefile $(DOCS) docs/screenshot-timeline.png docs/screenshot-heatmap.png docs/screenshot-profile.png docs/screenshot-settings.png docs/screenshot-radio.png .gitignore

dist: dist-linux dist-windows dist-src
	cd $(DIST) && sha256sum *.tar.gz *.zip > SHA256SUMS.txt

demo: $(APP)
	./$(APP) --demo

clean:
	rm -rf $(APP) $(APP).exe $(APP)_res.o $(DIST) build

.PHONY: windows dist dist-linux dist-windows dist-src demo clean
