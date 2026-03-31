/**
 * test_interactive.cpp
 *
 * sources/ 配下の対話型テストプログラムを mem_watchdog ライブラリで置き換えたもの。
 *
 * 元の sources/ コードでは:
 *   - w_mwatcher (カーネル syscall or 未完成 SIGSEGV ハンドラ) でメモリ監視
 *   - c_protect クラスで 2ページ分の aligned_alloc メモリを管理
 *   - 対話型コンソールから a/c/p/s コマンドで操作
 *
 * 本プログラムでは mem_watchdog (mprotect + SIGSEGV ハンドラ) を使い、
 * 同様の対話型テストを実現する。
 *
 * ビルド:
 *   make test_interactive
 *
 * 実行:
 *   ulimit -c unlimited
 *   ./test_interactive
 *
 * コマンド一覧:
 *   init                      - 2ページ分のメモリ確保 + mem_watchdog 初期化
 *   set <page> <offset> <str> - 指定ページのオフセットに文字列を書き込み
 *   clear <page>              - 指定ページをゼロクリア
 *   dump <page> [offset] [len]- メモリ内容をダンプ表示
 *   watch <page>              - ページ全体を inplace モードで書き込み監視開始
 *   watchr <page> <off> <sz>  - ページ内の特定範囲を isolated モードで監視開始
 *   unwatch <page>            - 監視停止
 *   access <page> <offset>    - 監視中のメモリに書き込みアクセス (検出テスト)
 *   status                    - mem_watchdog の監視状態を表示
 *   help                      - ヘルプ表示
 *   q                         - 終了
 */

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <string>
#include <vector>
#include <unistd.h>
#include <sys/mman.h>

extern "C" {
#include "mem_watchdog.h"
}

/* ------------------------------------------------------------------ */
/* ページ管理                                                           */
/* ------------------------------------------------------------------ */

#define NUM_PAGES   2

struct PageInfo {
    char   *base;           /* ページ先頭アドレス */
    size_t  size;           /* ページサイズ */
    bool    watching;       /* inplace 監視中か */
    void   *isolated_ptr;   /* isolated 監視時の新アドレス (NULL=未使用) */
    size_t  isolated_size;  /* isolated 監視対象サイズ */
};

static size_t   g_pagesize = 0;
static char    *g_mem = nullptr;      /* aligned_alloc で確保した領域 */
static PageInfo g_pages[NUM_PAGES];
static bool     g_initialized = false;

/* ------------------------------------------------------------------ */
/* ユーティリティ                                                       */
/* ------------------------------------------------------------------ */

static std::vector<std::string> split(const std::string &src, const char *delim)
{
    std::vector<std::string> ret;
    std::vector<char> buf(src.begin(), src.end());
    buf.push_back('\0');

    char *saveptr = nullptr;
    char *tok = strtok_r(&buf[0], delim, &saveptr);
    while (tok) {
        ret.emplace_back(tok);
        tok = strtok_r(nullptr, delim, &saveptr);
    }
    return ret;
}

static void print_help()
{
    std::cout <<
        "Commands:\n"
        "  init                        - Allocate 2 pages + init mem_watchdog\n"
        "  set <page> <offset> <str>   - Write string to page at offset\n"
        "  clear <page>                - Zero-fill page\n"
        "  dump <page> [offset] [len]  - Hex dump of page content\n"
        "  watch <page>                - Start inplace write-watch on entire page\n"
        "  watchr <page> <off> <size>  - Start isolated write-watch on sub-region\n"
        "  unwatch <page>              - Stop watching page\n"
        "  access <page> <offset>      - Write to watched memory (triggers detection)\n"
        "  status                      - Show mem_watchdog watchpoint status\n"
        "  help                        - This help\n"
        "  q                           - Quit\n"
        "\n"
        "  <page> is 1 or 2\n"
        << std::flush;
}

static bool check_init()
{
    if (!g_initialized) {
        std::cerr << "Not initialized. Run 'init' first.\n";
        return false;
    }
    return true;
}

