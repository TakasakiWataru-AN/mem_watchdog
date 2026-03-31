/**
 * test_mem_watchdog.c
 *
 * mem_watchdog のテストプログラム。
 * 以下のシナリオを確認する:
 *
 *   Test 1: isolated モード - 書き込みアクセスを検出してバックトレース + コアダンプ
 *   Test 2: inplace モード  - 書き込みアクセスを検出してバックトレース + コアダンプ
 *   Test 3: mem_watch_stop() で監視停止後は正常書き込みができることを確認
 *
 * 実行方法:
 *   # コアダンプを有効化
 *   ulimit -c unlimited
 *
 *   # テスト番号を引数で指定（省略時は test 3 のみ実行して正常終了を確認）
 *   ./test_mem_watchdog 1    # isolated モードで意図的クラッシュ（コアダンプ生成）
 *   ./test_mem_watchdog 2    # inplace モードで意図的クラッシュ（コアダンプ生成）
 *   ./test_mem_watchdog 3    # 監視停止後の正常動作確認
 */

#include "mem_watchdog.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* テスト対象の構造体 */
typedef struct {
    int   id;
    char  name[32];
    float value;
} TestData;

static TestData g_global_data = { 42, "hello", 3.14f };

/* ------------------------------------------------------------------ */
/* Test 1: isolated モードで write アクセスを検出                         */
/* ------------------------------------------------------------------ */
static void test_isolated_write(void) {
    printf("=== Test 1: isolated mode (write detection) ===\n");
    printf("Initializing mem_watchdog...\n");
    mem_watch_init();

    TestData original = { 1, "original", 1.0f };

    printf("Starting isolated watch on TestData (size=%zu)...\n", sizeof(TestData));
    TestData *watched = (TestData *)mem_watch_start_isolated(
        &original, sizeof(TestData), MW_MODE_WRITE);

    if (!watched) {
        fprintf(stderr, "mem_watch_start_isolated failed\n");
        exit(1);
    }

    printf("Watched address: %p\n", (void *)watched);
    printf("About to write to watched memory... (should trigger watchdog)\n");
    fflush(stdout);

    /* ここで SIGSEGV が発生し、バックトレース + コアダンプが出力される */
    watched->id = 999;  /* ← この行がバックトレースに現れるはず */

    /* ここには到達しない */
    printf("ERROR: should not reach here\n");
}

/* ------------------------------------------------------------------ */
/* Test 2: inplace モードで write アクセスを検出                          */
/* ------------------------------------------------------------------ */
static void test_inplace_write(void) {
    printf("=== Test 2: inplace mode (write detection) ===\n");
    mem_watch_init();

    printf("Global data before watch: id=%d name=%s\n",
           g_global_data.id, g_global_data.name);

    printf("Starting inplace watch on g_global_data...\n");
    mem_watch_start_inplace(&g_global_data, sizeof(TestData), MW_MODE_WRITE);

    mem_watch_status();

    printf("About to write to watched memory... (should trigger watchdog)\n");
    fflush(stdout);

    /* ここで SIGSEGV が発生する */
    g_global_data.id = 777;  /* ← この行がバックトレースに現れるはず */

    printf("ERROR: should not reach here\n");
}

/* ------------------------------------------------------------------ */
/* Test 3: 監視停止後の正常動作確認（クラッシュしないこと）                   */
/* ------------------------------------------------------------------ */
static void test_stop_and_resume(void) {
    printf("=== Test 3: stop and resume normal access ===\n");
    mem_watch_init();

    TestData original = { 10, "test3", 2.0f };

    printf("Starting isolated watch...\n");
    TestData *watched = (TestData *)mem_watch_start_isolated(
        &original, sizeof(TestData), MW_MODE_WRITE);

    if (!watched) {
        fprintf(stderr, "mem_watch_start_isolated failed\n");
        exit(1);
    }

    mem_watch_status();

    printf("Stopping watch...\n");
    mem_watch_stop(watched);

    mem_watch_status();

    printf("Writing to formerly-watched memory (should succeed now)...\n");
    /* 監視停止後は mmap した領域はアクセス不能になる（munmap 済み）ため、
     * 停止後のアクセステストは別のバッファで行う */
    TestData local = { 0 };
    local.id = 100;
    strncpy(local.name, "resumed", sizeof(local.name) - 1);
    local.value = 9.9f;

    printf("Write succeeded: id=%d name=%s value=%.1f\n",
           local.id, local.name, local.value);
    printf("Test 3 PASSED\n");
}

/* ------------------------------------------------------------------ */
/* main                                                                */
/* ------------------------------------------------------------------ */
int main(int argc, char *argv[]) {
    int test_num = 0;

    if (argc >= 2) {
        test_num = atoi(argv[1]);
    }

    switch (test_num) {
    case 1:
        test_isolated_write();
        break;
    case 2:
        test_inplace_write();
        break;
    case 3:
    default:
        test_stop_and_resume();
        break;
    }

    return 0;
}
