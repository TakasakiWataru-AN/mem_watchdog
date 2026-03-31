/**
 * test_false_positive.c
 *
 * inplace モードでのフォールスポジティブ再保護テスト。
 *
 * 同一ページ内に target (監視対象) と other (非監視) の2つのデータを配置し、
 * other への書き込み時にフォールスポジティブが発生しても:
 *   1. 書き込みが通ること（プログラムがクラッシュしないこと）
 *   2. 監視が継続すること（target への書き込みで検出されること）
 * を検証する。
 */

#include "mem_watchdog.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>
#include <signal.h>

int main(int argc, char *argv[])
{
    int do_final_access = 0;
    if (argc >= 2 && strcmp(argv[1], "crash") == 0) {
        do_final_access = 1;
    }

    printf("=== False-positive re-protection test ===\n");
    printf("  (pass 'crash' argument to also test target access detection)\n\n");

    mem_watch_init();

    /* 1ページ確保して、前半と後半に別データを配置 */
    size_t ps = (size_t)sysconf(_SC_PAGESIZE);
    char *page = (char *)aligned_alloc(ps, ps);
    if (!page) { perror("aligned_alloc"); return 1; }
    memset(page, 0, ps);

    /* target: ページ先頭 16バイト */
    char *target = page;
    size_t target_size = 16;
    memcpy(target, "WATCHED_DATA!!", target_size);

    /* other: ページの offset 256 に 16バイト */
    char *other = page + 256;
    memcpy(other, "other_data_here", 16);

    printf("Page base : %p (size=%zu)\n", (void *)page, ps);
    printf("Target    : %p (%zu bytes) = \"%.*s\"\n",
           (void *)target, target_size, (int)target_size, target);
    printf("Other     : %p = \"%s\"\n\n", (void *)other, other);

    /* target のみを inplace 監視 (ページ全体が保護される) */
    printf("Starting inplace watch on target...\n");
    if (mem_watch_start_inplace(target, target_size, MW_MODE_WRITE) != 0) {
        fprintf(stderr, "mem_watch_start_inplace failed\n");
        free(page);
        return 1;
    }
    mem_watch_status();

    /* other への書き込み: フォールスポジティブ → パススルー → 再保護 */
    printf("\n--- Writing to 'other' (should pass through, not crash) ---\n");
    fflush(stdout);
    fflush(stderr);
    other[0] = 'O';
    usleep(1000);  /* 再保護スレッドの完了を待つ */
    printf("Write to other succeeded: other[0] = '%c'\n", other[0]);

    /* 2回目: 再保護が効いているか確認 */
    printf("\n--- Writing to 'other' again (re-protection test) ---\n");
    fflush(stdout);
    fflush(stderr);
    other[1] = 'K';
    usleep(1000);
    printf("Write to other succeeded: other[1] = '%c'\n", other[1]);

    /* 3回目 */
    printf("\n--- Writing to 'other' 3rd time ---\n");
    fflush(stdout);
    fflush(stderr);
    other[2] = '!';
    usleep(1000);
    printf("Write to other succeeded: other = \"%s\"\n", other);

    mem_watch_status();

    if (do_final_access) {
        /* target への書き込み: これは検出されるべき */
        printf("\n--- Writing to TARGET (should trigger detection + core dump) ---\n");
        fflush(stdout);
        fflush(stderr);
        target[0] = 'X';  /* ← バックトレースに現れる */
        printf("ERROR: should not reach here\n");
    } else {
        printf("\n=== Test PASSED: false positives handled, watch still active ===\n");
        mem_watch_stop(target);
        free(page);
    }

    return 0;
}