static bool check_page(int page)
{
    if (page < 1 || page > NUM_PAGES) {
        std::cerr << "Page must be 1 to " << NUM_PAGES << ".\n";
        return false;
    }
    return true;
}

/* ------------------------------------------------------------------ */
/* コマンド実装                                                         */
/* ------------------------------------------------------------------ */

static void cmd_init()
{
    if (g_initialized) {
        std::cout << "Already initialized.\n";
        return;
    }

    g_pagesize = (size_t)sysconf(_SC_PAGESIZE);

    /* 2ページ分を aligned_alloc で確保（元の sources/ と同じ方式） */
    g_mem = static_cast<char *>(aligned_alloc(g_pagesize, g_pagesize * NUM_PAGES));
    if (!g_mem) {
        perror("aligned_alloc");
        return;
    }
    memset(g_mem, 0, g_pagesize * NUM_PAGES);

    for (int i = 0; i < NUM_PAGES; i++) {
        g_pages[i].base         = g_mem + g_pagesize * i;
        g_pages[i].size         = g_pagesize;
        g_pages[i].watching     = false;
        g_pages[i].isolated_ptr = nullptr;
        g_pages[i].isolated_size = 0;
    }

    /* mem_watchdog 初期化 (SIGSEGV ハンドラ登録) */
    if (mem_watch_init() != 0) {
        std::cerr << "mem_watch_init() failed.\n";
        free(g_mem);
        g_mem = nullptr;
        return;
    }

    g_initialized = true;
    std::cout << "Initialized: pagesize=" << g_pagesize << "\n";
    for (int i = 0; i < NUM_PAGES; i++) {
        std::cout << "  Page " << (i + 1) << ": " << static_cast<void *>(g_pages[i].base) << "\n";
    }
}

static void cmd_set(int page, int offset, const char *str)
{
    if (!check_init() || !check_page(page)) return;
    PageInfo &pi = g_pages[page - 1];

    size_t len = strlen(str);
    if ((size_t)offset + len > pi.size) {
        std::cerr << "Data exceeds page boundary.\n";
        return;
    }
    if (pi.watching) {
        std::cerr << "Page " << page << " is being watched (inplace). "
                  << "Write will trigger detection.\n";
    }

    memcpy(pi.base + offset, str, len);
    std::cout << "Wrote " << len << " bytes to page " << page
              << " offset " << offset << ".\n";
}

static void cmd_clear(int page)
{
    if (!check_init() || !check_page(page)) return;
    PageInfo &pi = g_pages[page - 1];

    if (pi.watching) {
        std::cerr << "Page " << page << " is being watched. Unwatch first.\n";
        return;
    }
    memset(pi.base, 0, pi.size);
    std::cout << "Page " << page << " cleared.\n";
}

static void cmd_dump(int page, int offset, int len)
{
    if (!check_init() || !check_page(page)) return;
    PageInfo &pi = g_pages[page - 1];

    if (offset < 0) offset = 0;
    if (len <= 0) len = 64;
    if ((size_t)(offset + len) > pi.size) len = (int)(pi.size - offset);

    const unsigned char *p = reinterpret_cast<unsigned char *>(pi.base + offset);
    std::printf("Page %d [%p + 0x%x], %d bytes:\n",
                page, static_cast<void *>(pi.base), offset, len);

    for (int i = 0; i < len; i += 16) {
        std::printf("  %04x: ", offset + i);
        /* Hex */
        for (int j = 0; j < 16 && (i + j) < len; j++) {
            std::printf("%02x ", p[i + j]);
        }
        /* Padding */
        for (int j = len - i; j < 16 && (i + j) >= len; j++) {
            std::printf("   ");
        }
        /* ASCII */
        std::printf(" |");
        for (int j = 0; j < 16 && (i + j) < len; j++) {
            unsigned char c = p[i + j];
            std::printf("%c", (c >= 0x20 && c < 0x7f) ? c : '.');
        }
        std::printf("|\n");
    }
    std::fflush(stdout);
}

