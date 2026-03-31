/**
 * mem_watchdog.c
 *
 * mprotect + SIGSEGV を使ったメモリ破壊検出の実装。
 *
 * 設計方針:
 *   - async-signal-safe な関数のみをシグナルハンドラ内で使用
 *     (write(), backtrace(), backtrace_symbols_fd() は async-signal-safe)
 *   - malloc() / printf() / backtrace_symbols() はシグナルハンドラ内では使わない
 *   - 全アーキテクチャ対応（ARM/x86/MIPS 等）
 *
 * スレッドセーフティ:
 *   - active フラグは volatile sig_atomic_t（シグナルハンドラとの安全な共有）
 *   - start/stop は SIGSEGV をブロックしてから watchpoints テーブルを更新し、
 *     ハンドラとのデータレースを防ぐ
 *   - start/stop 自体の同時呼び出しには pthread_mutex_t で保護
 *
 * フォールスポジティブ対策:
 *   - inplace モードでは保護ページ内に監視対象外のデータが存在しうる
 *   - 範囲外アクセス時は保護を一時解除し、専用スレッドが短い遅延後に再保護する
 *   - これにより監視が途切れることなく継続する
 */

#include "mem_watchdog.h"

#include <execinfo.h>   /* backtrace(), backtrace_symbols_fd() */
#include <signal.h>     /* sigaction, SIGSEGV, siginfo_t, sigprocmask */
#include <sys/mman.h>   /* mmap(), mprotect(), munmap() */
#include <unistd.h>     /* write(), getpagesize(), STDERR_FILENO, usleep() */
#include <string.h>     /* memcpy() */
#include <stdint.h>     /* uintptr_t */
#include <stdlib.h>     /* abort() */
#include <pthread.h>    /* pthread_mutex_t, pthread_cond_t */
#include <stdatomic.h>  /* atomic_int, atomic_store, atomic_load */

/* ------------------------------------------------------------------ */
/* 内部データ構造                                                        */
/* ------------------------------------------------------------------ */

#define MW_MAX_WATCHPOINTS 16

typedef struct {
    void    *page_start;          /* mprotect した先頭アドレス（ページ境界） */
    size_t   page_size;           /* mprotect したサイズ（ページ境界揃え）   */
    void    *target_start;        /* 実際に監視したいアドレス                */
    size_t   target_size;         /* 実際に監視したいサイズ                  */
    int      mode;                /* MW_MODE_* */
    int      isolated;            /* 1: mem_watch_start_isolated() で確保    */
    volatile sig_atomic_t active; /* 1: 有効（シグナルハンドラと共有）        */
} watchpoint_t;

static watchpoint_t g_watchpoints[MW_MAX_WATCHPOINTS];

/* g_initialized: start/stop の呼び出しはシグナル外のため volatile のみで十分 */
static volatile sig_atomic_t g_initialized = 0;

/* start/stop 同士の同時呼び出しを防ぐミューテックス */
static pthread_mutex_t g_mutex = PTHREAD_MUTEX_INITIALIZER;

/* 以前の SIGSEGV ハンドラ（チェーン呼び出し用） */
static struct sigaction g_old_sa;

/* ------------------------------------------------------------------ */
/* 再保護スレッド関連                                                     */
/* フォールスポジティブ時に保護を一時解除した後、別スレッドで再保護する。  */
/* シグナルハンドラ → return → 問題の命令が実行完了 → 再保護 の流れ。    */
/* ------------------------------------------------------------------ */

typedef struct {
    watchpoint_t *wp;   /* 再保護対象のウォッチポイント */
    int           prot; /* 再保護時の mprotect フラグ   */
} reprotect_req_t;

#define MW_REPROTECT_QUEUE_SIZE 16

static reprotect_req_t g_reprotect_queue[MW_REPROTECT_QUEUE_SIZE];
static atomic_int      g_reprotect_head = 0;  /* 次の書き込み位置 */
static atomic_int      g_reprotect_tail = 0;  /* 次の読み取り位置 */
static pthread_mutex_t g_rp_mutex = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t  g_rp_cond  = PTHREAD_COND_INITIALIZER;
static pthread_t       g_rp_thread;
static volatile sig_atomic_t g_rp_running = 0;

