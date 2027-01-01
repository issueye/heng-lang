# Windows 支持状态（M1 收口批 2）

## 已做：运行时 OS 垫片双实现

`seed/runtime/hg_os.h` 是运行时唯一的 OS 同步/线程面，`heng_rt.c` 不再直接
使用 pthread：

| 垫片 | POSIX | Windows |
|---|---|---|
| `HgMutex` | `pthread_mutex_t` | `SRWLOCK`（exclusive） |
| `HgCond` | `pthread_cond_t` | `CONDITION_VARIABLE` + `SleepConditionVariableSRW` |
| `HgRwLock` | `pthread_rwlock_t` | `SRWLOCK` shared/exclusive |
| `HgThread` | `pthread_t` create/join/detach | `CreateThread` / `WaitForSingleObject`+`CloseHandle` / `CloseHandle` |

语义对齐点：mutex 非递归；cond wait 原子释放 mutex；rwlock 读/写解锁
必须区分（SRW 要求），故运行时 ABI `hg_rwlock_unlock(p, write)` 增加
模式参数，守卫按 kind 解锁；thread join/detach 恰好一次由 `HgTask.joined`
状态机保证（与 POSIX 路径同一逻辑）。

运行时其余 POSIX 依赖已条件编译：`read_line` 改便携 fgets 分块（弃
`getline`）；文件 `sync` 在 Windows 用 `_commit(_fileno)`；`fs.exists`
用 `_access`。生成程序链接命令在 Windows 宿主下不再加 `-pthread`。

## 验证边界（明示未验）

- 本机无 MinGW 交叉工具链；`clang --target=x86_64-windows-gnu` 因缺
  Windows sysroot 头文件（`setjmp.h` not found）不可用。
- 已做替代核对：`python3 tools/win_syntax_check.py` 按编译器目标分流
  ——非 Windows 目标以桩 Win32 声明（SRWLOCK/CONDITION_VARIABLE/
  CreateThread/io.h）对 `-D_WIN32` 的 `heng_rt.c` 做
  `-fsyntax-only -Wall -Wextra -Werror` 类型检查；Windows 目标
  （原生 MinGW/交叉）不用桩（桩头会遮蔽真实 windows.h/io.h 并与 CRT
  声明冲突，CI 首跑已证），同口径对真实头检查。两者都只证明 Win32
  分支类型自洽，**不证明** MinGW/MSVC 链接成功或 Windows 真机运行正确。
- Linux 侧 `make test` / `make SAN=1 test` / conformance 全绿，证明
  POSIX 分支无回退。

## 仍未移植（Windows 真机前置）

1. **生成 C 依赖 GNU 扩展**：语句表达式 `({ ... })`、
   `__builtin_*_overflow`。Windows 目标编译器须为 MinGW GCC 或 clang，
   MSVC 不支持；这是既有后端约束，非本批引入。
2. **编译器宿主仍是 POSIX**：`seed/src/driver.c`/`codegen_c.c` 用
   `access/mkstemp/mkstemps/unlink/sys/wait.h`、`/tmp` 临时路径与
   POSIX shell 引号拼 C 编译命令。在 Windows 上运行 `heng` 本身需要
   MinGW/MSYS 环境或一轮宿主移植（临时文件、进程退出码、引号规则、
   `.exe` 后缀）；本批只做运行时垫片，未冒充完整 Windows 工具链。
3. `process.run` Windows 未实现（批 3）：返回 io.Error
   "process.run not yet implemented on Windows"；需 CreateProcess +
   管道重定向一轮。`time.now/sleep`、`process.args/exit` 已有 Win32
   分支（QueryPerformanceCounter/Sleep），同属未真机验证。
4. 路径编码：运行时文件 API 传 `char*` 路径，Windows 下为 ANSI 代码页
   语义，UTF-8 路径未做宽字符转换。

## 真机验收清单（拿到 Windows + MinGW 后）

- `CC=x86_64-w64-mingw32-gcc` 交叉编译 `heng_rt.c` + examples/06
  生成 C，Windows 上运行输出 4950；
- conformance `conc-*` 全集在 Windows 运行；
- Mutex/RwLock/Atomic 跨任务计数、channel 关闭、scope panic 传播；
- `heng run` 全链（宿主移植完成后）。

## CI 口径（pre-1.0 三平台）

`.github/workflows/ci.yml` 三个 job、无 `continue-on-error`：

| 平台 | 门禁 | 明示未覆盖 |
|---|---|---|
| Linux | `make test` + conformance 全集 + dual-run + win-check + `make SAN=1 clean test` | — |
| macOS | `make test` + conformance 全集 | dual-run（快速后端只出 Linux ELF）；SAN（macOS ASan 未验，Linux 为消毒门） |
| Windows | MinGW gcc 以真实 Win32 头编译 `heng_rt.c` 为 Windows 对象 + win-check 真实头 `-Werror` 核对 | `heng` 本体构建/运行（宿主仍 POSIX，见上「仍未移植」）；conformance 在 Windows 运行 |

Windows job 只证明运行时 Win32 分支在真实 MinGW 头下可编译，
不证明链接、运行或工具链全链；真机验收清单见上。CI 首跑
（2027-01-01）三 job 均红：Windows 真实头编译步绿、桩核对步因
桩头遮蔽真实头而红（已按上分流修复，待下一轮 CI 验证）。
