# ticket-system — 高併發搶票系統
#
#   make        編譯函式庫、Server、Client（有原始碼的才編）
#   make lib    只編譯 build/libnetutil.so
#   make gui    編譯 GTK 版 Client build/gui（需要 libgtk-3-dev；make 偵測到 GTK 時也會自動編）
#   make test   執行 tests/ 下的驗收測試
#   make bench  量測 ticket_book() 在空訂單表與近滿訂單表的耗時
#   build/hashpw 把帳號檔的明文密碼轉成加鹽雜湊（見 tools/hashpw.c）
#   make clean  清除編譯產物
#
# 產物一律放在 build/（目的檔在 build/obj/）；執行檔以 rpath=$ORIGIN 找到同目錄的 libnetutil.so，
# 不需要設定 LD_LIBRARY_PATH。

CC      ?= gcc
CFLAGS  ?= -O2 -g
override CFLAGS += -std=c11 -D_GNU_SOURCE -Wall -Wextra -Wshadow -Iinclude -MMD -MP
override LDLIBS += -lpthread -lrt -lcrypt
PYTHON  ?= python3

BUILD   := build
OBJ     := $(BUILD)/obj
LIBNAME := $(BUILD)/libnetutil.so
RPATH   := -Wl,-rpath,'$$ORIGIN'

LIB_SRCS := lib/protocol.c lib/connbuf.c lib/security.c lib/netutil.c lib/logger.c
LIB_OBJS := $(LIB_SRCS:%.c=$(OBJ)/%.o)