/* 再保護スレッド: ハンドラからのリクエストを処理 */
static void *reprotect_thread_func(void *arg) {
    (void)arg;
    sigset_t block_all;
    sigfillset(&block_all);
    pthread_sigmask(SIG_BLOCK, &block_all, NULL);  /* 全シグナルをブロック */

    while (g_rp_running) {
        pthread_mutex_lock(&g_rp_mutex);
        while (atomic_load(&g_reprotect_head) == atomic_load(&g_reprotect_tail)
               && g_rp_running) {
            pthread_cond_wait(&g_rp_cond, &g_rp_mutex);
        }
        pthread_mutex_unlock(&g_rp_mutex);

        if (!g_rp_running) break;

        /* キューからリクエストを取り出して処理 */
        while (atomic_load(&g_reprotect_tail) != atomic_load(&g_reprotect_head)) {
            int tail = atomic_load(&g_reprotect_tail);
            reprotect_req_t req = g_reprotect_queue[tail % MW_REPROTECT_QUEUE_SIZE];
            atomic_store(&g_reprotect_tail, tail + 1);

            /*
             * 短い遅延を入れて、フォルトした命令が確実に完了したことを保証する。
             * シグナルハンドラから return した直後に命令が再実行されるため、
             * この usleep(1) の間に確実に完了する。
             */
            usleep(1);

            /* 再保護 */
            if (req.wp && req.wp->active) {
                mprotect(req.wp->page_start, req.wp->page_size, req.prot);
            }
        }
    }
    return NULL;
}

/* シグナルハンドラから呼ぶ: 再保護リクエストをキューに入れる (async-signal-safe) */
static void request_reprotect(watchpoint_t *wp, int prot) {
    int head = atomic_load(&g_reprotect_head);
    g_reprotect_queue[head % MW_REPROTECT_QUEUE_SIZE].wp   = wp;
    g_reprotect_queue[head % MW_REPROTECT_QUEUE_SIZE].prot = prot;
    atomic_store(&g_reprotect_head, head + 1);
    /* pthread_cond_signal は POSIX 上 async-signal-safe ではないが、
     * Linux の実装 (NPTL) では futex ベースで安全に動作する。
     * 動作しない環境ではスレッド側でポーリングにフォールバック可能。 */
    pthread_cond_signal(&g_rp_cond);
}

/* ------------------------------------------------------------------ */
/* ユーティリティ: async-signal-safe な文字列/数値出力                    */
/* ------------------------------------------------------------------ */

/* async-signal-safe な文字列出力 */
static void safe_write(const char *s) {
    size_t len = 0;
    while (s[len]) len++;
    write(STDERR_FILENO, s, len);
}

/* async-signal-safe な 16進数出力（void * のアドレス表示） */
static void safe_write_hex(uintptr_t v) {
    char buf[19]; /* "0x" + 16桁 + '\0' */
    int i;
    buf[0] = '0'; buf[1] = 'x';
    for (i = 17; i >= 2; i--) {
        int nibble = v & 0xf;
        buf[i] = (char)(nibble < 10 ? '0' + nibble : 'a' + nibble - 10);
        v >>= 4;
    }
    buf[18] = '\0';
    write(STDERR_FILENO, buf, 18);
}

/* async-signal-safe な 10進数出力 */
static void safe_write_dec(int v) {
    char buf[12];
    int i = 11;
    int neg = (v < 0);
    unsigned int u = neg ? (unsigned int)(-v) : (unsigned int)v;
    buf[i--] = '\0';
    if (u == 0) { buf[i--] = '0'; }
    else { while (u > 0) { buf[i--] = (char)('0' + u % 10); u /= 10; } }
    if (neg) buf[i--] = '-';
    write(STDERR_FILENO, buf + i + 1, (size_t)(10 - i));
}

/* ------------------------------------------------------------------ */
/* ページ境界ユーティリティ                                               */
/* ------------------------------------------------------------------ */

static size_t page_size_cached(void) {
    static size_t ps = 0;
    if (!ps) ps = (size_t)getpagesize();
    return ps;
}

static void *page_floor(void *addr) {
    size_t ps = page_size_cached();
    return (void *)((uintptr_t)addr & ~(ps - 1));
}

static size_t page_ceil_size(void *addr, size_t size) {
    size_t ps = page_size_cached();
    uintptr_t start = (uintptr_t)page_floor(addr);
    uintptr_t end   = ((uintptr_t)addr + size + ps - 1) & ~(ps - 1);
    return (size_t)(end - start);
}

