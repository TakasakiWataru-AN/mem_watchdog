# Makefile for mem_watchdog
#
# ビルド:
#   make              # 通常ビルド（シンボル名あり）
#   make CROSS=arm-linux-gnueabihf-  # ARM クロスビルド
#
# テスト実行:
#   ulimit -c unlimited
#   ./test_mem_watchdog 1   # isolated モードでクラッシュテスト
#   ./test_mem_watchdog 2   # inplace モードでクラッシュテスト
#   ./test_mem_watchdog 3   # 正常動作テスト

CROSS   ?=
CC      := $(CROSS)gcc
CXX     := $(CROSS)g++
AR      := $(CROSS)ar

# -rdynamic: backtrace_symbols_fd でシンボル名を解決するために必要
# -g:        デバッグ情報（バックトレースの行番号）
# -fno-omit-frame-pointer: バックトレース精度向上
CFLAGS  := -Wall -Wextra -g -rdynamic -fno-omit-frame-pointer -O1
CXXFLAGS := $(CFLAGS)

LIB     := libmem_watchdog.a
TEST    := test_mem_watchdog
TEST_I  := test_interactive
TEST_FP := test_false_positive

.PHONY: all clean test

all: $(LIB) $(TEST) $(TEST_I) $(TEST_FP)

$(LIB): mem_watchdog.o
	$(AR) rcs $@ $^

mem_watchdog.o: mem_watchdog.c mem_watchdog.h
	$(CC) $(CFLAGS) -c -o $@ $<

$(TEST): test_mem_watchdog.o $(LIB)
	$(CC) $(CFLAGS) -o $@ $^ -L. -lmem_watchdog -lpthread

test_mem_watchdog.o: test_mem_watchdog.c mem_watchdog.h
	$(CC) $(CFLAGS) -c -o $@ $<

$(TEST_I): test_interactive.o $(LIB)
	$(CXX) $(CXXFLAGS) -o $@ $^ -L. -lmem_watchdog -lpthread

test_interactive.o: test_interactive.cpp mem_watchdog.h
	$(CXX) $(CXXFLAGS) -c -o $@ $<

$(TEST_FP): test_false_positive.o $(LIB)
	$(CC) $(CFLAGS) -o $@ $^ -L. -lmem_watchdog -lpthread

test_false_positive.o: test_false_positive.c mem_watchdog.h
	$(CC) $(CFLAGS) -c -o $@ $<

# 正常終了するテストのみ自動実行（クラッシュテストは手動）
test: $(TEST) $(TEST_FP)
	@echo "Running test 3 (normal operation)..."
	./$(TEST) 3
	@echo ""
	@echo "Running false-positive re-protection test..."
	./$(TEST_FP)
	@echo ""
	@echo "To test crash detection (will generate core dump):"
	@echo "  ulimit -c unlimited"
	@echo "  ./$(TEST) 1   # isolated mode"
	@echo "  ./$(TEST) 2   # inplace mode"
	@echo "  ./$(TEST_FP) crash  # false-positive then target detect"

clean:
	rm -f *.o $(LIB) $(TEST) $(TEST_I) $(TEST_FP) core core.*
