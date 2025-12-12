
# Compiler flags default
CFLAGS_DEF = -O3 -march=native -flto -fomit-frame-pointer -Wall
LDFLAGS_DEF = -flto

# Compiler flags for minimum size
CFLAGS_SIZE = -Os -flto -ffunction-sections -fdata-sections -fno-asynchronous-unwind-tables -DNDEBUG -Wall
#CFLAGS_SIZE = -Os -flto -ffunction-sections -fdata-sections -fno-asynchronous-unwind-tables -Wall
LDFLAGS_SIZE = -flto -Wl,--gc-sections -s

# Check if UPX is available
UPX := $(shell command -v upx 2> /dev/null)

# Defaults
CFLAGS = $(CFLAGS_DEF)
LDFLAGS = $(LDFLAGS_DEF)

# Linux server
server: src/server.c
	@mkdir -p bin
	gcc $(CFLAGS_DEF) -o bin/server src/server.c $(LDFLAGS_DEF)
	@echo "Built server: $$(du -h bin/server | cut -f1)"

# Linux server (size optimized)
server-small: src/server.c
	@mkdir -p bin
	gcc $(CFLAGS_SIZE) -o bin/server src/server.c $(LDFLAGS_SIZE)
	@echo "Built server (size optimized): $$(du -h bin/server | cut -f1)"

# Linux server (size optimized + UPX compressed)
server-tiny: src/server.c
	@mkdir -p bin
	gcc $(CFLAGS_SIZE) -o bin/server src/server.c $(LDFLAGS_SIZE)
ifdef UPX
	upx --best --lzma bin/server
	@echo "Built server (tiny + UPX): $$(du -h bin/server | cut -f1)"
else
	@echo "UPX not found, skipping compression"
	@echo "Built server (size optimized): $$(du -h bin/server | cut -f1)"
endif

# Windows client
client-windows: src/client-windows.c
	@mkdir -p bin
	x86_64-w64-mingw32-gcc $(CFLAGS_DEF) -o bin/client-windows.exe src/client-windows.c -lws2_32 $(LDFLAGS_DEF)
	x86_64-w64-mingw32-strip -s bin/client-windows.exe
	@echo "Built bin/client-windows.exe: $$(du -h bin/client-windows.exe | cut -f1)"

# Windows client (size optimized)
client-windows-small: src/client-windows.c
	@mkdir -p bin
	x86_64-w64-mingw32-gcc $(CFLAGS_SIZE) -o bin/client-windows.exe src/client-windows.c -lws2_32 $(LDFLAGS_SIZE)
	x86_64-w64-mingw32-strip -s bin/client-windows.exe
	@echo "Built bin/client-windows.exe (size optimized): $$(du -h bin/client-windows.exe | cut -f1)"

# Windows client (size optimized + UPX)
client-windows-tiny: src/client-windows.c
	@mkdir -p bin
	x86_64-w64-mingw32-gcc $(CFLAGS_SIZE) -o bin/client-windows.exe src/client-windows.c -lws2_32 $(LDFLAGS_SIZE)
	x86_64-w64-mingw32-strip -s bin/client-windows.exe
ifdef UPX
	upx --best --lzma bin/client-windows.exe
	@echo "Built bin/client-windows.exe (tiny + UPX): $$(du -h bin/client-windows.exe | cut -f1)"
else
	@echo "UPX not found, skipping compression"
	@echo "Built bin/client-windows.exe (size optimized): $$(du -h bin/client-windows.exe | cut -f1)"
endif

# Linux client
client-linux: src/client-linux.c
	@mkdir -p bin
	gcc $(CFLAGS_DEF) -o bin/client-linux src/client-linux.c -lpthread $(LDFLAGS_DEF)
	@echo "Built bin/client-linux: $$(du -h bin/client-linux | cut -f1)"

# Linux client (size optimized)
client-linux-small: src/client-linux.c
	@mkdir -p bin
	gcc $(CFLAGS_SIZE) -o bin/client-linux src/client-linux.c -lpthread $(LDFLAGS_SIZE)
	@echo "Built bin/client-linux (size optimized): $$(du -h bin/client-linux | cut -f1)"

# Linux client (size optimized + UPX compressed)
client-linux-tiny: src/client-linux.c
	@mkdir -p bin
	gcc $(CFLAGS_SIZE) -o bin/client-linux src/client-linux.c -lpthread $(LDFLAGS_SIZE)
ifdef UPX
	upx --best --lzma bin/client-linux
	@echo "Built bin/client-linux (tiny + UPX): $$(du -h bin/client-linux | cut -f1)"
else
	@echo "UPX not found, skipping compression"
	@echo "Built bin/client-linux (size optimized): $$(du -h bin/client-linux | cut -f1)"
endif

# Build everything with size optimization
small: clean server-small client-windows-small client-linux-small

# Build everything with maximum size reduction
tiny: clean server-tiny client-windows-tiny client-linux-tiny

# Build everything
all: clean server client-windows client-linux

clean:
	rm -rf bin

.PHONY: clean all small tiny server-small server-tiny client-windows client-windows-small client-windows-tiny client-linux client-linux-small client-linux-tiny