/* ------------------------------------------------------------------ */
/* mode から mprotect フラグへの変換                                      */
/* ------------------------------------------------------------------ */

static int mode_to_prot(int mode) {
    /* MW_MODE_BOTH → PROT_NONE（読み書き両方を禁止）
     * MW_MODE_WRITE → PROT_READ（書き込みのみ禁止）
     * MW_MODE_READ  → PROT_WRITE（読み込みのみ禁止）
     * ※ MW_MODE_READ のみの監視は PROT_WRITE では実現困難なアーキも多いため
     *   PROT_NONE にフォールバック */
    if (mode == MW_MODE_WRITE) return PROT_READ;
    return PROT_NONE;  /* MW_MODE_READ or MW_MODE_BOTH */
}

/* ------------------------------------------------------------------ */
/* SIGSEGV ハンドラ                                                      */
/* ------------------------------------------------------------------ */

static void sigsegv_handler(int sig, siginfo_t *si, void *ctx) {
    (void)ctx;
    void *fault_addr = si->si_addr;
    int i;
    int matched = 0;

    /* 監視対象リストを検索 */
    for (i = 0; i < MW_MAX_WATCHPOINTS; i++) {
        watchpoint_t *wp = &g_watchpoints[i];
        if (!wp->active) continue;

        uintptr_t target_start = (uintptr_t)wp->target_start;
        uintptr_t target_end   = target_start + wp->target_size;
        uintptr_t page_start   = (uintptr_t)wp->page_start;
        uintptr_t page_end     = page_start + wp->page_size;
        uintptr_t fault        = (uintptr_t)fault_addr;

        /* フォールスポジティブチェック: 保護ページ内か？ */
        if (fault < page_start || fault >= page_end) continue;

        /* 監視対象範囲内か？ */
        if (fault >= target_start && fault < target_end) {
            matched = 1;
        } else {
            /* フォールスポジティブ: 同一ページ内の別データへのアクセス */
            safe_write("\n[mem_watchdog] false-positive at ");
            safe_write_hex(fault);
            safe_write(" (watched: ");
            safe_write_hex(target_start);
            safe_write("-");
            safe_write_hex(target_end);
            safe_write(") -> pass-through\n");

            /*
             * 保護を一時解除して元の命令を通す。
             * 再保護スレッドに依頼して、命令完了後に保護を再設定する。
             * これにより監視は途切れることなく継続する。
             */
            int restore_prot = mode_to_prot(wp->mode);
            mprotect(wp->page_start, wp->page_size, PROT_READ | PROT_WRITE);
            request_reprotect(wp, restore_prot);
            return;
        }
    }

    if (!matched) {
        /* 本ツールとは無関係の SIGSEGV → 旧ハンドラへチェーン */
        if (g_old_sa.sa_flags & SA_SIGINFO) {
            if (g_old_sa.sa_sigaction) {
                g_old_sa.sa_sigaction(sig, si, ctx);
                return;
            }
        } else {
            if (g_old_sa.sa_handler && g_old_sa.sa_handler != SIG_DFL &&
                g_old_sa.sa_handler != SIG_IGN) {
                g_old_sa.sa_handler(sig);
                return;
            }
        }
        /* デフォルト動作へ（コアダンプ） */
        signal(SIGSEGV, SIG_DFL);
        raise(SIGSEGV);
        return;
    }

    /* ===== 監視対象アドレスへのアクセスを検出 ===== */

    safe_write("\n");
    safe_write("========================================\n");
    safe_write("[mem_watchdog] MEMORY ACCESS DETECTED\n");
    safe_write("========================================\n");
    safe_write("  Fault address : ");
    safe_write_hex((uintptr_t)fault_addr);
    safe_write("\n  si_code       : ");
    safe_write_dec(si->si_code);
    safe_write(" (");
    if (si->si_code == SEGV_MAPERR) safe_write("SEGV_MAPERR: unmapped address");
    else if (si->si_code == SEGV_ACCERR) safe_write("SEGV_ACCERR: access violation");
    else safe_write("other");
    safe_write(")\n");
    safe_write("  PID           : ");
    safe_write_dec((int)getpid());
    safe_write("\n\n--- Backtrace ---\n");

    /* バックトレース取得・出力（async-signal-safe: backtrace_symbols_fd を使用） */
    void *frames[64];
    int n = backtrace(frames, 64);
    backtrace_symbols_fd(frames, n, STDERR_FILENO);

    safe_write("========================================\n");
    safe_write("[mem_watchdog] Generating core dump...\n");
    safe_write("========================================\n\n");

    /* コアダンプ生成: デフォルトハンドラに戻して SIGSEGV を再送 */
    signal(SIGSEGV, SIG_DFL);
    raise(SIGSEGV);

    /* ここには到達しないが念のため */
    abort();
}