static void cmd_watch(int page)
{
    if (!check_init() || !check_page(page)) return;
    PageInfo &pi = g_pages[page - 1];

    if (pi.watching) {
        std::cerr << "Page " << page << " is already being watched (inplace).\n";
        return;
    }
    if (pi.isolated_ptr) {
        std::cerr << "Page " << page << " has an active isolated watch. Unwatch first.\n";
        return;
    }

    /*
     * inplace モードでページ全体を書き込み監視。
     * 元の sources/ では c_protect::changeRO() + カーネル syscall だったが、
     * ここでは mem_watchdog の inplace API で置き換え。
     */
    if (mem_watch_start_inplace(pi.base, pi.size, MW_MODE_WRITE) != 0) {
        std::cerr << "mem_watch_start_inplace() failed.\n";
        return;
    }
    pi.watching = true;
    std::cout << "Watching page " << page << " (inplace, write) at "
              << static_cast<void *>(pi.base) << "\n";
}

static void cmd_watchr(int page, int offset, int size)
{
    if (!check_init() || !check_page(page)) return;
    PageInfo &pi = g_pages[page - 1];

    if (pi.watching) {
        std::cerr << "Page " << page << " has an active inplace watch. Unwatch first.\n";
        return;
    }
    if (pi.isolated_ptr) {
        std::cerr << "Page " << page << " already has an isolated watch. Unwatch first.\n";
        return;
    }
    if (offset < 0 || (size_t)(offset + size) > pi.size || size <= 0) {
        std::cerr << "Invalid offset/size for page.\n";
        return;
    }

    /*
     * isolated モードで部分領域を監視。
     * 元の sources/ の protectMem() (syscall + mprotect) に相当。
     * データを専用 mmap ページにコピーするため、フォールスポジティブなし。
     */
    void *watched = mem_watch_start_isolated(pi.base + offset, (size_t)size, MW_MODE_WRITE);
    if (!watched) {
        std::cerr << "mem_watch_start_isolated() failed.\n";
        return;
    }
    pi.isolated_ptr  = watched;
    pi.isolated_size = (size_t)size;

    std::cout << "Watching page " << page << " region (isolated, write):\n"
              << "  original: " << static_cast<void *>(pi.base + offset)
              << " size=" << size << "\n"
              << "  watched copy: " << watched << "\n"
              << "  (access the watched copy address to trigger detection)\n";
}

static void cmd_unwatch(int page)
{
    if (!check_init() || !check_page(page)) return;
    PageInfo &pi = g_pages[page - 1];

    if (pi.watching) {
        /* inplace 監視停止 */
        if (mem_watch_stop(pi.base) != 0) {
            std::cerr << "mem_watch_stop() failed for inplace.\n";
            return;
        }
        pi.watching = false;
        std::cout << "Stopped inplace watch on page " << page << ".\n";
    } else if (pi.isolated_ptr) {
        /* isolated 監視停止 */
        if (mem_watch_stop(pi.isolated_ptr) != 0) {
            std::cerr << "mem_watch_stop() failed for isolated.\n";
            return;
        }
        pi.isolated_ptr  = nullptr;
        pi.isolated_size = 0;
        std::cout << "Stopped isolated watch on page " << page << ".\n";
    } else {
        std::cout << "Page " << page << " is not being watched.\n";
    }
}

static void cmd_access(int page, int offset)
{
    if (!check_init() || !check_page(page)) return;
    PageInfo &pi = g_pages[page - 1];

    /*
     * 監視中メモリへの書き込みアクセスを意図的に行う。
     * mem_watchdog が SIGSEGV を捕捉し、バックトレース + コアダンプを生成するはず。
     *
     * 元の sources/ では cmd_a() で "deadbeef" を setMem() 経由で書き込んでいた。
     */
    if (pi.watching) {
        /* inplace モード: 直接書き込み */
        std::cout << "Writing to watched page " << page << " at offset " << offset
                  << " (should trigger mem_watchdog)...\n";
        std::cout.flush();
        std::cerr.flush();
        volatile char *p = pi.base + offset;
        *p = 'X';  /* ← バックトレースに現れる行 */

        /* ここには到達しない（コアダンプ生成後にプロセス終了） */
        std::cout << "ERROR: should not reach here\n";

    } else if (pi.isolated_ptr) {
        /* isolated モード: コピー先に書き込み */
        if ((size_t)offset >= pi.isolated_size) {
            std::cerr << "Offset exceeds isolated region size ("
                      << pi.isolated_size << ").\n";
            return;
        }
        std::cout << "Writing to isolated watched region at offset " << offset
                  << " (should trigger mem_watchdog)...\n";
        std::cout.flush();
        std::cerr.flush();
        volatile char *p = static_cast<char *>(pi.isolated_ptr) + offset;
        *p = 'X';  /* ← バックトレースに現れる行 */

        std::cout << "ERROR: should not reach here\n";

    } else {
        std::cerr << "Page " << page << " is not being watched. "
                  << "Use 'watch' or 'watchr' first.\n";
    }
}

