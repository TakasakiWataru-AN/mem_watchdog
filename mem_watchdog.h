/**
 * mem_watchdog.h
 *
 * 実行時メモリ破壊検出ライブラリ
 *
 * 仕組み:
 *   mprotect() でメモリ領域を保護し、アクセス時の SIGSEGV を捕捉して
 *   バックトレースとコアダンプを生成する。
 *
 * 使い方:
 *   1. mem_watch_init() を一度呼ぶ（SIGSEGV ハンドラ登録）
 *   2. 監視開始: mem_watch_start_isolated() または mem_watch_start_inplace()
 *   3. アクセスが発生したら自動的にバックトレース出力 + コアダンプ生成
 *
 * 注意:
 *   - コアダンプを有効にするには事前に ulimit -c unlimited を設定すること
 *   - バックトレースには -rdynamic または -g でビルドすること（シンボル名解決のため）
 */

#ifndef MEM_WATCHDOG_H
#define MEM_WATCHDOG_H

#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

/* アクセス監視モード */
#define MW_MODE_WRITE  (1 << 0)  /* 書き込みアクセスを監視 */
#define MW_MODE_READ   (1 << 1)  /* 読み込みアクセスを監視 */
#define MW_MODE_BOTH   (MW_MODE_WRITE | MW_MODE_READ)

/**
 * mem_watch_init
 *
 * SIGSEGV ハンドラを登録する。プログラム起動時（または監視開始前）に
 * 一度だけ呼ぶ。
 *
 * @return 0: 成功, -1: 失敗
 */
int mem_watch_init(void);

/**
 * mem_watch_start_isolated
 *
 * 対象データを専用 mmap ページにコピーして監視を開始する。
 * 専用ページには対象データのみが存在するため、フォールスポジティブが発生しない。
 *
 * 使用例:
 *   struct MyStruct *p = (struct MyStruct *)
 *       mem_watch_start_isolated(original_ptr, sizeof(struct MyStruct), MW_MODE_WRITE);
 *   // 以降は p を original_ptr の代わりに使う
 *
 * @param addr  監視対象データの現在のアドレス（コピー元）
 * @param size  監視対象データのサイズ（バイト）
 * @param mode  MW_MODE_WRITE / MW_MODE_READ / MW_MODE_BOTH
 * @return 新しいアドレス（専用ページ上）。失敗時は NULL。
 *
 * 注意: 返されたアドレスは mem_watch_stop() でのみ解放すること（free() 不可）
 */
void *mem_watch_start_isolated(const void *addr, size_t size, int mode);

/**
 * mem_watch_start_inplace
 *
 * 既存のアドレスのまま、そのページを mprotect して監視を開始する。
 * 同一ページ内に他のデータが存在する場合はフォールスポジティブが発生しうる。
 *
 * 使用例（グローバル変数やスタック上の変数など、アドレスを変えられない場合）:
 *   mem_watch_start_inplace(&g_config, sizeof(g_config), MW_MODE_WRITE);
 *
 * @param addr  監視対象のアドレス（このページ全体が保護される）
 * @param size  監視対象のサイズ（バイト。ページをまたぐ場合は複数ページを保護）
 * @param mode  MW_MODE_WRITE / MW_MODE_READ / MW_MODE_BOTH
 * @return 0: 成功, -1: 失敗
 */
int mem_watch_start_inplace(void *addr, size_t size, int mode);

/**
 * mem_watch_stop
 *
 * 指定アドレスの監視を停止し、mprotect 保護を解除する。
 * mem_watch_start_isolated() で取得したアドレスはここで解放される。
 *
 * @param addr  mem_watch_start_*() に渡したアドレス（または返されたアドレス）
 * @return 0: 成功, -1: 失敗
 */
int mem_watch_stop(void *addr);

/**
 * mem_watch_status
 *
 * 現在の監視状態を stderr に出力する。
 */
void mem_watch_status(void);

#ifdef __cplusplus
}
#endif

#endif /* MEM_WATCHDOG_H */