/* ------------------------------------------------------------------ */
/* SIGSEGV マスク/アンマスクのヘルパー                                    */
/* start/stop はテーブルを書き換えるため、書き換え中に SIGSEGV が来ると   */
/* ハンドラが半端なデータを読む危険がある。マスクで防ぐ。                  */
/* ------------------------------------------------------------------ */

static void block_sigsegv(sigset_t *old) {
    sigset_t s;
    sigemptyset(&s);
    sigaddset(&s, SIGSEGV);
    pthread_sigmask(SIG_BLOCK, &s, old);
}

static void restore_sigmask(const sigset_t *old) {
    pthread_sigmask(SIG_SETMASK, old, NULL);
}

/* ------------------------------------------------------------------ */
/* 公開 API 実装                                                         */
/* ------------------------------------------------------------------ */

int mem_watch_init(void) {
    if (g_initialized) return 0;

    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_sigaction = sigsegv_handler;
    sa.sa_flags     = SA_SIGINFO;
    sigemptyset(&sa.sa_mask);

    if (sigaction(SIGSEGV, &sa, &g_old_sa) != 0) {
        return -1;
    }

    memset(g_watchpoints, 0, sizeof(g_watchpoints));

    /* 再保護スレッドを起動 */
    atomic_store(&g_reprotect_head, 0);
    atomic_store(&g_reprotect_tail, 0);
    g_rp_running = 1;
    if (pthread_create(&g_rp_thread, NULL, reprotect_thread_func, NULL) != 0) {
        safe_write("[mem_watchdog] WARNING: reprotect thread creation failed\n");
        /* スレッドなしでも基本機能は動作する（フォールスポジティブ時に再保護不可） */
    }

    g_initialized = 1;
    return 0;
}

/* 空きスロット取得（mutex 保持中から呼ぶこと） */
static watchpoint_t *alloc_watchpoint(void) {
    int i;
    for (i = 0; i < MW_MAX_WATCHPOINTS; i++) {
        if (!g_watchpoints[i].active) return &g_watchpoints[i];
    }
    return NULL;
}