# Server = server/ + service/（B、C）。main() 在 server/，所以有 server/ 才連結；
# 只有 service/ 時不編 server，避免 undefined reference to `main'
SERVICE_SRCS := $(wildcard service/*.c)
SERVER_MAIN  := $(wildcard server/*.c)
SERVER_SRCS  := $(if $(SERVER_MAIN),$(strip $(SERVER_MAIN) $(SERVICE_SRCS)))
SERVER_OBJS  := $(SERVER_SRCS:%.c=$(OBJ)/%.o)
# C 的獨立測試：service/ + tests/demo.c，以 fork 驗證共享記憶體與鎖（不經 TCP）
DEMO_SRCS := $(if $(and $(SERVICE_SRCS),$(wildcard tests/demo.c)),$(SERVICE_SRCS) tests/demo.c)
DEMO_OBJS := $(DEMO_SRCS:%.c=$(OBJ)/%.o)
# Client（A）：client.c 為互動 CLI；stress_test.c + benchmark.c 為壓測器
CLIENT_SRCS := $(wildcard client/client.c)
STRESS_SRCS := $(strip $(wildcard client/stress_test.c) $(wildcard client/benchmark.c))
# GUI（A）：client/gui.c 需要 GTK 3（libgtk-3-dev）。偵測到 GTK 才編進 make；
# 沒有 GTK 時 make 照常成功，只略過 GUI。GTK 標頭以 -isystem 引入，避免其警告混進輸出
GUI_SRCS := $(wildcard client/gui.c)
HAVE_GTK := $(if $(GUI_SRCS),$(shell pkg-config --exists gtk+-3.0 2>/dev/null && echo yes))
ifeq ($(HAVE_GTK),yes)
GTK_CFLAGS := $(patsubst -I%,-isystem %,$(shell pkg-config --cflags gtk+-3.0))
GTK_LIBS   := $(shell pkg-config --libs gtk+-3.0)
endif

BINS := $(BUILD)/hashpw
ifneq ($(SERVER_SRCS),)
BINS += $(BUILD)/server
endif
ifneq ($(CLIENT_SRCS),)
BINS += $(BUILD)/client
endif
ifneq ($(STRESS_SRCS),)
BINS += $(BUILD)/stress_test
endif
ifeq ($(HAVE_GTK),yes)
BINS += $(BUILD)/gui
endif

# D 的測試程式
TEST_BINS := $(BUILD)/test_protocol $(BUILD)/mock_server

# 有 demo 原始碼才把 C 的併發測試加進 make test
TEST_RACE := $(if $(DEMO_SRCS),test-race)

.PHONY: all lib gui test test-lib test-py test-race bench clean

all: lib $(BINS)
ifneq ($(GUI_SRCS),)
ifneq ($(HAVE_GTK),yes)
	@echo "note: GTK 3 not found, skipping build/gui (install libgtk-3-dev to build it)"
endif
endif

# make gui：明確要 GUI 時，缺 GTK 就直接報錯說明
ifeq ($(HAVE_GTK),yes)
gui: $(BUILD)/gui
else
gui:
	@echo "error: $(if $(GUI_SRCS),GTK 3 not found; install libgtk-3-dev to build build/gui,client/gui.c not found)" >&2; exit 1
endif

lib: $(LIBNAME)

# 函式庫以 -fPIC 編譯
$(OBJ)/lib/%.o: lib/%.c
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) -fPIC -fvisibility=default -c $< -o $@

$(OBJ)/%.o: %.c
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) -c $< -o $@

$(LIBNAME): $(LIB_OBJS)
	$(CC) -shared -o $@ $^ $(LDLIBS)

$(BUILD)/server: $(SERVER_OBJS) $(LIBNAME)
	$(CC) -o $@ $(SERVER_OBJS) -L$(BUILD) -lnetutil $(RPATH) $(LDLIBS)

$(BUILD)/client: $(CLIENT_SRCS:%.c=$(OBJ)/%.o) $(LIBNAME)
	$(CC) -o $@ $(CLIENT_SRCS:%.c=$(OBJ)/%.o) -L$(BUILD) -lnetutil $(RPATH) $(LDLIBS)

$(BUILD)/stress_test: $(STRESS_SRCS:%.c=$(OBJ)/%.o) $(LIBNAME)
	$(CC) -o $@ $(STRESS_SRCS:%.c=$(OBJ)/%.o) -L$(BUILD) -lnetutil $(RPATH) $(LDLIBS) -lm

# GUI 目的檔額外帶 GTK 的 include 路徑；連結時加上 GTK 函式庫
$(OBJ)/client/gui.o: override CFLAGS += $(GTK_CFLAGS)

$(BUILD)/gui: $(GUI_SRCS:%.c=$(OBJ)/%.o) $(LIBNAME)
	$(CC) -o $@ $(GUI_SRCS:%.c=$(OBJ)/%.o) -L$(BUILD) -lnetutil $(RPATH) $(GTK_LIBS) $(LDLIBS)

$(BUILD)/hashpw: $(OBJ)/tools/hashpw.o
	$(CC) -o $@ $< $(LDLIBS)

$(BUILD)/test_protocol: $(OBJ)/tests/test_protocol.o $(LIBNAME)
	$(CC) -o $@ $< -L$(BUILD) -lnetutil $(RPATH) $(LDLIBS)

$(BUILD)/mock_server: $(OBJ)/tests/mock_server.o $(LIBNAME)
	$(CC) -o $@ $< -L$(BUILD) -lnetutil $(RPATH) $(LDLIBS)

$(BUILD)/demo: $(DEMO_OBJS)
	$(CC) -o $@ $^ $(LDLIBS)

# 訂票耗時量測：service/ + tests/bench_book.c（不經 TCP）
BENCH_OBJS := $(SERVICE_SRCS:%.c=$(OBJ)/%.o) $(OBJ)/tests/bench_book.o
$(BUILD)/bench_book: $(BENCH_OBJS)
	$(CC) -o $@ $^ $(LDLIBS)

bench: $(BUILD)/bench_book
	$(BUILD)/bench_book

test: test-lib test-py $(TEST_RACE)
	@for t in tests/test_*.py; do \
	    case $$t in tests/test_protocol.py|tests/test_race_condition.py) continue ;; esac; \
	    echo "== $$t"; $(PYTHON) $$t || exit 1; \
	done

# C 的併發測試：腳本執行 ./demo 並讀 ./orders.log，所以在 build/ 裡跑，
# 用的是 Makefile 編出的 build/demo，而不是 repo 根目錄的舊執行檔
test-race: $(BUILD)/demo
	cd $(BUILD) && $(PYTHON) ../tests/test_race_condition.py

# C 單元測試：編解碼、CRC、半包、連續封包、送出緩衝、登入
test-lib: $(BUILD)/test_protocol
	$(BUILD)/test_protocol

# Python 黑箱測試：以獨立實作的 CTP 打 mock_server（或 --port 指定的真 Server）
test-py: $(BUILD)/mock_server
	$(PYTHON) tests/test_protocol.py --mock $(BUILD)/mock_server

clean:
	rm -rf $(BUILD)

-include $(shell find $(BUILD) -name '*.d' 2>/dev/null)
