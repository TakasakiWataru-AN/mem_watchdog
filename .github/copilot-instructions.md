# mem_watchdog — Project Guidelines

## Overview

組み込みLinux向けの軽量メモリ破壊検出ライブラリ。mprotect + SIGSEGV シグナルハンドラで特定メモリ領域へのアクセスを検出し、バックトレース + コアダンプを生成する。Valgrind/gdb が使えないメモリ制約環境を想定。

## Build & Test

```bash
make                              # ライブラリ + 全テストをビルド
make CROSS=arm-linux-gnueabihf-   # ARM クロスコンパイル
make test                         # 安全なテストのみ自動実行
make clean                        # クリーン

# クラッシュテスト（コアダンプ生成）
ulimit -c unlimited
./test_mem_watchdog 1             # isolated モード
./test_mem_watchdog 2             # inplace モード
./test_false_positive crash       # フォールスポジティブ後 target 検出
```

## Architecture

| コンポーネント | ファイル | 言語 |
|---|---|---|
| ライブラリ本体 | `mem_watchdog.c` / `mem_watchdog.h` | C (POSIX) |
| 基本テスト | `test_mem_watchdog.c` | C |
| 対話型テスト | `test_interactive.cpp` | C++ (extern "C" で API 呼び出し) |
| FP再保護テスト | `test_false_positive.c` | C |
| 旧カーネル試作 | `sources/` | C++ (参照用、ビルド対象外) |

## Conventions

- **言語**: ライブラリは純C (C11)。テストは C または C++ 可。C++ からは `extern "C"` で API を呼ぶ
- **命名**: 公開 API は `mem_watch_*`、マクロは `MW_*`、内部型は `*_t` suffix
- **コメント**: 日本語で記述（API ドキュメントは英語も可）
- **コンパイルフラグ**: `-rdynamic -g -fno-omit-frame-pointer` は必須（backtrace 解決に必要）
- **スレッドセーフ**: 全公開 API はスレッドセーフ。`-lpthread` 必須

## Critical Constraints

### シグナルハンドラ内 (sigsegv_handler)
**async-signal-safe な関数のみ使用可能。** 以下は禁止：
- `malloc()`, `free()`, `calloc()`
- `printf()`, `fprintf()`, `snprintf()`
- `backtrace_symbols()` (内部で malloc する)
- `pthread_mutex_lock()` (デッドロックの危険)

代わりに `write()`, `backtrace_symbols_fd()`, 自前の `safe_write*()` を使う。

### mprotect の制約
- ページ単位 (4KB) でしか保護できない
- サブページ領域の監視は SIGSEGV ハンドラ内のアドレス判定で実現
- フォールスポジティブ（同一ページ内の非監視領域アクセス）は再保護スレッドで処理

### 再保護スレッド (reprotect_thread_func)
- シグナルハンドラから atomic キューで依頼 → スレッドが usleep(1) 後に再保護
- `pthread_cond_signal` は POSIX 上 async-signal-safe でないが、Linux NPTL では安全に動作する

## Environment

- **開発環境**: Mac → UTM (Ubuntu 最新 LTS, AArch64)
- **ターゲット**: 組み込みLinux (ARM/AArch64)
- **PSTATE SS ビット**: UTM/QEMU 環境では動作しないため、シングルステップは専用スレッド方式で代替