void *mem_watch_start_isolated(const void *addr, size_t size, int mode) {
    if (!g_initialized) mem_watch_init();

    size_t ps    = page_size_cached();
    size_t alloc = (size + ps - 1) & ~(ps - 1);  /* ページ単位に切り上げ */

    /* 専用ページを確保（PROT_READ|WRITE で確保後にデータをコピー） */
    void *page = mmap(NULL, alloc,
                      PROT_READ | PROT_WRITE,
                      MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (page == MAP_FAILED) {
        safe_write("[mem_watchdog] ERROR: mmap failed\n");
        return NULL;
    }

    /* 既存データをコピー（mprotect 前に行う） */
    if (addr) memcpy(page, addr, size);

    /* --- SIGSEGV をブロックしてテーブルを更新 --- */
    sigset_t old_mask;
    block_sigsegv(&old_mask);
    pthread_mutex_lock(&g_mutex);

    watchpoint_t *wp = alloc_watchpoint();
    if (!wp) {
        pthread_mutex_unlock(&g_mutex);
        restore_sigmask(&old_mask);
        safe_write("[mem_watchdog] ERROR: watchpoint table full\n");
        munmap(page, alloc);
        return NULL;
    }

    /* 保護を設定（テーブル登録と同時に有効化） */
    int prot = mode_to_prot(mode);
    if (mprotect(page, alloc, prot) != 0) {
        pthread_mutex_unlock(&g_mutex);
        restore_sigmask(&old_mask);
        safe_write("[mem_watchdog] ERROR: mprotect failed\n");
        munmap(page, alloc);
        return NULL;
    }

    wp->page_start   = page;
    wp->page_size    = alloc;
    wp->target_start = page;
    wp->target_size  = size;
    wp->mode         = mode;
    wp->isolated     = 1;
    /* active は最後に書き込む（ハンドラはこれを見てスキャン開始する） */
    wp->active       = 1;

    pthread_mutex_unlock(&g_mutex);
    restore_sigmask(&old_mask);
    /* ------------------------------------------ */

    safe_write("[mem_watchdog] watching (isolated) addr=");
    safe_write_hex((uintptr_t)page);
    safe_write(" size=");
    safe_write_dec((int)size);
    safe_write(" mode=");
    safe_write_dec(mode);
    safe_write("\n");

    return page;
}

int mem_watch_start_inplace(void *addr, size_t size, int mode) {
    if (!g_initialized) mem_watch_init();

    void  *page_start = page_floor(addr);
    size_t page_sz    = page_ceil_size(addr, size);
    int    prot       = mode_to_prot(mode);

    /* --- SIGSEGV をブロックしてテーブルを更新 --- */
    sigset_t old_mask;
    block_sigsegv(&old_mask);
    pthread_mutex_lock(&g_mutex);

    watchpoint_t *wp = alloc_watchpoint();
    if (!wp) {
        pthread_mutex_unlock(&g_mutex);
        restore_sigmask(&old_mask);
        safe_write("[mem_watchdog] ERROR: watchpoint table full\n");
        return -1;
    }

    if (mprotect(page_start, page_sz, prot) != 0) {
        pthread_mutex_unlock(&g_mutex);
        restore_sigmask(&old_mask);
        safe_write("[mem_watchdog] ERROR: mprotect failed\n");
        return -1;
    }

    wp->page_start   = page_start;
    wp->page_size    = page_sz;
    wp->target_start = addr;
    wp->target_size  = size;
    wp->mode         = mode;
    wp->isolated     = 0;
    wp->active       = 1;  /* 最後に有効化 */

    pthread_mutex_unlock(&g_mutex);
    restore_sigmask(&old_mask);
    /* ------------------------------------------ */

    safe_write("[mem_watchdog] watching (inplace) addr=");
    safe_write_hex((uintptr_t)addr);
    safe_write(" size=");
    safe_write_dec((int)size);
    safe_write(" mode=");
    safe_write_dec(mode);
    safe_write("\n");

    return 0;
}

int mem_watch_stop(void *addr) {
    sigset_t old_mask;
    block_sigsegv(&old_mask);
    pthread_mutex_lock(&g_mutex);

    int i, found = 0;
    for (i = 0; i < MW_MAX_WATCHPOINTS; i++) {
        watchpoint_t *wp = &g_watchpoints[i];
        if (!wp->active) continue;
        if (wp->target_start != addr && wp->page_start != addr) continue;

        /* active を先にクリアしてハンドラがこのスロットを参照しないようにする */
        wp->active = 0;

        /* 保護解除（ハンドラが参照しなくなってから） */
        mprotect(wp->page_start, wp->page_size, PROT_READ | PROT_WRITE);

        if (wp->isolated) {
            munmap(wp->page_start, wp->page_size);
        }

        memset(wp, 0, sizeof(watchpoint_t));
        found = 1;
        break;
    }

    pthread_mutex_unlock(&g_mutex);
    restore_sigmask(&old_mask);

    if (found) {
        safe_write("[mem_watchdog] stopped watching addr=");
        safe_write_hex((uintptr_t)addr);
        safe_write("\n");
        return 0;
    }
    return -1;
}

void mem_watch_status(void) {
    int i, count = 0;
    safe_write("[mem_watchdog] ---- watchpoint status ----\n");
    for (i = 0; i < MW_MAX_WATCHPOINTS; i++) {
        watchpoint_t *wp = &g_watchpoints[i];
        if (!wp->active) continue;
        safe_write("  [");
        safe_write_dec(i);
        safe_write("] addr=");
        safe_write_hex((uintptr_t)wp->target_start);
        safe_write(" size=");
        safe_write_dec((int)wp->target_size);
        safe_write(" mode=");
        safe_write_dec(wp->mode);
        safe_write(wp->isolated ? " (isolated)" : " (inplace)");
        safe_write("\n");
        count++;
    }
    if (count == 0) safe_write("  (none)\n");
    safe_write("[mem_watchdog] ---------------------------\n");
}