/* ------------------------------------------------------------------ */
/* メインループ                                                         */
/* ------------------------------------------------------------------ */

int main()
{
    std::cout <<
        "mem_watchdog interactive test\n"
        "(replaces sources/ kernel-syscall approach with mem_watchdog library)\n"
        "Type 'help' for commands, 'q' to quit.\n\n";

    std::string line;

    while (true) {
        std::cout << "% " << std::flush;

        if (!std::getline(std::cin, line)) break;
        if (line.empty()) continue;

        auto args = split(line, " ,\t");
        if (args.empty()) continue;

        const std::string &cmd = args[0];

        if (cmd == "q") {
            break;

        } else if (cmd == "help" || cmd == "h") {
            print_help();

        } else if (cmd == "init") {
            cmd_init();

        } else if (cmd == "set") {
            if (args.size() < 4) {
                std::cerr << "Usage: set <page> <offset> <string>\n";
                continue;
            }
            cmd_set(std::atoi(args[1].c_str()),
                    std::atoi(args[2].c_str()),
                    args[3].c_str());

        } else if (cmd == "clear") {
            if (args.size() < 2) { std::cerr << "Usage: clear <page>\n"; continue; }
            cmd_clear(std::atoi(args[1].c_str()));

        } else if (cmd == "dump") {
            if (args.size() < 2) { std::cerr << "Usage: dump <page> [offset] [len]\n"; continue; }
            int page = std::atoi(args[1].c_str());
            int off  = (args.size() >= 3) ? std::atoi(args[2].c_str()) : 0;
            int len  = (args.size() >= 4) ? std::atoi(args[3].c_str()) : 64;
            cmd_dump(page, off, len);

        } else if (cmd == "watch") {
            if (args.size() < 2) { std::cerr << "Usage: watch <page>\n"; continue; }
            cmd_watch(std::atoi(args[1].c_str()));

        } else if (cmd == "watchr") {
            if (args.size() < 4) {
                std::cerr << "Usage: watchr <page> <offset> <size>\n";
                continue;
            }
            cmd_watchr(std::atoi(args[1].c_str()),
                       std::atoi(args[2].c_str()),
                       std::atoi(args[3].c_str()));

        } else if (cmd == "unwatch") {
            if (args.size() < 2) { std::cerr << "Usage: unwatch <page>\n"; continue; }
            cmd_unwatch(std::atoi(args[1].c_str()));

        } else if (cmd == "access") {
            if (args.size() < 3) { std::cerr << "Usage: access <page> <offset>\n"; continue; }
            cmd_access(std::atoi(args[1].c_str()),
                       std::atoi(args[2].c_str()));

        } else if (cmd == "status") {
            mem_watch_status();

        } else {
            std::cerr << "Unknown command: " << cmd << " (type 'help')\n";
        }
    }

    /* クリーンアップ */
    if (g_initialized) {
        for (int i = 0; i < NUM_PAGES; i++) {
            if (g_pages[i].watching) {
                mem_watch_stop(g_pages[i].base);
            }
            if (g_pages[i].isolated_ptr) {
                mem_watch_stop(g_pages[i].isolated_ptr);
            }
        }
        free(g_mem);
    }

    std::cout << "Bye.\n";
    return 0;
}
